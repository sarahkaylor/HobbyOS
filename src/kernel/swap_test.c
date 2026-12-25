#ifdef KERNEL_MODE_UNIT_TEST

/*
 * swap_test.c - Fast kernel unit tests for the portable swap subsystem.
 *
 * Covers:
 *   1. Inactive behavior & boundary validation
 *   2. Mock swap_blk_ops backend: SWAPSPACE2 formatting & verification,
 *      1-based slot allocation/exhaustion/reuse, COW refcounting
 *      (swap_slot_dup / swap_free_slot / swap_free_slot_u64), 4 KiB
 *      write/read round-trip using physical frames, injected I/O errors,
 *      swap_off -EBUSY guard, and clean teardown with 0 leaked frames
 *   3. Real disk-backed swapfile on mounted ext2 root (swap_create_file ->
 *      swap_on -> raw disk write/read verify -> swap_off -> vfs_unlink)
 *   4. GPT + MBR Linux Swap partition recognition in part_probe()
 */

#include "unit_test.h"
#include "swap.h"
#include "frame.h"
#include "kmem.h"
#include "part.h"
#include "vfs.h"
#include "ext2_vfs.h"
#include "errno.h"

struct sw_mock_dev {
  uint8_t *mem;
  uint32_t num_pages;
  uint64_t base_lba;
  int fail_reads;
  int fail_writes;
  uint32_t read_ops;
  uint32_t write_ops;
};

static int sw_mock_read(void *ctx, uint64_t lba, void *page_buf) {
  struct sw_mock_dev *d = (struct sw_mock_dev *)ctx;
  d->read_ops++;
  if (d->fail_reads) return -1;
  if (lba < d->base_lba) return -1;
  uint64_t rel = lba - d->base_lba;
  if ((rel & 7u) != 0) return -1;
  uint64_t pg = rel >> 3;
  if (pg >= d->num_pages) return -1;
  const uint8_t *src = d->mem + pg * SWAP_PAGE_SIZE;
  uint8_t *dst = (uint8_t *)page_buf;
  for (uint32_t i = 0; i < SWAP_PAGE_SIZE; i++) dst[i] = src[i];
  return 0;
}

static int sw_mock_write(void *ctx, uint64_t lba, const void *page_buf) {
  struct sw_mock_dev *d = (struct sw_mock_dev *)ctx;
  d->write_ops++;
  if (d->fail_writes) return -1;
  if (lba < d->base_lba) return -1;
  uint64_t rel = lba - d->base_lba;
  if ((rel & 7u) != 0) return -1;
  uint64_t pg = rel >> 3;
  if (pg >= d->num_pages) return -1;
  uint8_t *dst = d->mem + pg * SWAP_PAGE_SIZE;
  const uint8_t *src = (const uint8_t *)page_buf;
  for (uint32_t i = 0; i < SWAP_PAGE_SIZE; i++) dst[i] = src[i];
  return 0;
}

static void sw_fill_pattern(uint64_t phys, uint32_t seed) {
  uint8_t *p = (uint8_t *)phys_to_virt(phys);
  for (uint32_t i = 0; i < SWAP_PAGE_SIZE; i++) {
    p[i] = (uint8_t)((seed * 37u + i * 13u + (i >> 8)) & 0xFFu);
  }
}

static int sw_check_pattern(uint64_t phys, uint32_t seed) {
  const uint8_t *p = (const uint8_t *)phys_to_virt(phys);
  for (uint32_t i = 0; i < SWAP_PAGE_SIZE; i++) {
    uint8_t want = (uint8_t)((seed * 37u + i * 13u + (i >> 8)) & 0xFFu);
    if (p[i] != want) return 0;
  }
  return 1;
}

static void test_swap_inactive_and_mock(void) {
  tests_run++;
  swap_init();

  /* Ensure clean starting state. */
  if (swap_is_active()) (void)swap_off();
  ASSERT(!swap_is_active());
  EXPECT_EQ((int)swap_total_slots(), 0);
  EXPECT_EQ((int)swap_free_slots(), 0);
  EXPECT_EQ((int)swap_alloc_slot(), 0);
  EXPECT_EQ(swap_off(), -EINVAL);

  /* Allocate 17 pages for mock backing store (1 header + 16 usable slots)
   * plus 2 test data frames. */
  const uint32_t mock_pages = 17u;
  uint64_t mock_pa = frame_alloc_contig((int)mock_pages);
  uint64_t fr_a = frame_alloc();
  uint64_t fr_b = frame_alloc();
  ASSERT(mock_pa != 0 && fr_a != 0 && fr_b != 0);

  uint8_t *mock_mem = (uint8_t *)phys_to_virt(mock_pa);
  for (uint32_t i = 0; i < mock_pages * SWAP_PAGE_SIZE; i++) mock_mem[i] = 0;

  struct sw_mock_dev dev;
  dev.mem = mock_mem;
  dev.num_pages = mock_pages;
  dev.base_lba = 2048u;
  dev.fail_reads = 0;
  dev.fail_writes = 0;
  dev.read_ops = 0;
  dev.write_ops = 0;

  struct swap_blk_ops ops;
  ops.ctx = &dev;
  ops.read_page = sw_mock_read;
  ops.write_page = sw_mock_write;

  /* Unformatted backing must be rejected without SWAP_ON_FORMAT. */
  EXPECT_EQ(swap_on_raw(SWAP_DEV_BOOT, dev.base_lba, mock_pages, 0, &ops), -EINVAL);
  ASSERT(!swap_is_active());

  /* Format and activate. */
  EXPECT_EQ(swap_on_raw(SWAP_DEV_BOOT, dev.base_lba, mock_pages, SWAP_ON_FORMAT, &ops), 0);
  ASSERT(swap_is_active());
  EXPECT_EQ((int)swap_total_slots(), 16);
  EXPECT_EQ((int)swap_free_slots(), 16);

  /* Second swap_on while active must return -EBUSY. */
  EXPECT_EQ(swap_on_raw(SWAP_DEV_BOOT, dev.base_lba, mock_pages, 0, &ops), -EBUSY);

  /* Re-activate without SWAP_ON_FORMAT to confirm persisted SWAPSPACE2 header. */
  EXPECT_EQ(swap_off(), 0);
  ASSERT(!swap_is_active());
  EXPECT_EQ(swap_on_raw(SWAP_DEV_BOOT, dev.base_lba, mock_pages, 0, &ops), 0);
  ASSERT(swap_is_active());
  EXPECT_EQ((int)swap_total_slots(), 16);

  /* Allocate all 16 slots, verify 1-based uniqueness & exhaustion. */
  uint32_t slots[16];
  uint32_t seen_mask = 0;
  for (uint32_t i = 0; i < 16u; i++) {
    slots[i] = swap_alloc_slot();
    ASSERT(slots[i] >= 1u && slots[i] <= 16u);
    ASSERT((seen_mask & (1u << slots[i])) == 0);
    seen_mask |= (1u << slots[i]);
    EXPECT_EQ((int)swap_slot_refcount(slots[i]), 1);
  }
  EXPECT_EQ((int)swap_free_slots(), 0);
  EXPECT_EQ((int)swap_alloc_slot(), 0); /* exhausted */

  /* Write/read round-trip on first and last slots. */
  sw_fill_pattern(fr_a, 0xA5u);
  EXPECT_EQ(swap_write_page(slots[0], fr_a), 0);
  sw_fill_pattern(fr_a, 0x5Au);
  EXPECT_EQ(swap_write_page(slots[15], fr_a), 0);

  sw_fill_pattern(fr_b, 0x00u);
  EXPECT_EQ(swap_read_page(slots[0], fr_b), 0);
  ASSERT(sw_check_pattern(fr_b, 0xA5u));
  EXPECT_EQ(swap_read_page(slots[15], fr_b), 0);
  ASSERT(sw_check_pattern(fr_b, 0x5Au));

  /* COW refcounting: dup -> refcnt=2, unref -> refcnt=1 (still live),
   * swap_free_slot_u64 -> refcnt=0 (freed & reusable). */
  uint32_t s0 = slots[0];
  EXPECT_EQ(swap_slot_dup(s0), 0);
  EXPECT_EQ((int)swap_slot_refcount(s0), 2);
  swap_free_slot(s0);
  EXPECT_EQ((int)swap_slot_refcount(s0), 1);
  EXPECT_EQ((int)swap_free_slots(), 0);

  /* swap_off must fail with -EBUSY while slots are allocated. */
  EXPECT_EQ(swap_off(), -EBUSY);

  /* Free s0 via swap_free_slot_u64 and verify it can be reallocated. */
  swap_free_slot_u64((uint64_t)s0);
  EXPECT_EQ((int)swap_slot_refcount(s0), 0);
  EXPECT_EQ((int)swap_free_slots(), 1);
  uint32_t reused = swap_alloc_slot();
  EXPECT_EQ((int)reused, (int)s0);

  /* Injected I/O error accounting. */
  dev.fail_writes = 1;
  EXPECT_EQ(swap_write_page(reused, fr_a), -EIO);
  dev.fail_writes = 0;
  dev.fail_reads = 1;
  EXPECT_EQ(swap_read_page(reused, fr_b), -EIO);
  dev.fail_reads = 0;

  /* Invalid arguments & OOB slot rejection. */
  EXPECT_EQ(swap_write_page(0, fr_a), -EINVAL);
  EXPECT_EQ(swap_write_page(17u, fr_a), -EINVAL);
  EXPECT_EQ(swap_write_page(reused, fr_a + 16u), -EINVAL); /* unaligned */
  EXPECT_EQ(swap_slot_dup(0), -EINVAL);
  EXPECT_EQ(swap_slot_dup(99u), -EINVAL);

  struct swap_stats st;
  swap_get_stats(&st);
  ASSERT(st.active == 1);
  EXPECT_EQ((int)st.total_slots, 16);
  EXPECT_EQ((int)st.used_slots, 16);
  ASSERT(st.pages_out >= 2u);
  ASSERT(st.pages_in >= 2u);
  ASSERT(st.io_errors >= 2u);
  ASSERT(st.alloc_fails >= 1u);

  /* Free all slots & deactivate cleanly. */
  for (uint32_t i = 0; i < 16u; i++) swap_free_slot(slots[i]);
  EXPECT_EQ((int)swap_free_slots(), 16);
  EXPECT_EQ(swap_off(), 0);
  ASSERT(!swap_is_active());

  frame_free(fr_b);
  frame_free(fr_a);
  for (uint32_t i = 0; i < mock_pages; i++)
    frame_free(mock_pa + (uint64_t)i * SWAP_PAGE_SIZE);
}

static void test_swap_disk_file_backing(void) {
  tests_run++;
  struct vfs_mount *rm = ext2v_root_mount();
  if (!rm || !rm->active || (rm->flags & VFS_MNT_RO)) {
    /* Root ext2 not mounted writable in this mode; skip gracefully. */
    return;
  }

  const char *path = "/.swap_utest";
  const uint64_t sz = 16u * SWAP_PAGE_SIZE; /* 64 KiB = 1 hdr + 15 slots */

  /* Create preallocated non-sparse swapfile on real ext2 root disk. */
  EXPECT_EQ(swap_create_file(path, sz), 0);

  /* Activate via real extent resolution + SWAPSPACE2 verification. */
  EXPECT_EQ(swap_on(path, 0), 0);
  ASSERT(swap_is_active());
  EXPECT_EQ((int)swap_total_slots(), 15);
  EXPECT_EQ((int)swap_free_slots(), 15);

  struct swap_stats st;
  swap_get_stats(&st);
  ASSERT(st.num_extents >= 1u);

  /* Round-trip real raw disk I/O (VirtIO MMIO on ARM64 / NVMe on x86_64)
   * across 4 slots with distinct byte patterns. */
  uint64_t wfr = frame_alloc();
  uint64_t rfr = frame_alloc();
  ASSERT(wfr != 0 && rfr != 0);

  uint32_t s[4];
  for (uint32_t i = 0; i < 4u; i++) {
    s[i] = swap_alloc_slot();
    ASSERT(s[i] >= 1u && s[i] <= 15u);
    sw_fill_pattern(wfr, 0x100u + i * 17u);
    EXPECT_EQ(swap_write_page(s[i], wfr), 0);
  }
  for (uint32_t i = 0; i < 4u; i++) {
    sw_fill_pattern(rfr, 0u);
    EXPECT_EQ(swap_read_page(s[i], rfr), 0);
    ASSERT(sw_check_pattern(rfr, 0x100u + i * 17u));
  }
  for (uint32_t i = 0; i < 4u; i++) swap_free_slot(s[i]);

  frame_free(rfr);
  frame_free(wfr);

  EXPECT_EQ(swap_off(), 0);
  ASSERT(!swap_is_active());
  (void)vfs_unlink(path);
}

static uint32_t sw_pt_crc32(const uint8_t *buf, uint32_t len) {
  uint32_t crc = 0xFFFFFFFFu;
  for (uint32_t i = 0; i < len; i++) {
    crc ^= (uint32_t)buf[i];
    for (int b = 0; b < 8; b++) {
      uint32_t mask = -(crc & 1u);
      crc = (crc >> 1) ^ (0xEDB88320u & mask);
    }
  }
  return ~crc;
}

static void sw_wr32_le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void sw_wr64_le(uint8_t *p, uint64_t v) {
  sw_wr32_le(p, (uint32_t)v);
  sw_wr32_le(p + 4, (uint32_t)(v >> 32));
}

struct sw_part_disk {
  uint8_t *buf;
  uint32_t nsecs;
};

static int sw_part_read(void *ctx, uint64_t sec, void *out, uint32_t cnt) {
  struct sw_part_disk *d = (struct sw_part_disk *)ctx;
  if (sec >= d->nsecs || cnt > d->nsecs - sec) return -1;
  uint8_t *dst = (uint8_t *)out;
  const uint8_t *src = d->buf + sec * 512u;
  for (uint32_t i = 0; i < cnt * 512u; i++) dst[i] = src[i];
  return 0;
}

static void test_swap_partition_probe(void) {
  tests_run++;
  uint64_t pa = frame_alloc_contig(16); /* 64 KiB = 128 sectors */
  ASSERT(pa != 0);
  uint8_t *img = (uint8_t *)phys_to_virt(pa);
  for (uint32_t i = 0; i < 16u * SWAP_PAGE_SIZE; i++) img[i] = 0;

  struct sw_part_disk d;
  d.buf = img;
  d.nsecs = 128u;

  /* 1. MBR with type 0x82 Linux Swap partition at LBA 64..127. */
  img[446 + 4] = PART_MBR_LINUX_SWAP;
  sw_wr32_le(img + 446 + 8, 64u);
  sw_wr32_le(img + 446 + 12, 64u);
  img[510] = 0x55;
  img[511] = 0xAA;

  struct part_table pt;
  EXPECT_EQ(part_probe(sw_part_read, &d, 128u, &pt), 0);
  EXPECT_EQ(pt.scheme, PART_SCHEME_MBR);
  EXPECT_EQ(pt.swap_idx, 0);
  EXPECT_EQ(pt.entries[0].kind, PART_KIND_SWAP);
  EXPECT_EQ((int)pt.entries[0].lba_start, 64);

  /* 2. GPT with Linux Swap GUID (0657FD6D-A4AB-43C4-84E5-0933C84B4F4F). */
  for (uint32_t i = 0; i < 16u * SWAP_PAGE_SIZE; i++) img[i] = 0;
  /* Protective MBR */
  img[446 + 4] = PART_MBR_GPT_PMBR;
  sw_wr32_le(img + 446 + 8, 1u);
  sw_wr32_le(img + 446 + 12, 127u);
  img[510] = 0x55;
  img[511] = 0xAA;

  /* GPT entry 0 at LBA 2 */
  static const uint8_t guid_swap[16] = {
    0x6D, 0xFD, 0x57, 0x06, 0xAB, 0xA4, 0xC4, 0x43,
    0x84, 0xE5, 0x09, 0x33, 0xC8, 0x4B, 0x4F, 0x4F
  };
  uint8_t *e0 = img + 2u * 512u;
  for (int i = 0; i < 16; i++) e0[i] = guid_swap[i];
  e0[16] = 1; /* non-zero unique GUID */
  sw_wr64_le(e0 + 32, 40u);
  sw_wr64_le(e0 + 40, 87u);
  uint32_t arr_crc = sw_pt_crc32(img + 2u * 512u, 4u * 128u);

  /* GPT header at LBA 1 */
  uint8_t *hdr = img + 512u;
  static const char sig[8] = {'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'};
  for (int i = 0; i < 8; i++) hdr[i] = (uint8_t)sig[i];
  sw_wr32_le(hdr + 8, 0x00010000u);
  sw_wr32_le(hdr + 12, 92u);
  sw_wr64_le(hdr + 24, 1u);
  sw_wr64_le(hdr + 32, 127u);
  sw_wr64_le(hdr + 40, 34u);
  sw_wr64_le(hdr + 48, 120u);
  sw_wr64_le(hdr + 72, 2u);
  sw_wr32_le(hdr + 80, 4u);
  sw_wr32_le(hdr + 84, 128u);
  sw_wr32_le(hdr + 88, arr_crc);
  uint32_t hdr_crc = sw_pt_crc32(hdr, 92u);
  sw_wr32_le(hdr + 16, hdr_crc);

  EXPECT_EQ(part_probe(sw_part_read, &d, 128u, &pt), 0);
  EXPECT_EQ(pt.scheme, PART_SCHEME_GPT);
  EXPECT_EQ(pt.swap_idx, 0);
  EXPECT_EQ(pt.entries[0].kind, PART_KIND_SWAP);
  EXPECT_EQ((int)pt.entries[0].lba_start, 40);
  EXPECT_EQ((int)pt.entries[0].lba_count, 48);

  for (uint32_t i = 0; i < 16u; i++)
    frame_free(pa + (uint64_t)i * SWAP_PAGE_SIZE);
}

struct sw_big_dev {
  uint64_t base_lba;
  uint64_t data_lba;
  uint8_t *hdr;
  uint8_t *page;
};

static int sw_big_read(void *ctx, uint64_t lba, void *buf) {
  struct sw_big_dev *d = (struct sw_big_dev *)ctx;
  uint8_t *dst = (uint8_t *)buf;
  const uint8_t *src = 0;
  if (lba == d->base_lba) src = d->hdr;
  else if (lba == d->data_lba) src = d->page;
  if (!src) {
    for (uint32_t i = 0; i < SWAP_PAGE_SIZE; i++) dst[i] = 0;
    return 0;
  }
  for (uint32_t i = 0; i < SWAP_PAGE_SIZE; i++) dst[i] = src[i];
  return 0;
}

static int sw_big_write(void *ctx, uint64_t lba, const void *buf) {
  struct sw_big_dev *d = (struct sw_big_dev *)ctx;
  uint8_t *dst = 0;
  const uint8_t *src = (const uint8_t *)buf;
  if (lba == d->base_lba) dst = d->hdr;
  else if (lba == d->data_lba) dst = d->page;
  if (!dst) return 0;
  for (uint32_t i = 0; i < SWAP_PAGE_SIZE; i++) dst[i] = src[i];
  return 0;
}

/* Activate the full 32 GiB slot range (8,388,608 slots) against a sparse
 * mock device: proves the paged metadata allocation/free at max size works
 * on the kernel frame pool and leaves no frames behind. */
static void test_swap_max_area_sparse(void) {
  tests_run++;
  if (swap_is_active()) (void)swap_off();
  uint64_t hdr_fr = frame_alloc();
  uint64_t data_fr = frame_alloc();
  uint64_t store_fr = frame_alloc();
  ASSERT(hdr_fr != 0 && data_fr != 0 && store_fr != 0);
  uint8_t *hdr = (uint8_t *)phys_to_virt(hdr_fr);
  uint8_t *store = (uint8_t *)phys_to_virt(store_fr);
  uint8_t *data = (uint8_t *)phys_to_virt(data_fr);
  for (uint32_t i = 0; i < SWAP_PAGE_SIZE; i++) {
    hdr[i] = 0;
    store[i] = 0;
    data[i] = 0;
  }
  struct sw_big_dev dev = {2048u, 0u, hdr, store};
  struct swap_blk_ops ops = {&dev, sw_big_read, sw_big_write};
  int free0 = frame_free_count();

  EXPECT_EQ(swap_on_raw(SWAP_DEV_BOOT, dev.base_lba, SWAP_MAX_SLOTS + 1u,
                        SWAP_ON_FORMAT, &ops), 0);
  ASSERT(swap_is_active());
  EXPECT_EQ((int)swap_total_slots(), (int)SWAP_MAX_SLOTS);
  EXPECT_EQ((int)swap_free_slots(), (int)SWAP_MAX_SLOTS);

  uint32_t s = swap_alloc_slot();
  EXPECT_EQ((int)s, 1);
  dev.data_lba = dev.base_lba + (uint64_t)s * SWAP_SECTORS_PER_PAGE;
  for (uint32_t i = 0; i < SWAP_PAGE_SIZE; i++)
    data[i] = (uint8_t)((i * 13u + 0x5Au) & 0xFFu);
  EXPECT_EQ(swap_write_page(s, data_fr), 0);
  {
    int ok = 1;
    for (uint32_t i = 0; i < SWAP_PAGE_SIZE; i++)
      if (store[i] != (uint8_t)((i * 13u + 0x5Au) & 0xFFu)) ok = 0;
    EXPECT_EQ(ok, 1);
  }
  for (uint32_t i = 0; i < SWAP_PAGE_SIZE; i++) data[i] = 0;
  EXPECT_EQ(swap_read_page(s, data_fr), 0);
  {
    int ok = 1;
    for (uint32_t i = 0; i < SWAP_PAGE_SIZE; i++)
      if (data[i] != (uint8_t)((i * 13u + 0x5Au) & 0xFFu)) ok = 0;
    EXPECT_EQ(ok, 1);
  }
  swap_free_slot(s);
  EXPECT_EQ(swap_off(), 0);
  EXPECT_EQ(frame_free_count(), free0);
  frame_free(store_fr);
  frame_free(hdr_fr);
  frame_free(data_fr);
}

void swap_test_suite(void) {
  uart_puts("\n--- Running Swap Subsystem Tests ---\n");
  test_swap_inactive_and_mock();
  test_swap_disk_file_backing();
  test_swap_partition_probe();
  test_swap_max_area_sparse();
}

#else
void swap_test_suite(void) {}
#endif /* KERNEL_MODE_UNIT_TEST */
