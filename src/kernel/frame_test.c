#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"
#include "frame.h"

extern void uart_puts(const char *s);
extern void uart_print_hex(uint64_t val);
extern uint64_t frame_ram_probe(uint64_t phys);

/* Expected pool sizes (design section 2.1).  ARM: [0x70000000,
   0x240000000); x64: [0x20000000, 0x70000000) + [0x100000000,
   0x200000000).  These are the VMM constants the boot log line
   validates; a mismatch here means a constant and the bitmap drifted.
   L75: x64 extent 1 starts at 4 GiB -- 2-4 GiB is the 32-bit PCI MMIO hole
   on this machine and the NVMe BAR lives there (see
   test_frame_pool_is_ram_only). */
#ifdef __x86_64__
#define EXPECT_FRAMES 1376256
/* x64: the kernel image lives inside ext0, so the reservation always
   bounds the walk frontier below 0x70000000. */
#define POOL_FRONTIER_CAP 0x70000000ULL
#else
#define EXPECT_FRAMES 1900544
/* ARM: single extent [0x70000000, 0x240000000).  WE1 (arm-16gib-map):
   Limine loads the kernel image near the TOP of RAM, which with a
   12/16 GiB guest (~12.98/16.98 GiB) sits ABOVE the pool — frame_init's
   image reservation then correctly no-ops, so the walk's frontier is the
   pool top, not the (out-of-pool) image. */
#define POOL_FRONTIER_CAP 0x240000000ULL
#endif

static void test_frame_counts(void) {
  tests_run++;
  uart_puts("  Running test_frame_counts...\n");
  /* P1 (S3b): the pool is ext0 + ext1 (EXPECT_FRAMES, unchanged) plus the
     RAM above 8 GiB the firmware map reported; the total is their sum. */
  {
    uint64_t lo, hi, sum = 0;
    for (int e = 0; frame_extent_bounds(e, &lo, &hi) == 0; e++)
      sum += (hi - lo) / FRAME_SIZE;
    EXPECT_EQ((frame_total_count() >= EXPECT_FRAMES), 1);
    EXPECT_EQ(((uint64_t)frame_total_count() == sum), 1);
  }
  EXPECT_EQ(frame_total_count(), frame_free_count() + frame_used_count());
  EXPECT_EQ((frame_high_water() >= frame_used_count()), 1);
  EXPECT_EQ((frame_block_count() == frame_total_count() / FRAME_BLOCK_FRAMES), 1);
}

static void test_frame_alloc_free_delta(void) {
  tests_run++;
  uart_puts("  Running test_frame_alloc_free_delta...\n");

  int free0 = frame_free_count();
  uint64_t f = frame_alloc();
  EXPECT_EQ((f != 0), 1);
  EXPECT_EQ((f & (FRAME_SIZE - 1)), 0);
  /* In-pool: between the lowest possible base (0x20000000 x64) and the
     direct-map ceiling on both arches. */
#ifdef __x86_64__
  EXPECT_EQ((f >= 0x20000000ULL && f < DMAP_RAM_MAX), 1);
#else
  EXPECT_EQ((f >= 0x20000000ULL && f < 0x240000000ULL), 1);
#endif
  EXPECT_EQ(frame_free_count(), free0 - 1);
  EXPECT_EQ(frame_used_count() >= 1, 1);

  frame_free(f);
  EXPECT_EQ(frame_free_count(), free0);

  /* Freeing again is idempotent (no double-decrement).  C1-k6: and it is
     counted, with one [FRAME-DFREE] row -- the tripwire's contract. */
  int dfree0 = frame_dfree_count();
  frame_free(f);
  EXPECT_EQ(frame_free_count(), free0);
  EXPECT_EQ(frame_dfree_count(), dfree0 + 1);

  /* Out-of-pool / misaligned frees are ignored (and are not double frees). */
  frame_free(0x1000);
  frame_free(f + 1);
  EXPECT_EQ(frame_free_count(), free0);
  EXPECT_EQ(frame_dfree_count(), dfree0 + 1);
}

static void test_frame_reuse(void) {
  tests_run++;
  uart_puts("  Running test_frame_reuse...\n");

  /* The rotating hint + find-first-zero word scan makes this exact:
     the frame just freed is the first zero bit the next scan sees. */
  uint64_t f = frame_alloc();
  EXPECT_EQ((f != 0), 1);
  frame_free(f);
  uint64_t g = frame_alloc();
  EXPECT_EQ((g == f), 1);
  frame_free(g);
}

/* H7-fault (docs/cp-fault.md §4): a frame freed after the allocator has
   moved on is handed out again first (the warm LIFO), not only after the
   rotating hint wraps the whole pool.  Before frame.c's LIFO, `g` came from
   the hint's word, four words past `f`. */
static void test_frame_warm_lifo(void) {
  tests_run++;
  uart_puts("  Running test_frame_warm_lifo...\n");
  enum { PAD = 256 };
  static uint64_t pad[PAD];
  uint64_t f = frame_alloc();
  EXPECT_EQ((f != 0), 1);
  int padded = 0;
  for (int i = 0; i < PAD; i++) {
    pad[i] = frame_alloc();
    if (pad[i])
      padded++;
  }
  frame_free(f);
  uint64_t g = frame_alloc();
  uart_puts("  [warm] f=");
  uart_print_hex(f);
  uart_puts(" g=");
  uart_print_hex(g);
  uart_puts("\n");
  int same = (g == f);
  frame_free(g);
  for (int i = 0; i < PAD; i++)
    if (pad[i])
      frame_free(pad[i]);
  EXPECT_EQ(padded, PAD);
  EXPECT_EQ(same, 1);
}

static void test_frame_alloc_zeroed(void) {
  tests_run++;
  uart_puts("  Running test_frame_alloc_zeroed...\n");

  uint64_t f = frame_alloc_zeroed();
  EXPECT_EQ((f != 0), 1);
  volatile uint64_t *p = (volatile uint64_t *)phys_to_virt(f);
  EXPECT_EQ((p[0] == 0), 1);
  EXPECT_EQ((p[FRAME_SIZE / 8 - 1] == 0), 1);

  /* Dirty the frame, free it, and prove the next zeroed alloc of the
     same frame is clean (the demand-frame guarantee). */
  p[0] = 0x1122334455667788ULL;
  p[FRAME_SIZE / 8 - 1] = 0xDEADBEEFCAFEF00DULL;
  frame_free(f);
  uint64_t g = frame_alloc_zeroed();
  EXPECT_EQ((g == f), 1);
  volatile uint64_t *q = (volatile uint64_t *)phys_to_virt(g);
  EXPECT_EQ((q[0] == 0), 1);
  EXPECT_EQ((q[FRAME_SIZE / 8 - 1] == 0), 1);
  frame_free(g);
}

static void test_frame_block_layer(void) {
  tests_run++;
  uart_puts("  Running test_frame_block_layer...\n");

  int blocks = frame_block_count();
  EXPECT_EQ((blocks >= 40), 1);
  EXPECT_EQ(frame_phys_block_free_count(), blocks - frame_blocks_used_count());

  /* First-fit handover: the block returned is the lowest free one. */
  int expect_first = -1;
  for (int i = 0; i < blocks; i++) {
    if (frame_block_is_free(i)) {
      expect_first = i;
      break;
    }
  }
  EXPECT_EQ((expect_first >= 0), 1);

  int free0 = frame_phys_block_free_count();
  int used0 = frame_blocks_used_count();
  int frames_free0 = frame_free_count();

  int b = frame_block_alloc_first_free();
  EXPECT_EQ((b == expect_first), 1);
  EXPECT_EQ(frame_block_is_free(b), 0);
  EXPECT_EQ(frame_phys_block_free_count(), free0 - 1);
  EXPECT_EQ(frame_blocks_used_count(), used0 + 1);
  EXPECT_EQ(frame_free_count(), frames_free0 - FRAME_BLOCK_FRAMES);

  /* The block's base is 32 MiB-aligned and in-pool. */
  uint64_t base = frame_block_base_phys(b);
  EXPECT_EQ((base & (FRAME_BLOCK_SIZE - 1)), 0);
  EXPECT_EQ((base >= 0x20000000ULL && base < 0x240000000ULL), 1);

  frame_block_free(b);
  EXPECT_EQ(frame_block_is_free(b), 1);
  EXPECT_EQ(frame_phys_block_free_count(), free0);
  EXPECT_EQ(frame_blocks_used_count(), used0);
  EXPECT_EQ(frame_free_count(), frames_free0);

  /* A second allocation round gets the same block back (first-fit). */
  int b2 = frame_block_alloc_first_free();
  EXPECT_EQ((b2 == b), 1);
  frame_block_free(b2);
  EXPECT_EQ(frame_free_count(), frames_free0);
}

static void test_frame_exhaustion_path(void) {
  tests_run++;
  uart_puts("  Running test_frame_exhaustion_path...\n");

  /* Bounded real churn first: many allocs stay distinct and freeing
     each restores the count exactly. */
  int free0 = frame_free_count();
  uint64_t batch[64];
  for (int i = 0; i < 64; i++) {
    batch[i] = frame_alloc();
    EXPECT_EQ((batch[i] != 0), 1);
  }
  for (int i = 0; i < 64; i++) {
    for (int j = i + 1; j < 64; j++) {
      if (batch[j] == batch[i]) {
        uart_puts("ASSERTION FAILED: duplicate frame\n");
        tests_failed++;
        return;
      }
    }
  }
  EXPECT_EQ(frame_free_count(), free0 - 64);
  for (int i = 0; i < 64; i++)
    frame_free(batch[i]);
  EXPECT_EQ(frame_free_count(), free0);

  /* Exhaustion path: with the pool full, frame_alloc must report 0
     (not spin).  Taking 1.9M real allocs would burn the unit-tier
     budget, so snapshot the bitmap, fake it full, check the return,
     and restore — the scan is exactly the code under test. */
  frame_test_save_all();
  frame_test_pretend_full();
  EXPECT_EQ(frame_free_count(), 0);
  EXPECT_EQ(frame_alloc(), (uint64_t)0);
  EXPECT_EQ(frame_alloc_zeroed(), (uint64_t)0);
  frame_test_restore_all();
  EXPECT_EQ(frame_free_count(), free0);
  EXPECT_EQ(frame_blocks_used_count(), frame_block_count() - frame_phys_block_free_count());
}

static void test_frame_image_reserved(void) {
  extern char _start[];
  extern char __stack_top[];
  tests_run++;
  uart_puts("  Running test_frame_image_reserved...\n");

  /* The kernel image must be reserved in the pool: the allocation hint
     walks forward with churn (frame_alloc_contig sets it past each run),
     and if the image is not marked the frontier eventually allocates
     over live kernel pages and frame_alloc_zeroed wipes them.  This is
     the soak-freeze mechanism; the churn below reproduces the frontier
     walk up to the reserved region deterministically.  frame_init
     reserves the image as whole 32 MiB blocks, so the reserved extent
     starts at the image's block boundary. */
  uint64_t img_lo = kimg_pa(_start);
  uint64_t img_hi = kimg_pa(__stack_top);
  uint64_t rsv_lo = img_lo & ~((uint64_t)FRAME_BLOCK_SIZE - 1);

  int used0 = frame_used_count();

  /* Churn the frontier from the pool bottom up to the reserved region:
     each step allocates a run at the frontier and frees the previous
     one, exactly like the loader/fork cycle.  No allocation may land
     inside the image, and the walk must reach the region's edge and
     wrap (nothing free lives past the reserved top-block tail).
     Run size 2048 frames (8 MiB) keeps ~920 steps for the walk. */
  frame_test_save_all();
  enum { RUN = 2048 };
  uint64_t last = 0;
  uint64_t seen_high = 0;
  int wrapped = 0;
  int inside = 0;
  int iters = 0;
  /* Enough steps to walk the whole pool and wrap once: on a 128 GiB guest
   * the pool is ~133 GiB, >12000 runs of 8 MiB. */
  int max_iters = frame_total_count() / RUN + 4096;
  if (max_iters < 12000) max_iters = 12000;
  while (iters++ < max_iters) {
    uint64_t b = frame_alloc_contig(RUN);
    if (!b)
      break;
    if (!(b + RUN * FRAME_SIZE <= img_lo || b >= img_hi))
      inside++;
    if (b > seen_high)
      seen_high = b;
    if (last && b < last)
      wrapped = 1; /* reached the reserved tail, allocation wrapped low */
    if (last) {
      for (int j = 0; j < RUN; j++)
        frame_free(last + (uint64_t)j * FRAME_SIZE);
    }
    last = b;
    if (wrapped)
      break;
  }
  if (last) {
    for (int j = 0; j < RUN; j++)
      frame_free(last + (uint64_t)j * FRAME_SIZE);
  }
  /* Above 64 GiB the frame really was handed out by the allocator and must
   * be reachable through the direct map (write/read-back probe). */
#ifdef __x86_64__
  int hi_probe = 1;
  if (seen_high >= 0x1000000000ULL)
    hi_probe = (int)frame_ram_probe(seen_high);
#else
  int hi_probe = 1;
#endif

  /* The single-frame path shares the bitmap scan; singles after the
     walk (post-wrap hint, so they land low) must not land inside the
     image either. */
  uint64_t singles[4];
  int singles_ok = 1;
  for (int i = 0; i < 4; i++) {
    singles[i] = frame_alloc();
    if (singles[i] == 0 || !(singles[i] < img_lo || singles[i] >= img_hi))
      singles_ok = 0;
  }
  for (int i = 0; i < 4; i++)
    frame_free(singles[i]);

  /* Restore the exact pre-test pool state before asserting: EXPECT_EQ
     returns from the test on failure, and an early return must not
     leave the churned bitmap in place (it would starve every later
     suite of free blocks). */
  frame_test_restore_all();

  uart_puts("  [imgrsv] iters=");
  print_int(iters);
  uart_puts(" high=");
  uart_print_hex(seen_high);
  uart_puts(" last=");
  uart_print_hex(last);
  uart_puts(" inside=");
  print_int(inside);
  uart_puts(" wrapped=");
  print_int(wrapped);
  uart_puts("\n");
  EXPECT_EQ(inside, 0);
  /* The walk must reach the border of the free region: the reserved
     image edge when the image is inside the pool, else the pool top.
     "Reach" means no further run fits: the walk's runs start wherever the
     hint was, so the last one can end up to one run short of the border.
     (Measured on the ARM unit tier: high=0x23F100000 with the 7 MiB above it
     free, frontier 0x240000000 -- the old ">= frontier" demanded an exact
     landing and failed although the walk was complete.) */
  uint64_t frontier = rsv_lo < POOL_FRONTIER_CAP ? rsv_lo : POOL_FRONTIER_CAP;
  EXPECT_EQ((seen_high + 2 * (uint64_t)RUN * FRAME_SIZE > frontier), 1);
  EXPECT_EQ(wrapped, 1);
  EXPECT_EQ(singles_ok, 1);
#ifdef __x86_64__
  if (seen_high >= 0x1000000000ULL)
    EXPECT_EQ(hi_probe, 1);
#endif
  EXPECT_EQ(frame_free_count(), frame_total_count() - used0);
}

/* L75: the pool must be RAM and only RAM.
 *
 * Extent 1 used to start at 0x80000000, the base of the 32-bit PCI MMIO hole
 * on `-M q35 -m 12288M`; QEMU put the NVMe BAR at 0x81000000, inside it.  A
 * page-cache fill into the frame at that physical address wrote the
 * controller's register file -- AQA/ASQ/ACQ/CC -- which is the "host reset"
 * every L65-L73 window died on (measured: a 4 KiB zero fill disabled the
 * controller, CC 0x460001 -> 0x0, with the driver's own CC-write counter
 * still 0).  These are the invariants that make it impossible. */
static void test_frame_pool_is_ram_only(void) {
  uint64_t lo, hi;
  tests_run++;
  uart_puts("  Running test_frame_pool_is_ram_only...\n");
#ifdef __x86_64__
  EXPECT_EQ(frame_extent_bounds(0, &lo, &hi), 0);
  EXPECT_EQ((hi <= 0x80000000ULL || lo >= 0x100000000ULL), 1);
  EXPECT_EQ(frame_extent_bounds(1, &lo, &hi), 0);
  EXPECT_EQ(lo, 0x100000000ULL);
  EXPECT_EQ((hi <= 0x80000000ULL || lo >= 0x100000000ULL), 1);
  /* Every frame the allocator can hand out is below the 64-bit window. */
  EXPECT_EQ((hi <= 0x200000000ULL), 1);
  /* P1 (S4): the NVMe / virtio-gpu windows live in the ioremap area and no
     longer shadow the RAM at 0x1FC000000-0x200000000, so there is no shadow
     reservation to assert.  Every extent above ext1 must lie above 8 GiB
     (RAM the firmware map reported, mapped by the direct map) and never in
     the 32-bit PCI hole. */
  for (int e = 2; frame_extent_bounds(e, &lo, &hi) == 0; e++) {
    EXPECT_EQ((lo >= 0x200000000ULL && hi > lo), 1);
    EXPECT_EQ((hi <= 0x80000000ULL || lo >= 0x100000000ULL), 1);
  }
  /* The page that was the NVMe BAR is not in the pool at all. */
  EXPECT_EQ(frame_is_alloced(0x81000000ULL), 0);
#endif
  EXPECT_EQ(frame_hole_allocs(), 0);
}

/* The direct map must cover a 128 GiB machine's RAM: DMAP_RAM_MAX has room
 * for the >128 GiB physical top, and on a guest actually booted with that
 * much RAM the last in-pool frame reads/writes through phys_to_virt. */
static void test_frame_high_ram_direct_map(void) {
  tests_run++;
  uart_puts("  Running test_frame_high_ram_direct_map...\n");
#ifdef __x86_64__
  EXPECT_EQ((DMAP_RAM_MAX >= 0x2000000000ULL), 1);
  uint64_t top = 0;
  for (int e = 0; ; e++) {
    uint64_t lo, hi;
    if (frame_extent_bounds(e, &lo, &hi) != 0) break;
    if (hi > top) top = hi;
  }
  if (top > 0x1000000000ULL) {
    uint64_t pa = top - FRAME_SIZE;
    uart_puts("  [hiram] top=");
    uart_print_hex(top);
    uart_puts(" probe=");
    print_int((int)frame_ram_probe(pa));
    uart_puts("\n");
    EXPECT_EQ(frame_phys_in_pool(pa), 1);
    if (!frame_is_alloced(pa))
      EXPECT_EQ((int)frame_ram_probe(pa), 1);
  }
#else
  (void)0;
#endif
}

static void test_frame_soft_limit(void) {
  tests_run++;
  uart_puts("  Running test_frame_soft_limit...\n");
  int free0 = frame_free_count();
  EXPECT_EQ((frame_get_soft_limit() == 0), 1);
  frame_test_set_limit(4);
  EXPECT_EQ((frame_get_soft_limit() != 0), 1);
  EXPECT_EQ(frame_free_count(), 4);

  uint64_t f[4];
  for (int i = 0; i < 4; i++) {
    f[i] = frame_alloc();
    EXPECT_EQ((f[i] != 0), 1);
  }
  EXPECT_EQ(frame_free_count(), 0);
  EXPECT_EQ(frame_alloc(), (uint64_t)0);

  frame_free(f[0]);
  EXPECT_EQ(frame_free_count(), 1);
  f[0] = frame_alloc();
  EXPECT_EQ((f[0] != 0), 1);
  EXPECT_EQ(frame_free_count(), 0);

  for (int i = 0; i < 4; i++)
    frame_free(f[i]);
  frame_test_set_limit(0);
  EXPECT_EQ((frame_get_soft_limit() == 0), 1);
  EXPECT_EQ(frame_free_count(), free0);
}

static uint64_t test_parked_buf[8];
static int test_parked_n;
static int test_unpark_calls;

static uint64_t test_unpark_cb(uint64_t max_frames) {
  test_unpark_calls++;
  uint64_t freed = 0;
  while (test_parked_n > 0 && freed < max_frames) {
    uint64_t fr = test_parked_buf[--test_parked_n];
    frame_parked_add(-1);
    frame_free(fr);
    freed++;
  }
  return freed;
}

static void test_frame_parked_bitmap_and_unpark(void) {
  tests_run++;
  uart_puts("  Running test_frame_parked_bitmap_and_unpark...\n");
  int free0 = frame_free_count();
  int bmap0 = frame_bitmap_free_count();
  int parked0 = frame_parked_count();

  /* Park 8 real frames and verify frame_bitmap_free_count() reflects real
     bitmap usage (not blinded by frame_parked), while frame_free_count()
     preserves the unit-tier spare-frame accounting contract. */
  test_parked_n = 0;
  test_unpark_calls = 0;
  for (int i = 0; i < 8; i++) {
    uint64_t fr = frame_alloc();
    ASSERT(fr != 0);
    test_parked_buf[test_parked_n++] = fr;
    frame_parked_add(1);
  }
  EXPECT_EQ(frame_parked_count(), parked0 + 8);
  EXPECT_EQ(frame_free_count(), free0);
  EXPECT_EQ(frame_bitmap_free_count(), bmap0 - 8);

  frame_unpark_fn_t prev_hook = frame_register_unpark_hook(test_unpark_cb);

  /* Cap frame_used at current bitmap occupancy (0 bitmap headroom) while 8
     frames sit parked: frame_alloc() must invoke the unpark hook and succeed. */
  uint64_t cur_used = (uint64_t)(frame_used_count() + frame_parked_count());
  frame_set_soft_limit(cur_used);
  EXPECT_EQ(frame_bitmap_free_count(), 0);
  uint64_t got = frame_alloc();
  EXPECT_EQ((got != 0), 1);
  EXPECT_EQ((test_unpark_calls >= 1), 1);
  frame_free(got);
  frame_set_soft_limit(0);

  /* Drain any remaining test-parked frames, then verify frame_alloc_contig()
     also triggers the unpark hook under soft-limit pressure. */
  (void)test_unpark_cb(8);
  test_unpark_calls = 0;
  uint64_t run4 = frame_alloc_contig(4);
  ASSERT(run4 != 0);
  for (int i = 0; i < 4; i++) {
    test_parked_buf[test_parked_n++] = run4 + (uint64_t)i * FRAME_SIZE;
    frame_parked_add(1);
  }
  cur_used = (uint64_t)(frame_used_count() + frame_parked_count());
  frame_set_soft_limit(cur_used);
  uint64_t got4 = frame_alloc_contig(4);
  EXPECT_EQ((got4 != 0), 1);
  EXPECT_EQ((test_unpark_calls >= 1), 1);
  if (got4) {
    for (int i = 0; i < 4; i++)
      frame_free(got4 + (uint64_t)i * FRAME_SIZE);
  }
  frame_set_soft_limit(0);
  (void)test_unpark_cb(8);
  (void)frame_register_unpark_hook(prev_hook);

  EXPECT_EQ(frame_parked_count(), parked0);
  EXPECT_EQ(frame_free_count(), free0);
  EXPECT_EQ(frame_bitmap_free_count(), bmap0);
}

void frame_test_suite(void) {
  uart_puts("frame_test_suite:\n");
  test_frame_counts();
  test_frame_alloc_free_delta();
  test_frame_reuse();
  test_frame_warm_lifo();
  test_frame_alloc_zeroed();
  test_frame_block_layer();
  test_frame_exhaustion_path();
  test_frame_soft_limit();
  test_frame_parked_bitmap_and_unpark();
  test_frame_image_reserved();
  test_frame_pool_is_ram_only();
  test_frame_high_ram_direct_map();
}

#endif // KERNEL_MODE_UNIT_TEST
