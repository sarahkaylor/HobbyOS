#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"
#include "errno.h"
#include "fat16.h"
#include "file_obj.h"
#include "frame.h"
#include "fs.h"
#include "mmu.h"
#include "page_cache.h"
#include "swap.h"
#include "vm.h"
#include "blk_cache.h"
#include "virtio_blk.h"
#include "process.h"
static int *vm_test_fdt_take(void); /* C1-k5: fake fd tables (below) */

extern void uart_puts(const char *s);
extern void print_int(int v);
extern void uart_print_hex(uint64_t v); /* so-vm lane A: physaddr evidence */
#ifdef KERNEL_MODE_UNIT_TEST
/* M6/L77: the publish-path identity assertion's seam and counters (vm.c). */
extern void vm_test_corrupt_next_publish(int on);
extern uint32_t vm_test_id_fail(void);
extern uint32_t vm_test_id_checks(void);
#endif

/* P2.2 (S2) window/paging unit tests.  Everything here runs against the
 * real frame allocator and the real arch page-table code (the same paths
 * the loader and the scheduler use), then restores the pool exactly.
 *
 * AS tags 60..63 are reserved for this suite (L12 raised MAX_PROCESSES to
 * 192, so 60..63 is inside the table but no process holds those slots at
 * test time; each test tears its AS down before the next one starts, so a
 * leaked table frame shows up as a count mismatch). */

#define VM_TEST_TAG 60

static void test_vm_as_lifecycle(void) {
  tests_run++;
  uart_puts("  Running test_vm_as_lifecycle...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as) {
    uart_puts("ASSERTION FAILED: vm_as_create returned NULL\n");
    return;
  }
  EXPECT_EQ(as->ver, AS_V2);
  EXPECT_EQ((as->root_phys != 0), 1);
  EXPECT_EQ((as->root_phys & 0xFFF), 0);
  EXPECT_EQ((as->asid == VM_TEST_TAG), 1);
  EXPECT_EQ(as->nr, 0);
  EXPECT_EQ(as->resident_frames, 0);
  EXPECT_EQ((as->table_frames >= 1), 1); /* at least the root */
  EXPECT_EQ((frame_free_count() < free0), 1);

  /* A second create for the same tag is rejected while a live owner holds it.
     GB-217 added the other half of this contract: an AS-pool entry that no
     PCB and no CPU claim points at is an ORPHAN, and vm_as_create() reclaims
     it rather than failing every future spawn of that pid.  The unit tier has
     no process for tag 60, so without a planted claim this is the reclaim
     path -- plant the claim the kernel's process_still_running() reads, as
     process_test.c does for its own pid-claim cases. */
  int saved_claim = cpu_current_pids[0];
  cpu_current_pids[0] = (int)VM_TEST_TAG;
  EXPECT_EQ((vm_as_create(VM_TEST_TAG) == 0), 1);
  cpu_current_pids[0] = saved_claim;
  /* Tag 0 is illegal. */
  EXPECT_EQ((vm_as_create(0) == 0), 1);

  vm_as_teardown(as);
  /* Teardown returns the pool to exactly the prior state: root frame,
     table frames and the region-array frame all come back. */
  EXPECT_EQ(frame_free_count(), free0);

  /* Idempotent: a second teardown is a no-op. */
  vm_as_teardown(as);
  EXPECT_EQ(frame_free_count(), free0);

  /* And the tag can be recreated after teardown. */
  struct addr_space *as2 = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as2 != 0), 1);
  vm_as_teardown(as2);
  EXPECT_EQ(frame_free_count(), free0);
}

static void test_vm_as_orphan_reclaim(void) {
  tests_run++;
  uart_puts("  Running test_vm_as_orphan_reclaim...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;
  /* Abandon it exactly as a deferred-release race does: no teardown, no PCB,
     no claim.  GB-217: the next create for that pid must RECLAIM the entry
     (otherwise every later spawn of the pid reports "no address space"). */
  uint32_t before = vm_as_reclaim_count();
  struct addr_space *as2 = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as2 != 0), 1);
  EXPECT_EQ(vm_as_reclaim_count() == before + 1, 1);
  if (as2)
    vm_as_teardown(as2);
  EXPECT_EQ(frame_free_count(), free0);
}

static void test_vm_region_list(void) {
  tests_run++;
  uart_puts("  Running test_vm_region_list...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;

  /* Insert one region at the image slot. */
  EXPECT_EQ(vm_region_insert(as, USER_IMG_BASE, 0x4000,
                             VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC,
                             VMK_IMG, VM_MAP_PRIVATE, 0, 0),
            0);
  EXPECT_EQ(as->nr, 1);
  struct vm_region *r = vm_region_find(as, USER_IMG_BASE);
  EXPECT_EQ((r != 0), 1);
  if (r) {
    EXPECT_EQ(r->kind, VMK_IMG);
    EXPECT_EQ(r->len, 0x4000ULL);
  }
  /* Every page of the region hits; one byte past misses; a hole misses. */
  EXPECT_EQ((vm_region_find(as, USER_IMG_BASE + 0x3FFF) != 0), 1);
  EXPECT_EQ((vm_region_find(as, USER_IMG_BASE + 0x4000) == 0), 1);
  EXPECT_EQ((vm_region_find(as, USER_IMG_BASE - 0x1000) == 0), 1);

  /* Overlap is rejected. */
  EXPECT_EQ(vm_region_insert(as, USER_IMG_BASE + 0x2000, 0x2000,
                             VM_PROT_READ, VMK_ANON, VM_MAP_PRIVATE, 0, 0),
            -1);
  EXPECT_EQ(as->nr, 1);

  /* Adjacent + identical merges (prot of the second insert differs ->
     no merge; then identical -> merge). */
  EXPECT_EQ(vm_region_insert(as, USER_IMG_BASE + 0x4000, 0x4000,
                             VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC,
                             VMK_IMG, VM_MAP_PRIVATE, 0, 0),
            0);
  EXPECT_EQ(as->nr, 1);
  r = vm_region_find(as, USER_IMG_BASE);
  EXPECT_EQ((r && r->len == 0x8000), 1);

  /* A different kind is a separate region, sorted after. */
  EXPECT_EQ(vm_region_insert(as, USER_MAIN_STK_LIMIT_V2, USER_MAIN_STK_SIZE,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_STACK,
                             VM_MAP_PRIVATE, 0, 0),
            0);
  EXPECT_EQ(as->nr, 2);
  EXPECT_EQ((vm_region_find(as, USER_MAIN_STK_LIMIT_V2)->kind == VMK_STACK), 1);
  /* The guard gap below the stack limit is a hole. */
  EXPECT_EQ((vm_region_find(as, USER_MAIN_STK_GUARD_LIMIT_V2) == 0), 1);

  /* Above the window is rejected; unaligned is rejected. */
  EXPECT_EQ(vm_region_insert(as, USER_VA_TOP - 0x1000, 0x2000, VM_PROT_READ,
                             VMK_ANON, VM_MAP_PRIVATE, 0, 0),
            -1);
  EXPECT_EQ(vm_region_insert(as, USER_IMG_BASE, 0x2345, VM_PROT_READ,
                             VMK_ANON, VM_MAP_PRIVATE, 0, 0),
            -1);

  /* Removal: whole-region, then a trimmed region vanishes cleanly. */
  EXPECT_EQ(vm_region_remove(as, USER_IMG_BASE, 0x8000), 0);
  EXPECT_EQ(as->nr, 1);
  EXPECT_EQ(vm_region_remove(as, USER_IMG_BASE, 0x8000), 0); /* idempotent */
  EXPECT_EQ(vm_region_remove(as, USER_MAIN_STK_LIMIT_V2, USER_MAIN_STK_SIZE), 0);
  EXPECT_EQ(as->nr, 0);

  vm_as_teardown(as);
  EXPECT_EQ(frame_free_count(), free0);
}

static void test_vm_map_grow_commit(void) {
  tests_run++;
  uart_puts("  Running test_vm_map_grow_commit...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;
  int after_create = frame_free_count();

  /* Region over two pages at the heap slot; map two frames. */
  uint64_t base = USER_HEAP_BASE_V2;
  EXPECT_EQ(vm_region_insert(as, base, 0x2000, VM_PROT_READ | VM_PROT_WRITE,
                             VMK_HEAP, VM_MAP_PRIVATE, 0, 0),
            0);
  int f0 = frame_free_count();
  uint64_t p0 = frame_alloc_zeroed();
  uint64_t p1 = frame_alloc_zeroed();
  EXPECT_EQ((p0 != 0 && p1 != 0), 1);
  EXPECT_EQ(vm_map_page(as, base, p0, VM_PROT_READ | VM_PROT_WRITE, VMK_HEAP), 0);
  EXPECT_EQ(vm_map_page(as, base + 0x1000, p1, VM_PROT_READ | VM_PROT_WRITE,
                        VMK_HEAP),
            0);
  EXPECT_EQ(as->resident_frames, 2);
  /* The maps may also have grown the AS's table set (L2/L3 allocation);
     those frames are the AS's until teardown, so the unmap baseline is
     taken here, after the tables exist. */
  int f_mapped = frame_free_count();

  /* The arch walk sees them (this is the CR3/TTBR0 translation the user
     will use), and vm_range_ok accepts the whole span. */
  uint64_t leaf = 0;
  EXPECT_EQ(vm_arch_walk(as, base, &leaf), 0);
  EXPECT_EQ((leaf != 0), 1);
  EXPECT_EQ(vm_arch_walk(as, base + 0x2000, 0), -1);
  struct process fake;
  for (unsigned i = 0; i < sizeof(fake); i++)
    ((unsigned char *)&fake)[i] = 0;
  fake.as = as;
  EXPECT_EQ(vm_range_ok(&fake, base, 0x2000, 1), 0);
  /* Unmapped third page inside no region -> rejected. */
  EXPECT_EQ(vm_range_ok(&fake, base + 0x2000, 0x1000, 0), -1);
  /* Write check against a read-only... region has RW, so flip and check. */
  EXPECT_EQ(vm_region_remove(as, base, 0x2000), 0);
  EXPECT_EQ(vm_range_ok(&fake, base, 0x1000, 0), -1);

  /* Unmap frees the leaves back to the pool (exactly the two pages; the
     table frames stay with the AS until teardown). */
  EXPECT_EQ(vm_unmap_page(as, base), 0);
  EXPECT_EQ(vm_unmap_page(as, base + 0x1000), 0);
  EXPECT_EQ(as->resident_frames, 0);
  EXPECT_EQ(frame_free_count(), f_mapped + 2);

  /* Bad-argument paths: misaligned VA, out-of-window VA. */
  EXPECT_EQ(vm_map_page(as, base + 1, p0, VM_PROT_READ, VMK_HEAP), -1);
  EXPECT_EQ(vm_map_page(as, USER_VA_TOP, p0, VM_PROT_READ, VMK_HEAP), -1);
  EXPECT_EQ(vm_unmap_page(as, USER_VA_BASE - 0x1000), 0); /* absent = ok */

  vm_as_teardown(as);
  EXPECT_EQ(frame_free_count(), free0);
  (void)after_create;
  (void)f0;
}

static void test_vm_windows_distinct(void) {
  tests_run++;
  uart_puts("  Running test_vm_windows_distinct...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;

  /* One region per slot: the windows must not overlap each other. */
  EXPECT_EQ(vm_region_insert(as, USER_IMG_BASE, 0x1000,
                             VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC,
                             VMK_IMG, VM_MAP_PRIVATE, 0, 0),
            0);
  EXPECT_EQ(vm_region_insert(as, USER_HEAP_BASE_V2, 0x1000,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_HEAP,
                             VM_MAP_PRIVATE, 0, 0),
            0);
  EXPECT_EQ(vm_region_insert(as, USER_MMAP_BASE_V2, 0x1000,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                             VM_MAP_PRIVATE, 0, 0),
            0);
  EXPECT_EQ(vm_region_insert(as, USER_TSTK_BASE_V2, 0x1000,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_STACK,
                             VM_MAP_PRIVATE, 0, 0),
            0);
  EXPECT_EQ(vm_region_insert(as, USER_MAIN_STK_LIMIT_V2, 0x1000,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_STACK,
                             VM_MAP_PRIVATE, 0, 0),
            0);
  EXPECT_EQ(as->nr, 5);

  /* Slot ordering holds: each base is inside its own region only. */
  EXPECT_EQ((vm_region_find(as, USER_IMG_BASE)->kind == VMK_IMG), 1);
  EXPECT_EQ((vm_region_find(as, USER_HEAP_BASE_V2)->kind == VMK_HEAP), 1);
  EXPECT_EQ((vm_region_find(as, USER_MMAP_BASE_V2)->kind == VMK_ANON), 1);
  EXPECT_EQ((vm_region_find(as, USER_TSTK_BASE_V2)->kind == VMK_STACK), 1);
  EXPECT_EQ(
      (vm_region_find(as, USER_MAIN_STK_LIMIT_V2)->kind == VMK_STACK), 1);
  /* Inter-slot holes are holes. */
  EXPECT_EQ((vm_region_find(as, USER_IMG_BASE + 0x1000) == 0), 1);
  EXPECT_EQ((vm_region_find(as, USER_HEAP_BASE_V2 - 0x1000) == 0), 1);
  EXPECT_EQ((vm_region_find(as, USER_MMAP_BASE_V2 - 0x1000) == 0), 1);

  /* PROT_NONE region (design section 1.3): the range is covered but the
     access check fails both read and write. */
  EXPECT_EQ(vm_region_insert(as, USER_MMAP_BASE_V2 + 0x10000, 0x1000, 0,
                             VMK_ANON, VM_MAP_PRIVATE, 0, 0),
            0);
  struct process fake;
  for (unsigned i = 0; i < sizeof(fake); i++)
    ((unsigned char *)&fake)[i] = 0;
  fake.as = as;
  EXPECT_EQ(vm_range_ok(&fake, USER_MMAP_BASE_V2 + 0x10000, 0x1000, 0), -1);
  EXPECT_EQ(vm_range_ok(&fake, USER_MMAP_BASE_V2 + 0x10000, 0x1000, 1), -1);

  /* The stack guard gap is NOT covered by the stack region. */
  EXPECT_EQ(vm_range_ok(&fake, USER_MAIN_STK_GUARD_LIMIT_V2, 0x1000, 0), -1);

  vm_as_teardown(as);
  EXPECT_EQ(frame_free_count(), free0);
}

static void test_vm_hole_find(void) {
  tests_run++;
  uart_puts("  Running test_vm_hole_find...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;

  /* Empty AS: the first hole is the aligned start. */
  EXPECT_EQ((vm_hole_find(as, USER_MMAP_BASE_V2, USER_MMAP_LIMIT_V2, 0x2000) ==
             USER_MMAP_BASE_V2),
            1);

  EXPECT_EQ(vm_region_insert(as, USER_MMAP_BASE_V2 + 0x10000, 0x1000,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                             VM_MAP_PRIVATE, 0, 0),
            0);
  /* The VM_HOLE_GAP invariant: a new mapping must keep a raw >=64 KiB gap
     from the existing region, so the 0x1000 request skips past it even
     though the space below is physically free. */
  uint64_t h = vm_hole_find(as, USER_MMAP_BASE_V2, USER_MMAP_LIMIT_V2, 0x1000);
  EXPECT_EQ((h == USER_MMAP_BASE_V2 + 0x11000), 1);
  /* A span that starts at the existing region and has less room after it
     than requested finds no hole at all. */
  EXPECT_EQ((vm_hole_find(as, USER_MMAP_BASE_V2 + 0x10000,
                          USER_MMAP_BASE_V2 + 0x12000, 0x2000) == 0),
            1);
  uint64_t h2 = vm_hole_find(as, USER_MMAP_BASE_V2, USER_MMAP_LIMIT_V2, 0x8000);
  EXPECT_EQ((h2 == USER_MMAP_BASE_V2 + 0x11000), 1);

  vm_as_teardown(as);
  EXPECT_EQ(frame_free_count(), free0);
}

/* P2.3 (S3, design sections 3/5.1-5.5): demand + the fault classifier. */
static void test_vm_demand_fault(void) {
  tests_run++;
  uart_puts("  Running test_vm_demand_fault...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;

  EXPECT_EQ(vm_region_insert(as, USER_MMAP_BASE_V2, 0x2000,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                             VM_MAP_PRIVATE, 0, 0),
            0);
  struct process fake;
  for (unsigned i = 0; i < sizeof(fake); i++)
    ((unsigned char *)&fake)[i] = 0;
  fake.as = as;
  int f1 = frame_free_count();

  /* S3 change: the range check now materializes (demand) instead of
     failing on non-residency. */
  EXPECT_EQ(vm_range_ok(&fake, USER_MMAP_BASE_V2, 0x1000, 0), 0);
  EXPECT_EQ(as->resident_frames, 1);
  EXPECT_EQ((frame_free_count() < f1), 1);
  /* ... and the second page too. */
  EXPECT_EQ(vm_touch(&fake, USER_MMAP_BASE_V2 + 0x1000, 1, 1), 0);
  EXPECT_EQ(as->resident_frames, 2);

  /* Holes fail: below the region, and the inter-slot gap. */
  EXPECT_EQ(vm_touch(&fake, USER_MMAP_BASE_V2 - 0x1000, 1, 0), -1);
  EXPECT_EQ(vm_range_ok(&fake, USER_MMAP_BASE_V2 + 0x2000, 0x1000, 0), -1);

  /* The fault classifier: hole -> HOLE (kill); absent in-region -> demand.
     w5 (iv): a present-but-permissive page is the L9 prefetch race (the
     prefetch mapped it between the hardware's walk and this handler), so
     it is a TLB-flush-and-RETRY (0), bounded: after FAULT_RETRY_MAX
     consecutive present-faults on the SAME VA it is a real fault (1,
     "PROT").  Genuine permission violations still kill (line 355+). */
  const char *why = 0;
  EXPECT_EQ(vm_handle_fault(&fake, USER_MMAP_BASE_V2 + 0x2000, 0, 0, &why), 1);
  EXPECT_EQ((why && why[0] == 'H'), 1); /* "HOLE" */
  /* present + permissive: retry, never kill */
  EXPECT_EQ(vm_handle_fault(&fake, USER_MMAP_BASE_V2, 0, 0, &why), 0);
  EXPECT_EQ(vm_handle_fault(&fake, USER_MMAP_BASE_V2, 0, 0, &why), 0);
  EXPECT_EQ(vm_handle_fault(&fake, USER_MMAP_BASE_V2, 0, 0, &why), 0);
  EXPECT_EQ(vm_handle_fault(&fake, USER_MMAP_BASE_V2, 0, 0, &why), 0);
  EXPECT_EQ(vm_handle_fault(&fake, USER_MMAP_BASE_V2, 0, 0, &why), 1);
  EXPECT_EQ((why && why[0] == 'P'), 1); /* budget exhausted: "PROT" */
  /* a different VA resets the retry budget */
  EXPECT_EQ(vm_handle_fault(&fake, USER_MMAP_BASE_V2 + 0x1000, 0, 0, &why), 0);
  EXPECT_EQ(vm_handle_fault(&fake, USER_MMAP_BASE_V2 + 0x1000, 0, 0, &why), 0);

  /* A fresh page faults in as zero-fill: the walk must now succeed (the
     zero-content half of demand-zero is proven end to end by MMTEST,
     which reads back pages under its own AS). */
  struct vm_region *r = vm_region_find(as, USER_MMAP_BASE_V2);
  EXPECT_EQ((r != 0), 1);
  uint64_t leaf = 0;
  EXPECT_EQ(vm_arch_walk(as, USER_MMAP_BASE_V2, &leaf), 0);
  EXPECT_EQ((leaf & 1), 1);

  /* Write-protect the whole span: a read-only region kills a write. */
  EXPECT_EQ(vm_mprotect(&fake, USER_MMAP_BASE_V2, 0x2000, VM_PROT_READ), 0);
  EXPECT_EQ(vm_handle_fault(&fake, USER_MMAP_BASE_V2 + 0x1000, 1, 0, &why), 1);
  EXPECT_EQ((why && why[0] == 'P'), 1);
  /* And the pages were re-encoded, not zapped, by the RW->RO change. */
  EXPECT_EQ(as->resident_frames, 2);

  /* PROT_NONE zaps the resident leaves (design 4.4 divergence). */
  EXPECT_EQ(vm_mprotect(&fake, USER_MMAP_BASE_V2, 0x2000, 0), 0);
  EXPECT_EQ(as->resident_frames, 0);
  EXPECT_EQ(vm_arch_walk(as, USER_MMAP_BASE_V2, 0), -1);

  vm_as_teardown(as);
  EXPECT_EQ(frame_free_count(), free0);
}

/* P2.3 (S3, design section 4.1): the v2 mmap family at the vm layer. */
static void test_vm_mmap_family(void) {
  tests_run++;
  uart_puts("  Running test_vm_mmap_family...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;
  struct process fake;
  for (unsigned i = 0; i < sizeof(fake); i++)
    ((unsigned char *)&fake)[i] = 0;
  fake.as = as;

  /* First anonymous mapping lands at the arena base. */
  int64_t b1 = vm_mmap(&fake, 0, 0x2000, VM_PROT_READ | VM_PROT_WRITE,
                       VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  EXPECT_EQ((b1 == (int64_t)USER_MMAP_BASE_V2), 1);
  /* The second keeps the hook gap. */
  int64_t b2 = vm_mmap(&fake, 0, 0x1000, VM_PROT_READ,
                       VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  EXPECT_EQ((b2 >= (int64_t)USER_MMAP_BASE_V2 + 0x2000), 1);
  EXPECT_EQ((b2 > b1), 1);

  /* fd-backed and MAP_SHARED are S4: rejected, and a bad len too.  Pin the
     fake fd table first: a zeroed struct reads global fd 0, which an earlier
     suite may have left holding a real file — and a regular-file fd is now
     a legal (file-backed) mmap source.  fd 3 CLOSED is the deterministic
     "not a mappable fd" case: -ENOTSUP, unchanged. */
  fake.open_fds = vm_test_fdt_take(); /* C1-k5: the table is a pointer */
  fake.open_fds[3] = -1;
  EXPECT_EQ(vm_mmap(&fake, 0, 0x1000, VM_PROT_READ, VM_MAP_PRIVATE, 3, 0),
            -ENOTSUP);
  EXPECT_EQ(vm_mmap(&fake, 0, 0, VM_PROT_READ, VM_MAP_PRIVATE, -1, 0), -EINVAL);

  /* MAP_FIXED places exactly. */
  uint64_t fix = USER_MMAP_BASE_V2 + 0x100000;
  int64_t b3 = vm_mmap(&fake, fix, 0x1000, VM_PROT_READ | VM_PROT_WRITE,
                       VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_FIXED, -1, 0);
  EXPECT_EQ((b3 == (int64_t)fix), 1);

  /* mprotect: hole -> -ENOMEM; covered -> ok and visible in the list. */
  EXPECT_EQ(vm_mprotect(&fake, USER_MMAP_BASE_V2 + 0x200000, 0x1000,
                        VM_PROT_READ),
            -ENOMEM);
  EXPECT_EQ(vm_mprotect(&fake, fix, 0x1000, VM_PROT_READ), 0);
  struct vm_region *r = vm_region_find(as, fix);
  EXPECT_EQ((r && r->prot == VM_PROT_READ), 1);

  /* Demand one page of the fixed mapping, then madvise it away. */
  EXPECT_EQ(vm_touch(&fake, fix, 1, 0), 0);
  EXPECT_EQ(as->resident_frames, 1);
  EXPECT_EQ(vm_madvise(&fake, fix, 0x1000, VM_MADV_DONTNEED), 0);
  EXPECT_EQ(as->resident_frames, 0);
  EXPECT_EQ(vm_arch_walk(as, fix, 0), -1);
  /* The mapping itself survives DONTNEED. */
  EXPECT_EQ((vm_region_find(as, fix) != 0), 1);
  /* Unknown advice is a no-op; an unmapped address is -ENOMEM (Linux). */
  EXPECT_EQ(vm_madvise(&fake, fix, 0x1000, 99), 0);
  EXPECT_EQ(vm_madvise(&fake, USER_MMAP_BASE_V2 + 0x300000, 0x1000,
                       VM_MADV_DONTNEED),
            -ENOMEM);
  /* Partially mapped span: zaps the mapped portion AND returns -ENOMEM. */
  EXPECT_EQ(vm_touch(&fake, fix, 1, 0), 0);
  EXPECT_EQ(as->resident_frames, 1);
  EXPECT_EQ(vm_madvise(&fake, fix, 0x2000, VM_MADV_DONTNEED), -ENOMEM);
  EXPECT_EQ(as->resident_frames, 0);
  EXPECT_EQ(vm_arch_walk(as, fix, 0), -1);

  /* Lazy MADV_FREE: with ample free RAM, preserves resident page without
   * zapping/shootdown, while still returning -ENOMEM on any unmapped hole. */
  EXPECT_EQ(vm_touch(&fake, fix, 1, 0), 0);
  EXPECT_EQ(as->resident_frames, 1);
  EXPECT_EQ(vm_madvise(&fake, fix, 0x1000, VM_MADV_FREE), 0);
  if (frame_free_count() > 16384) {
    EXPECT_EQ(as->resident_frames, 1);
    EXPECT_EQ(vm_arch_walk(as, fix, 0), 0);
  }
  EXPECT_EQ(vm_madvise(&fake, fix, 0x2000, VM_MADV_FREE), -ENOMEM);

  /* munmap drops the mapping (and its resident pages). */
  EXPECT_EQ(vm_touch(&fake, fix, 1, 0), 0);
  EXPECT_EQ(vm_munmap_range(&fake, fix, 0x1000), 0);
  EXPECT_EQ((vm_region_find(as, fix) == 0), 1);
  EXPECT_EQ(vm_munmap_range(&fake, fix, 0x1000), -EINVAL);

  vm_as_teardown(as);
  EXPECT_EQ(frame_free_count(), free0);
}

/* P2.4 (S4, design section 10 item 5): shared objects -- the memfd-object
 * / MAP_SHARED core at the vm layer.  Object create/ftruncate/seals; two
 * independent address spaces mapping one object materialize the SAME
 * frame; refcounts unwind back to the exact baseline frame count. */
static void test_vm_shared_objects(void) {
  tests_run++;
  uart_puts("  Running test_vm_shared_objects...\n");

  int free0 = frame_free_count();
  struct vm_object *o = vm_object_create(VM_OBJ_MEMFD, 0);
  EXPECT_EQ((o != 0), 1);
  if (!o)
    return;

  /* ftruncate sets the capacity; pages stay sparse until touched. */
  EXPECT_EQ(vm_object_size(o), 0);
  EXPECT_EQ(vm_object_truncate(o, 0x3000), 0);
  EXPECT_EQ(vm_object_size(o), 0x3000);

  /* Seals (design 4.3, OQ7 minimal set): SHRINK blocks shrink, GROW
     blocks grow, SEAL latches against any further seal. */
  EXPECT_EQ(vm_object_add_seals(o, VM_SEAL_SHRINK), 0);
  EXPECT_EQ(vm_object_truncate(o, 0x1000), -EPERM);
  EXPECT_EQ(vm_object_truncate(o, 0x4000), 0);
  EXPECT_EQ(vm_object_add_seals(o, VM_SEAL_GROW | VM_SEAL_WRITE), 0);
  EXPECT_EQ(vm_object_get_seals(o),
            VM_SEAL_SHRINK | VM_SEAL_GROW | VM_SEAL_WRITE);
  EXPECT_EQ(vm_object_truncate(o, 0x8000), -EPERM);
  EXPECT_EQ(vm_object_add_seals(o, VM_SEAL_SEAL), 0);
  EXPECT_EQ(vm_object_add_seals(o, VM_SEAL_SHRINK), -EPERM);

  /* Two fake groups map the same object span. */
  struct process f1, f2;
  for (unsigned i = 0; i < sizeof(f1); i++)
    ((unsigned char *)&f1)[i] = 0;
  for (unsigned i = 0; i < sizeof(f2); i++)
    ((unsigned char *)&f2)[i] = 0;
  f1.as = vm_as_create(VM_TEST_TAG + 1);
  f2.as = vm_as_create(VM_TEST_TAG + 2);
  EXPECT_EQ((f1.as != 0 && f2.as != 0), 1);
  if (!f1.as || !f2.as) {
    if (f1.as)
      vm_as_teardown(f1.as);
    if (f2.as)
      vm_as_teardown(f2.as);
    vm_object_unref(o);
    return;
  }
  EXPECT_EQ(vm_region_insert(f1.as, USER_MMAP_BASE_V2, 0x2000,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_SHARED,
                             VM_MAP_SHARED, o, 0),
            0);
  EXPECT_EQ(vm_region_insert(f2.as, USER_MMAP_BASE_V2, 0x2000,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_SHARED,
                             VM_MAP_SHARED, o, 0),
            0);

  /* First touch in each AS: the same backing frame must come back. */
  EXPECT_EQ(vm_touch(&f1, USER_MMAP_BASE_V2, 8, 1), 0);
  EXPECT_EQ(vm_touch(&f2, USER_MMAP_BASE_V2, 8, 1), 0);
  uint64_t l1 = 0, l2 = 0;
  EXPECT_EQ(vm_arch_walk(f1.as, USER_MMAP_BASE_V2, &l1), 0);
  EXPECT_EQ(vm_arch_walk(f2.as, USER_MMAP_BASE_V2, &l2), 0);
  l1 = vm_arch_leaf_phys(l1); /* walk returns the full leaf: mask attrs */
  l2 = vm_arch_leaf_phys(l2);
  EXPECT_EQ((l1 != 0 && l1 == l2), 1);
  EXPECT_EQ(vm_object_page_locked(o, 0), l1);

  /* Write visibility both ways (one physical frame). */
  *(volatile uint64_t *)phys_to_virt(l1) = 0x5A5A1234ULL;
  EXPECT_EQ(*(volatile uint64_t *)phys_to_virt(l2), 0x5A5A1234ULL);
  *(volatile uint64_t *)phys_to_virt(l2) = 0x0BADF00DULL;
  EXPECT_EQ(*(volatile uint64_t *)phys_to_virt(l1), 0x0BADF00DULL);

  /* Page 1 is sparse and independent (fresh zero frame). */
  EXPECT_EQ(vm_touch(&f1, USER_MMAP_BASE_V2 + 0x1000, 8, 1), 0);
  uint64_t l1b = 0;
  EXPECT_EQ(vm_arch_walk(f1.as, USER_MMAP_BASE_V2 + 0x1000, &l1b), 0);
  l1b = vm_arch_leaf_phys(l1b);
  EXPECT_EQ((l1b != 0 && l1b != l1), 1);
  EXPECT_EQ(*(volatile uint64_t *)phys_to_virt(l1b), 0);

  /* Teardown drops the region record refs; the create ref keeps the
     object (and its pages) alive until the final unref. */
  vm_as_teardown(f2.as);
  vm_as_teardown(f1.as);
  EXPECT_EQ((frame_free_count() < free0), 1);
  EXPECT_EQ(vm_object_page_locked(o, 0), l1);
  vm_object_unref(o);
  EXPECT_EQ(frame_free_count(), free0);
}

/* P2.4 (S4, design section 10 item 6): v2 fork clone at the vm layer.
 * Resident private pages are copied frame-by-frame (distinct frames, same
 * content, isolated); untouched pages stay holes; object pages re-map the
 * same shared frame; teardown returns the pool to the baseline. */
static void test_vm_as_clone_fork(void) {
  tests_run++;
  uart_puts("  Running test_vm_as_clone_fork...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_TEST_TAG + 3);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;
  struct process p;
  for (unsigned i = 0; i < sizeof(p); i++)
    ((unsigned char *)&p)[i] = 0;
  p.as = as;

  int64_t b = vm_mmap(&p, 0, 0x4000, VM_PROT_READ | VM_PROT_WRITE,
                      VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  EXPECT_EQ((b > 0), 1);
  if (b <= 0) {
    vm_as_teardown(as);
    return;
  }
  /* Touch page 0 only; write a pattern. */
  EXPECT_EQ(vm_touch(&p, (uint64_t)b, 8, 1), 0);
  uint64_t lp = 0;
  EXPECT_EQ(vm_arch_walk(as, (uint64_t)b, &lp), 0);
  lp = vm_arch_leaf_phys(lp); /* mask the leaf's attribute bits */
  *(volatile uint64_t *)phys_to_virt(lp) = 0xA1B2C3D4ULL;

  /* An object-backed (memfd-style) region as well. */
  struct vm_object *o = vm_object_create(VM_OBJ_MEMFD, 0x1000);
  EXPECT_EQ((o != 0), 1);
  uint64_t ob = USER_MMAP_LIMIT_V2 - 0x2000;
  EXPECT_EQ(vm_region_insert(as, ob, 0x1000, VM_PROT_READ | VM_PROT_WRITE,
                             VMK_SHARED, VM_MAP_SHARED, o, 0),
            0);
  EXPECT_EQ(vm_touch(&p, ob, 8, 1), 0);
  uint64_t lo = 0;
  EXPECT_EQ(vm_arch_walk(as, ob, &lo), 0);
  lo = vm_arch_leaf_phys(lo);
  *(volatile uint64_t *)phys_to_virt(lo) = 0x1111222233334444ULL;

  struct addr_space *c = vm_as_clone(as, VM_TEST_TAG); /* tag 60, free again */
  EXPECT_EQ((c != 0), 1);
  if (!c) {
    vm_as_teardown(as);
    vm_object_unref(o);
    return;
  }

  uint64_t lc = 0;
  EXPECT_EQ(vm_arch_walk(c, (uint64_t)b, &lc), 0);
#ifdef __x86_64__
  /* C1-fork: the private page is SHARED copy-on-write: the same frame,
     read-only + COW in both, counted twice. */
  {
    uint64_t lpl = 0;
    EXPECT_EQ(vm_arch_walk(as, (uint64_t)b, &lpl), 0);
    EXPECT_EQ(vm_arch_leaf_cow(lpl), 1);
    EXPECT_EQ(vm_arch_leaf_writable(lpl), 0);
    EXPECT_EQ(vm_arch_leaf_cow(lc), 1);
    EXPECT_EQ(vm_arch_leaf_writable(lc), 0);
    EXPECT_EQ((vm_arch_leaf_phys(lc) == lp), 1);
    EXPECT_EQ(vm_cow_frame_shared(lp), 1);
  }
  /* A kernel-side write in the child breaks the share: a new frame with the
     same content, the parent's frame untouched and no longer shared. */
  {
    struct process pc;
    for (unsigned i = 0; i < sizeof(pc); i++)
      ((unsigned char *)&pc)[i] = 0;
    pc.as = c;
    EXPECT_EQ(vm_touch(&pc, (uint64_t)b, 8, 1), 0);
    EXPECT_EQ(vm_arch_walk(c, (uint64_t)b, &lc), 0);
    EXPECT_EQ(vm_arch_leaf_cow(lc), 0);
    EXPECT_EQ(vm_arch_leaf_writable(lc), 1);
    EXPECT_EQ(vm_cow_frame_shared(lp), 0);
  }
#endif
  /* Private page: present in the clone, DIFFERENT frame, same content. */
  lc = vm_arch_leaf_phys(lc);
  EXPECT_EQ((lc != 0 && lc != lp), 1);
  EXPECT_EQ(*(volatile uint64_t *)phys_to_virt(lc), 0xA1B2C3D4ULL);
  /* ...and the copies are isolated. */
  *(volatile uint64_t *)phys_to_virt(lc) = 0xDEADULL;
  EXPECT_EQ(*(volatile uint64_t *)phys_to_virt(lp), 0xA1B2C3D4ULL);
#ifdef __x86_64__
  /* The parent, now the frame's only mapper, takes its leaf back in place. */
  EXPECT_EQ(vm_touch(&p, (uint64_t)b, 8, 1), 0);
  {
    uint64_t lpl = 0;
    EXPECT_EQ(vm_arch_walk(as, (uint64_t)b, &lpl), 0);
    EXPECT_EQ((vm_arch_leaf_phys(lpl) == lp), 1);
    EXPECT_EQ(vm_arch_leaf_cow(lpl), 0);
    EXPECT_EQ(vm_arch_leaf_writable(lpl), 1);
  }
#endif
  /* The untouched page of the same region stays a hole in the clone. */
  EXPECT_EQ(vm_arch_walk(c, (uint64_t)b + 0x1000, 0), -1);
  /* Object page: the SAME shared frame, not a copy. */
  uint64_t lo2 = 0;
  EXPECT_EQ(vm_arch_walk(c, ob, &lo2), 0);
  lo2 = vm_arch_leaf_phys(lo2);
  EXPECT_EQ((lo2 == lo), 1);
  EXPECT_EQ(*(volatile uint64_t *)phys_to_virt(lo2), 0x1111222233334444ULL);

  /* Teardowns return every private frame; the object survives on the
     create ref (both records dropped the child/parent refs). */
  vm_as_teardown(c);
  vm_as_teardown(as);
  EXPECT_EQ(vm_object_page_locked(o, 0), lo);
  vm_object_unref(o);
  EXPECT_EQ(frame_free_count(), free0);
}

/* P2.4 (S4, design section 10 item 7): repeated create/map/touch/teardown
 * cycles leave the used-frame count exactly unchanged (leak check). */
static void test_vm_teardown_leak_cycles(void) {
  tests_run++;
  uart_puts("  Running test_vm_teardown_leak_cycles...\n");

  int free0 = frame_free_count();
  for (int i = 0; i < 4; i++) {
    struct addr_space *as = vm_as_create(VM_TEST_TAG + 1); /* tag 61 */
    EXPECT_EQ((as != 0), 1);
    if (!as)
      return;
    struct process p;
    for (unsigned j = 0; j < sizeof(p); j++)
      ((unsigned char *)&p)[j] = 0;
    p.as = as;
    int64_t b = vm_mmap(&p, 0, 0x8000, VM_PROT_READ | VM_PROT_WRITE,
                        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
    EXPECT_EQ((b > 0), 1);
    if (b <= 0) {
      vm_as_teardown(as);
      return;
    }
    EXPECT_EQ(vm_touch(&p, (uint64_t)b, 8, 1), 0);
    EXPECT_EQ(vm_touch(&p, (uint64_t)b + 0x4000, 8, 1), 0);
    /* churn: partial unmap, then a second mapping */
    EXPECT_EQ(vm_munmap_range(&p, (uint64_t)b + 0x4000, 0x1000), 0);
    int64_t b2 = vm_mmap(&p, 0, 0x1000, VM_PROT_READ | VM_PROT_WRITE,
                         VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
    EXPECT_EQ((b2 > 0), 1);
    vm_as_teardown(as);
  }
  EXPECT_EQ(frame_free_count(), free0);
}

/* cp/wine2: MAP_PRIVATE copy-on-write over a memfd / tmpfs object.
 *   (a) a read fault maps the object's OWN frame, read-only;
 *   (b) a later store into the object is visible through it (read-through);
 *   (c) a write fault copies: new writable frame, object untouched;
 *   (d) a write to a page the object never materialized is a private zero
 *       page and does not materialize the object's page;
 *   (e) vm_touch's kernel-side write breaks the copy the same way;
 *   (f) fork: an object-frame leaf stays the object's frame AND read-only in
 *       the child, a COW copy is copied again (isolated);
 *   (g) teardown frees every private copy and never the object's frames. */
static void test_vm_memfd_private_cow(void) {
  tests_run++;
  uart_puts("  Running test_vm_memfd_private_cow...\n");

  int free0 = frame_free_count();
  struct vm_object *o = vm_object_create(VM_OBJ_MEMFD, 0x4000);
  EXPECT_EQ((o != 0), 1);
  if (!o)
    return;
  uint64_t of0 = vm_object_page_locked(o, 0);
  uint64_t of3 = vm_object_page_locked(o, 0x3000);
  EXPECT_EQ((of0 != 0 && of3 != 0), 1);
  if (!of0 || !of3) {
    vm_object_unref(o);
    return;
  }
  *(volatile uint64_t *)phys_to_virt(of0) = 0x1111ULL;
  *(volatile uint64_t *)phys_to_virt(of3) = 0x4444ULL;

  struct process p;
  for (unsigned i = 0; i < sizeof(p); i++)
    ((unsigned char *)&p)[i] = 0;
  p.as = vm_as_create(VM_TEST_TAG + 1);
  EXPECT_EQ((p.as != 0), 1);
  if (!p.as) {
    vm_object_unref(o);
    return;
  }
  uint64_t b = USER_MMAP_BASE_V2;
  EXPECT_EQ(vm_region_insert(p.as, b, 0x4000, VM_PROT_READ | VM_PROT_WRITE,
                             VMK_LIB, VM_MAP_PRIVATE, o, 0),
            0);
  const char *why = 0;
  uint64_t lf = 0;

  /* (a) */
  EXPECT_EQ(vm_handle_fault(&p, b, 0, 0, &why), 0);
  EXPECT_EQ(vm_arch_walk(p.as, b, &lf), 0);
  EXPECT_EQ((vm_arch_leaf_phys(lf) == of0), 1);
  EXPECT_EQ(vm_arch_leaf_writable(lf), 0);
  /* (b) */
  *(volatile uint64_t *)phys_to_virt(of0) = 0x2222ULL;
  EXPECT_EQ(*(volatile uint64_t *)phys_to_virt(vm_arch_leaf_phys(lf)), 0x2222ULL);
  /* (c) */
  EXPECT_EQ(vm_handle_fault(&p, b, 1, 0, &why), 0);
  EXPECT_EQ(vm_arch_walk(p.as, b, &lf), 0);
  uint64_t c0 = vm_arch_leaf_phys(lf);
  EXPECT_EQ((c0 != 0 && c0 != of0), 1);
  EXPECT_EQ((vm_arch_leaf_writable(lf) != 0), 1);
  EXPECT_EQ(*(volatile uint64_t *)phys_to_virt(c0), 0x2222ULL);
  *(volatile uint64_t *)phys_to_virt(c0) = 0x3333ULL;
  EXPECT_EQ(*(volatile uint64_t *)phys_to_virt(of0), 0x2222ULL);
  EXPECT_EQ((vm_object_peek(o, 0) == of0), 1);
  /* (d) */
  EXPECT_EQ(vm_handle_fault(&p, b + 0x1000, 1, 0, &why), 0);
  EXPECT_EQ(vm_arch_walk(p.as, b + 0x1000, &lf), 0);
  EXPECT_EQ((vm_arch_leaf_writable(lf) != 0), 1);
  EXPECT_EQ(*(volatile uint64_t *)phys_to_virt(vm_arch_leaf_phys(lf)), 0ULL);
  EXPECT_EQ(vm_object_peek(o, 0x1000), 0ULL);
  /* (e) read touch -> object frame; write touch -> private copy */
  EXPECT_EQ(vm_touch(&p, b + 0x2000, 8, 0), 0);
  EXPECT_EQ(vm_arch_walk(p.as, b + 0x2000, &lf), 0);
  uint64_t of2 = vm_object_peek(o, 0x2000);
  EXPECT_EQ((of2 != 0 && vm_arch_leaf_phys(lf) == of2), 1);
  EXPECT_EQ(vm_arch_leaf_writable(lf), 0);
  EXPECT_EQ(vm_touch(&p, b + 0x2000, 8, 1), 0);
  EXPECT_EQ(vm_arch_walk(p.as, b + 0x2000, &lf), 0);
  EXPECT_EQ((vm_arch_leaf_phys(lf) != of2), 1);
  EXPECT_EQ((vm_arch_leaf_writable(lf) != 0), 1);
  /* page 3 stays the object's frame (read-only) for the fork check */
  EXPECT_EQ(vm_handle_fault(&p, b + 0x3000, 0, 0, &why), 0);

  /* (f) */
  struct addr_space *c = vm_as_clone(p.as, VM_TEST_TAG + 2);
  EXPECT_EQ((c != 0), 1);
  if (c) {
    uint64_t cl = 0;
    EXPECT_EQ(vm_arch_walk(c, b + 0x3000, &cl), 0);
    EXPECT_EQ((vm_arch_leaf_phys(cl) == of3), 1);
    EXPECT_EQ(vm_arch_leaf_writable(cl), 0);
    EXPECT_EQ(vm_arch_walk(c, b, &cl), 0);
#ifdef __x86_64__
    /* C1-fork: the parent's private copy is shared copy-on-write; the
       child's first write (here a kernel write) gives it its own frame. */
    EXPECT_EQ((vm_arch_leaf_phys(cl) == c0 && vm_arch_leaf_cow(cl)), 1);
    {
      struct process pc;
      for (unsigned i = 0; i < sizeof(pc); i++)
        ((unsigned char *)&pc)[i] = 0;
      pc.as = c;
      EXPECT_EQ(vm_touch(&pc, b, 8, 1), 0);
      EXPECT_EQ(vm_arch_walk(c, b, &cl), 0);
    }
#endif
    uint64_t cc0 = vm_arch_leaf_phys(cl);
    EXPECT_EQ((cc0 != c0 && cc0 != of0), 1);
    EXPECT_EQ(*(volatile uint64_t *)phys_to_virt(cc0), 0x3333ULL);
    *(volatile uint64_t *)phys_to_virt(cc0) = 0x5555ULL;
    EXPECT_EQ(*(volatile uint64_t *)phys_to_virt(c0), 0x3333ULL);
    vm_as_teardown(c);
  }

  /* (g) */
  vm_as_teardown(p.as);
  EXPECT_EQ(*(volatile uint64_t *)phys_to_virt(of0), 0x2222ULL);
  EXPECT_EQ((vm_object_peek(o, 0) == of0 && vm_object_peek(o, 0x3000) == of3), 1);
  vm_object_unref(o);
  EXPECT_EQ(frame_free_count(), free0);
}

/* cp/pfx (docs/cp-pfx.md): what an object far above the old 64 MiB cap costs
 * the kernel, measured in frames against the real allocator.  A 200 MiB
 * object (Wine's 64 MiB memfd x3, above P0's 192 MiB GPU BO) costs its frame
 * array -- 8 bytes per page, 51,200 entries = 101 frames, allocated
 * contiguously at create -- plus one frame per materialized page; a MAP_SHARED
 * mapping of all of it costs each address space its page tables (one 4 KiB
 * table per 2 MiB, ~100 + the upper levels).  Everything comes back at
 * teardown + unref.  At the 4 GiB cap (cp-sync; 1 GiB before) the array is
 * 2049 contiguous frames. */
static void test_vm_big_object_cost(void) {
  tests_run++;
  uart_puts("  Running test_vm_big_object_cost...\n");
  const uint64_t big = 200ULL << 20, npg = big / FRAME_SIZE;
  int free0 = frame_free_count();
  struct vm_object *o = vm_object_create(VM_OBJ_MEMFD, big);
  EXPECT_EQ((o != 0), 1);
  if (!o)
    return;
  int arr = free0 - frame_free_count();
  EXPECT_EQ(arr, 101);
  struct process p;
  for (unsigned i = 0; i < sizeof(p); i++)
    ((unsigned char *)&p)[i] = 0;
  p.as = vm_as_create(VM_TEST_TAG + 1);
  EXPECT_EQ((p.as != 0), 1);
  if (!p.as) {
    vm_object_unref(o);
    return;
  }
  int f_as = frame_free_count();
  uint64_t b = USER_MMAP_BASE_V2;
  EXPECT_EQ(vm_region_insert(p.as, b, big, VM_PROT_READ | VM_PROT_WRITE,
                             VMK_SHARED, VM_MAP_SHARED, o, 0),
            0);
  /* Materialize every page through the object (no lock-holding fault-path
     diagnostics: faulting all 51,200 pages through vm_handle_fault once held
     vm_lock with IRQs off for 930 ms in one fault -- a [PUB]/[PUBS] console
     row emitted under the lock -- and tripped the tier's IRQ-off budget), and
     fault one page per 2 MiB through the mapping: that is what builds every
     page table the full mapping needs. */
  const char *why = 0;
  int bad = 0;
  for (uint64_t i = 0; i < npg; i++) {
    uint64_t fr = vm_object_page_locked(o, i * FRAME_SIZE);
    if (!fr) { bad++; continue; }
    *(volatile uint64_t *)phys_to_virt(fr) = 0xB16B0000ULL + i;
  }
  for (uint64_t i = 0; i < npg; i += 512)
    if (vm_handle_fault(&p, b + i * FRAME_SIZE, 1, 0, &why) != 0)
      bad++;
  if (vm_handle_fault(&p, b + (npg - 1) * FRAME_SIZE, 1, 0, &why) != 0)
    bad++;
  EXPECT_EQ(bad, 0);
  uint64_t lf = 0;
  EXPECT_EQ(vm_arch_walk(p.as, b + (npg - 1) * FRAME_SIZE, &lf), 0);
  EXPECT_EQ(*(volatile uint64_t *)phys_to_virt(vm_arch_leaf_phys(lf)), 0xB16B0000ULL + npg - 1);
  int used = f_as - frame_free_count();      /* data + this AS's tables + region array */
  int tables = used - (int)npg;
  uart_puts("  [VMCOST] 200 MiB object: frame array=");
  print_int(arr);
  uart_puts(" frames, data=");
  print_int((int)npg);
  uart_puts(" frames, mapping overhead (page tables + region array)=");
  print_int(tables);
  uart_puts(" frames\n");
  EXPECT_EQ((tables >= 100 && tables <= 110), 1);
  vm_as_teardown(p.as);
  if (free0 - frame_free_count() != arr + (int)npg) {
    uart_puts("  [VMCOST] after teardown: used=");
    print_int(free0 - frame_free_count());
    uart_puts(" want=");
    print_int(arr + (int)npg);
    uart_puts("\n");
  }
  EXPECT_EQ(free0 - frame_free_count(), arr + (int)npg); /* tables back; pages stay the object's */
  vm_object_unref(o);
  EXPECT_EQ(frame_free_count(), free0);
  /* the ceiling itself: create costs only the array */
  struct vm_object *g = vm_object_create(VM_OBJ_MEMFD, VM_OBJ_MAX_BYTES);
  EXPECT_EQ((g != 0), 1);
  if (g) {
    int garr = free0 - frame_free_count();
    uart_puts("  [VMCOST] 4 GiB (VM_OBJ_MAX_BYTES) object: frame array=");
    print_int(garr);
    uart_puts(" contiguous frames\n");
    EXPECT_EQ(garr, (int)((VM_OBJ_MAX_FRAMES * 8) / FRAME_SIZE) + 1); /* 2049 at 4 GiB */
    vm_object_unref(g);
  }
  EXPECT_EQ((vm_object_create(VM_OBJ_MEMFD, VM_OBJ_MAX_BYTES + FRAME_SIZE) == 0), 1);
  EXPECT_EQ(frame_free_count(), free0);
}

/* L9 (prefetch): the eager first page — the entry page is resident right
 * after the loader mapped the image, everything else stays lazy. */
/* Helper: obtain a >=4 MiB FAT16 file filled with "HO_BIGLOAD_30MB\n".
 * Uses BIG.BIN when on FAT16 root, or lazily creates /VMBIG.BIN on the
 * mounted FAT16 ESP when "/" is ext2. */
static uint16_t vm_big_cluster = 0;
static uint32_t vm_big_size = 0;
static int vm_big_created = 0;

static int vm_test_get_big_bin(uint16_t *cluster_out, uint32_t *size_out) {
  if (vm_big_size >= (4u << 20) && vm_big_cluster != 0) {
    *cluster_out = vm_big_cluster;
    *size_out = vm_big_size;
    return 0;
  }
  struct fat16_dir_entry e;
  if (fat16_resolve_path("BIG.BIN", &e, 0, 0) == 0 &&
      e.file_size >= (4u << 20)) {
    vm_big_cluster = e.start_cluster;
    vm_big_size = e.file_size;
    *cluster_out = vm_big_cluster;
    *size_out = vm_big_size;
    return 0;
  }
  struct file f;
  if (fat16_open("/VMBIG.BIN", &f) != 0) return -1;
  if (f.fat16.entry.file_size < (4u << 20)) {
    static uint8_t pat_blk[4096];
    const char *pat = "HO_BIGLOAD_30MB\n";
    for (int i = 0; i < 4096; i++) pat_blk[i] = (uint8_t)pat[i & 15];
    uint32_t target = (4u << 20) + 16384u;
    uint32_t written = 0;
    while (written < target) {
      int w = fat16_write(&f, pat_blk, sizeof pat_blk);
      if (w != (int)sizeof pat_blk) {
        fat16_close(&f);
        return -1;
      }
      written += (uint32_t)w;
    }
    vm_big_created = 1;
  }
  vm_big_cluster = f.fat16.entry.start_cluster;
  vm_big_size = f.fat16.entry.file_size;
  fat16_close(&f);
  *cluster_out = vm_big_cluster;
  *size_out = vm_big_size;
  return (vm_big_size >= (4u << 20)) ? 0 : -1;
}

static void vm_test_cleanup_big_bin(void) {
  if (vm_big_created) {
    (void)fat16_unlink("/VMBIG.BIN");
    vm_big_created = 0;
  }
  vm_big_cluster = 0;
  vm_big_size = 0;
}

static void test_v2_image_first_page(void) {
  tests_run++;
  uart_puts("  Running test_v2_image_first_page...\n");

  uint16_t b_cluster = 0;
  uint32_t b_size = 0;
  if (vm_test_get_big_bin(&b_cluster, &b_size) != 0) {
    uart_puts("ASSERTION FAILED: BIG.BIN missing from the boot disk\n");
    tests_failed++;
    return;
  }

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_TEST_TAG + 1);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;

  as->img_active = 1;
  as->img_file_size = b_size;
  as->img_start_cluster = b_cluster;

  EXPECT_EQ(vm_region_insert(as, USER_IMG_BASE, 4 * FRAME_SIZE,
                             VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC,
                             VMK_IMG, VM_MAP_PRIVATE, 0, 0),
            0);
  EXPECT_EQ(vm_image_load_first_page(as), 0);
  uint64_t leaf = 0;
  EXPECT_EQ(vm_arch_walk(as, USER_IMG_BASE, &leaf), 0);
  const char *pat = "HO_BIGLOAD_30MB\n"; /* BIG.BIN's 16-byte generator unit */
  volatile uint8_t *p0 = (volatile uint8_t *)phys_to_virt(vm_arch_leaf_phys(leaf));
  int ok = 1;
  for (int i = 0; i < 16; i++) {
    if (p0[i] != (volatile uint8_t)pat[i])
      ok = 0;
  }
  EXPECT_EQ(ok, 1);
  /* The rest of the region stays lazy. */
  EXPECT_EQ(vm_arch_walk(as, USER_IMG_BASE + FRAME_SIZE, 0), -1);

  vm_as_teardown(as);
  EXPECT_EQ(frame_free_count(), free0);
}

/* L9 (prefetch): the background-loader engine driven synchronously (the
 * unit tier has no scheduler, so the kernel task itself cannot run here).
 * Sources the real 30 MB BIG.BIN from the boot disk and checks the
 * batched fill, the skip protocol, content parity and frame accounting. */
static void test_v2_image_prefetch(void) {
  tests_run++;
  uart_puts("  Running test_v2_image_prefetch...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;

  uint16_t cluster = 0;
  uint32_t fsize = 0;
  if (vm_test_get_big_bin(&cluster, &fsize) != 0) {
    uart_puts("ASSERTION FAILED: BIG.BIN missing from the boot disk\n");
    vm_as_teardown(as);
    return;
  }
  EXPECT_EQ((fsize >= (4u << 20)), 1);

  const uint64_t pages = 300; /* 1.2 MB window: 2 full batches + a tail */
  EXPECT_EQ(vm_region_insert(as, USER_IMG_BASE, pages * FRAME_SIZE,
                             VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC,
                             VMK_IMG, VM_MAP_PRIVATE, 0, 0),
            0);
  as->img_active = 1;
  as->img_file_size = fsize;
  as->img_start_cluster = cluster;

  /* The loader's eager first page; capture its frame to prove the
     prefetch pass skips (never remaps) resident pages. */
  EXPECT_EQ(vm_image_load_first_page(as), 0);
  uint64_t leaf0 = 0;
  EXPECT_EQ(vm_arch_walk(as, USER_IMG_BASE, &leaf0), 0);
  EXPECT_EQ((vm_arch_leaf_phys(leaf0) != 0), 1);

  struct vm_prefetch_stats st;
  int mapped = vm_image_prefetch_run(as, 0, pages, &st);
  EXPECT_EQ(st.stopped, 0);
  EXPECT_EQ(st.pages, pages);
  EXPECT_EQ(st.processed, pages);
  EXPECT_EQ(st.mapped, pages - 1); /* page 0 was already resident */
  EXPECT_EQ(st.skipped, 1);
  EXPECT_EQ((mapped == (int)(pages - 1)), 1);
  EXPECT_EQ((st.batches >= 3 && st.batches <= 8), 1); /* 300/128 -> 3 */

  uint64_t leaf0b = 0;
  EXPECT_EQ(vm_arch_walk(as, USER_IMG_BASE, &leaf0b), 0);
  EXPECT_EQ((leaf0b == leaf0), 1); /* skipped, not remapped */

  /* Every page resident; content byte-exact against a fresh positional
     read of the same file, plus the generator's 16-byte pattern at the
     window's page starts. */
  {
    uint64_t ref = frame_alloc();
    EXPECT_EQ((ref != 0), 1);
    int bad = 0;
    for (uint64_t p = 0; p < pages && ref; p++) {
      uint64_t leaf = 0;
      if (vm_arch_walk(as, USER_IMG_BASE + p * FRAME_SIZE, &leaf) != 0) {
        bad++;
        continue;
      }
      int n = fat16_read_direct_pos(cluster, fsize, ref, FRAME_SIZE,
                                    (uint32_t)(p * FRAME_SIZE));
      if (n != (int)FRAME_SIZE) {
        bad++;
        continue;
      }
      volatile uint8_t *a = (volatile uint8_t *)phys_to_virt(vm_arch_leaf_phys(leaf));
      volatile uint8_t *b = (volatile uint8_t *)phys_to_virt(ref);
      for (int i = 0; i < (int)FRAME_SIZE; i++) {
        if (a[i] != b[i]) {
          bad++;
          break;
        }
      }
      if (p == 0 || p == pages - 1) {
        const char *pat = "HO_BIGLOAD_30MB\n";
        for (int i = 0; i < 16; i++) {
          if (a[i] != (volatile uint8_t)pat[i])
            bad++;
        }
      }
    }
    if (ref)
      frame_free(ref);
    EXPECT_EQ(bad, 0);
  }

  /* A pass against a torn-down AS aborts without touching anything. */
  vm_as_teardown(as);
  struct vm_prefetch_stats st2;
  EXPECT_EQ(vm_image_prefetch_run(as, 0, pages, &st2) < 0, 1);
  EXPECT_EQ(frame_free_count(), free0);
}

/* w5 (iii): a page-table walk on a torn-down (zero-root) AS must return
 * -1 (absent) without dereferencing anything — the L9 prefetch kernel
 * task races a peer CPU's group teardown, and the w4-clang pid=5/pid=4
 * housekeeping EL1 fault (FAR 0xFFFF...F000, vm_arch_walk+0x2c) was a
 * walk deref of a dead/reused table chain.  Also (w5 iv): a recreated
 * AS must not inherit a stale fault-retry budget. */
static void test_vm_walk_dead_as_safe(void) {
  tests_run++;
  uart_puts("  Running test_vm_walk_dead_as_safe...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;

  /* Live walks: absent reports -1; after a map the same VA reports 0. */
  EXPECT_EQ(vm_arch_walk(as, USER_IMG_BASE, 0), -1);
  uint64_t fr = frame_alloc();
  EXPECT_EQ((fr != 0), 1);
  EXPECT_EQ(vm_arch_map(as, USER_IMG_BASE, fr,
                        VM_PROT_READ | VM_PROT_EXEC, VMK_IMG),
            0);
  EXPECT_EQ(vm_arch_walk(as, USER_IMG_BASE, 0), 0);

  /* Teardown zeroes the root; a subsequent walk must return absent
     WITHOUT dereferencing (any deref here is a kernel-mode fault). */
  vm_as_teardown(as);
  EXPECT_EQ(as->root_phys, 0);
  EXPECT_EQ(vm_arch_walk(as, USER_IMG_BASE, 0), -1);
  EXPECT_EQ(vm_arch_walk(as, USER_IMG_BASE + 0x1000, 0), -1);

  /* w5 (iv): a fresh AS on the same slot starts with a clean budget. */
  as->retry_va = 0x12345000u;
  as->retry_count = 9;
  struct addr_space *as2 = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as2 != 0), 1);
  if (as2) {
    EXPECT_EQ(as2->retry_count, 0);
    EXPECT_EQ(as2->retry_va, 0);
    vm_as_teardown(as2);
    EXPECT_EQ(frame_free_count(), free0);
  }
}

/* SEC-2 (security-plan.md #2): vm_user_read must validate and copy
 * atomically — never hand back a mapping it did not confirm under the same
 * lock, and never fault on holes / protection changes. */
static void test_vm_user_read(void) {
  tests_run++;
  uart_puts("  Running test_vm_user_read...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;
  EXPECT_EQ(vm_region_insert(as, USER_MMAP_BASE_V2, 0x2000,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                             VM_MAP_PRIVATE, 0, 0),
            0);
  struct process fake;
  for (unsigned i = 0; i < sizeof(fake); i++)
    ((unsigned char *)&fake)[i] = 0;
  fake.as = as;

  /* Materialize page one and stamp a pattern into its frame. */
  EXPECT_EQ(vm_touch(&fake, USER_MMAP_BASE_V2, 1, 1), 0);
  uint64_t leaf = 0;
  EXPECT_EQ(vm_arch_walk(as, USER_MMAP_BASE_V2, &leaf), 0);
  unsigned char *pa = (unsigned char *)phys_to_virt(vm_arch_leaf_phys(leaf));
  for (int i = 0; i < 64; i++)
    pa[i] = (unsigned char)(i + 0xA0);

  /* Read-back through the atomic primitive matches. */
  unsigned char out[80];
  EXPECT_EQ(vm_user_read(&fake, USER_MMAP_BASE_V2, out, 64), 0);
  int differs = 0;
  for (int i = 0; i < 64; i++)
    if (out[i] != (unsigned char)(i + 0xA0))
      differs = 1;
  EXPECT_EQ(differs, 0);

  /* Cross-page read materializes the second (lazy) page: succeeds. */
  for (int i = 0; i < 80; i++)
    out[i] = 0xFF;
  EXPECT_EQ(vm_user_read(&fake, USER_MMAP_BASE_V2 + 0xFF8, out, 16), 0);
  int nonzero = 0;
  for (int i = 0; i < 16; i++)
    if (out[i])
      nonzero = 1; /* both pages are zero-filled anon */
  EXPECT_EQ(nonzero, 0);

  /* Holes reject with -1 instead of faulting. */
  EXPECT_EQ(vm_user_read(&fake, USER_MMAP_BASE_V2 - 0x10, out, 16), -1);
  EXPECT_EQ(vm_user_read(&fake, USER_MMAP_BASE_V2 + 0x2000, out, 16), -1);

  /* Protection change is honored at read time: vm_mprotect rewrites the
     region (the same r->prot this primitive re-checks under lock). */
  EXPECT_EQ(vm_mprotect(&fake, USER_MMAP_BASE_V2, 0x1000, VM_PROT_WRITE), 0);
  EXPECT_EQ(vm_user_read(&fake, USER_MMAP_BASE_V2, out, 8), -1);

  /* Regression for the validate-then-use race: after a peer unmaps the
     page, an atomic read must NOT return stale bytes from the freed frame
     (the old pattern would have dereferenced it).  The anon region gets a
     fresh zeroed remap instead. */
  EXPECT_EQ(vm_mprotect(&fake, USER_MMAP_BASE_V2, 0x1000,
                        VM_PROT_READ | VM_PROT_WRITE),
            0);
  EXPECT_EQ(vm_unmap_page(as, USER_MMAP_BASE_V2), 0);
  for (int i = 0; i < 80; i++)
    out[i] = 0xFF;
  EXPECT_EQ(vm_user_read(&fake, USER_MMAP_BASE_V2, out, 64), 0);
  nonzero = 0;
  for (int i = 0; i < 64; i++)
    if (out[i])
      nonzero = 1; /* rematerialized zero page, never the old pattern */
  EXPECT_EQ(nonzero, 0);

  /* No process context: nothing to validate against -> reject. */
  EXPECT_EQ(vm_user_read(0, USER_MMAP_BASE_V2, out, 4), -1);
  /* Zero length is a no-op success. */
  EXPECT_EQ(vm_user_read(&fake, 0x12345678ULL, out, 0), 0);

  vm_as_teardown(as);
  EXPECT_EQ(frame_free_count(), free0);
}

/* SEC-8 (security-plan.md #8): vm_kwrite must self-validate per page —
 * materialize, re-check region + write protection + leaf PTE under
 * vm_lock, and only then store.  Holes reject, read-only ranges reject
 * (the old form wrote through any resolvable PTE regardless of the
 * region's current protection), and demand pages materialize on write. */
static void test_vm_kwrite(void) {
  tests_run++;
  uart_puts("  Running test_vm_kwrite...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;
  EXPECT_EQ(vm_region_insert(as, USER_MMAP_BASE_V2, 0x2000,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                             VM_MAP_PRIVATE, 0, 0),
            0);
  struct process fake;
  for (unsigned i = 0; i < sizeof(fake); i++)
    ((unsigned char *)&fake)[i] = 0;
  fake.as = as;

  unsigned char pat[80];
  for (int i = 0; i < 80; i++)
    pat[i] = (unsigned char)(i + 0x3C);

  /* Fully lazy region: the write materializes page one on demand. */
  EXPECT_EQ(vm_kwrite(&fake, USER_MMAP_BASE_V2, pat, 64), 0);
  uint64_t leaf = 0;
  EXPECT_EQ(vm_arch_walk(as, USER_MMAP_BASE_V2, &leaf), 0);
  unsigned char *pa1 = (unsigned char *)phys_to_virt(vm_arch_leaf_phys(leaf));
  int differs = 0;
  for (int i = 0; i < 64; i++)
    if (pa1[i] != pat[i])
      differs = 1;
  EXPECT_EQ(differs, 0);

  /* Cross-page store lands on both pages. */
  EXPECT_EQ(vm_kwrite(&fake, USER_MMAP_BASE_V2 + 0xFF8, pat, 16), 0);
  for (int i = 0; i < 8; i++)
    if (pa1[0xFF8 + i] != pat[i])
      differs = 1;
  uint64_t leaf2 = 0;
  EXPECT_EQ(vm_arch_walk(as, USER_MMAP_BASE_V2 + 0x1000, &leaf2), 0);
  unsigned char *pa2 = (unsigned char *)phys_to_virt(vm_arch_leaf_phys(leaf2));
  for (int i = 0; i < 8; i++)
    if (pa2[i] != pat[8 + i])
      differs = 1;
  EXPECT_EQ(differs, 0);

  /* Holes reject with -1 instead of faulting or writing stale frames. */
  EXPECT_EQ(vm_kwrite(&fake, USER_MMAP_BASE_V2 - 0x10, pat, 16), -1);
  EXPECT_EQ(vm_kwrite(&fake, USER_MMAP_BASE_V2 + 0x2000, pat, 16), -1);

  /* Protection change is honored at write time: vm_mprotect rewrites the
     region (the same r->prot this primitive re-checks under lock).  The
     pre-existing bytes must survive the rejected call untouched. */
  EXPECT_EQ(vm_mprotect(&fake, USER_MMAP_BASE_V2, 0x1000, VM_PROT_READ), 0);
  unsigned char before = pa1[0];
  EXPECT_EQ(vm_kwrite(&fake, USER_MMAP_BASE_V2, pat, 8), -1);
  EXPECT_EQ((int)pa1[0], (int)before);

  /* v1 process (no address space): caller owns translation -> reject. */
  struct process v1;
  for (unsigned i = 0; i < sizeof(v1); i++)
    ((unsigned char *)&v1)[i] = 0;
  EXPECT_EQ(vm_kwrite(&v1, USER_MMAP_BASE_V2, pat, 4), -1);

  /* Zero length is a no-op success (contract preserved). */
  EXPECT_EQ(vm_kwrite(&fake, 0x12345678ULL, pat, 0), 0);

  vm_as_teardown(as);
  EXPECT_EQ(frame_free_count(), free0);
}

/* =====================================================================
 * so-vm lane A (docs/shared-libs.md section 4): file-backed shared
 * mappings.  SYS_MMAP of a regular FAT16 file goes through the
 * VM_OBJ_FILE page cache, so two address spaces mapping one file share
 * the same physical frames until a MAP_PRIVATE write breaks the copy.
 * The fixture is created through the FAT16 API on the unit-test disk
 * (VMOBJ1.DAT, 8.3) and tolerates a leftover copy from an earlier run:
 * it is truncated and rewritten every time.
 * ===================================================================== */

#define VM_FILE_TAG1 60
#define VM_FILE_TAG2 61
#define VM_FILE_FAT "/VMOBJ1.DAT"
extern struct vfs_mount *ext2v_root_mount(void);
#define VM_FILE_NAME \
  ((fat16_part_offset() != 0 && ext2v_root_mount() != 0) ? "/boot/VMOBJ1.DAT" \
                                                         : "/VMOBJ1.DAT")
#define VM_FILE_LEN 5000u /* 0x1388: 2 pages, 0x388-byte zero tail past EOF */

static void vm_file_pat(unsigned char *b, int n, uint32_t start) {
  for (int i = 0; i < n; i++)
    b[i] = (unsigned char)(((start + (uint32_t)i) * 7u + 3u) & 0xFFu);
}

/* (Re)write the fixture and report the identity SYS_MMAP keys the page
 * cache by.  Returns 0 / -1. */
static int vm_file_fixture(uint16_t *cluster, uint32_t *size) {
  struct file f;
  for (unsigned i = 0; i < sizeof(f); i++)
    ((unsigned char *)&f)[i] = 0;
  if (fat16_open(VM_FILE_FAT, &f) != 0)
    return -1;
  if (fat16_truncate_to(&f, 0) != 0) {
    fat16_close(&f);
    return -1;
  }
  unsigned char buf[125]; /* chunked: no large kernel stack frames */
  uint32_t done = 0;
  while (done < VM_FILE_LEN) {
    int n = (int)(VM_FILE_LEN - done);
    if (n > (int)sizeof(buf))
      n = (int)sizeof(buf);
    vm_file_pat(buf, n, done);
    int w = fat16_write(&f, buf, n);
    if (w != n) {
      fat16_close(&f);
      return -1;
    }
    done += (uint32_t)n;
  }
  fat16_close(&f);

  struct file g;
  for (unsigned i = 0; i < sizeof(g); i++)
    ((unsigned char *)&g)[i] = 0;
  if (fat16_open(VM_FILE_FAT, &g) != 0)
    return -1;
  *cluster = g.fat16.entry.start_cluster;
  *size = g.fat16.entry.file_size;
  fat16_close(&g);
  return (*cluster != 0 && *size == VM_FILE_LEN) ? 0 : -1;
}

/* A fake process with a usable fd table (open_fds[] must read -1 = free).
 * C1-k5: struct process holds a POINTER to its table now (process.c
 * process_fdt_alloc); a fake takes the next of four static tables, so the
 * two fakes a test holds at once never share one. */
static int vm_test_fdt[4][MAX_OPEN_FDS];
static int vm_test_fdt_next;
static int *vm_test_fdt_take(void) {
  int *t = vm_test_fdt[vm_test_fdt_next++ & 3];
  for (int i = 0; i < MAX_OPEN_FDS; i++)
    t[i] = -1;
  return t;
}
static void vm_file_proc_init(struct process *p, struct addr_space *as) {
  for (unsigned i = 0; i < sizeof(*p); i++)
    ((unsigned char *)p)[i] = 0;
  p->open_fds = vm_test_fdt_take();
  p->num_open_fds = 0;
  p->as = as;
}

/* (a) one file, two address spaces, the SAME physical frames;
 * (b) a MAP_PRIVATE write is invisible to the peer and to the object page;
 * (c) a MAP_SHARED write IS visible through the other mapping. */
static void test_vm_file_map_shared_frames(void) {
  tests_run++;
  uart_puts("  Running test_vm_file_map_shared_frames...\n");

  int free0 = frame_free_count();
  int c0 = file_obj_count();
  uint16_t cluster = 0;
  uint32_t fsize = 0;
  if (vm_file_fixture(&cluster, &fsize) != 0) {
    uart_puts("ASSERTION FAILED: VMOBJ1.DAT fixture not creatable\n");
    return;
  }

  struct process p1, p2;
  vm_file_proc_init(&p1, vm_as_create(VM_FILE_TAG1));
  vm_file_proc_init(&p2, vm_as_create(VM_FILE_TAG2));
  EXPECT_EQ((p1.as != 0 && p2.as != 0), 1);
  if (!p1.as || !p2.as) {
    if (p1.as)
      vm_as_teardown(p1.as);
    if (p2.as)
      vm_as_teardown(p2.as);
    return;
  }
  int fd1 = file_open(&p1, VM_FILE_NAME, 0);
  int fd2 = file_open(&p2, VM_FILE_NAME, 0);
  EXPECT_EQ((fd1 >= 0 && fd2 >= 0), 1);
  if (fd1 < 0 || fd2 < 0)
    goto out;

  /* (a) MAP_PRIVATE in both spaces — the DSO text case. */
  int64_t b1 = vm_mmap(&p1, 0, fsize, VM_PROT_READ | VM_PROT_WRITE,
                       VM_MAP_PRIVATE, fd1, 0);
  int64_t b2 = vm_mmap(&p2, 0, fsize, VM_PROT_READ | VM_PROT_WRITE,
                       VM_MAP_PRIVATE, fd2, 0);
  EXPECT_EQ((b1 > 0 && b2 > 0), 1);
  EXPECT_EQ((b1 == b2), 1); /* same slot in two independent ASs */
  EXPECT_EQ(file_obj_count(), c0 + 1); /* ONE cache object for the file */
  if (b1 <= 0 || b2 <= 0)
    goto out;

  struct vm_region *r = vm_region_find(p1.as, (uint64_t)b1);
  EXPECT_EQ((r != 0), 1);
  EXPECT_EQ((r && r->kind == VMK_LIB), 1);
  EXPECT_EQ((r && r->obj != 0), 1);
  EXPECT_EQ((r && r->obj && r->obj->kind == VM_OBJ_FILE), 1);

  EXPECT_EQ(vm_touch(&p1, (uint64_t)b1, 8, 0), 0);
  EXPECT_EQ(vm_touch(&p2, (uint64_t)b2, 8, 0), 0);
  uint64_t l1 = 0, l2 = 0;
  EXPECT_EQ(vm_arch_walk(p1.as, (uint64_t)b1, &l1), 0);
  EXPECT_EQ(vm_arch_walk(p2.as, (uint64_t)b2, &l2), 0);
  uint64_t ph1 = vm_arch_leaf_phys(l1);
  uint64_t ph2 = vm_arch_leaf_phys(l2);
  /* THE acceptance property: two address spaces, one physical frame. */
  EXPECT_EQ((ph1 != 0 && ph1 == ph2), 1);
  /* ... and that frame is the page cache's own page 0. */
  EXPECT_EQ((r && r->obj && vm_object_peek(r->obj, 0) == ph1), 1);
  /* Printed as quotable evidence: the two ASs' leaves, and the object page,
     are one and the same physical frame. */
  uart_puts("  [VM-FILE] as1 leaf=");
  uart_print_hex(ph1);
  uart_puts(" as2 leaf=");
  uart_print_hex(ph2);
  uart_puts(" object page0=");
  uart_print_hex(r ? vm_object_peek(r->obj, 0) : 0);
  uart_puts("\n");

  /* The page really came from the file (not a zero fill). */
  {
    int bad = 0;
    for (int i = 0; i < 64; i++) {
      if (((const volatile unsigned char *)phys_to_virt(ph1))[i] !=
          (unsigned char)((i * 7 + 3) & 0xFF))
        bad = 1;
    }
    EXPECT_EQ(bad, 0);
  }

  /* (b) a write fault in p1 copies: new private frame, same bytes. */
  const char *why = 0;
  EXPECT_EQ(vm_handle_fault(&p1, (uint64_t)b1, 1, 0, &why), 0);
  uint64_t l1b = 0;
  EXPECT_EQ(vm_arch_walk(p1.as, (uint64_t)b1, &l1b), 0);
  uint64_t ph1b = vm_arch_leaf_phys(l1b);
  EXPECT_EQ((ph1b != 0 && ph1b != ph1), 1);
  {
    int bad = 0;
    for (int i = 0; i < 64; i++) {
      if (((const volatile unsigned char *)phys_to_virt(ph1b))[i] !=
          (unsigned char)((i * 7 + 3) & 0xFF))
        bad = 1;
    }
    EXPECT_EQ(bad, 0); /* the copy carries the file's bytes */
  }
  ((volatile unsigned char *)phys_to_virt(ph1b))[0] = 0xEE;
  /* Peer mapping and object page are untouched. */
  EXPECT_EQ((int)(((const volatile unsigned char *)phys_to_virt(ph2))[0]), 3);
  EXPECT_EQ((int)(((const volatile unsigned char *)phys_to_virt(vm_object_peek(r->obj, 0)))[0]),
            3);
  /* The private page stays private: a second write never COWs again. */
  EXPECT_EQ(vm_touch(&p1, (uint64_t)b1, 1, 1), 0);
  uint64_t l1c = 0;
  EXPECT_EQ(vm_arch_walk(p1.as, (uint64_t)b1, &l1c), 0);
  EXPECT_EQ((vm_arch_leaf_phys(l1c) == ph1b), 1);
  EXPECT_EQ((int)(((const volatile unsigned char *)phys_to_virt(ph1b))[0]), 0xEE);

  /* (c) MAP_SHARED in both spaces: one frame, write-through both ways. */
  int64_t s1 = vm_mmap(&p1, 0, fsize, VM_PROT_READ | VM_PROT_WRITE,
                       VM_MAP_SHARED, fd1, 0);
  int64_t s2 = vm_mmap(&p2, 0, fsize, VM_PROT_READ | VM_PROT_WRITE,
                       VM_MAP_SHARED, fd2, 0);
  EXPECT_EQ((s1 > 0 && s2 > 0), 1);
  EXPECT_EQ((s1 == s2), 1);
  if (s1 > 0 && s2 > 0) {
    struct vm_region *rs = vm_region_find(p1.as, (uint64_t)s1);
    EXPECT_EQ((rs && rs->kind == VMK_LIB && rs->obj == r->obj), 1);
    EXPECT_EQ(vm_touch(&p1, (uint64_t)s1, 8, 1), 0);
    EXPECT_EQ(vm_touch(&p2, (uint64_t)s2, 8, 0), 0);
    uint64_t ls1 = 0, ls2 = 0;
    EXPECT_EQ(vm_arch_walk(p1.as, (uint64_t)s1, &ls1), 0);
    EXPECT_EQ(vm_arch_walk(p2.as, (uint64_t)s2, &ls2), 0);
    uint64_t shp1 = vm_arch_leaf_phys(ls1);
    uint64_t shp2 = vm_arch_leaf_phys(ls2);
    EXPECT_EQ((shp1 != 0 && shp1 == shp2), 1);
    EXPECT_EQ((shp1 == ph1), 1); /* the very same page-cache page */
    *(volatile uint64_t *)phys_to_virt(shp1) = 0xCAFEF00D12345678ULL;
    EXPECT_EQ((*(volatile uint64_t *)phys_to_virt(shp2) == 0xCAFEF00D12345678ULL), 1);
    /* ... and a third view (the object page the private mapping bypassed)
       sees the same write: MAP_SHARED really is write-through. */
    EXPECT_EQ((*(volatile uint64_t *)phys_to_virt(vm_object_peek(r->obj, 0)) ==
               0xCAFEF00D12345678ULL),
              1);
  }


out:
  if (p1.as)
    vm_as_teardown(p1.as);
  if (p2.as)
    vm_as_teardown(p2.as);
  if (fd1 >= 0)
    file_close(&p1, fd1);
  if (fd2 >= 0)
    file_close(&p2, fd2);
  /* The page cache owns its frames by design; flush it so the suite's
     exact frame accounting starts from the recorded baseline. */
  file_obj_invalidate_all();
  EXPECT_EQ(file_obj_count(), c0);
  EXPECT_EQ(frame_free_count(), free0);
}

/* (d) a file whose size is not a page multiple: the bytes past EOF in the
 * last page read as zeros.  (5) mprotect can drop PROT_WRITE on a mapped
 * file region (W^X) and the next write faults cleanly; mprotect that ADDS
 * PROT_WRITE never hands out a writable shared text page. */
static void test_vm_file_map_tail_wx(void) {
  tests_run++;
  uart_puts("  Running test_vm_file_map_tail_wx...\n");

  int free0 = frame_free_count();
  int c0 = file_obj_count();
  uint16_t cluster = 0;
  uint32_t fsize = 0;
  if (vm_file_fixture(&cluster, &fsize) != 0) {
    uart_puts("ASSERTION FAILED: VMOBJ1.DAT fixture not creatable\n");
    return;
  }

  struct process p;
  vm_file_proc_init(&p, vm_as_create(VM_FILE_TAG1));
  EXPECT_EQ((p.as != 0), 1);
  if (!p.as)
    return;
  int fd = file_open(&p, VM_FILE_NAME, 0);
  EXPECT_EQ((fd >= 0), 1);

  int64_t b = vm_mmap(&p, 0, fsize, VM_PROT_READ, VM_MAP_PRIVATE, fd, 0);
  EXPECT_EQ((b > 0), 1);
  if (fd < 0 || b <= 0)
    goto out;

  /* (d) page 1 = file bytes 4096..4999 then zeros to the page end. */
  EXPECT_EQ(vm_touch(&p, (uint64_t)b + 0x1000, 8, 0), 0);
  {
    uint64_t leaf = 0;
    EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b + 0x1000, &leaf), 0);
    const volatile unsigned char *pa =
        (const volatile unsigned char *)phys_to_virt(vm_arch_leaf_phys(leaf));
    EXPECT_EQ((int)pa[0], (int)((4096u * 7u + 3u) & 0xFFu));
    EXPECT_EQ((int)pa[903], (int)((4999u * 7u + 3u) & 0xFFu));
    EXPECT_EQ((int)pa[904], 0); /* first byte past EOF */
    EXPECT_EQ((int)pa[4095], 0);
    int nz = 0;
    for (int i = 904; i < 4096; i++) {
      if (pa[i])
        nz = 1;
    }
    EXPECT_EQ(nz, 0); /* the whole tail is zero-filled */
  }

  /* (5) W^X: adding PROT_WRITE to a resident file page must not make the
     shared object frame writable — the write breaks the copy instead. */
  uint64_t objleaf = 0;
  EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b + 0x1000, &objleaf), 0);
  uint64_t objph = vm_arch_leaf_phys(objleaf);
  EXPECT_EQ(vm_mprotect(&p, (uint64_t)b + 0x1000, 0x1000,
                        VM_PROT_READ | VM_PROT_WRITE),
            0);
  const char *why = 0;
  EXPECT_EQ(vm_handle_fault(&p, (uint64_t)b + 0x1000, 1, 0, &why), 0);
  {
    uint64_t leaf = 0;
    EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b + 0x1000, &leaf), 0);
    EXPECT_EQ((vm_arch_leaf_phys(leaf) != objph), 1);
    /* the object page still carries the file's byte, not our write */
    EXPECT_EQ((int)(((const volatile unsigned char *)phys_to_virt(objph))[0]), 
              (int)((4096u * 7u + 3u) & 0xFFu));
  }

  /* A lazy page (never touched) under mprotect(PROT_READ|PROT_WRITE): the
     fill installs it read-only, so the write fault is the COW, never a
     direct store into the page cache. */
  EXPECT_EQ(vm_mprotect(&p, (uint64_t)b, 0x1000,
                        VM_PROT_READ | VM_PROT_WRITE),
            0);
  EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b, 0), -1);
  EXPECT_EQ(vm_handle_fault(&p, (uint64_t)b, 1, 0, &why), 0);
  {
    uint64_t leaf = 0;
    EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b, &leaf), 0);
    uint64_t ph = vm_arch_leaf_phys(leaf);
    struct vm_region *rr = vm_region_find(p.as, (uint64_t)b);
    EXPECT_EQ((ph != 0 && rr && rr->obj && ph != vm_object_peek(rr->obj, 0)), 1);
  }

  /* Drop PROT_WRITE (the interpreter's post-relocation W^X step): the
     resident page goes read-only and the next write is a clean PROT kill,
     never a silent store. */
  EXPECT_EQ(vm_mprotect(&p, (uint64_t)b, 0x2000, VM_PROT_READ), 0);
  EXPECT_EQ(vm_handle_fault(&p, (uint64_t)b, 1, 0, &why), 1);
  EXPECT_EQ((why && why[0] == 'P'), 1); /* "PROT" */

out:
  if (p.as)
    vm_as_teardown(p.as);
  if (fd >= 0)
    file_close(&p, fd);
  file_obj_invalidate_all();
  EXPECT_EQ(file_obj_count(), c0);
  EXPECT_EQ(frame_free_count(), free0);
}

/* (e) munmap and AS teardown never free the page cache's frames: the
 * object keeps them (other mappings may share them), and only the cache
 * flush returns the pool to the exact baseline. */
static void test_vm_file_map_accounting(void) {
  tests_run++;
  uart_puts("  Running test_vm_file_map_accounting...\n");

  int free0 = frame_free_count();
  int c0 = file_obj_count();
  uint16_t cluster = 0;
  uint32_t fsize = 0;
  if (vm_file_fixture(&cluster, &fsize) != 0) {
    uart_puts("ASSERTION FAILED: VMOBJ1.DAT fixture not creatable\n");
    return;
  }

  struct process p;
  vm_file_proc_init(&p, vm_as_create(VM_FILE_TAG1));
  EXPECT_EQ((p.as != 0), 1);
  if (!p.as)
    return;
  int fd = file_open(&p, VM_FILE_NAME, 0);
  EXPECT_EQ((fd >= 0), 1);
  int64_t b = vm_mmap(&p, 0, fsize, VM_PROT_READ | VM_PROT_WRITE,
                      VM_MAP_PRIVATE, fd, 0);
  EXPECT_EQ((b > 0), 1);
  if (fd < 0 || b <= 0)
    goto out;

  /* Fault both pages in: two page-cache frames + the AS's own frames. */
  EXPECT_EQ(vm_touch(&p, (uint64_t)b, 8, 0), 0);
  EXPECT_EQ(vm_touch(&p, (uint64_t)b + 0x1000, 8, 0), 0);
  EXPECT_EQ(p.as->resident_frames, 2);
  struct vm_region *r = vm_region_find(p.as, (uint64_t)b);
  EXPECT_EQ((r && r->obj != 0), 1);
  uint64_t ph0 = vm_object_peek(r->obj, 0);
  uint64_t ph1 = vm_object_peek(r->obj, 0x1000);
  EXPECT_EQ((ph0 != 0 && ph1 != 0 && ph0 != ph1), 1);
  int f_mapped = frame_free_count();
  EXPECT_EQ((f_mapped < free0), 1);

  /* munmap: resident object pages are dropped from the mapping WITHOUT
     freeing their frames (the object still owns them). */
  EXPECT_EQ(vm_munmap_range(&p, (uint64_t)b, fsize), 0);
  EXPECT_EQ(p.as->resident_frames, 0);
  EXPECT_EQ(frame_free_count(), f_mapped);
  EXPECT_EQ((vm_region_find(p.as, (uint64_t)b) == 0), 1);
  EXPECT_EQ((vm_object_peek(r->obj, 0) == ph0), 1);
  EXPECT_EQ((vm_object_peek(r->obj, 0x1000) == ph1), 1);

  /* Teardown: only the AS's own table frames and region array come back;
     the cache's frames stay allocated. */
  {
    int tabs = p.as->table_frames;
    int arrf = (int)(((uint64_t)p.as->cap * sizeof(struct vm_region)) /
                     FRAME_SIZE) + 1;
    int f_pre = frame_free_count();
    vm_as_teardown(p.as);
    p.as = 0;
    EXPECT_EQ(frame_free_count(), f_pre + tabs + arrf);
    EXPECT_EQ((frame_free_count() < free0), 1); /* cache frames still out */
  }

  /* Flushing the cache returns every remaining frame: exact baseline. */
  file_obj_invalidate_all();
  EXPECT_EQ(file_obj_count(), c0);
  EXPECT_EQ(frame_free_count(), free0);

out:
  if (p.as)
    vm_as_teardown(p.as);
  if (fd >= 0)
    file_close(&p, fd);
  file_obj_invalidate_all();
  EXPECT_EQ(frame_free_count(), free0);
}

/* (f) fork with a file mapping (vm_as_clone_into): a page still pointing at
 * the object's frame is re-mapped SHARED in the child (same physical frame);
 * a page the parent already copied-on-write is copied again, so the child
 * never inherits the object's stale text. */
static void test_vm_file_map_fork(void) {
  tests_run++;
  uart_puts("  Running test_vm_file_map_fork...\n");

  int free0 = frame_free_count();
  int c0 = file_obj_count();
  uint16_t cluster = 0;
  uint32_t fsize = 0;
  if (vm_file_fixture(&cluster, &fsize) != 0) {
    uart_puts("ASSERTION FAILED: VMOBJ1.DAT fixture not creatable\n");
    return;
  }

  struct process p;
  vm_file_proc_init(&p, vm_as_create(VM_FILE_TAG1 + 1)); /* tag 61 */
  EXPECT_EQ((p.as != 0), 1);
  if (!p.as)
    return;
  int fd = file_open(&p, VM_FILE_NAME, 0);
  EXPECT_EQ((fd >= 0), 1);
  int64_t b = vm_mmap(&p, 0, fsize, VM_PROT_READ | VM_PROT_WRITE,
                      VM_MAP_PRIVATE, fd, 0);
  EXPECT_EQ((b > 0), 1);
  struct addr_space *child = 0;
  if (fd < 0 || b <= 0)
    goto out;

  struct vm_region *r = vm_region_find(p.as, (uint64_t)b);
  EXPECT_EQ((r && r->obj != 0), 1);
  if (!r || !r->obj)
    goto out;

  /* Page 0: read-touch (object frame), then a write fault copies it. */
  EXPECT_EQ(vm_touch(&p, (uint64_t)b, 8, 0), 0);
  const char *why = 0;
  EXPECT_EQ(vm_handle_fault(&p, (uint64_t)b, 1, 0, &why), 0);
  uint64_t lp0 = 0;
  EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b, &lp0), 0);
  uint64_t priv0 = vm_arch_leaf_phys(lp0);
  EXPECT_EQ((priv0 != 0 && priv0 != vm_object_peek(r->obj, 0)), 1);
  ((volatile unsigned char *)phys_to_virt(priv0))[0] = 0x5A; /* parent-private edit */

  /* Page 1: read-touch only — still the object's shared frame. */
  EXPECT_EQ(vm_touch(&p, (uint64_t)b + 0x1000, 8, 0), 0);
  uint64_t lp1 = 0;
  EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b + 0x1000, &lp1), 0);
  uint64_t shared1 = vm_arch_leaf_phys(lp1);
  EXPECT_EQ((shared1 != 0 && shared1 == vm_object_peek(r->obj, 0x1000)), 1);

  child = vm_as_clone(p.as, VM_FILE_TAG1 + 2); /* tag 62 */
  EXPECT_EQ((child != 0), 1);
  if (!child)
    goto out;
  struct process pc;
  vm_file_proc_init(&pc, child); /* the child's fake PCB (fault context) */

  /* The COW'd page is copied: different frame, same content (0x5A), and the
     object page still holds the file's byte. */
  uint64_t lc0 = 0;
  EXPECT_EQ(vm_arch_walk(child, (uint64_t)b, &lc0), 0);
#ifdef __x86_64__
  /* C1-fork: the parent's private copy is shared copy-on-write; the child's
     first write copies it. */
  EXPECT_EQ((vm_arch_leaf_phys(lc0) == priv0 && vm_arch_leaf_cow(lc0)), 1);
  EXPECT_EQ(vm_handle_fault(&pc, (uint64_t)b, 1, 0, &why), 0);
  EXPECT_EQ(vm_arch_walk(child, (uint64_t)b, &lc0), 0);
  EXPECT_EQ(vm_arch_leaf_cow(lc0), 0);
#endif
  uint64_t c0phys = vm_arch_leaf_phys(lc0);
  EXPECT_EQ((c0phys != 0 && c0phys != priv0), 1);
  EXPECT_EQ((int)(((const volatile unsigned char *)phys_to_virt(c0phys))[0]), 0x5A);
  EXPECT_EQ((int)(((const volatile unsigned char *)phys_to_virt(vm_object_peek(r->obj, 0)))[0]),
            3);
  /* The shared page keeps the SAME physical frame across the fork. */
  uint64_t lc1 = 0;
  EXPECT_EQ(vm_arch_walk(child, (uint64_t)b + 0x1000, &lc1), 0);
  EXPECT_EQ((vm_arch_leaf_phys(lc1) == shared1), 1);
  /* A child write to it copies instead of dirtying the page cache. */
  EXPECT_EQ(vm_handle_fault(&pc, (uint64_t)b + 0x1000, 1, 0, &why), 0);
  uint64_t lc1b = 0;
  EXPECT_EQ(vm_arch_walk(child, (uint64_t)b + 0x1000, &lc1b), 0);
  EXPECT_EQ((vm_arch_leaf_phys(lc1b) != shared1), 1);
  EXPECT_EQ((int)(((const volatile unsigned char *)phys_to_virt(shared1))[0]),
            (int)((4096u * 7u + 3u) & 0xFFu));

out:
  if (child)
    vm_as_teardown(child);
  if (p.as)
    vm_as_teardown(p.as);
  if (fd >= 0)
    file_close(&p, fd);
  file_obj_invalidate_all();
  EXPECT_EQ(file_obj_count(), c0);
  if (frame_free_count() != free0) {
    uart_puts("  [VMFILE-FORK] frames: free0=");
    print_int(free0);
    uart_puts(" now=");
    print_int(frame_free_count());
    uart_puts("\n");
  }
  EXPECT_EQ(frame_free_count(), free0);
}

/* M6/L30 (a): the COW decision must not depend on the resident leaf being
 * the region object's page.  Measured state from the RimWorld boot: the VMA
 * permits the write, the PTE is read-only, and the leaf is NOT what the
 * region's object would serve for that offset — the old test refused the
 * copy, the "present but permissive" retry refaulted FAULT_RETRY_MAX times
 * and the process was killed with in=PROT.  Build that state exactly (a
 * private page a protection change left read-only under a writable VMA) and
 * require: the write fault succeeds, the old page is untouched, and the new
 * leaf is a writable private copy carrying the old bytes.
 *
 * (b) it also proves vm_arch_leaf_writable() and the fill path agree: the
 * object's page-cache frame stays read-only and is never written. */
static void test_vm_file_cow_private_leaf(void) {
  tests_run++;
  uart_puts("  Running test_vm_file_cow_private_leaf...\n");

  int free0 = frame_free_count();
  int c0 = file_obj_count();
  uint16_t cluster = 0;
  uint32_t fsize = 0;
  if (vm_file_fixture(&cluster, &fsize) != 0) {
    uart_puts("ASSERTION FAILED: VMOBJ1.DAT fixture not creatable\n");
    return;
  }

  struct process p;
  vm_file_proc_init(&p, vm_as_create(VM_FILE_TAG1));
  EXPECT_EQ((p.as != 0), 1);
  if (!p.as)
    return;
  int fd = file_open(&p, VM_FILE_NAME, 0);
  EXPECT_EQ((fd >= 0), 1);

  int64_t b = vm_mmap(&p, 0, fsize, VM_PROT_READ | VM_PROT_WRITE,
                      VM_MAP_PRIVATE, fd, 0);
  EXPECT_EQ((b > 0), 1);
  if (fd < 0 || b <= 0)
    goto out;

  /* First touch is a READ fill: the object's frame, installed read-only. */
  EXPECT_EQ(vm_touch(&p, (uint64_t)b, 8, 0), 0);
  uint64_t l0 = 0;
  EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b, &l0), 0);
  uint64_t objfr = vm_arch_leaf_phys(l0);
  EXPECT_EQ(vm_arch_leaf_writable(l0), 0); /* read-only: the COW setup */
  struct vm_region *r = vm_region_find(p.as, (uint64_t)b);
  EXPECT_EQ((r && r->obj && vm_object_peek(r->obj, 0) == objfr), 1);

  /* The write fault breaks the copy: private, writable, same bytes. */
  const char *why = 0;
  EXPECT_EQ(vm_handle_fault(&p, (uint64_t)b, 1, 0, &why), 0);
  uint64_t l1 = 0;
  EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b, &l1), 0);
  uint64_t priv = vm_arch_leaf_phys(l1);
  EXPECT_EQ((priv != 0 && priv != objfr), 1);
  EXPECT_EQ(vm_arch_leaf_writable(l1), 1);
  EXPECT_EQ((int)(((const volatile unsigned char *)phys_to_virt(priv))[0]),
            (int)((0u * 7u + 3u) & 0xFFu));

  /* A protection change that leaves the PRIVATE page read-only while the VMA
     still says read-write: exactly the disagreement the boot hit.  The leaf
     is no longer the object's frame, so the old identity test said "not a
     COW" and looped on the retry path until it killed the process. */
  vm_arch_prot(p.as, (uint64_t)b, VM_PROT_READ);
  uint64_t l2 = 0;
  EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b, &l2), 0);
  EXPECT_EQ(vm_arch_leaf_writable(l2), 0);
  EXPECT_EQ(vm_arch_leaf_phys(l2), priv); /* still our private page */
  struct vm_region *r2 = vm_region_find(p.as, (uint64_t)b);
  EXPECT_EQ((r2 && (r2->prot & VM_PROT_WRITE) && r2->obj &&
             vm_object_peek(r2->obj, 0) != priv),
            1); /* VMA writable, leaf neither writable nor the object page */

  ((volatile unsigned char *)phys_to_virt(priv))[0] = 0x5A; /* a private byte to carry */
  EXPECT_EQ((int)(((const volatile unsigned char *)phys_to_virt(priv))[0]), 0x5A);
  why = 0;
  EXPECT_EQ(vm_handle_fault(&p, (uint64_t)b, 1, 0, &why), 0);
  uint64_t l3 = 0;
  EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b, &l3), 0);
  uint64_t priv2 = vm_arch_leaf_phys(l3);
  EXPECT_EQ((priv2 != 0 && priv2 != priv), 1);   /* a NEW private copy */
  EXPECT_EQ(vm_arch_leaf_writable(l3), 1);       /* and it is writable */
  EXPECT_EQ((int)(((const volatile unsigned char *)phys_to_virt(priv2))[0]), 0x5A);
  /* The object's page-cache frame still carries the file's byte: the copy
     never touched the page every other mapping shares. */
  EXPECT_EQ((int)(((const volatile unsigned char *)phys_to_virt(objfr))[0]),
            (int)((0u * 7u + 3u) & 0xFFu));

  /* REGRESSION (measured, docs/rimworld-launch-log.md §19.6/§20): a loader
     that dlopen/dlcloses probe DSOs re-uses one base, so the SAME VA is
     copy-on-write relocated once per load — five times in the RimWorld audio
     probe.  Charging each correct COW to the "keeps refaulting" budget killed
     the fifth with in=PROT.  Eight consecutive COWs on one VA must all
     succeed and each must leave a writable private page. */
  for (int i = 0; i < 8; i++) {
    vm_arch_prot(p.as, (uint64_t)b, VM_PROT_READ); /* next load's RO fill */
    const char *w2 = 0;
    if (vm_handle_fault(&p, (uint64_t)b, 1, 0, &w2) != 0) {
      uart_puts("ASSERTION FAILED: COW #");
      print_int(i + 1);
      uart_puts(" on the same VA was killed (in=");
      uart_puts(w2 ? w2 : "?");
      uart_puts(")\n");
      EXPECT_EQ(1, 0);
      break;
    }
    uint64_t lr = 0;
    if (vm_arch_walk(p.as, (uint64_t)b, &lr) != 0 ||
        !vm_arch_leaf_writable(lr)) {
      EXPECT_EQ(1, 0); /* a COW must install a writable page */
      break;
    }
  }

out:
  if (p.as)
    vm_as_teardown(p.as);
  if (fd >= 0)
    file_close(&p, fd);
  file_obj_invalidate_all();
  uart_puts("  [VM-FILE] cow_private_leaf objects c0=");
  print_int(c0);
  uart_puts(" now=");
  print_int(file_obj_count());
  uart_puts(" frames free0=");
  print_int(free0);
  uart_puts(" now=");
  print_int(frame_free_count());
  uart_puts("\n");
  EXPECT_EQ(file_obj_count(), c0);
  EXPECT_EQ(frame_free_count(), free0);
}

/* =====================================================================
 * M6/L63: an executable page whose read failed must NEVER be published.
 *
 * The L62 soak executed a page of zeros in UnityPlayer's text (0x9AD000)
 * immediately after the block layer reset, and the row said the leaf was a
 * private copy whose *fresh full-page read agreed with the zeros*
 * (`rd=4096 same=1`): not a short read, a full-length page the device never
 * delivered.  The publisher was vm_touch's object-file branch, which had no
 * exec clause and so skipped L60's gate entirely.
 *
 * This test injects both faults into the file object's read path and asserts
 * the mapping gets an I/O error and stays ABSENT -- never a zero page:
 *
 *   1. short read          -> vm_touch = -1, page absent
 *   2. full-length zeros   -> vm_touch = -1, page absent   (the soak's shape)
 *   3. injection cleared   -> vm_touch = 0, page holds the FILE's bytes
 *      (the gate REPLACES the poisoned cache frame instead of publishing it)
 *   4. the demand-fault path (exec) refuses the same page, same shape
 * ===================================================================== */
#define VM_EXEC_TAG 64
static void test_vm_exec_page_eio(void) {
  tests_run++;
  uart_puts("  Running test_vm_exec_page_eio...\n");

  int free0 = frame_free_count();
  int c0 = file_obj_count();
  uint16_t cluster = 0;
  uint32_t fsize = 0;
  if (vm_file_fixture(&cluster, &fsize) != 0) {
    uart_puts("ASSERTION FAILED: VMOBJ1.DAT fixture not creatable\n");
    return;
  }
  /* The fixture write invalidates the cache; be explicit so the object this
     test maps has NO pages and page 0 really is read (not a cached hit). */
  file_obj_invalidate_all();

  struct process p;
  vm_file_proc_init(&p, vm_as_create(VM_EXEC_TAG));
  EXPECT_EQ((p.as != 0), 1);
  if (!p.as)
    return;
  int fd = file_open(&p, VM_FILE_NAME, 0);
  EXPECT_EQ((fd >= 0), 1);
  if (fd < 0)
    goto out;

  /* TEXT, private: the DSO case.  A read-touch is a publish for execution. */
  int64_t b = vm_mmap(&p, 0, fsize, VM_PROT_READ | VM_PROT_EXEC,
                      VM_MAP_PRIVATE, fd, 0);
  EXPECT_EQ((b > 0), 1);
  if (b <= 0)
    goto out;
  {
    struct vm_region *r = vm_region_find(p.as, (uint64_t)b);
    EXPECT_EQ((r && (r->prot & VM_PROT_EXEC)), 1);
  }

  uint64_t leaf = 0;
  int bad = 0;
  const char *why = 0;

  /* (1) short read: vm_touch must refuse, page must stay absent. */
  fat16_test_inject(1, 0, 64);
  int rc1 = vm_touch(&p, (uint64_t)b, 8, 0);
  fat16_test_inject(0, 0, 0);
  EXPECT_EQ(rc1, -1);
  EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b, &leaf) != 0, 1);

  /* (2) full-length zeros: the exact §48 delivery.  Still -1, still absent. */
  fat16_test_inject(2, 0, 64);
  int rc2 = vm_touch(&p, (uint64_t)b, 8, 0);
  fat16_test_inject(0, 0, 0);
  EXPECT_EQ(rc2, -1);
  EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b, &leaf) != 0, 1);

  /* (3) injection off: the SAME page now publishes the FILE's bytes.  The
     object's cache still holds the zero page from (2); the gate reads the
     file and must publish the verified copy, not the cache frame. */
  int rc3 = vm_touch(&p, (uint64_t)b, 8, 0);
  EXPECT_EQ(rc3, 0);
  if (vm_arch_walk(p.as, (uint64_t)b, &leaf) == 0) {
    uint64_t ph = vm_arch_leaf_phys(leaf);
    for (int i = 0; i < 64; i++)
      if (((const volatile unsigned char *)phys_to_virt(ph))[i] !=
          (unsigned char)((i * 7 + 3) & 0xFF))
        bad++;
    EXPECT_EQ(bad, 0); /* verified bytes, not zeros */
    /* The repair publishes a private copy: the leaf is not the object's
       (still zero) page-cache frame. */
    struct vm_region *r3 = vm_region_find(p.as, (uint64_t)b);
    uint64_t objfr = (r3 && r3->obj) ? vm_object_peek(r3->obj, 0) : 0;
    EXPECT_EQ(objfr != 0, 1);
    EXPECT_EQ((ph != objfr), 1);
  } else {
    EXPECT_EQ(1, 0);
  }

  /* (4) the demand-fault publisher (exec=1) takes the same gate.  M6/L69: a
     refused EXEC page is an I/O error on the MAPPING (2), not a protection
     fault (1): the trap layer turns it into SIGBUS, and the region is marked
     so a handler that returns cannot drive another device read. */
  EXPECT_EQ(vm_unmap_page(p.as, (uint64_t)b), 0);
  fat16_test_inject(2, 0, 64);
  int frc = vm_handle_fault(&p, (uint64_t)b, 0, 1, &why);
  fat16_test_inject(0, 0, 0);
  EXPECT_EQ(frc, 2); /* EIO: a failed page-in, not a protection violation */
  EXPECT_EQ(why != 0 && why[0] == 'E' && why[1] == 'I' && why[2] == 'O', 1);
  EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b, &leaf) != 0, 1);
  {
    struct vm_region *r4 = vm_region_find(p.as, (uint64_t)b);
    EXPECT_EQ((r4 && (r4->flags & VM_MAP_IOERR)), 1);
  }
  /* ... the SAME fault with the device healthy now answers 2 immediately and
     WITHOUT a device read: the mapping is failed, and re-reading it page by
     page is the storm this flag exists to stop. */
  {
    struct blk_cache_stats s0, s1;
    blk_cache_get_stats(&s0);
    int frc_again = vm_handle_fault(&p, (uint64_t)b, 0, 1, &why);
    blk_cache_get_stats(&s1);
    EXPECT_EQ(frc_again, 2);
    EXPECT_EQ((s1.raw_sectors - s0.raw_sectors), 0);
  }
  /* Clear the marker (a test-only reset of the mapping's failure) and the
     same fault resolves into the file's bytes. */
  {
    struct vm_region *r4 = vm_region_find(p.as, (uint64_t)b);
    if (r4)
      r4->flags &= ~(uint32_t)VM_MAP_IOERR;
  }
  int frc2 = vm_handle_fault(&p, (uint64_t)b, 0, 1, &why);
  EXPECT_EQ(frc2, 0);
  if (vm_arch_walk(p.as, (uint64_t)b, &leaf) == 0) {
    uint64_t ph = vm_arch_leaf_phys(leaf);
    int bad2 = 0;
    for (int i = 0; i < 64; i++)
      if (((const volatile unsigned char *)phys_to_virt(ph))[i] !=
          (unsigned char)((i * 7 + 3) & 0xFF))
        bad2++;
    EXPECT_EQ(bad2, 0);
  } else {
    EXPECT_EQ(1, 0);
  }

  /* (5) THE PUBLISHER PROPERTY (L62 §48.3).  With a HEALTHY object cache the
     page must still be published as a PRIVATE copy: that is the exec clause
     in vm_touch, and without it the leaf here IS the object's frame (shared
     with every other mapping of the same file -- the shape that made the
     zero page visible at 0x9AD000).  A fresh address space + a fresh object
     guarantees the cache page comes straight from the file. */
  {
    struct process p2;
    vm_file_proc_init(&p2, vm_as_create(VM_EXEC_TAG + 1));
    EXPECT_EQ((p2.as != 0), 1);
    if (p2.as) {
      /* Drop the slot so p2's mmap builds a NEW object whose page 0 is read
         from the file, not the zero page steps (1)-(2) left in the old one. */
      file_obj_invalidate_all();
      int fd2 = file_open(&p2, VM_FILE_NAME, 0);
      EXPECT_EQ((fd2 >= 0), 1);
      if (fd2 >= 0) {
        int64_t b2 = vm_mmap(&p2, 0, fsize, VM_PROT_READ | VM_PROT_EXEC,
                             VM_MAP_PRIVATE, fd2, 0);
        EXPECT_EQ((b2 > 0), 1);
        if (b2 > 0) {
          EXPECT_EQ(vm_touch(&p2, (uint64_t)b2, 8, 0), 0);
          uint64_t l5 = 0;
          if (vm_arch_walk(p2.as, (uint64_t)b2, &l5) == 0) {
            struct vm_region *r5 = vm_region_find(p2.as, (uint64_t)b2);
            uint64_t ofr = (r5 && r5->obj) ? vm_object_peek(r5->obj, 0) : 0;
            uart_puts("  [VM-FILE] exec_eio p2 b=");
            uart_print_hex((uint64_t)b2);
            uart_puts(" leaf=");
            uart_print_hex(vm_arch_leaf_phys(l5));
            uart_puts(" objfr=");
            uart_print_hex(ofr);
            uart_puts(ofr && vm_arch_leaf_phys(l5) == ofr ? " SHARED\n" : " private\n");
            EXPECT_EQ(ofr != 0, 1);
            EXPECT_EQ((vm_arch_leaf_phys(l5) != ofr), 1);
          } else {
            EXPECT_EQ(1, 0);
          }
        }
        file_close(&p2, fd2);
      }
      vm_as_teardown(p2.as);
    }
  }

out:
  if (p.as)
    vm_as_teardown(p.as);
  if (fd >= 0)
    file_close(&p, fd);
  file_obj_invalidate_all();
  uart_puts("  [VM-FILE] exec_eio objects c0=");
  print_int(c0);
  uart_puts(" now=");
  print_int(file_obj_count());
  uart_puts(" frames free0=");
  print_int(free0);
  uart_puts(" now=");
  print_int(frame_free_count());
  uart_puts("\n");
  EXPECT_EQ(file_obj_count(), c0);
  EXPECT_EQ(frame_free_count(), free0);
}

/* =====================================================================
 * cp-pagein (H9-12): A PAGE-IN THAT FINDS NO FRAME IS NOT AN I/O ERROR.
 *
 * h4-l01/l02: the guest was out of frames, nfs_obj_page() returned the same
 * 0 for "no frame" as for "read failed", the materialize path made it -EIO,
 * and vm_page_io_error() marked Wine's executable text VM_MAP_IOERR for good:
 * every later fault in it was SIGBUS.  This test takes EVERY free frame for
 * real (no fake bitmap: what the page-in sees is what a full guest shows it),
 * faults an executable private file page, and asserts:
 *   1. the fault is NOT the EIO answer (2) and the region is NOT marked
 *      VM_MAP_IOERR; with the fix it is VM_FAULT_NOMEM (3, "NOMEM");
 *   2. a syscall-side touch of the same page answers ENOMEM (-2), not -1;
 *   3. (fix, x86) frames parked in vmzero's pool are reclaimed and the same
 *      page then loads, with the file's bytes;
 *   4. with memory back, the other page loads and holds the file's bytes;
 *   5. a REAL read failure (the zero-delivery injection) still answers 2 and
 *      marks the region (M6/L69 unchanged).
 * ===================================================================== */
#ifdef VM_FAULT_NOMEM
extern uint64_t vm_test_pagein_unpark(void);
extern int vm_test_pagein_park(uint64_t fr);
extern volatile uint32_t vm_pagein_nomem_n, vm_pagein_nomem_recovered,
    vm_pagein_nomem_failed;
#endif
/* Every free frame, held in a chain of index frames: [0] next index frame,
   [1] entries used, [2..511] held frames.  Only 1 frame in 511 is written. */
static uint64_t pgin_head;
static int pgin_held;
static void pgin_hold(uint64_t f) {
  volatile uint64_t *q = pgin_head ? (volatile uint64_t *)phys_to_virt(pgin_head) : 0;
  if (!q || q[1] >= 510) {
    volatile uint64_t *nq = (volatile uint64_t *)phys_to_virt(f);
    nq[0] = pgin_head;
    nq[1] = 0;
    pgin_head = f;
    pgin_held++;
    return;
  }
  q[2 + q[1]] = f;
  q[1]++;
  pgin_held++;
}
static uint64_t pgin_take(void) { /* one held frame back (0: none left) */
  while (pgin_head) {
    volatile uint64_t *q = (volatile uint64_t *)phys_to_virt(pgin_head);
    if (q[1] > 0) {
      q[1]--;
      pgin_held--;
      return q[2 + q[1]];
    }
    uint64_t f = pgin_head; /* an empty index frame is itself a frame */
    pgin_head = q[0];
    pgin_held--;
    return f;
  }
  return 0;
}
static void pgin_exhaust(void) {
  for (int round = 0; round < 8; round++) {
    uint64_t f;
    while ((f = frame_alloc()) != 0)
      pgin_hold(f);
#ifdef VM_FAULT_NOMEM
    /* parked zeroed frames count as free; give them back and take them too,
       so the reclaim under test starts from nothing */
    if (vm_test_pagein_unpark() == 0)
      break;
#else
    break;
#endif
  }
}
static void pgin_release_all(void) {
  uint64_t f;
  while ((f = pgin_take()) != 0)
    frame_free(f);
}

static void test_vm_exec_page_nomem(void) {
  tests_run++;
  uart_puts("  Running test_vm_exec_page_nomem...\n");
  uint16_t cluster = 0;
  uint32_t fsize = 0;
  if (vm_file_fixture(&cluster, &fsize) != 0) {
    uart_puts("ASSERTION FAILED: VMOBJ1.DAT fixture not creatable\n");
    return;
  }
  file_obj_invalidate_all();
#ifdef VM_FAULT_NOMEM
  (void)file_obj_reclaim_unmapped(); /* round 2 must find nothing of others' */
#endif
  int c0 = file_obj_count();
  int free0 = frame_free_count();
  struct process p;
  vm_file_proc_init(&p, vm_as_create(VM_EXEC_TAG + 2));
  EXPECT_EQ((p.as != 0), 1);
  if (!p.as)
    return;
  int fd = file_open(&p, VM_FILE_NAME, 0);
  int64_t b = fd >= 0 ? vm_mmap(&p, 0, fsize, VM_PROT_READ | VM_PROT_EXEC,
                                VM_MAP_PRIVATE, fd, 0)
                      : -1;
  if (fd < 0 || b <= 0) {
    if (fd >= 0)
      file_close(&p, fd);
    vm_as_teardown(p.as);
    EXPECT_EQ(1, 0);
    return;
  }
  const char *why = 0;
  uint64_t leaf = 0;
#ifdef VM_FAULT_NOMEM
  uint32_t n0 = vm_pagein_nomem_n, f0 = vm_pagein_nomem_failed,
           r0 = vm_pagein_nomem_recovered;
#endif

  /* ---- everything below up to pgin_release_all() runs with NO free frame:
     no EXPECT_EQ (it returns early) until the memory is back ---- */
  pgin_exhaust();
  int held = pgin_held;
  int free_at = frame_free_count();
  int frc1 = vm_handle_fault(&p, (uint64_t)b, 0, 1, &why);
  const char *why1 = why;
  struct vm_region *r1 = vm_region_find(p.as, (uint64_t)b);
  int ioerr1 = (r1 && (r1->flags & VM_MAP_IOERR)) ? 1 : 0;
  int absent1 = vm_arch_walk(p.as, (uint64_t)b, &leaf) != 0;
  if (r1)
    r1->flags &= ~(uint32_t)VM_MAP_IOERR; /* so step 2 asks the page source */
  int trc = vm_touch(&p, (uint64_t)b, 8, 0);
  int frc3 = -1, bad3 = -1;
#ifdef VM_FAULT_NOMEM
  uint32_t n1 = vm_pagein_nomem_n, f1 = vm_pagein_nomem_failed;
#if defined(__x86_64__)
  /* (3) round 1 of the reclaim: park 16 of the held frames in vmzero's pool
     (they count as free but frame_alloc cannot reach them) and fault again */
  for (int k = 0; k < 16; k++) {
    uint64_t f = pgin_take();
    if (f && !vm_test_pagein_park(f))
      frame_free(f);
  }
  frc3 = vm_handle_fault(&p, (uint64_t)b, 0, 1, &why);
  if (frc3 == 0 && vm_arch_walk(p.as, (uint64_t)b, &leaf) == 0) {
    bad3 = 0;
    uint64_t ph = vm_arch_leaf_phys(leaf);
    for (int i = 0; i < 64; i++)
      if (((const volatile unsigned char *)phys_to_virt(ph))[i] !=
          (unsigned char)((i * 7 + 3) & 0xFF))
        bad3++;
  }
#endif
#endif
  pgin_release_all();
  /* ---- memory is back ---- */

  uart_puts("  [PAGEIN] exhausted held=");
  print_int(held);
  uart_puts(" free_at=");
  print_int(free_at);
  uart_puts(" fault=");
  print_int(frc1);
  uart_puts(" why=");
  uart_puts(why1 ? why1 : "-");
  uart_puts(" ioerr=");
  print_int(ioerr1);
  uart_puts(" touch=");
  print_int(trc);
  uart_puts(" reclaim_fault=");
  print_int(frc3);
  uart_puts(" reclaim_bad=");
  print_int(bad3);
  uart_puts("\n");
  /* (4) memory back: the page that met the shortage loads and holds the
     file's bytes (on x86 step 3 already mapped it: drop that leaf first, so
     this is a fresh fault through the same, unmarked region) */
  if (vm_arch_walk(p.as, (uint64_t)b, &leaf) == 0)
    (void)vm_unmap_page(p.as, (uint64_t)b);
  int frc4 = vm_handle_fault(&p, (uint64_t)b, 0, 1, &why);
  int bad4 = -1;
  if (frc4 == 0 && vm_arch_walk(p.as, (uint64_t)b, &leaf) == 0) {
    uint64_t ph = vm_arch_leaf_phys(leaf);
    bad4 = 0;
    for (int i = 0; i < 64; i++)
      if (((const volatile unsigned char *)phys_to_virt(ph))[i] !=
          (unsigned char)((i * 7 + 3) & 0xFF))
        bad4++;
  }

  /* (5) a REAL read failure is unchanged: EIO (2) and the region marked */
  int unm5 = vm_unmap_page(p.as, (uint64_t)b);
  fat16_test_inject(2, 0, 64);
  int frc5 = vm_handle_fault(&p, (uint64_t)b, 0, 1, &why);
  fat16_test_inject(0, 0, 0);
  struct vm_region *r5 = vm_region_find(p.as, (uint64_t)b);
  int ioerr5 = (r5 && (r5->flags & VM_MAP_IOERR)) ? 1 : 0;
  if (r5)
    r5->flags &= ~(uint32_t)VM_MAP_IOERR;
  uart_puts("  [PAGEIN] memory back fault=");
  print_int(frc4);
  uart_puts(" bad=");
  print_int(bad4);
  uart_puts("; real read error fault=");
  print_int(frc5);
  uart_puts(" ioerr=");
  print_int(ioerr5);
  uart_puts("\n");

  vm_as_teardown(p.as);
  file_close(&p, fd);
  file_obj_invalidate_all();
  /* asserts only now: EXPECT_EQ returns early */
  EXPECT_EQ((held > 1000), 1);  /* the exhaustion really took the pool */
  EXPECT_EQ((frc1 != 2), 1);    /* NOT the EIO answer ... */
  EXPECT_EQ(ioerr1, 0);         /* ... and the mapping NOT marked */
  EXPECT_EQ(absent1, 1);        /* nothing was published */
  EXPECT_EQ(trc, -2);           /* the syscall side: ENOMEM, not EFAULT */
#ifdef VM_FAULT_NOMEM
  EXPECT_EQ(frc1, VM_FAULT_NOMEM);
  EXPECT_EQ((why1 && why1[0] == 'N' && why1[1] == 'O' && why1[2] == 'M'), 1);
  EXPECT_EQ((int)(n1 - n0) >= 2, 1);
  EXPECT_EQ((int)(f1 - f0) >= 2, 1);
#if defined(__x86_64__)
  EXPECT_EQ(frc3, 0);           /* round 1 gave the parked frames back */
  EXPECT_EQ(bad3, 0);           /* ... and the page holds the file's bytes */
  EXPECT_EQ((int)(vm_pagein_nomem_recovered - r0) >= 1, 1);
#endif
#endif
  EXPECT_EQ(frc4, 0);
  EXPECT_EQ(bad4, 0);
  EXPECT_EQ(unm5, 0);
  EXPECT_EQ(frc5, 2);
  EXPECT_EQ(ioerr5, 1);
  EXPECT_EQ(file_obj_count(), c0);
  /* the exhaustion emptied the blk cache, which only frees frames */
  EXPECT_EQ((frame_free_count() >= free0), 1);
}

/* =====================================================================
 * M6/L69: A POISONED CACHE FRAME MUST NOT DEFEAT THE EXEC GATE.
 *
 * The measured field failure (L69, UnityPlayer.so off 0x757000):
 *
 *   [BLKQ] device off cid=44153 op=R lba=0x7B6DE cc=0x0 csts=0x0
 *   [BLKQ] controller reset #1 / recovered us=53000
 *   [BLKC] distrust unit=63195 (reset during fill) -> frame dropped
 *   [TXT] PROBE off=0x757000 ... cache found=1 fstate=0 valid=0xFF c_nz=0
 *           | raw rc=0 r_nz=3754 r_sum=0x6A3B1
 *   [TXT] ZERO off=0x757000 reads=3 n0=4096 -> not published   (x64 died)
 *
 * The device holds the page (3754 non-zero bytes); the CACHE held a page of
 * zeros with every sector valid.  Every read the gate makes went through that
 * frame, so its two-agreeing-reads test could only confirm the cache against
 * itself.  The fix is that the gate treats the DEVICE as the truth: on an
 * all-zero answer it reads the page once with the cache bypassed and, if the
 * device has bytes, publishes those and drops the poisoned frame.
 *
 * This test builds that exact state — a fully valid, CLEAN, all-zero cache
 * unit covering the page — and asserts the page still publishes the file's
 * bytes, byte for byte, and that the poisoned unit is gone afterwards.
 * ===================================================================== */
static void test_vm_poisoned_cache_page(void) {
  tests_run++;
  uart_puts("  Running test_vm_poisoned_cache_page...\n");

  /* Start from a clean slate so the frame accounting at the end is exact. */
  blk_cache_flush_all();
  file_obj_invalidate_all();
  int free0 = frame_free_count();

  uint16_t cluster = 0;
  uint32_t fsize = 0;
  if (vm_file_fixture(&cluster, &fsize) != 0) {
    uart_puts("ASSERTION FAILED: VMOBJ1.DAT fixture not creatable\n");
    return;
  }
  /* The fixture write invalidated the cache; make the object fresh too. */
  file_obj_invalidate_all();

  struct process p;
  vm_file_proc_init(&p, vm_as_create(VM_EXEC_TAG + 3));
  EXPECT_EQ((p.as != 0), 1);
  if (!p.as)
    return;
  int fd = file_open(&p, VM_FILE_NAME, 0);
  EXPECT_EQ((fd >= 0), 1);
  if (fd < 0) {
    vm_as_teardown(p.as);
    return;
  }
  int64_t b = vm_mmap(&p, 0, fsize, VM_PROT_READ | VM_PROT_EXEC,
                      VM_MAP_PRIVATE, fd, 0);
  EXPECT_EQ((b > 0), 1);
  if (b <= 0) {
    file_close(&p, fd);
    vm_as_teardown(p.as);
    return;
  }

  /* Poison every 4 KiB unit covering page 0 (FAT16 ESP uses 2 KiB clusters). */
  uint32_t lba = 0;
  EXPECT_EQ(fat16_test_lba(cluster, 0, &lba), 0);
  static uint8_t zeros[4096];
  uint32_t prev_unit = 0xFFFFFFFFu;
  for (uint32_t off = 0; off < 4096; off += 512) {
    uint32_t lu = 0;
    if (fat16_test_lba(cluster, off, &lu) == 0 && (lu >> 3) != prev_unit) {
      EXPECT_EQ(blk_cache_test_poison(lu, zeros, 4096), 0);
      prev_unit = lu >> 3;
    }
  }

  /* The cache really does answer zeros for that page now.  This is the
     precondition: without it the test would pass on a healthy cache. */
  {
    static uint8_t chk[512];
    EXPECT_EQ(virtio_blk_read_sector(lba, chk, 1), 0);
    int allz = 1;
    for (int i = 0; i < 512; i++)
      if (chk[i]) { allz = 0; break; }
    EXPECT_EQ(allz, 1);
  }

  /* The exec publish must NOT believe it: the device has the file's bytes. */
  EXPECT_EQ(vm_touch(&p, (uint64_t)b, 8, 0), 0);
  {
    uint64_t leaf = 0;
    if (vm_arch_walk(p.as, (uint64_t)b, &leaf) == 0) {
      uint64_t ph = vm_arch_leaf_phys(leaf);
      int bad = 0;
      for (int i = 0; i < 64; i++)
        if (((const volatile unsigned char *)phys_to_virt(ph))[i] !=
            (unsigned char)((i * 7 + 3) & 0xFF))
          bad++;
      EXPECT_EQ(bad, 0); /* the FILE's bytes, not the poisoned zeros */
    } else {
      EXPECT_EQ(1, 0);
    }
  }

  /* The poisoned entry is dropped, not left to be served to the next reader. */
  {
    struct blk_cache_unit_info ci;
    blk_cache_probe_unit(lba, &ci);
    EXPECT_EQ(ci.found, 0);
  }

  /* And a cache-bypassing read agrees with the mapping (device == file). */
  {
    static uint8_t raw[512];
    EXPECT_EQ(fat16_read_direct_pos_raw(cluster, fsize, virt_to_phys(raw), 512, 0),
              512);
    EXPECT_EQ(raw[0], (uint8_t)((0 * 7 + 3) & 0xFF));
    EXPECT_EQ(raw[5], (uint8_t)((5 * 7 + 3) & 0xFF));
  }

  file_close(&p, fd);
  vm_as_teardown(p.as);
  blk_cache_flush_all();
  file_obj_invalidate_all();
  uart_puts("  [VM-FILE] poisoned_cache frames free0=");
  print_int(free0);
  uart_puts(" now=");
  print_int(frame_free_count());
  uart_puts("\n");
  EXPECT_EQ(frame_free_count(), free0);
}

/* M6/L63: the same rule on the IMAGE path, with a stronger witness.
 *
 * Two agreeing reads are not proof (the soak caught the device answering the
 * same zeros twice, and the boot program then executed 0x1000010EA0 while
 * the file holds `55 48 89 e5` there).  vm_image_sums_build() reads the image
 * once at exec and keeps a sum32 per page; a fill must match it.  This test
 * injects a full-length zero delivery for one exec image page and asserts the
 * page is refused, then that a healthy read publishes the FILE's bytes.
 */
#define VM_IMG2_TAG 65
static void test_vm_img_page_eio(void) {
  tests_run++;
  uart_puts("  Running test_vm_img_page_eio...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_IMG2_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;
  uint16_t cluster = 0;
  uint32_t fsize = 0;
  if (vm_test_get_big_bin(&cluster, &fsize) != 0) {
    uart_puts("ASSERTION FAILED: BIG.BIN missing from the boot disk\n");
    vm_as_teardown(as);
    return;
  }

  const uint64_t pages = 8;
  EXPECT_EQ(vm_region_insert(as, USER_IMG_BASE, pages * FRAME_SIZE,
                             VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC,
                             VMK_IMG, VM_MAP_PRIVATE, 0, 0), 0);
  as->img_active = 1;
  as->img_file_size = fsize;
  as->img_start_cluster = cluster;
  EXPECT_EQ(vm_image_sums_build(as), 0);
  EXPECT_EQ((as->img_sums != 0 && as->img_sums_pages >= pages), 1);

  struct process p;
  vm_file_proc_init(&p, as);
  uint64_t va = USER_IMG_BASE + 0x1000;
  uint64_t leaf = 0;
  int bad = 0;

  /* Healthy: page 1 publishes and carries the file's bytes. */
  EXPECT_EQ(vm_touch(&p, va, 8, 0), 0);
  if (vm_arch_walk(as, va, &leaf) == 0) {
    uint64_t ph = vm_arch_leaf_phys(leaf);
    for (int i = 0; i < 16; i++)
      if (((const volatile unsigned char *)phys_to_virt(ph))[i] !=
          (unsigned char)"HO_BIGLOAD_30MB\n"[i])
        bad++;
    EXPECT_EQ(bad, 0);
  } else {
    EXPECT_EQ(1, 0);
  }

  /* A full-length page of zeros must be refused: the sum table says the file
     holds the pattern there. */
  EXPECT_EQ(vm_unmap_page(as, va), 0);
  fat16_test_inject(2, 0x1000, 64);
  int rc = vm_touch(&p, va, 8, 0);
  fat16_test_inject(0, 0, 0);
  EXPECT_EQ(rc, -1);
  EXPECT_EQ(vm_arch_walk(as, va, &leaf) != 0, 1);

  /* Healthy again: the same page publishes, byte-exact. */
  EXPECT_EQ(vm_touch(&p, va, 8, 0), 0);
  if (vm_arch_walk(as, va, &leaf) == 0) {
    uint64_t ph = vm_arch_leaf_phys(leaf);
    int bad2 = 0;
    for (int i = 0; i < 16; i++)
      if (((const volatile unsigned char *)phys_to_virt(ph))[i] !=
          (unsigned char)"HO_BIGLOAD_30MB\n"[i])
        bad2++;
    EXPECT_EQ(bad2, 0);
  } else {
    EXPECT_EQ(1, 0);
  }

  vm_as_teardown(as);
  uart_puts("  [VM-FILE] img_eio frames free0=");
  print_int(free0);
  uart_puts(" now=");
  print_int(frame_free_count());
  uart_puts("\n");
  EXPECT_EQ(frame_free_count(), free0);
}

/* M6/L38: the JIT code arena.
 *
 * The property under test is the one Mono's amd64 codegen needs: every
 * executable anonymous mapping of one process lands inside ONE contiguous
 * span of at most 2 GiB, so `mono_x86_patch` can encode a rel32 branch
 * between any two of them.  Everything else about placement must be
 * unchanged: non-exec mappings never enter the arena, and an exhausted
 * arena degrades to ordinary first-fit instead of failing.
 */
#define VM_JIT_TAG 63 /* 60=vm suite, 61=file suite, 62=trap_test */
static void test_vm_jit_arena(void) {
  tests_run++;
  uart_puts("  Running test_vm_jit_arena...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_JIT_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;
  struct process fake;
  for (unsigned i = 0; i < sizeof(fake); i++)
    ((unsigned char *)&fake)[i] = 0;
  fake.as = as;

  /* --- (1) N exec mappings land inside a 2 GiB span ------------------- */
#define JIT_N 12
  int64_t b[JIT_N];
  int ok = 1;
  for (int i = 0; i < JIT_N; i++) {
    b[i] = vm_mmap(&fake, 0, 0x10000, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC,
                   VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
    if (b[i] <= 0)
      ok = 0;
  }
  EXPECT_EQ(ok, 1);
  /* The arena was claimed, is a real contiguous span, and every mapping is
     inside it. */
  EXPECT_EQ((as->jit_base != 0), 1);
  EXPECT_EQ((as->jit_end > as->jit_base), 1);
  EXPECT_EQ((as->jit_end - as->jit_base >= 0x10000 * JIT_N), 1);
  uint64_t lo = (uint64_t)-1, hi = 0;
  for (int i = 0; ok && i < JIT_N; i++) {
    uint64_t a = (uint64_t)b[i];
    EXPECT_EQ((a >= as->jit_base && a + 0x10000 <= as->jit_end), 1);
    if (a < lo)
      lo = a;
    if (a + 0x10000 > hi)
      hi = a + 0x10000;
    struct vm_region *r = vm_region_find(as, a);
    EXPECT_EQ((r && (r->prot & VM_PROT_EXEC)), 1);
  }
  /* The rel32 property itself: the whole cluster fits in +-2 GiB (it is
     actually one arena, so far tighter). */
  EXPECT_EQ((hi - lo <= 0x80000000ULL), 1);
  /* And it is monotone: successive chunks take successive addresses, which
     is what makes the cluster contiguous rather than merely close. */
  for (int i = 1; ok && i < JIT_N; i++)
    EXPECT_EQ((uint64_t)b[i] > (uint64_t)b[i - 1], 1);

  /* --- (2) the arena is skipped for non-exec mappings ----------------- */
  int64_t rw = vm_mmap(&fake, 0, 0x2000, VM_PROT_READ | VM_PROT_WRITE,
                       VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  EXPECT_EQ((rw > 0), 1);
  /* Not inside the arena ... */
  EXPECT_EQ((uint64_t)rw < as->jit_base ||
            (uint64_t)rw + 0x2000 > as->jit_end, 1);
  /* ... and the arena itself is untouched by it. */
  uint64_t bump_before = as->jit_bump;
  int64_t rw2 = vm_mmap(&fake, 0, 0x1000, VM_PROT_READ,
                        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  EXPECT_EQ((rw2 > 0), 1);
  EXPECT_EQ(as->jit_bump, bump_before);
  /* A DSO-band mapping (MAP_FIXED in the library window) is not moved
     either: the arena must not change the DSO placement rule. */
  uint64_t fix = USER_LIB_BASE + 0x200000;
  int64_t fx = vm_mmap(&fake, fix, 0x1000, VM_PROT_READ | VM_PROT_WRITE,
                       VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_FIXED, -1, 0);
  EXPECT_EQ((fx == (int64_t)fix), 1);

  /* --- (3) a freed arena chunk comes back ----------------------------- */
  int64_t freed = b[JIT_N - 1];
  EXPECT_EQ(vm_munmap_range(&fake, (uint64_t)freed, 0x10000), 0);
  int64_t reuse = vm_mmap(&fake, 0, 0x10000, VM_PROT_READ | VM_PROT_EXEC,
                          VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  EXPECT_EQ((reuse == freed), 1);

  /* --- (4) exhaustion falls back cleanly ------------------------------ */
  /* Fill the remaining arena with one request that cannot fit inside it. */
  uint64_t left = (as->jit_end - as->jit_bump) & ~0xFFFULL;
  if (left >= 0x1000) {
    int64_t big = vm_mmap(&fake, 0, left, VM_PROT_READ | VM_PROT_EXEC,
                          VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
    /* It may take the arena's tail exactly, or (if the tail is unaligned)
       go to first-fit; either way the mapping must exist. */
    EXPECT_EQ((big > 0), 1);
  }
  /* Any further exec mapping now needs the ordinary first-fit path; it must
     succeed, and it must NOT be inside the arena. */
  int64_t fb = vm_mmap(&fake, 0, 0x10000, VM_PROT_READ | VM_PROT_EXEC,
                       VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  EXPECT_EQ((fb > 0), 1);
  EXPECT_EQ((uint64_t)fb < as->jit_base || (uint64_t)fb + 0x10000 > as->jit_end,
            1);
  EXPECT_EQ((vm_region_find(as, (uint64_t)fb) != 0), 1);

  vm_as_teardown(as);
  EXPECT_EQ(frame_free_count(), free0);
}

/* M6/L30 (b): the DSO slot allocator.  A loader that maps several DSOs of
 * colliding size/hash (our audio shims were byte-identical) must get a
 * DISTINCT base for every live mapping, and a hint that names an occupied
 * base must be skipped rather than honoured.  Also: one page-cache object
 * per file no matter how many times it is mapped. */
/* M6/L38 (b): the arena must end where the free gap ends.
 *
 * The claim aligns its base up to the code-chunk granularity.  Aligning the
 * BASE without shrinking the SIZE by the same amount pushes the arena one
 * chunk past the gap's end, `vm_region_insert` then refuses the placeholder
 * and the claim silently fails -- which is exactly how the first version lost
 * the cluster on every desktop run while its own test (an empty address
 * space, where every gap ends on a 2 GiB boundary) passed.  This test builds a
 * bounded, deliberately mis-aligned gap and pins both ends.
 */
static void test_vm_jit_arena_gap_end(void) {
  tests_run++;
  uart_puts("  Running test_vm_jit_arena_gap_end...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_JIT_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as)
    return;
  struct process fake;
  for (unsigned i = 0; i < sizeof(fake); i++)
    ((unsigned char *)&fake)[i] = 0;
  fake.as = as;

  /* A 32 KiB mapping at the arena base leaves the next free span starting at
     MMAP_BASE+0x8000 (not 64 KiB aligned), and one big ceiling mapping closes
     the span -- and the whole +-2 GiB window -- exactly at its end. */
  int64_t lo = vm_mmap(&fake, 0, 0x8000, VM_PROT_READ | VM_PROT_WRITE,
                       VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  EXPECT_EQ((lo == (int64_t)USER_MMAP_BASE_V2), 1);
  uint64_t ceiling = USER_MMAP_BASE_V2 + 0x10008000;
  int64_t cl = vm_mmap(&fake, ceiling, 0x70000000ULL, VM_PROT_READ,
                       VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_FIXED, -1, 0);
  EXPECT_EQ((cl == (int64_t)ceiling), 1);

  int64_t e = vm_mmap(&fake, 0, 0x10000, VM_PROT_READ | VM_PROT_EXEC,
                      VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  EXPECT_EQ((e > 0), 1);
  /* The arena exists, is 64 KiB aligned, and its END is the gap's end -- never
     one byte into the ceiling. */
  EXPECT_EQ((as->jit_base != 0), 1);
  EXPECT_EQ((as->jit_base & (USER_JIT_ALIGN - 1)), 0);
  EXPECT_EQ((as->jit_base >= (uint64_t)lo + 0x8000), 1);
  EXPECT_EQ((as->jit_end == ceiling), 1);
  EXPECT_EQ((e >= (int64_t)as->jit_base && (uint64_t)e + 0x10000 <= as->jit_end),
            1);
  struct vm_region *rc = vm_region_find(as, ceiling);
  EXPECT_EQ((rc && rc->base == ceiling), 1);

  vm_as_teardown(as);
  EXPECT_EQ(frame_free_count(), free0);
}

static void test_vm_dso_bases_distinct(void) {
  tests_run++;
  uart_puts("  Running test_vm_dso_bases_distinct...\n");

  int free0 = frame_free_count();
  int c0 = file_obj_count();
  uint16_t cluster = 0;
  uint32_t fsize = 0;
  if (vm_file_fixture(&cluster, &fsize) != 0) {
    uart_puts("ASSERTION FAILED: VMOBJ1.DAT fixture not creatable\n");
    return;
  }

  struct process p;
  vm_file_proc_init(&p, vm_as_create(VM_FILE_TAG1));
  EXPECT_EQ((p.as != 0), 1);
  if (!p.as)
    return;
  int fd = file_open(&p, VM_FILE_NAME, 0);
  EXPECT_EQ((fd >= 0), 1);
  if (fd < 0)
    goto out;

#define DSO_N 6
  int64_t b[DSO_N];
  int ok = 1;
  for (int i = 0; i < DSO_N; i++) {
    b[i] = vm_mmap(&p, 0, fsize, VM_PROT_READ | VM_PROT_WRITE,
                   VM_MAP_PRIVATE, fd, 0);
    if (b[i] <= 0)
      ok = 0;
  }
  EXPECT_EQ(ok, 1);
  /* Every base is inside the mmap arena, distinct, and owned by the region
     that was just created there. */
  for (int i = 0; ok && i < DSO_N; i++) {
    EXPECT_EQ((b[i] >= (int64_t)USER_MMAP_BASE_V2 &&
               b[i] + (int64_t)fsize <= (int64_t)USER_MMAP_LIMIT_V2),
              1);
    struct vm_region *ri = vm_region_find(p.as, (uint64_t)b[i]);
    EXPECT_EQ((ri && ri->base == (uint64_t)b[i]), 1);
    for (int j = 0; j < i; j++) {
      uint64_t lo1 = (uint64_t)b[i], lo2 = (uint64_t)b[j];
      uint64_t end1 = lo1 + ((fsize + 0xFFFu) & ~0xFFFu);
      uint64_t end2 = lo2 + ((fsize + 0xFFFu) & ~0xFFFu);
      EXPECT_EQ((end1 <= lo2 || end2 <= lo1), 1); /* no overlap */
      EXPECT_EQ((lo1 != lo2), 1);                /* distinct base */
    }
  }
  /* Colliding size/hash still means ONE page-cache object.  (Region pointers
     are re-fetched: the registry array can grow under an insert.) */
  struct vm_object *ob0 = 0;
  {
    struct vm_region *r0 = vm_region_find(p.as, (uint64_t)b[0]);
    ob0 = r0 ? r0->obj : 0;
  }
  EXPECT_EQ((ob0 != 0), 1);
  for (int i = 1; ok && i < DSO_N; i++) {
    struct vm_region *ri = vm_region_find(p.as, (uint64_t)b[i]);
    EXPECT_EQ((ri && ri->obj == ob0), 1);
  }
  /* A hint that names an OCCUPIED base is not honoured: the allocator must
     skip the live mapping, not land on top of it. */
  int64_t hb = vm_mmap(&p, (uint64_t)b[0], fsize, VM_PROT_READ | VM_PROT_WRITE,
                       VM_MAP_PRIVATE, fd, 0);
  EXPECT_EQ((hb > 0 && hb != b[0]), 1);
  struct vm_region *rh = hb > 0 ? vm_region_find(p.as, (uint64_t)hb) : 0;
  EXPECT_EQ((rh && rh->base == (uint64_t)hb && rh->obj == ob0), 1);

  /* Independent private copies: a write fault in each mapping must not
     disturb the others (no shared base means no shared leaves). */
  for (int i = 0; ok && i < DSO_N; i++) {
    const char *why = 0;
    if (vm_handle_fault(&p, (uint64_t)b[i], 1, 0, &why) != 0) {
      EXPECT_EQ(1, 0); /* a write fault must COW, never kill */
      break;
    }
    uint64_t li = 0;
    EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b[i], &li), 0);
    ((volatile unsigned char *)phys_to_virt(vm_arch_leaf_phys(li)))[0] =
        (unsigned char)(0xA0 + i);
  }
  for (int i = 0; ok && i < DSO_N; i++) {
    uint64_t li = 0;
    EXPECT_EQ(vm_arch_walk(p.as, (uint64_t)b[i], &li), 0);
    EXPECT_EQ((int)(((const volatile unsigned char *)
                         phys_to_virt(vm_arch_leaf_phys(li)))[0]),
              (int)(0xA0 + i));
  }
  /* The file's page-cache page never saw any of those writes. */
  EXPECT_EQ((int)(((const volatile unsigned char *)
                       phys_to_virt(vm_object_peek(ob0, 0)))[0]),
            (int)((0u * 7u + 3u) & 0xFFu));
#undef DSO_N

out:
  if (p.as)
    vm_as_teardown(p.as);
  if (fd >= 0)
    file_close(&p, fd);
  file_obj_invalidate_all();
  EXPECT_EQ(file_obj_count(), c0);
  EXPECT_EQ(frame_free_count(), free0);
}

/* M6/L30 (c): file identity as a loader sees it.  Two DSOs with IDENTICAL
 * contents under different names (the audio shims were byte-identical) must
 * report distinct (st_dev, st_ino) pairs, and stat(path) must agree with
 * fstat(fd) for the same file — otherwise glibc's dlopen "already loaded"
 * test hands back the same link map for two different libraries. */
static void test_fs_dso_identity_pair(void) {
  tests_run++;
  uart_puts("  Running test_fs_dso_identity_pair...\n");

  int use_boot = (fat16_part_offset() != 0 && ext2v_root_mount() != 0);
  const char *fat_names[2] = {"/VMSOID1.DAT", "/VMSOID2.DAT"};
  const char *names[2] = {
      use_boot ? "/boot/VMSOID1.DAT" : "/VMSOID1.DAT",
      use_boot ? "/boot/VMSOID2.DAT" : "/VMSOID2.DAT"};
  struct file f;
  for (int i = 0; i < 2; i++) {
    for (unsigned k = 0; k < sizeof(f); k++)
      ((unsigned char *)&f)[k] = 0;
    if (fat16_open(fat_names[i], &f) != 0) {
      uart_puts("ASSERTION FAILED: identity fixture not creatable\n");
      return;
    }
    fat16_truncate_to(&f, 0);
    unsigned char buf[256];
    for (int k = 0; k < 256; k++)
      buf[k] = (unsigned char)(0x40 + k); /* identical contents */
    int w = fat16_write(&f, buf, 256);
    fat16_close(&f);
    EXPECT_EQ(w, 256);
  }

  struct k_stat sp[2], sf[2];
  int e = 0;
  EXPECT_EQ(file_stat_path(0, names[0], &sp[0], &e), 0);
  EXPECT_EQ(file_stat_path(0, names[1], &sp[1], &e), 0);

  struct process p;
  vm_file_proc_init(&p, 0); /* stat/fstat need only the fd table */
  for (int i = 0; i < 2; i++) {
    int fd = file_open(&p, names[i], 0);
    EXPECT_EQ((fd >= 0), 1);
    if (fd < 0)
      return;
    EXPECT_EQ(file_stat_fd(&p, fd, &sf[i], &e), 0);
    file_close(&p, fd);
  }

  /* Both are regular files on the same volume... */
  EXPECT_EQ((sp[0].st_dev != 0 && sp[0].st_dev == sp[1].st_dev), 1);
  /* ...with different directory entries, so different inodes... */
  EXPECT_EQ((sp[0].st_ino != sp[1].st_ino), 1);
  /* ...and the pair a loader compares is never equal. */
  EXPECT_EQ((sp[0].st_dev != sp[1].st_dev || sp[0].st_ino != sp[1].st_ino), 1);
  /* stat(path) and fstat(fd) name the same object. */
  for (int i = 0; i < 2; i++) {
    EXPECT_EQ((sp[i].st_dev == sf[i].st_dev), 1);
    EXPECT_EQ((sp[i].st_ino == sf[i].st_ino), 1);
  }
  {
    struct k_stat sd = {0};
    int ep = 0;
    if (file_stat_path(0, "/dev/console", &sd, &ep) == 0) {
      /* A device on its own pseudo-volume is never "the same file" as a FAT
         volume object, and never (0,0). */
      EXPECT_EQ((sd.st_dev != 0), 1);
      EXPECT_EQ((sd.st_dev != sp[0].st_dev), 1);
    }
  }
}

/* L56: the base-select race, at the primitive vm_mmap now uses.
 *
 * vm_mmap used to call vm_hole_find() (a lock-free reader) and then
 * vm_region_insert() (a separate critical section) with object creation in
 * between.  Two threads of one group could therefore choose the same base;
 * the loser's insert was refused and vm_mmap answered -ENOMEM although the
 * whole arena was free (measured on RimWorld's four DirectXmlLoader threads:
 * 8 defs per run died as `Could not map file`, disjoint run to run).
 *
 * This test runs the production primitive, so its invariant is mechanical:
 * after vm_region_alloc_hole() returns, the chosen base IS in the region list
 * (a peer cannot pick it), and R repeats never collide and never report
 * -ENOMEM while the window has room.  The true concurrency test lives in
 * src/user/linux_probe_mmap_race.c because the unit tier runs before
 * start_scheduler() — no kernel thread can run here.
 */
static void test_vm_alloc_hole_atomic(void) {
  tests_run++;
  uart_puts("  Running test_vm_alloc_hole_atomic...\n");

  int free0 = frame_free_count();
  struct addr_space *as = vm_as_create(VM_TEST_TAG);
  EXPECT_EQ((as != 0), 1);
  if (!as) {
    uart_puts("ASSERTION FAILED: vm_as_create returned NULL\n");
    return;
  }

  enum { NR = 32 };
  uint64_t bases[NR];
  uint64_t len = 0x2000;
  int bad = 0;
  for (int i = 0; i < NR; i++) {
    uint64_t b = 0;
    int rc = vm_region_alloc_hole(as, USER_MMAP_BASE_V2, USER_MMAP_LIMIT_V2,
                                  len, VM_PROT_READ | VM_PROT_WRITE,
                                  VMK_ANON, VM_MAP_PRIVATE, 0, 0, &b);
    if (rc != 0) {
      bad++;
      uart_puts("ASSERTION FAILED: alloc_hole refused a free arena\n");
      break;
    }
    bases[i] = b;
    /* The reservation must already be visible when the call returns: find
       the region and require it to cover the whole request. */
    struct vm_region *r = vm_region_find(as, b);
    if (!r || b < r->base || b + len > r->base + r->len) {
      bad++;
      uart_puts("ASSERTION FAILED: returned base is not reserved\n");
      break;
    }
  }
  EXPECT_EQ(bad, 0);

  /* No two bases may be equal (they cannot be, if each is reserved). */
  int dups = 0;
  for (int i = 0; i < NR; i++)
    for (int j = i + 1; j < NR; j++)
      if (bases[i] == bases[j])
        dups++;
  EXPECT_EQ(dups, 0);

  /* The window is [bases[0], bases[0] + 3 pages): two 2-page requests fit
     under the VM_HOLE_GAP rule only if alignment allows, and the third must
     be refused.  Genuine exhaustion still answers -ENOMEM — the fix must not
     turn a full arena into a silent success. */
  {
    uint64_t nb = 0;
    int rc = vm_region_alloc_hole(as, bases[0], bases[0] + 0x3000, len,
                                  VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                                  VM_MAP_PRIVATE, 0, 0, &nb);
    EXPECT_EQ((rc != 0), 1);
  }

  /* MAP_FIXED-style replacement is one critical section too: installing over
     a live mapping must replace it, never fail with an overlap. */
  {
    int rc = vm_region_install_fixed(as, bases[1], len, VM_PROT_READ,
                                     VMK_ANON, VM_MAP_PRIVATE, 0, 0);
    EXPECT_EQ(rc, 0);
    struct vm_region *r = vm_region_find(as, bases[1]);
    EXPECT_EQ((r != 0), 1);
    if (r)
      EXPECT_EQ((int)r->prot, (int)VM_PROT_READ);
  }

  vm_as_teardown(as);
  EXPECT_EQ(frame_free_count(), free0);
}

static void test_vm_alloc_user_hole_bounds(void) {
  tests_run++;
  uart_puts("  Running test_vm_alloc_user_hole_bounds...\n");

  int free0 = frame_free_count();
  uint64_t b = 0;

  /* Argument validation. */
  EXPECT_EQ(vm_region_alloc_user_hole(0, 0, 0, 0, FRAME_SIZE, VM_PROT_READ,
                                      VMK_ANON, VM_MAP_PRIVATE, 0, 0, &b),
            -EINVAL);

  /* 1. Native AS stays strictly inside [USER_MMAP_BASE_V2, USER_MMAP_LIMIT_V2). */
  struct addr_space *as_nat = vm_as_create(VM_TEST_TAG);
  ASSERT(as_nat != 0);
  EXPECT_EQ(vm_region_alloc_user_hole(as_nat, 0, 0, 0, 0, VM_PROT_READ,
                                      VMK_ANON, VM_MAP_PRIVATE, 0, 0, &b),
            -EINVAL);
  EXPECT_EQ(vm_region_alloc_user_hole(as_nat, 0, 0, 0, 123, VM_PROT_READ,
                                      VMK_ANON, VM_MAP_PRIVATE, 0, 0, &b),
            -EINVAL);
  EXPECT_EQ(vm_region_alloc_user_hole(as_nat, 0, 0x200000ULL, 0x100000ULL,
                                      FRAME_SIZE, VM_PROT_READ, VMK_ANON,
                                      VM_MAP_PRIVATE, 0, 0, &b),
            -EINVAL);
  EXPECT_EQ(vm_region_alloc_user_hole(as_nat, 0, 0x700000000000ULL,
                                      0x7F0000000000ULL, 2ULL * FRAME_SIZE,
                                      VM_PROT_READ | VM_PROT_WRITE, VMK_FB,
                                      VM_MAP_SHARED, 0, 0, &b),
            0);
  EXPECT_EQ((b >= USER_MMAP_BASE_V2 &&
             b + 2ULL * FRAME_SIZE <= USER_MMAP_LIMIT_V2),
            1);
  vm_as_teardown(as_nat);

  /* 2. 64-bit compat AS: dedicated high band + default window->compat fallback. */
  struct addr_space *as64 = vm_as_create(VM_TEST_TAG);
  ASSERT(as64 != 0);
  EXPECT_EQ(vm_as_set_layout(as64, VM_LAYOUT_COMPAT), 0);

  uint64_t b_hi = 0;
  EXPECT_EQ(vm_region_alloc_user_hole(as64, 0, 0x700000000000ULL,
                                      0x7F0000000000ULL, 4ULL * FRAME_SIZE,
                                      VM_PROT_READ | VM_PROT_WRITE, VMK_FB,
                                      VM_MAP_SHARED, 0, 0, &b_hi),
            0);
  EXPECT_EQ((b_hi >= 0x700000000000ULL &&
             b_hi + 4ULL * FRAME_SIZE <= 0x7F0000000000ULL),
            1);

  /* Default (0, 0) uses native MMAP window first, then falls back top-down to
     [khole_hi, CP_MMAP_TOP) once the native window is full. */
  uint64_t b_def1 = 0;
  EXPECT_EQ(vm_region_alloc_user_hole(as64, 0, 0, 0, 2ULL * FRAME_SIZE,
                                      VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                                      VM_MAP_PRIVATE, 0, 0, &b_def1),
            0);
  EXPECT_EQ((b_def1 >= USER_MMAP_BASE_V2 &&
             b_def1 + 2ULL * FRAME_SIZE <= USER_MMAP_LIMIT_V2),
            1);
  EXPECT_EQ(vm_region_remove(as64, b_def1, 2ULL * FRAME_SIZE), 0);
  EXPECT_EQ(vm_region_insert(as64, USER_MMAP_BASE_V2,
                             USER_MMAP_LIMIT_V2 - USER_MMAP_BASE_V2, 0,
                             VMK_ANON, VM_MAP_PRIVATE, 0, 0),
            0);
  uint64_t b_fb = 0;
  EXPECT_EQ(vm_region_alloc_user_hole(as64, 0, 0, 0, 2ULL * FRAME_SIZE,
                                      VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                                      VM_MAP_PRIVATE, 0, 0, &b_fb),
            0);
#ifdef __x86_64__
  EXPECT_EQ((b_fb >= CP_KHOLE_HI && b_fb + 2ULL * FRAME_SIZE <= CP_MMAP_TOP),
            1);
#else
  EXPECT_EQ(
      (b_fb >= ARM_COMPAT_KHOLE_HI && b_fb + 2ULL * FRAME_SIZE <= CP_MMAP_TOP),
      1);
#endif
  EXPECT_EQ(vm_range_hits_hole(as64, b_fb, 2ULL * FRAME_SIZE), 0);
  vm_as_teardown(as64);

#ifdef __x86_64__
  /* 3. IA-32 compat AS: all bands stay < 0xFFFF0000 and avoid kernel hole. */
  struct addr_space *as32 = vm_as_create(VM_TEST_TAG);
  ASSERT(as32 != 0);
  EXPECT_EQ(vm_as_set_layout(as32, VM_LAYOUT_COMPAT), 0);
  as32->va_lo = 0x10000ULL;
  as32->va_hi = 0xFFFF0000ULL;

  /* Even when caller passes 64-bit DRM/BAR1/Venus compat bounds, IA-32 stays
     strictly in Band 1 [CP_KHOLE_HI, 0xF7000000). */
  uint64_t b1 = 0;
  EXPECT_EQ(vm_region_alloc_user_hole(as32, 1, 0x700000000000ULL,
                                      0x7F0000000000ULL, 4ULL * FRAME_SIZE,
                                      VM_PROT_READ | VM_PROT_WRITE, VMK_FB,
                                      VM_MAP_SHARED, 0, 0, &b1),
            0);
  EXPECT_EQ((b1 >= CP_KHOLE_HI && b1 + 4ULL * FRAME_SIZE <= 0xF7000000ULL), 1);
  EXPECT_EQ(((uint64_t)(uint32_t)b1 == b1), 1);
  EXPECT_EQ(vm_range_hits_hole(as32, b1, 4ULL * FRAME_SIZE), 0);

  /* Auto-detection via as->va_hi <= 4 GiB with ia32=0 also stays < 4 GiB. */
  uint64_t b1_auto = 0;
  EXPECT_EQ(vm_region_alloc_user_hole(as32, 0, 0, 0, 2ULL * FRAME_SIZE,
                                      VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                                      VM_MAP_PRIVATE, 0, 0, &b1_auto),
            0);
  EXPECT_EQ((b1_auto >= CP_KHOLE_HI &&
             b1_auto + 2ULL * FRAME_SIZE <= 0xF7000000ULL),
            1);
  EXPECT_EQ(vm_region_remove(as32, b1, 4ULL * FRAME_SIZE), 0);
  EXPECT_EQ(vm_region_remove(as32, b1_auto, 2ULL * FRAME_SIZE), 0);

  /* Fill Band 1 -> must fall back to Band 2 [0xF7000000, 0xFFFF0000). */
  EXPECT_EQ(vm_region_insert(as32, CP_KHOLE_HI, 0xF7000000ULL - CP_KHOLE_HI, 0,
                             VMK_ANON, VM_MAP_PRIVATE, 0, 0),
            0);
  uint64_t b2 = 0;
  EXPECT_EQ(vm_region_alloc_user_hole(as32, 1, 0, 0, 2ULL * FRAME_SIZE,
                                      VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                                      VM_MAP_PRIVATE, 0, 0, &b2),
            0);
  EXPECT_EQ((b2 >= 0xF7000000ULL && b2 + 2ULL * FRAME_SIZE <= 0xFFFF0000ULL),
            1);
  EXPECT_EQ(vm_region_remove(as32, b2, 2ULL * FRAME_SIZE), 0);

  /* Fill Band 2 -> must fall back to Band 3 [0x10000, KIMG_BASE). */
  EXPECT_EQ(vm_region_insert(as32, 0xF7000000ULL, 0xFFFF0000ULL - 0xF7000000ULL,
                             0, VMK_ANON, VM_MAP_PRIVATE, 0, 0),
            0);
  uint64_t b3 = 0;
  EXPECT_EQ(vm_region_alloc_user_hole(as32, 1, 0, 0, 2ULL * FRAME_SIZE,
                                      VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                                      VM_MAP_PRIVATE, 0, 0, &b3),
            0);
  EXPECT_EQ((b3 >= 0x10000ULL && b3 + 2ULL * FRAME_SIZE <= KIMG_BASE), 1);
  EXPECT_EQ(vm_range_hits_hole(as32, b3, 2ULL * FRAME_SIZE), 0);
  EXPECT_EQ(vm_region_remove(as32, b3, 2ULL * FRAME_SIZE), 0);

  /* Fill Band 3 -> must fail -ENOMEM (never enter kernel hole or >= 4 GiB). */
  EXPECT_EQ(vm_region_insert(as32, 0x10000ULL, KIMG_BASE - 0x10000ULL, 0,
                             VMK_ANON, VM_MAP_PRIVATE, 0, 0),
            0);
  uint64_t b_full = 0;
  EXPECT_EQ(vm_region_alloc_user_hole(as32, 1, 0, 0, FRAME_SIZE, VM_PROT_READ,
                                      VMK_ANON, VM_MAP_PRIVATE, 0, 0, &b_full),
            -ENOMEM);
  vm_as_teardown(as32);

  /* Explicit ia32=1 with 64-bit va_hi still stays strictly < 0xFFFF0000. */
  struct addr_space *as32_flag = vm_as_create(VM_TEST_TAG);
  ASSERT(as32_flag != 0);
  EXPECT_EQ(vm_as_set_layout(as32_flag, VM_LAYOUT_COMPAT), 0);
  uint64_t b_flag = 0;
  EXPECT_EQ(vm_region_alloc_user_hole(as32_flag, 1, 0x700000000000ULL,
                                      0x7F0000000000ULL, 2ULL * FRAME_SIZE,
                                      VM_PROT_READ | VM_PROT_WRITE, VMK_FB,
                                      VM_MAP_SHARED, 0, 0, &b_flag),
            0);
  EXPECT_EQ((b_flag >= CP_KHOLE_HI &&
             b_flag + 2ULL * FRAME_SIZE <= 0xFFFF0000ULL),
            1);
  vm_as_teardown(as32_flag);
#endif

  EXPECT_EQ(frame_free_count(), free0);
}

/* M6/L77: verify(buf) == publish(buf), asserted on the publish path.
 *
 * L76 ended with an executable page PUBLISHED as verified (`[PUB] … zero=4096
 * ver=1`) although the probe's own read of that offset held 3547 non-zero
 * bytes, and the process took #UD in UnityPlayer.so's text.  The probe's
 * verdict and the bytes that reached the faulting instruction were not about
 * the same memory.
 *
 * This test exercises the two halves of the fix:
 *   1. the probe's identity describes the CALLER'S buffer (pointer, offset,
 *      nz, sum) and that buffer holds the file's bytes -- verification and
 *      publication are of one buffer;
 *   2. when the published copy is made to diverge (test seam), the assertion
 *      counts the failure and the diverged bytes are NOT published: the page
 *      still ends up with the file's bytes, by the independent device re-read.
 * A clean publish must count a check and no failure.
 */
static void pat_nz_sum(const unsigned char *p, int n, uint32_t *nz, uint32_t *sum) {
  uint32_t z = 0, s = 0;
  for (int i = 0; i < n; i++) {
    if (p[i])
      z++;
    s += p[i];
  }
  if (nz)
    *nz = z;
  if (sum)
    *sum = s;
}

static void test_vm_publish_identity(void) {
  tests_run++;
  uart_puts("  Running test_vm_publish_identity...\n");

  blk_cache_flush_all();
  file_obj_invalidate_all();
  int free0 = frame_free_count();

  uint16_t cluster = 0;
  uint32_t fsize = 0;
  if (vm_file_fixture(&cluster, &fsize) != 0) {
    uart_puts("ASSERTION FAILED: VMOBJ1.DAT fixture not creatable\n");
    return;
  }
  file_obj_invalidate_all();

  /* 1. The probe verifies the caller's buffer, and its identity says so. */
  {
    uint64_t b1 = frame_alloc();
    EXPECT_EQ((b1 != 0), 1);
    if (b1) {
      struct fat16_page_id id;
      int r = fat16_page_probe(cluster, fsize, 0, (uint8_t *)phys_to_virt(b1), &id);
      EXPECT_EQ(r, 1);
      EXPECT_EQ((id.buf == b1), 1); /* pointer identity: same buffer */
      EXPECT_EQ((long)id.off, 0);
      uint32_t nz = 0, sum = 0;
      pat_nz_sum((const unsigned char *)phys_to_virt(b1), 4096, &nz, &sum);
      EXPECT_EQ((long)id.nz, (long)nz);
      EXPECT_EQ((long)id.sum, (long)sum);
      /* and the buffer really holds the file's bytes, not zeros */
      int bad = 0;
      for (int i = 0; i < 64; i++)
        if (((const unsigned char *)phys_to_virt(b1))[i] !=
            (unsigned char)(((0 + (uint32_t)i) * 7u + 3u) & 0xFFu))
          bad++;
      EXPECT_EQ(bad, 0);
      EXPECT_EQ((nz > 0), 1);
      frame_free(b1);
    }
  }

  struct process p;
  vm_file_proc_init(&p, vm_as_create(VM_EXEC_TAG + 5));
  EXPECT_EQ((p.as != 0), 1);
  if (!p.as)
    return;
  int fd = file_open(&p, VM_FILE_NAME, 0);
  EXPECT_EQ((fd >= 0), 1);
  if (fd < 0) {
    vm_as_teardown(p.as);
    return;
  }
  int64_t b = vm_mmap(&p, 0, fsize, VM_PROT_READ | VM_PROT_EXEC,
                      VM_MAP_PRIVATE, fd, 0);
  EXPECT_EQ((b > 0), 1);
  if (b <= 0) {
    file_close(&p, fd);
    vm_as_teardown(p.as);
    return;
  }

  static unsigned char zeros[4096];

  /* 2. The poisoned cache sends the gate to the probe; the publisher's copy is
     corrupted on purpose, and the assertion must refuse it. */
  uint32_t lba0 = 0;
  EXPECT_EQ(fat16_test_lba(cluster, 0, &lba0), 0);
  {
    uint32_t prev_u = 0xFFFFFFFFu;
    for (uint32_t off = 0; off < 4096; off += 512) {
      uint32_t lu = 0;
      if (fat16_test_lba(cluster, off, &lu) == 0 && (lu >> 3) != prev_u) {
        EXPECT_EQ(blk_cache_test_poison(lu, zeros, 4096), 0);
        prev_u = lu >> 3;
      }
    }
  }
  {
    uint32_t f0 = vm_test_id_fail();
    uint32_t c0 = vm_test_id_checks();
    vm_test_corrupt_next_publish(1);
    EXPECT_EQ(vm_touch(&p, (uint64_t)b, 8, 0), 0);
    /* The divergence was seen AND counted: this is the tripwire that replaces
       a #UD one instruction later. */
    EXPECT_EQ((long)(vm_test_id_fail() - f0), 1);
    EXPECT_EQ((vm_test_id_checks() > c0), 1);
    /* ... and the diverged bytes were not published: the page has the file's
       bytes, published by the independent device re-read. */
    uint64_t leaf = 0;
    if (vm_arch_walk(p.as, (uint64_t)b, &leaf) == 0) {
      uint64_t ph = vm_arch_leaf_phys(leaf);
      int bad = 0;
      for (int i = 0; i < 64; i++)
        if (((const volatile unsigned char *)phys_to_virt(ph))[i] !=
            (unsigned char)(((0 + (uint32_t)i) * 7u + 3u) & 0xFFu))
          bad++;
      EXPECT_EQ(bad, 0);
    } else {
      EXPECT_EQ(1, 0);
    }
  }

  /* 3. A clean probe publish counts a check and no failure: the same page, a
     fresh mapping, the cache poisoned again and NO corruption.  (Page 1 of
     this fixture is a 904-byte tail, which the exec gate refuses as a short
     read -- pre-existing behaviour, not this lane's subject.) */
  file_close(&p, fd);
  vm_as_teardown(p.as);
  blk_cache_flush_all();
  file_obj_invalidate_all();
  {
    struct process q;
    vm_file_proc_init(&q, vm_as_create(VM_EXEC_TAG + 6));
    EXPECT_EQ((q.as != 0), 1);
    if (q.as) {
      int fd2 = file_open(&q, VM_FILE_NAME, 0);
      EXPECT_EQ((fd2 >= 0), 1);
      if (fd2 >= 0) {
        int64_t b2 = vm_mmap(&q, 0, fsize, VM_PROT_READ | VM_PROT_EXEC,
                             VM_MAP_PRIVATE, fd2, 0);
        EXPECT_EQ((b2 > 0), 1);
        if (b2 > 0) {
          uint32_t prev_uc = 0xFFFFFFFFu;
          for (uint32_t off = 0; off < 4096; off += 512) {
            uint32_t luc = 0;
            if (fat16_test_lba(cluster, off, &luc) == 0 && (luc >> 3) != prev_uc) {
              EXPECT_EQ(blk_cache_test_poison(luc, zeros, 4096), 0);
              prev_uc = luc >> 3;
            }
          }
          uint32_t f0 = vm_test_id_fail();
          uint32_t c0 = vm_test_id_checks();
          EXPECT_EQ(vm_touch(&q, (uint64_t)b2, 8, 0), 0);
          EXPECT_EQ((long)(vm_test_id_fail() - f0), 0);
          EXPECT_EQ((vm_test_id_checks() > c0), 1);
          uint64_t leaf = 0;
          if (vm_arch_walk(q.as, (uint64_t)b2, &leaf) == 0) {
            uint64_t ph = vm_arch_leaf_phys(leaf);
            int bad = 0;
            for (int i = 0; i < 64; i++)
              if (((const volatile unsigned char *)phys_to_virt(ph))[i] !=
                  (unsigned char)(((0 + (uint32_t)i) * 7u + 3u) & 0xFFu))
                bad++;
            EXPECT_EQ(bad, 0);
          } else {
            EXPECT_EQ(1, 0);
          }
        }
        file_close(&q, fd2);
      }
      vm_as_teardown(q.as);
    }
  }
  blk_cache_flush_all();
  file_obj_invalidate_all();
  uart_puts("  [VM-PBI] checks=");
  print_int((int)vm_test_id_checks());
  uart_puts(" fails=");
  print_int((int)vm_test_id_fail());
  uart_puts(" frames free0=");
  print_int(free0);
  uart_puts(" now=");
  print_int(frame_free_count());
  uart_puts("\n");
  EXPECT_EQ(frame_free_count(), free0);
}

/* M6/L69: the poisoned-cache regression needs blk_cache_init() to have run
 * (the vm suite itself runs before the cache is enabled so its exact frame
 * accounting holds).  unit_test.c calls this right after the blk-cache
 * suites. */
void vm_test_post_cache_suite(void) {
  test_vm_poisoned_cache_page();
  test_vm_publish_identity();
}

/* Gate C2: MADV_WIPEONFORK / MADV_KEEPONFORK VMA splitting, inheritance,
 * child demand-zeroing, parent preservation, and negative checks (MAP_SHARED,
 * object-backed, unmapped, unaligned). */
static void test_vm_madv_wipeonfork(void) {
  tests_run++;
  uart_puts("  Running test_vm_madv_wipeonfork...\n");

  int free0 = frame_free_count();
  static struct process par, ch1, gch;
  for (unsigned i = 0; i < sizeof(par); i++) {
    ((unsigned char *)&par)[i] = 0;
    ((unsigned char *)&ch1)[i] = 0;
    ((unsigned char *)&gch)[i] = 0;
  }
  par.pid = par.tgid = 60;
  ch1.pid = ch1.tgid = 61;
  gch.pid = gch.tgid = 62;
  par.as = vm_as_create(60);
  ch1.as = vm_as_create(61);
  gch.as = vm_as_create(62);
  ASSERT(par.as != 0 && ch1.as != 0 && gch.as != 0);

  /* 3-page private anonymous mapping. */
  int64_t base = vm_mmap(&par, 0, 3 * FRAME_SIZE,
                         VM_PROT_READ | VM_PROT_WRITE,
                         VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  ASSERT(base > 0);
  uint64_t va = (uint64_t)base;

  uint8_t pat0[16], pat1[16], pat2[16], buf[16];
  for (int i = 0; i < 16; i++) {
    pat0[i] = (uint8_t)(0xA0 + i);
    pat1[i] = (uint8_t)(0xB0 + i);
    pat2[i] = (uint8_t)(0xC0 + i);
  }
  EXPECT_EQ(vm_kwrite(&par, va + 0 * FRAME_SIZE, pat0, 16), 0);
  EXPECT_EQ(vm_kwrite(&par, va + 1 * FRAME_SIZE, pat1, 16), 0);
  EXPECT_EQ(vm_kwrite(&par, va + 2 * FRAME_SIZE, pat2, 16), 0);

  /* Mark ONLY middle page WIPEONFORK (tests VMA split). */
  EXPECT_EQ(vm_madvise(&par, va + FRAME_SIZE, FRAME_SIZE, VM_MADV_WIPEONFORK), 0);
  struct vm_region *r0 = vm_region_find(par.as, va);
  struct vm_region *r1 = vm_region_find(par.as, va + FRAME_SIZE);
  struct vm_region *r2 = vm_region_find(par.as, va + 2 * FRAME_SIZE);
  ASSERT(r0 != 0 && r1 != 0 && r2 != 0);
  EXPECT_EQ((r0->flags & VM_MAP_WIPEONFORK) == 0, 1);
  EXPECT_EQ((r1->flags & VM_MAP_WIPEONFORK) != 0, 1);
  EXPECT_EQ((r2->flags & VM_MAP_WIPEONFORK) == 0, 1);

  /* Fork clone into ch1: middle page absent in ch1, reads all zero; parent keeps pat1. */
  EXPECT_EQ(vm_as_clone_into(par.as, ch1.as), 0);
  EXPECT_EQ(vm_arch_walk(ch1.as, va + FRAME_SIZE, 0) != 0, 1); /* wiped, not mapped */
  struct vm_region *cr1 = vm_region_find(ch1.as, va + FRAME_SIZE);
  ASSERT(cr1 != 0);
  EXPECT_EQ((cr1->flags & VM_MAP_WIPEONFORK) != 0, 1); /* inherited */

  EXPECT_EQ(vm_user_read(&par, va + FRAME_SIZE, buf, 16), 0);
  for (int i = 0; i < 16; i++) EXPECT_EQ(buf[i], pat1[i]);

  EXPECT_EQ(vm_user_read(&ch1, va + 0 * FRAME_SIZE, buf, 16), 0);
  for (int i = 0; i < 16; i++) EXPECT_EQ(buf[i], pat0[i]);
  EXPECT_EQ(vm_user_read(&ch1, va + 1 * FRAME_SIZE, buf, 16), 0);
  for (int i = 0; i < 16; i++) EXPECT_EQ(buf[i], 0);
  EXPECT_EQ(vm_user_read(&ch1, va + 2 * FRAME_SIZE, buf, 16), 0);
  for (int i = 0; i < 16; i++) EXPECT_EQ(buf[i], pat2[i]);

  /* Child writes new secret to middle page, forks grandchild: wiped again! */
  uint8_t pat3[16];
  for (int i = 0; i < 16; i++) pat3[i] = (uint8_t)(0xD0 + i);
  EXPECT_EQ(vm_kwrite(&ch1, va + FRAME_SIZE, pat3, 16), 0);
  EXPECT_EQ(vm_as_clone_into(ch1.as, gch.as), 0);
  EXPECT_EQ(vm_user_read(&ch1, va + FRAME_SIZE, buf, 16), 0);
  for (int i = 0; i < 16; i++) EXPECT_EQ(buf[i], pat3[i]);
  EXPECT_EQ(vm_user_read(&gch, va + FRAME_SIZE, buf, 16), 0);
  for (int i = 0; i < 16; i++) EXPECT_EQ(buf[i], 0);

  /* MADV_KEEPONFORK restores normal fork copy and re-merges VMA. */
  vm_as_teardown(gch.as);
  gch.as = vm_as_create(62);
  ASSERT(gch.as != 0);
  EXPECT_EQ(vm_madvise(&par, va + FRAME_SIZE, FRAME_SIZE, VM_MADV_KEEPONFORK), 0);
  r1 = vm_region_find(par.as, va + FRAME_SIZE);
  ASSERT(r1 != 0);
  EXPECT_EQ((r1->flags & VM_MAP_WIPEONFORK) == 0, 1);
  EXPECT_EQ(vm_as_clone_into(par.as, gch.as), 0);
  EXPECT_EQ(vm_user_read(&gch, va + FRAME_SIZE, buf, 16), 0);
  for (int i = 0; i < 16; i++) EXPECT_EQ(buf[i], pat1[i]);

  /* Negative tests: MAP_SHARED, object-backed MAP_PRIVATE, unmapped, unaligned. */
  int64_t sh = vm_mmap(&par, 0, FRAME_SIZE, VM_PROT_READ | VM_PROT_WRITE,
                       VM_MAP_SHARED | VM_MAP_ANONYMOUS, -1, 0);
  ASSERT(sh > 0);
  EXPECT_EQ(vm_madvise(&par, (uint64_t)sh, FRAME_SIZE, VM_MADV_WIPEONFORK), -EINVAL);
  /* Object-backed MAP_PRIVATE (memfd/vm_object) also rejected with -EINVAL. */
  struct vm_object *obj = vm_object_create(VM_OBJ_MEMFD, FRAME_SIZE);
  ASSERT(obj != 0);
  uint64_t obj_va = 0;
  EXPECT_EQ(vm_region_alloc_hole(par.as, USER_MMAP_BASE_V2, USER_MMAP_LIMIT_V2,
                                 FRAME_SIZE, VM_PROT_READ | VM_PROT_WRITE,
                                 VMK_LIB, VM_MAP_PRIVATE, obj, 0, &obj_va), 0);
  vm_object_unref(obj);
  EXPECT_EQ(vm_madvise(&par, obj_va, FRAME_SIZE, VM_MADV_WIPEONFORK), -EINVAL);
  /* Unmapped hole -> -ENOMEM; unaligned -> -EINVAL.
   * Note: sh and obj_va were allocated immediately after va, so probe a
   * guaranteed-unmapped hole well above them. */
  EXPECT_EQ(vm_madvise(&par, va + 0x10000, FRAME_SIZE, VM_MADV_WIPEONFORK), -ENOMEM);
  EXPECT_EQ(vm_madvise(&par, va + 1, FRAME_SIZE, VM_MADV_WIPEONFORK), -EINVAL);

  vm_as_teardown(gch.as);
  vm_as_teardown(ch1.as);
  vm_as_teardown(par.as);
  EXPECT_EQ(frame_free_count(), free0);
}

/* Gate C2/C7 (DRI3 xshmfence): MAP_SHARED memfd mapped at TWO different VAs
 * across two distinct address spaces must resolve to the SAME non-zero
 * physical futex key, while MAP_PRIVATE returns 0. */
static void test_vm_futex_shared_phys(void) {
  uart_puts("  Running test_vm_futex_shared_phys...\n");
  tests_run++;

  int free0 = frame_free_count();
  struct vm_object *obj = vm_object_create(VM_OBJ_MEMFD, 0x2000);
  ASSERT(obj != 0);

  struct process p1 = {0}, p2 = {0};
  p1.pid = 77; p1.tgid = 77;
  p2.pid = 78; p2.tgid = 78;
  p1.as = vm_as_create(77);
  p2.as = vm_as_create(78);
  ASSERT(p1.as != 0 && p2.as != 0);

  uint64_t va1 = USER_MMAP_BASE_V2 + 0x10000;
  uint64_t va2 = USER_MMAP_BASE_V2 + 0x50000;
  uint64_t va_priv = USER_MMAP_BASE_V2 + 0x90000;

  /* vm_region_insert acquires the region's object reference internally. */
  EXPECT_EQ(vm_region_insert(p1.as, va1, 0x2000, VM_PROT_READ | VM_PROT_WRITE,
                             VMK_SHARED, VM_MAP_SHARED, obj, 0), 0);
  EXPECT_EQ(vm_region_insert(p2.as, va2, 0x2000, VM_PROT_READ | VM_PROT_WRITE,
                             VMK_SHARED, VM_MAP_SHARED, obj, 0), 0);
  EXPECT_EQ(vm_region_insert(p1.as, va_priv, 0x1000,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                             VM_MAP_PRIVATE, 0, 0), 0);

  uint64_t pa1 = vm_futex_shared_phys(&p1, va1 + 0x140);
  uint64_t pa2 = vm_futex_shared_phys(&p2, va2 + 0x140);
  uint64_t pa_next = vm_futex_shared_phys(&p2, va2 + 0x144);
  uint64_t pa_priv = vm_futex_shared_phys(&p1, va_priv + 0x10);
  uint64_t pa_unmapped = vm_futex_shared_phys(&p1, va1 + 0x8000);

  ASSERT(pa1 != 0);
  EXPECT_EQ((pa1 == pa2), 1);
  EXPECT_EQ((pa_next == pa1 + 4), 1);
  EXPECT_EQ((pa_priv == 0), 1);
  EXPECT_EQ((pa_unmapped == 0), 1);

  vm_as_teardown(p2.as);
  vm_as_teardown(p1.as);
  vm_object_unref(obj);
  EXPECT_EQ(frame_free_count(), free0);
}

void vm_test_suite(void) {
  uart_puts("vm_test_suite:\n");
  test_vm_as_lifecycle();
  test_vm_as_orphan_reclaim(); /* GB-217: no live owner -> reclaim, not collide */
  test_vm_region_list();
  test_vm_map_grow_commit();
  test_vm_windows_distinct();
  test_vm_hole_find();
  test_vm_demand_fault();
  test_v2_image_first_page();
  test_v2_image_prefetch();
  test_vm_walk_dead_as_safe(); /* w5 (iii)/(iv) */
  test_vm_mmap_family();
  test_vm_shared_objects();
  test_vm_as_clone_fork();
  test_vm_madv_wipeonfork();
  test_vm_futex_shared_phys();
  test_vm_teardown_leak_cycles();
  test_vm_memfd_private_cow();
  test_vm_big_object_cost(); /* cp/pfx */
  test_vm_user_read(); /* SEC-2 */
  test_vm_kwrite();    /* SEC-8 */
  /* so-vm lane A: file-backed shared mappings (docs/shared-libs.md §4) */
  test_vm_file_map_shared_frames();
  test_vm_file_map_tail_wx();
  test_vm_file_map_accounting();
  test_vm_file_map_fork();
  /* M6/L30: COW without the frame-identity gate; DSO base allocation */
  test_vm_file_cow_private_leaf();
  /* M6/L63: a failed/short/zero-delivering read on an exec page => EIO */
  test_vm_exec_page_eio();
  /* cp-pagein (H9-12): no frame for an exec page-in is not EIO */
  test_vm_exec_page_nomem();
  /* M6/L63: the image path's sum table catches a consistent zero delivery */
  test_vm_img_page_eio();
  test_vm_jit_arena(); /* M6/L38: exec mappings cluster in one +-2 GiB span */
  test_vm_jit_arena_gap_end(); /* M6/L38: the arena stops at the gap's end */
  test_vm_alloc_hole_atomic(); /* L56: find+reserve is one critical section */
  test_vm_alloc_user_hole_bounds();
  test_vm_dso_bases_distinct();
  test_fs_dso_identity_pair();
  vm_test_cleanup_big_bin();
}

/* =========================================================================
 * Portable Swap Integration, Reclaim & OOM Killer Unit Tests
 * (runs after blk_cache_init/pcache_init/swap_test_suite in unit_test.c)
 * ========================================================================= */

struct vm_test_swap_ram {
  uint64_t base_phys;
  uint32_t num_pages;
  uint32_t reads;
  uint32_t writes;
};

static int vm_test_swap_read(void *ctx, uint64_t lba, void *page_buf) {
  struct vm_test_swap_ram *r = (struct vm_test_swap_ram *)ctx;
  if (!r || (lba & 7u) != 0)
    return -EINVAL;
  uint64_t pidx = lba >> 3;
  if (pidx >= r->num_pages)
    return -EINVAL;
  const uint64_t *src = (const uint64_t *)phys_to_virt(r->base_phys + pidx * FRAME_SIZE);
  uint64_t *dst = (uint64_t *)page_buf;
  for (int i = 0; i < (int)(FRAME_SIZE / sizeof(uint64_t)); i++)
    dst[i] = src[i];
  r->reads++;
  return 0;
}

static int vm_test_swap_write(void *ctx, uint64_t lba, const void *page_buf) {
  struct vm_test_swap_ram *r = (struct vm_test_swap_ram *)ctx;
  if (!r || (lba & 7u) != 0)
    return -EINVAL;
  uint64_t pidx = lba >> 3;
  if (pidx >= r->num_pages)
    return -EINVAL;
  uint64_t *dst = (uint64_t *)phys_to_virt(r->base_phys + pidx * FRAME_SIZE);
  const uint64_t *src = (const uint64_t *)page_buf;
  for (int i = 0; i < (int)(FRAME_SIZE / sizeof(uint64_t)); i++)
    dst[i] = src[i];
  r->writes++;
  return 0;
}

static void vm_test_fill_pat(uint8_t *buf, uint32_t seed) {
  for (int i = 0; i < FRAME_SIZE; i++)
    buf[i] = (uint8_t)((seed * 37u + (uint32_t)i * 13u + 0x5Au) & 0xFFu);
}

static int vm_test_check_pat(const uint8_t *buf, uint32_t seed) {
  for (int i = 0; i < FRAME_SIZE; i++) {
    uint8_t want = (uint8_t)((seed * 37u + (uint32_t)i * 13u + 0x5Au) & 0xFFu);
    if (buf[i] != want)
      return 0;
  }
  return 1;
}

static void test_vm_swap_roundtrip_and_mlock(struct vm_test_swap_ram *ram) {
  tests_run++;
  uart_puts("  Running test_vm_swap_roundtrip_and_mlock...\n");
  int free0 = frame_free_count();
  uint32_t sw_free0 = swap_free_slots();

  struct addr_space *as = vm_as_create(VM_TEST_TAG);
  ASSERT(as != 0);
  struct process p;
  for (unsigned i = 0; i < sizeof(p); i++) ((uint8_t *)&p)[i] = 0;
  p.pid = VM_TEST_TAG;
  p.tgid = VM_TEST_TAG;
  p.as = as;

  int64_t base = vm_mmap(&p, 0, 8 * FRAME_SIZE, VM_PROT_READ | VM_PROT_WRITE,
                         VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  ASSERT(base > 0);
  uint64_t b = (uint64_t)base;

  static uint8_t wbuf[FRAME_SIZE];
  static uint8_t rbuf[FRAME_SIZE];
  for (uint32_t i = 0; i < 8; i++) {
    vm_test_fill_pat(wbuf, 100u + i);
    EXPECT_EQ(vm_kwrite(&p, b + (uint64_t)i * FRAME_SIZE, wbuf, FRAME_SIZE), 0);
  }
  EXPECT_EQ((int)as->resident_frames, 8);
  EXPECT_EQ((int)vm_as_swap_frames(as), 0);

  /* Pin page 0 with mlock: MADV_PAGEOUT must leave page 0 resident and swap
     out pages 1..3. */
  EXPECT_EQ(vm_mlock_range(&p, b, FRAME_SIZE, 1), 0);
  int free_before_out = frame_free_count();
  EXPECT_EQ(vm_madvise(&p, b, 4 * FRAME_SIZE, VM_MADV_PAGEOUT), 0);
  EXPECT_EQ((int)vm_as_swap_frames(as), 3);
  EXPECT_EQ((int)as->resident_frames, 5);
  EXPECT_EQ(frame_free_count(), free_before_out + 3);
  EXPECT_EQ(swap_free_slots(), sw_free0 - 3u);
  EXPECT_EQ(ram->writes >= 3u, 1);

  /* mincore: page 0 resident (1), pages 1..3 swapped (0), pages 4..7 resident (1). */
  unsigned char vec[8];
  EXPECT_EQ(vm_mincore_batch(as, b, 8, vec), 0);
  EXPECT_EQ(vec[0], 1);
  EXPECT_EQ(vec[1], 0);
  EXPECT_EQ(vec[2], 0);
  EXPECT_EQ(vec[3], 0);
  EXPECT_EQ(vec[4], 1);

  /* Transparent swap-in via vm_handle_fault (page 1) and vm_user_read (pages 2..3). */
  const char *why = 0;
  EXPECT_EQ(vm_handle_fault(&p, b + FRAME_SIZE, 0, 0, &why), 0);
  EXPECT_EQ((int)vm_as_swap_frames(as), 2);
  for (uint32_t i = 0; i < 8; i++) {
    EXPECT_EQ(vm_user_read(&p, b + (uint64_t)i * FRAME_SIZE, rbuf, FRAME_SIZE), 0);
    EXPECT_EQ(vm_test_check_pat(rbuf, 100u + i), 1);
  }
  EXPECT_EQ((int)vm_as_swap_frames(as), 0);
  EXPECT_EQ(swap_free_slots(), sw_free0);
  EXPECT_EQ(ram->reads >= 3u, 1);

  EXPECT_EQ(vm_mlock_range(&p, b, FRAME_SIZE, 0), 0);
  vm_as_teardown(as);
  EXPECT_EQ(frame_free_count(), free0);
  EXPECT_EQ(swap_free_slots(), sw_free0);
}

static void test_vm_swap_fork_and_cleanup(void) {
  tests_run++;
  uart_puts("  Running test_vm_swap_fork_and_cleanup...\n");
  int free0 = frame_free_count();
  uint32_t sw_free0 = swap_free_slots();

  struct addr_space *par_as = vm_as_create(VM_TEST_TAG);
  ASSERT(par_as != 0);
  struct process par;
  for (unsigned i = 0; i < sizeof(par); i++) ((uint8_t *)&par)[i] = 0;
  par.pid = VM_TEST_TAG;
  par.tgid = VM_TEST_TAG;
  par.as = par_as;

  int64_t base = vm_mmap(&par, 0, 4 * FRAME_SIZE, VM_PROT_READ | VM_PROT_WRITE,
                         VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  ASSERT(base > 0);
  uint64_t b = (uint64_t)base;

  static uint8_t wbuf[FRAME_SIZE];
  static uint8_t rbuf[FRAME_SIZE];
  for (uint32_t i = 0; i < 4; i++) {
    vm_test_fill_pat(wbuf, 200u + i);
    EXPECT_EQ(vm_kwrite(&par, b + (uint64_t)i * FRAME_SIZE, wbuf, FRAME_SIZE), 0);
  }
  /* Swap out pages 0..2 before fork. */
  EXPECT_EQ(vm_swapout_range(par_as, b, 3 * FRAME_SIZE), 3);
  EXPECT_EQ((int)vm_as_swap_frames(par_as), 3);
  EXPECT_EQ(swap_free_slots(), sw_free0 - 3u);

  /* Clone AS: child shares the 3 swap slots via refcount dup. */
  struct addr_space *ch_as = vm_as_clone(par_as, VM_TEST_TAG + 1);
  ASSERT(ch_as != 0);
  struct process ch;
  for (unsigned i = 0; i < sizeof(ch); i++) ((uint8_t *)&ch)[i] = 0;
  ch.pid = VM_TEST_TAG + 1;
  ch.tgid = VM_TEST_TAG + 1;
  ch.as = ch_as;
  EXPECT_EQ((int)vm_as_swap_frames(ch_as), 3);
  EXPECT_EQ(swap_free_slots(), sw_free0 - 3u);

  /* Child reads page 0 (swaps in private copy) and overwrites it. */
  EXPECT_EQ(vm_user_read(&ch, b, rbuf, FRAME_SIZE), 0);
  EXPECT_EQ(vm_test_check_pat(rbuf, 200u), 1);
  vm_test_fill_pat(wbuf, 999u);
  EXPECT_EQ(vm_kwrite(&ch, b, wbuf, FRAME_SIZE), 0);

  /* Parent reads page 0 and MUST see its original bytes (200u), not child's. */
  EXPECT_EQ(vm_user_read(&par, b, rbuf, FRAME_SIZE), 0);
  EXPECT_EQ(vm_test_check_pat(rbuf, 200u), 1);

  /* Parent zaps swapped page 1 via MADV_DONTNEED; child's page 1 stays intact! */
  EXPECT_EQ(vm_madvise(&par, b + FRAME_SIZE, FRAME_SIZE, VM_MADV_DONTNEED), 0);
  EXPECT_EQ((int)vm_as_swap_frames(par_as), 1);
  EXPECT_EQ(vm_user_read(&ch, b + FRAME_SIZE, rbuf, FRAME_SIZE), 0);
  EXPECT_EQ(vm_test_check_pat(rbuf, 201u), 1);

  /* Parent munmaps swapped page 2; child tears down with page 2 still swapped.
     Both paths must release swap slots cleanly -> ZERO swap-slot leaks! */
  EXPECT_EQ(vm_munmap_range(&par, b + 2 * FRAME_SIZE, FRAME_SIZE), 0);
  vm_as_teardown(ch_as);
  vm_as_teardown(par_as);

  EXPECT_EQ(swap_free_slots(), sw_free0);
  EXPECT_EQ(frame_free_count(), free0);
}

static void test_vm_reclaim_pressure_swap(void) {
  tests_run++;
  uart_puts("  Running test_vm_reclaim_pressure_swap...\n");
  /* Drain all Tier-0 clean caches & parked reaps before snapshotting free0 so
     pressure in this test goes straight to Tier-1 swap-out with exact frame accounting. */
  (void)vm_reclaim_pages(100000, 0, 0);
  int free0 = frame_free_count();
  uint32_t sw_free0 = swap_free_slots();

  struct addr_space *as = vm_as_create(VM_TEST_TAG);
  ASSERT(as != 0);
  struct process p;
  for (unsigned i = 0; i < sizeof(p); i++) ((uint8_t *)&p)[i] = 0;
  p.pid = VM_TEST_TAG;
  p.tgid = VM_TEST_TAG;
  p.as = as;

  int64_t base = vm_mmap(&p, 0, 16 * FRAME_SIZE, VM_PROT_READ | VM_PROT_WRITE,
                         VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  ASSERT(base > 0);
  uint64_t b = (uint64_t)base;

  static uint8_t wbuf[FRAME_SIZE];
  static uint8_t rbuf[FRAME_SIZE];
  /* Touch pages 0..7 so they are resident. */
  for (uint32_t i = 0; i < 8; i++) {
    vm_test_fill_pat(wbuf, 300u + i);
    EXPECT_EQ(vm_kwrite(&p, b + (uint64_t)i * FRAME_SIZE, wbuf, FRAME_SIZE), 0);
  }

  /* Constrain pool headroom to 2 frames so touching pages 8..15 MUST trigger
     automatic direct reclaim -> anonymous swap-out -> succeed without OOM! */
  frame_test_set_limit(2);
  for (uint32_t i = 8; i < 16; i++) {
    vm_test_fill_pat(wbuf, 300u + i);
    EXPECT_EQ(vm_kwrite(&p, b + (uint64_t)i * FRAME_SIZE, wbuf, FRAME_SIZE), 0);
  }
  EXPECT_EQ(vm_as_swap_frames(as) > 0, 1);

  /* Lift limit and verify every single one of all 16 pages (both resident and
     swapped-in) kept its exact byte pattern! */
  frame_test_set_limit(0);
  for (uint32_t i = 0; i < 16; i++) {
    EXPECT_EQ(vm_user_read(&p, b + (uint64_t)i * FRAME_SIZE, rbuf, FRAME_SIZE), 0);
    EXPECT_EQ(vm_test_check_pat(rbuf, 300u + i), 1);
  }

  vm_as_teardown(as);
  EXPECT_EQ(swap_free_slots(), sw_free0);
  EXPECT_EQ(frame_free_count(), free0);
}

static void test_vm_oom_killer_policy(void) {
  tests_run++;
  uart_puts("  Running test_vm_oom_killer_policy...\n");
  int free0 = frame_free_count();
  int old_init = process_get_protected_init();

  /* Create 5 real v2 processes in proc_table:
     - p_init   : protected init (24 pages) -> MUST be spared
     - p_immune : oom_score_adj=-1000 (24 pages) -> MUST be spared
     - p_daemon : oom_score_adj=-900 (24 pages, like hbrdpd) -> spared while p_small lives
     - p_small  : normal adj=0 (4 pages) -> killed before p_daemon despite smaller RSS
     - p_hog    : normal adj=+100 (24 pages) -> MUST be selected & killed first */
  int pid_init = process_create_v2();
  int pid_imm = process_create_v2();
  int pid_daemon = process_create_v2();
  int pid_small = process_create_v2();
  int pid_hog = process_create_v2();
  ASSERT(pid_init > 0 && pid_imm > 0 && pid_daemon > 0 && pid_small > 0 && pid_hog > 0);

  struct process *p_init = process_get_pcb(pid_init);
  struct process *p_imm = process_get_pcb(pid_imm);
  struct process *p_daemon = process_get_pcb(pid_daemon);
  struct process *p_small = process_get_pcb(pid_small);
  struct process *p_hog = process_get_pcb(pid_hog);
  p_init->state = PROC_STATE_BLOCKED;
  p_imm->state = PROC_STATE_BLOCKED;
  p_daemon->state = PROC_STATE_BLOCKED;
  p_small->state = PROC_STATE_BLOCKED;
  p_hog->state = PROC_STATE_BLOCKED;
  process_set_protected_init(pid_init);
  EXPECT_EQ(process_set_oom_score_adj(pid_imm, OOM_SCORE_ADJ_MIN), 0);
  EXPECT_EQ(process_set_oom_score_adj(pid_daemon, -900), 0);
  EXPECT_EQ(process_set_oom_score_adj(pid_hog, 100), 0);
  EXPECT_EQ(process_get_oom_score_adj(pid_imm), OOM_SCORE_ADJ_MIN);
  EXPECT_EQ(process_get_oom_score_adj(pid_daemon), -900);
  EXPECT_EQ(process_get_oom_score_adj(pid_hog), 100);

  int64_t b_init = vm_mmap(p_init, 0, 24 * FRAME_SIZE, VM_PROT_READ | VM_PROT_WRITE,
                           VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  int64_t b_imm = vm_mmap(p_imm, 0, 24 * FRAME_SIZE, VM_PROT_READ | VM_PROT_WRITE,
                          VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  int64_t b_daemon = vm_mmap(p_daemon, 0, 24 * FRAME_SIZE, VM_PROT_READ | VM_PROT_WRITE,
                             VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  int64_t b_small = vm_mmap(p_small, 0, 4 * FRAME_SIZE, VM_PROT_READ | VM_PROT_WRITE,
                            VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  int64_t b_hog = vm_mmap(p_hog, 0, 24 * FRAME_SIZE, VM_PROT_READ | VM_PROT_WRITE,
                          VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  ASSERT(b_init > 0 && b_imm > 0 && b_daemon > 0 && b_small > 0 && b_hog > 0);

  EXPECT_EQ(vm_touch(p_init, (uint64_t)b_init, 24 * FRAME_SIZE, 1), 0);
  EXPECT_EQ(vm_touch(p_imm, (uint64_t)b_imm, 24 * FRAME_SIZE, 1), 0);
  EXPECT_EQ(vm_touch(p_daemon, (uint64_t)b_daemon, 24 * FRAME_SIZE, 1), 0);
  EXPECT_EQ(vm_touch(p_small, (uint64_t)b_small, 4 * FRAME_SIZE, 1), 0);
  EXPECT_EQ(vm_touch(p_hog, (uint64_t)b_hog, 24 * FRAME_SIZE, 1), 0);

  EXPECT_EQ(process_get_oom_score(pid_init), 0);
  EXPECT_EQ(process_get_oom_score(pid_imm), 0);
  EXPECT_EQ(process_get_oom_score(pid_hog) > process_get_oom_score(pid_small), 1);

  /* OOM trigger 1 from p_small: must kill p_hog, spare init/immune/daemon/small,
     and immediately reclaim p_hog's address space frames! */
  int free_before_kill = frame_free_count();
  int killed_self = -1;
  EXPECT_EQ(vm_oom_kill_one(p_small, &killed_self), 1);
  EXPECT_EQ(killed_self, 0);
  EXPECT_EQ(p_hog->state == PROC_STATE_EXITED || p_hog->state == PROC_STATE_FREE, 1);
  EXPECT_EQ(p_hog->as == 0, 1); /* AS torn down immediately */
  EXPECT_EQ(frame_free_count() >= free_before_kill + 24, 1);
  /* process_kill_group_sig() wakes waiters, so BLOCKED peers may transition to READY;
     verify all non-victims remain alive with intact address spaces and !oom_killed. */
  EXPECT_EQ(p_init->state == PROC_STATE_BLOCKED || p_init->state == PROC_STATE_READY, 1);
  EXPECT_EQ(p_init->as != 0 && !p_init->oom_killed, 1);
  EXPECT_EQ(p_imm->state == PROC_STATE_BLOCKED || p_imm->state == PROC_STATE_READY, 1);
  EXPECT_EQ(p_imm->as != 0 && !p_imm->oom_killed, 1);
  EXPECT_EQ(p_daemon->state == PROC_STATE_BLOCKED || p_daemon->state == PROC_STATE_READY, 1);
  EXPECT_EQ(p_daemon->as != 0 && !p_daemon->oom_killed, 1);
  EXPECT_EQ(p_small->state == PROC_STATE_BLOCKED || p_small->state == PROC_STATE_READY, 1);
  EXPECT_EQ(p_small->as != 0 && !p_small->oom_killed, 1);

  /* OOM trigger 2 from p_daemon: p_small (4 pages, adj=0) MUST be killed before
     the 6x-larger protected p_daemon (24 pages, adj=-900). */
  EXPECT_EQ(vm_oom_kill_one(p_daemon, &killed_self), 1);
  EXPECT_EQ(killed_self, 0);
  EXPECT_EQ(p_small->state == PROC_STATE_EXITED || p_small->state == PROC_STATE_FREE, 1);
  EXPECT_EQ(p_small->as == 0, 1);
  EXPECT_EQ(p_daemon->as != 0 && !p_daemon->oom_killed, 1);

  /* OOM trigger 3 from p_daemon (now the ONLY non-immune process left):
     must select self, mark oom_killed=1, set killed_self=1, and still spare
     protected init and -1000 immune process! */
  EXPECT_EQ(vm_oom_kill_one(p_daemon, &killed_self), 1);
  EXPECT_EQ(killed_self, 1);
  EXPECT_EQ(p_daemon->oom_killed, 1);
  EXPECT_EQ(p_init->state == PROC_STATE_BLOCKED || p_init->state == PROC_STATE_READY, 1);
  EXPECT_EQ(p_init->as != 0 && !p_init->oom_killed, 1);
  EXPECT_EQ(p_imm->state == PROC_STATE_BLOCKED || p_imm->state == PROC_STATE_READY, 1);
  EXPECT_EQ(p_imm->as != 0 && !p_imm->oom_killed, 1);

  /* Cleanup all test processes and verify zero frame leak. */
  process_set_protected_init(old_init);
  process_free(pid_init);
  process_free(pid_imm);
  process_free(pid_daemon);
  process_free(pid_small);
  process_free(pid_hog);
  (void)process_reap_parked_now();
  EXPECT_EQ(frame_free_count(), free0);
}

static void test_vm_swap_cow_and_mprotect(void) {
  tests_run++;
  uart_puts("  Running test_vm_swap_cow_and_mprotect...\n");
  int free0 = frame_free_count();
  uint32_t sw_free0 = swap_free_slots();

  struct addr_space *par_as = vm_as_create(VM_TEST_TAG);
  ASSERT(par_as != 0);
  struct process par;
  for (unsigned i = 0; i < sizeof(par); i++) ((uint8_t *)&par)[i] = 0;
  par.pid = VM_TEST_TAG;
  par.tgid = VM_TEST_TAG;
  par.as = par_as;

  int64_t base = vm_mmap(&par, 0, 16 * FRAME_SIZE, VM_PROT_READ | VM_PROT_WRITE,
                         VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  ASSERT(base > 0);
  uint64_t b = (uint64_t)base;

  static uint8_t wbuf[FRAME_SIZE];
  static uint8_t rbuf[FRAME_SIZE];
  for (uint32_t i = 0; i < 16; i++) {
    vm_test_fill_pat(wbuf, 400u + i);
    EXPECT_EQ(vm_kwrite(&par, b + (uint64_t)i * FRAME_SIZE, wbuf, FRAME_SIZE), 0);
  }

  /* Clone into child via vm_as_clone_into: creates COW-shared leaves in cowt_tab on x86_64. */
  struct addr_space *ch_as = vm_as_create(VM_TEST_TAG + 1);
  ASSERT(ch_as != 0);
  EXPECT_EQ(vm_as_clone_into(par_as, ch_as), 0);
  struct process ch;
  for (unsigned i = 0; i < sizeof(ch); i++) ((uint8_t *)&ch)[i] = 0;
  ch.pid = VM_TEST_TAG + 1;
  ch.tgid = VM_TEST_TAG + 1;
  ch.as = ch_as;

#ifdef __x86_64__
  /* COW-shared pages must be skipped cleanly by swap-out without corrupting child. */
  EXPECT_EQ(vm_swapout_range(par_as, b, 16 * FRAME_SIZE), 0);
#endif
  for (uint32_t i = 0; i < 16; i++) {
    EXPECT_EQ(vm_user_read(&ch, b + (uint64_t)i * FRAME_SIZE, rbuf, FRAME_SIZE), 0);
    EXPECT_EQ(vm_test_check_pat(rbuf, 400u + i), 1);
  }

  /* Break COW on pages 0..7 in parent; pages 8..15 stay COW-shared on x86_64. */
  for (uint32_t i = 0; i < 8; i++) {
    vm_test_fill_pat(wbuf, 500u + i);
    EXPECT_EQ(vm_kwrite(&par, b + (uint64_t)i * FRAME_SIZE, wbuf, FRAME_SIZE), 0);
  }
#ifdef __x86_64__
  EXPECT_EQ(vm_swapout_range(par_as, b, 16 * FRAME_SIZE), 8);
  EXPECT_EQ((int)vm_as_swap_frames(par_as), 8);
#else
  EXPECT_EQ(vm_swapout_range(par_as, b, 16 * FRAME_SIZE), 16);
  EXPECT_EQ((int)vm_as_swap_frames(par_as), 16);
#endif
  for (uint32_t i = 0; i < 16; i++) {
    EXPECT_EQ(vm_user_read(&ch, b + (uint64_t)i * FRAME_SIZE, rbuf, FRAME_SIZE), 0);
    EXPECT_EQ(vm_test_check_pat(rbuf, 400u + i), 1);
  }

  /* Tear down child: pages 8..15 become sole-owner COW in parent and can now swap out. */
  vm_as_teardown(ch_as);
#ifdef __x86_64__
  EXPECT_EQ(vm_swapout_range(par_as, b, 16 * FRAME_SIZE), 8);
#endif
  EXPECT_EQ((int)vm_as_swap_frames(par_as), 16);

  /* Fault all 16 pages back in writable and verify exact contents + writable leaf bits. */
  EXPECT_EQ(vm_touch(&par, b, 16 * FRAME_SIZE, 1), 0);
  EXPECT_EQ((int)vm_as_swap_frames(par_as), 0);
  for (uint32_t i = 0; i < 16; i++) {
    uint64_t va = b + (uint64_t)i * FRAME_SIZE;
    EXPECT_EQ(vm_user_read(&par, va, rbuf, FRAME_SIZE), 0);
    EXPECT_EQ(vm_test_check_pat(rbuf, (i < 8 ? 500u : 400u) + i), 1);
    uint64_t leaf = 0;
    EXPECT_EQ(vm_arch_walk(par_as, va, &leaf), 0);
    EXPECT_EQ(vm_arch_leaf_is_writable(leaf), 1);
  }

  /* mprotect on swapped pages: RO downgrade + RW upgrade + PROT_NONE zap + teardown cleanup. */
  EXPECT_EQ(vm_swapout_range(par_as, b, 8 * FRAME_SIZE), 8);
  EXPECT_EQ(vm_mprotect(&par, b, 8 * FRAME_SIZE, VM_PROT_READ), 0);
  EXPECT_EQ(vm_mprotect(&par, b + 4 * FRAME_SIZE, 4 * FRAME_SIZE,
                        VM_PROT_READ | VM_PROT_WRITE), 0);
  /* Read-fault pages 0..3 -> must be mapped RO with original bytes. */
  for (uint32_t i = 0; i < 4; i++) {
    uint64_t va = b + (uint64_t)i * FRAME_SIZE;
    EXPECT_EQ(vm_user_read(&par, va, rbuf, FRAME_SIZE), 0);
    EXPECT_EQ(vm_test_check_pat(rbuf, 500u + i), 1);
    uint64_t leaf = 0;
    EXPECT_EQ(vm_arch_walk(par_as, va, &leaf), 0);
    EXPECT_EQ(vm_arch_leaf_is_writable(leaf), 0);
  }
  /* Write-fault pages 4..7 -> upgraded while swapped, must map RW with original bytes. */
  EXPECT_EQ(vm_touch(&par, b + 4 * FRAME_SIZE, 4 * FRAME_SIZE, 1), 0);
  for (uint32_t i = 4; i < 8; i++) {
    uint64_t va = b + (uint64_t)i * FRAME_SIZE;
    EXPECT_EQ(vm_user_read(&par, va, rbuf, FRAME_SIZE), 0);
    EXPECT_EQ(vm_test_check_pat(rbuf, 500u + i), 1);
    uint64_t leaf = 0;
    EXPECT_EQ(vm_arch_walk(par_as, va, &leaf), 0);
    EXPECT_EQ(vm_arch_leaf_is_writable(leaf), 1);
  }

  /* Restore pages 0..3 RW, swap out pages 0..7, PROT_NONE zap 0..3 -> frees 4 slots immediately. */
  EXPECT_EQ(vm_mprotect(&par, b, 4 * FRAME_SIZE, VM_PROT_READ | VM_PROT_WRITE), 0);
  EXPECT_EQ(vm_swapout_range(par_as, b, 8 * FRAME_SIZE), 8);
  EXPECT_EQ(swap_free_slots(), sw_free0 - 8u);
  EXPECT_EQ(vm_mprotect(&par, b, 4 * FRAME_SIZE, 0), 0);
  EXPECT_EQ(swap_free_slots(), sw_free0 - 4u);
  EXPECT_EQ((int)vm_as_swap_frames(par_as), 4);

  /* Teardown with pages 4..7 still swapped must free all frames & swap slots cleanly. */
  vm_as_teardown(par_as);
  EXPECT_EQ(frame_free_count(), free0);
  EXPECT_EQ(swap_free_slots(), sw_free0);
}

void vm_swap_oom_test_suite(void) {
  uart_puts("vm_swap_oom_test_suite:\n");
  (void)vm_reclaim_pages(100000, 0, 0);
  int free_start = frame_free_count();

  enum { MOCK_PAGES = 64 };
  uint64_t ram_phys = frame_alloc_contig(MOCK_PAGES);
  ASSERT(ram_phys != 0);
  struct vm_test_swap_ram ram = { ram_phys, MOCK_PAGES, 0, 0 };
  struct swap_blk_ops ops = { &ram, vm_test_swap_read, vm_test_swap_write };

  ASSERT(vm_swap_init() == 0);
  ASSERT(swap_on_raw(SWAP_DEV_BOOT, 0, MOCK_PAGES, SWAP_ON_FORMAT, &ops) == 0);
  ASSERT(swap_is_active() == 1);

  test_vm_swap_roundtrip_and_mlock(&ram);
  test_vm_swap_fork_and_cleanup();
  test_vm_swap_cow_and_mprotect();
  test_vm_reclaim_pressure_swap();
  test_vm_oom_killer_policy();

  ASSERT(swap_off() == 0);
  vm_swap_shutdown();
  for (int i = 0; i < MOCK_PAGES; i++)
    frame_free(ram_phys + (uint64_t)i * FRAME_SIZE);
  EXPECT_EQ(frame_free_count(), free_start);
}

#endif /* KERNEL_MODE_UNIT_TEST */
