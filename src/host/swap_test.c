/*
 * src/host/swap_test.c - Standalone host golden test for swap.c + part.c.
 *
 * Build & run on macOS/Linux:
 *   cc -DHOST_TEST -Isrc/include -Wall -Wextra -O2 -pthread \
 *      src/kernel/swap.c src/kernel/part.c src/host/swap_test.c -o swap_host_test
 */

#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "swap.h"
#include "part.h"
#include "errno.h"

struct ram_blk {
  uint8_t *mem;
  uint32_t pages;
  uint64_t base_lba;
  int fail_r;
  int fail_w;
};

static int ram_read(void *ctx, uint64_t lba, void *buf) {
  struct ram_blk *r = (struct ram_blk *)ctx;
  if (r->fail_r || lba < r->base_lba) return -1;
  uint64_t rel = lba - r->base_lba;
  if ((rel & 7u) != 0) return -1;
  uint64_t pg = rel >> 3;
  if (pg >= r->pages) return -1;
  memcpy(buf, r->mem + pg * SWAP_PAGE_SIZE, SWAP_PAGE_SIZE);
  return 0;
}

static int ram_write(void *ctx, uint64_t lba, const void *buf) {
  struct ram_blk *r = (struct ram_blk *)ctx;
  if (r->fail_w || lba < r->base_lba) return -1;
  uint64_t rel = lba - r->base_lba;
  if ((rel & 7u) != 0) return -1;
  uint64_t pg = rel >> 3;
  if (pg >= r->pages) return -1;
  memcpy(r->mem + pg * SWAP_PAGE_SIZE, buf, SWAP_PAGE_SIZE);
  return 0;
}

static void *alloc_page(void) {
  void *p = NULL;
  assert(posix_memalign(&p, SWAP_PAGE_SIZE, SWAP_PAGE_SIZE) == 0);
  memset(p, 0, SWAP_PAGE_SIZE);
  return p;
}

struct mt_arg {
  int tid;
  int iters;
};

static void *mt_worker(void *arg) {
  struct mt_arg *a = (struct mt_arg *)arg;
  uint8_t *wbuf = (uint8_t *)alloc_page();
  uint8_t *rbuf = (uint8_t *)alloc_page();

  for (int i = 0; i < a->iters; i++) {
    uint32_t s = swap_alloc_slot();
    if (s == SWAP_SLOT_INVALID) continue;
    assert(swap_slot_dup(s) == 0);
    assert(swap_slot_refcount(s) == 2);

    uint8_t pat = (uint8_t)((a->tid * 31 + i) & 0xFF);
    memset(wbuf, pat, SWAP_PAGE_SIZE);
    assert(swap_write_page(s, (uint64_t)(uintptr_t)wbuf) == 0);
    memset(rbuf, (uint8_t)(pat ^ 0xFF), SWAP_PAGE_SIZE);
    assert(swap_read_page(s, (uint64_t)(uintptr_t)rbuf) == 0);
    assert(memcmp(wbuf, rbuf, SWAP_PAGE_SIZE) == 0);

    swap_free_slot(s);
    assert(swap_slot_refcount(s) == 1);
    swap_free_slot_u64((uint64_t)s);
  }
  free(rbuf);
  free(wbuf);
  return NULL;
}

static void test_basic_and_multithreaded(void) {
  swap_init();
  assert(!swap_is_active());
  assert(swap_alloc_slot() == SWAP_SLOT_INVALID);

  const uint32_t npages = 257; /* 1 header + 256 usable slots */
  struct ram_blk blk;
  blk.mem = (uint8_t *)calloc(npages, SWAP_PAGE_SIZE);
  assert(blk.mem != NULL);
  blk.pages = npages;
  blk.base_lba = 8000;
  blk.fail_r = 0;
  blk.fail_w = 0;

  struct swap_blk_ops ops = { &blk, ram_read, ram_write };

  /* Reject unformatted */
  assert(swap_on_raw(SWAP_DEV_BOOT, blk.base_lba, npages, 0, &ops) == -EINVAL);
  /* Format + activate */
  assert(swap_on_raw(SWAP_DEV_BOOT, blk.base_lba, npages, SWAP_ON_FORMAT, &ops) == 0);
  assert(swap_is_active());
  assert(swap_total_slots() == 256);
  assert(swap_free_slots() == 256);

  /* Corrupt header detection */
  assert(swap_off() == 0);
  blk.mem[4090] ^= 0xFF;
  assert(swap_on_raw(SWAP_DEV_BOOT, blk.base_lba, npages, 0, &ops) == -EINVAL);
  blk.mem[4090] ^= 0xFF;
  assert(swap_on_raw(SWAP_DEV_BOOT, blk.base_lba, npages, 0, &ops) == 0);

  /* Multi-threaded SMP stress across 8 threads */
  pthread_t th[8];
  struct mt_arg args[8];
  for (int i = 0; i < 8; i++) {
    args[i].tid = i;
    args[i].iters = 400;
    assert(pthread_create(&th[i], NULL, mt_worker, &args[i]) == 0);
  }
  for (int i = 0; i < 8; i++)
    assert(pthread_join(th[i], NULL) == 0);

  struct swap_stats st;
  swap_get_stats(&st);
  assert(st.active == 1);
  assert(st.used_slots == 0);
  assert(st.free_slots == 256);
  assert(st.pages_out == 8u * 400u);
  assert(st.pages_in == 8u * 400u);
  assert(st.io_errors == 0);

  /* Test refcount overflow guard */
  uint32_t s = swap_alloc_slot();
  assert(s != SWAP_SLOT_INVALID);
  for (int i = 1; i < 65535; i++) assert(swap_slot_dup(s) == 0);
  assert(swap_slot_dup(s) == -ERANGE);
  assert(swap_off() == -EBUSY);
  for (int i = 0; i < 65535; i++) swap_free_slot(s);
  assert(swap_slot_refcount(s) == 0);
  assert(swap_free_slots() == 256);

  assert(swap_off() == 0);
  assert(!swap_is_active());
  free(blk.mem);
}

extern int swap_host_on_pages(const uint64_t *page_lbas, uint32_t num_pages,
                              uint32_t flags, const struct swap_blk_ops *ops);

static void test_fragmented_extents(void) {
  /* Backing store of 512 pages; map 129 non-contiguous pages (header + 128
   * slots across ~32 coalesced extents of varying sizes). */
  struct ram_blk blk;
  blk.pages = 512;
  blk.mem = (uint8_t *)calloc(blk.pages, SWAP_PAGE_SIZE);
  assert(blk.mem != NULL);
  blk.base_lba = 1000;
  blk.fail_r = 0;
  blk.fail_w = 0;
  struct swap_blk_ops ops = { &blk, ram_read, ram_write };

  uint64_t lbas[129];
  lbas[0] = blk.base_lba + 500u * 8u; /* header at page 500 */
  for (uint32_t i = 0; i < 128u; i++) {
    /* Groups of 4 contiguous pages separated by gaps of 2 pages -> 32 extents */
    uint32_t grp = i / 4u;
    uint32_t off = i % 4u;
    uint32_t disk_pg = grp * 6u + off;
    lbas[i + 1u] = blk.base_lba + (uint64_t)disk_pg * 8u;
  }

  assert(swap_host_on_pages(lbas, 129u, SWAP_ON_FORMAT, &ops) == 0);
  struct swap_stats st;
  swap_get_stats(&st);
  assert(st.active == 1);
  assert(st.total_slots == 128);
  assert(st.num_extents == 32);

  uint8_t *wbuf = (uint8_t *)alloc_page();
  uint8_t *rbuf = (uint8_t *)alloc_page();
  uint32_t slots[128];
  for (uint32_t i = 0; i < 128u; i++) {
    slots[i] = swap_alloc_slot();
    assert(slots[i] >= 1u && slots[i] <= 128u);
    for (uint32_t k = 0; k < SWAP_PAGE_SIZE; k++)
      wbuf[k] = (uint8_t)((slots[i] * 73u + k * 7u) & 0xFFu);
    assert(swap_write_page(slots[i], (uint64_t)(uintptr_t)wbuf) == 0);
  }
  /* Read back in reverse order to exercise binary search across all 32 extents */
  for (int i = 127; i >= 0; i--) {
    memset(rbuf, 0, SWAP_PAGE_SIZE);
    assert(swap_read_page(slots[i], (uint64_t)(uintptr_t)rbuf) == 0);
    for (uint32_t k = 0; k < SWAP_PAGE_SIZE; k++) {
      uint8_t want = (uint8_t)((slots[i] * 73u + k * 7u) & 0xFFu);
      assert(rbuf[k] == want);
    }
    swap_free_slot(slots[i]);
  }
  assert(swap_off() == 0);
  free(rbuf);
  free(wbuf);
  free(blk.mem);
}

/* 32 GiB swap area: SWAP_MAX_SLOTS usable slots (8,388,608) with a sparse
 * backing device (only the header page and the chosen data page are stored).
 * Exercises the 32-bit slot ID at the top of the range, its 64-bit LBA
 * arithmetic, and the paged metadata allocation/free at max size. */
struct big_blk {
  uint64_t base_lba;
  uint64_t data_lba;
  uint8_t hdr[SWAP_PAGE_SIZE];
  uint8_t page[SWAP_PAGE_SIZE];
};

static int big_read(void *ctx, uint64_t lba, void *buf) {
  struct big_blk *b = (struct big_blk *)ctx;
  if (lba == b->base_lba) {
    memcpy(buf, b->hdr, SWAP_PAGE_SIZE);
    return 0;
  }
  if (lba == b->data_lba) {
    memcpy(buf, b->page, SWAP_PAGE_SIZE);
    return 0;
  }
  memset(buf, 0, SWAP_PAGE_SIZE);
  return 0;
}

static int big_write(void *ctx, uint64_t lba, const void *buf) {
  struct big_blk *b = (struct big_blk *)ctx;
  if (lba == b->base_lba) {
    memcpy(b->hdr, buf, SWAP_PAGE_SIZE);
    return 0;
  }
  if (lba == b->data_lba) {
    memcpy(b->page, buf, SWAP_PAGE_SIZE);
    return 0;
  }
  return 0;
}

static void test_max_32gib_area(void) {
  swap_init();
  if (swap_is_active()) assert(swap_off() == 0);
  struct big_blk blk;
  memset(&blk, 0, sizeof(blk));
  blk.base_lba = 1000;
  struct swap_blk_ops ops = {&blk, big_read, big_write};

  uint32_t pages = SWAP_MAX_SLOTS + 1u; /* header + 8,388,608 slots */
  assert(swap_on_raw(SWAP_DEV_BOOT, blk.base_lba, pages, SWAP_ON_FORMAT,
                     &ops) == 0);
  assert(swap_is_active());
  assert(swap_total_slots() == SWAP_MAX_SLOTS);
  assert(swap_free_slots() == SWAP_MAX_SLOTS);

  uint32_t last = 0;
  for (uint32_t i = 0; i < SWAP_MAX_SLOTS; i++) {
    uint32_t s = swap_alloc_slot();
    assert(s == i + 1u);
    last = s;
  }
  assert(last == SWAP_MAX_SLOTS);
  assert(swap_free_slots() == 0);
  assert(swap_alloc_slot() == SWAP_SLOT_INVALID);

  /* Slot N's page lives at base + N*8 LBAs (slot 1 is page 1). */
  blk.data_lba = blk.base_lba + (uint64_t)last * SWAP_SECTORS_PER_PAGE;
  uint8_t *wbuf = (uint8_t *)alloc_page();
  uint8_t *rbuf = (uint8_t *)alloc_page();
  for (uint32_t k = 0; k < SWAP_PAGE_SIZE; k++)
    wbuf[k] = (uint8_t)((k * 13u + 0xA7u) & 0xFFu);
  assert(swap_write_page(last, (uint64_t)(uintptr_t)wbuf) == 0);
  memset(rbuf, 0, SWAP_PAGE_SIZE);
  assert(swap_read_page(last, (uint64_t)(uintptr_t)rbuf) == 0);
  assert(memcmp(wbuf, rbuf, SWAP_PAGE_SIZE) == 0);

  for (uint32_t s = 1u; s <= SWAP_MAX_SLOTS; s++) swap_free_slot(s);
  assert(swap_free_slots() == SWAP_MAX_SLOTS);
  assert(swap_off() == 0);
  assert(!swap_is_active());
  free(rbuf);
  free(wbuf);
}

int main(void) {
  test_basic_and_multithreaded();
  test_fragmented_extents();
  test_max_32gib_area();
  printf("swap_host_test: ALL PASSED\n");
  return 0;
}
