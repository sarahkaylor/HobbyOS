#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"
#include "blk_cache.h"
#include "virtio_blk.h"
#include <stdint.h>

static uint8_t vblk_vec_a[4 * 4096];
static uint8_t vblk_vec_b[4 * 4096];
static uint8_t vblk_vec_orig[4 * 4096];

static int vblk_bytes_eq(const uint8_t *a, const uint8_t *b, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    if (a[i] != b[i]) return 0;
  }
  return 1;
}

static void test_virtio_blk_read(void) {
  uart_puts("  Running test_virtio_blk_read...\n");
  tests_run++;
  char buf[512] = {0};
  int res = virtio_blk_read_sector(0, buf, 1);
  EXPECT_EQ(res, 0);
}

static void test_virtio_blk_part_vec(void) {
  uart_puts("  Running test_virtio_blk_part_vec...\n");
  tests_run++;

  /* Assign element-by-element (no aggregate .rodata initializer: ARM64 Limine
   * relocates the flat binary without applying .rela.rodata fixups). */
  void *bufs4[4];
  for (uint32_t i = 0; i < 4u; i++) bufs4[i] = &vblk_vec_a[i * 4096u];
  void *bad_null[2];
  bad_null[0] = &vblk_vec_a[0];
  bad_null[1] = 0;

  /* Argument, overflow, partition-bounds, and sector-0 write-guard checks. */
  EXPECT_EQ(virtio_blk_rw_part_vec(0, 64, 0, 0, 1, 1, 0), -1);
  EXPECT_EQ(virtio_blk_rw_part_vec(0, 64, 0, bufs4, 0, 1, 0), -1);
  EXPECT_EQ(virtio_blk_rw_part_vec(0, 64, 0, bufs4, 1, 0, 0), -1);
  EXPECT_EQ(virtio_blk_rw_part_vec(0, 64, 0, bad_null, 2, 1, 0), -1);
  EXPECT_EQ(virtio_blk_rw_part_vec(0, 64, 64, bufs4, 1, 1, 0), -1);
  EXPECT_EQ(virtio_blk_rw_part_vec(0, 64, 63, bufs4, 1, 2, 0), -1);
  EXPECT_EQ(virtio_blk_rw_part_vec(0, 64, 0, bufs4, 4, 17, 0), -1);
  EXPECT_EQ(virtio_blk_rw_part_vec(UINT64_MAX, 0, 1, bufs4, 1, 1, 0), -1);
  EXPECT_EQ(virtio_blk_rw_part_vec(0, 64, 0, bufs4, 1, 1, 1), -1);

  /* Multi-block reads exercising PRP1 (8 sec), PRP2 (16 sec), and PRP-list
   * (32 sec) must match single-sector raw reads byte-for-byte. */
  for (uint32_t s = 0; s < 32u; s++) {
    EXPECT_EQ(virtio_blk_read_raw(s, &vblk_vec_b[s * 512u], 1u), 0);
  }
  EXPECT_EQ(virtio_blk_rw_part_vec(0, 64, 0, bufs4, 1, 8, 0), 0);
  EXPECT_EQ(vblk_bytes_eq(vblk_vec_a, vblk_vec_b, 8u * 512u), 1);

  EXPECT_EQ(virtio_blk_rw_part_vec(0, 64, 0, bufs4, 2, 8, 0), 0);
  EXPECT_EQ(vblk_bytes_eq(vblk_vec_a, vblk_vec_b, 16u * 512u), 1);

  EXPECT_EQ(virtio_blk_rw_part_vec(0, 64, 0, bufs4, 4, 8, 0), 0);
  EXPECT_EQ(vblk_bytes_eq(vblk_vec_a, vblk_vec_b, 32u * 512u), 1);

  /* Partition offset: part_lba=4 + sector=4 -> disk LBA 8..23. */
  EXPECT_EQ(virtio_blk_rw_part_vec(4, 32, 4, bufs4, 2, 8, 0), 0);
  EXPECT_EQ(vblk_bytes_eq(vblk_vec_a, &vblk_vec_b[8u * 512u], 16u * 512u), 1);

  /* Multi-block raw read (24 sectors = 3 pages, PRP-list path). */
  EXPECT_EQ(virtio_blk_read_raw(4, vblk_vec_a, 24u), 0);
  EXPECT_EQ(vblk_bytes_eq(vblk_vec_a, &vblk_vec_b[4u * 512u], 24u * 512u), 1);

  /* 4-page vectored write + blk_cache invalidation coherency on scratch LBA
   * (adjacent to blk_cache_test's BC_ABORT_SEC_B, restored after test). */
  if (virtio_blk_sectors() > 1004200ULL) {
    blk_cache_flush_all();
    uint64_t part_lba = 1004120ULL;
    uint64_t rel_sec = 8ULL;
    uint64_t abs_lba = part_lba + rel_sec;
    void *orig_bufs[4];
    void *rbufs[4];
    for (uint32_t i = 0; i < 4u; i++) {
      orig_bufs[i] = &vblk_vec_orig[i * 4096u];
      rbufs[i] = &vblk_vec_b[i * 4096u];
    }
    EXPECT_EQ(virtio_blk_rw_part_vec(part_lba, 64, rel_sec, orig_bufs, 4, 8, 0),
              0);
    /* Populate blk_cache with original bytes first. */
    EXPECT_EQ(virtio_blk_read_sector(abs_lba, vblk_vec_b, 32u), 0);
    for (uint32_t i = 0; i < 4u * 4096u; i++) {
      vblk_vec_a[i] = (uint8_t)((i * 37u + 0x5Au) & 0xFFu);
    }
    EXPECT_EQ(virtio_blk_rw_part_vec(part_lba, 64, rel_sec, bufs4, 4, 8, 1), 0);
    /* Cached read must observe the new bytes (write invalidated blk_cache). */
    EXPECT_EQ(virtio_blk_read_sector(abs_lba, vblk_vec_b, 32u), 0);
    EXPECT_EQ(vblk_bytes_eq(vblk_vec_a, vblk_vec_b, 4u * 4096u), 1);
    /* Vectored read must also observe the exact written bytes. */
    for (uint32_t i = 0; i < 4u * 4096u; i++) vblk_vec_b[i] = 0;
    EXPECT_EQ(virtio_blk_rw_part_vec(part_lba, 64, rel_sec, rbufs, 4, 8, 0), 0);
    EXPECT_EQ(vblk_bytes_eq(vblk_vec_a, vblk_vec_b, 4u * 4096u), 1);
    /* Restore original scratch contents. */
    EXPECT_EQ(virtio_blk_rw_part_vec(part_lba, 64, rel_sec, orig_bufs, 4, 8, 1),
              0);
    blk_cache_flush_all();
  }
}

void virtio_blk_test_suite(void) {
  uart_puts("virtio_blk_test_suite:\n");
  test_virtio_blk_read();
  test_virtio_blk_part_vec();
}

#endif // KERNEL_MODE_UNIT_TEST
