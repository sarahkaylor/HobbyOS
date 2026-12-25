/*
 * swap.c - Portable extent-mapped page-file / swap backing subsystem.
 *
 * Contract: src/include/swap.h.
 * Freestanding, strictly byte-wise header parsing, zero FP/SIMD, tiny .bss
 * (page-pointer tables only; the slot/extent metadata pages themselves are
 * allocated from the frame pool at swap_on and freed at swap_off).
 * Compiles identically for ARM64, x86_64, and HOST_TEST.
 */

#include "swap.h"
#include "errno.h"

#ifdef HOST_TEST
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

typedef pthread_mutex_t swap_spin_t;
typedef pthread_mutex_t swap_ctl_t;

static void sw_spin_init(swap_spin_t *l) { pthread_mutex_init(l, NULL); }
static uint64_t sw_spin_lock(swap_spin_t *l) { pthread_mutex_lock(l); return 0; }
static void sw_spin_unlock(swap_spin_t *l, uint64_t f) { (void)f; pthread_mutex_unlock(l); }
static void sw_ctl_init(swap_ctl_t *l) { pthread_mutex_init(l, NULL); }
static void sw_ctl_lock(swap_ctl_t *l) { pthread_mutex_lock(l); }
static void sw_ctl_unlock(swap_ctl_t *l) { pthread_mutex_unlock(l); }

static uint64_t sw_alloc_pages(int n) {
  void *p = NULL;
  if (n <= 0) return 0;
  if (posix_memalign(&p, SWAP_PAGE_SIZE, (size_t)n * SWAP_PAGE_SIZE) != 0)
    return 0;
  memset(p, 0, (size_t)n * SWAP_PAGE_SIZE);
  return (uint64_t)(uintptr_t)p;
}
static void sw_free_pages(uint64_t pa, int n) {
  (void)n;
  free((void *)(uintptr_t)pa);
}
static void *sw_phys_to_virt(uint64_t pa) { return (void *)(uintptr_t)pa; }
static void sw_log_line(const char *msg, uint32_t a, uint32_t b) {
  (void)msg; (void)a; (void)b;
}

#else /* Kernel build (ARM64 + x86_64) */

#include "lock.h"
#include "frame.h"
#include "kmem.h"
#include "virtio_blk.h"
#include "blk_cache.h"
#include "part.h"
#include "vfs.h"
#include "fs.h"
#include "ext2_vfs.h"
#include "fat16.h"
#include "kline.h"

typedef spinlock_t swap_spin_t;
typedef ylock_t    swap_ctl_t;

static void sw_spin_init(swap_spin_t *l) { spinlock_init(l); }
static uint64_t sw_spin_lock(swap_spin_t *l) { return spinlock_acquire_irqsave(l); }
static void sw_spin_unlock(swap_spin_t *l, uint64_t f) { spinlock_release_irqrestore(l, f); }

static void sw_ctl_init(swap_ctl_t *l) {
  ylock_init(l);
  /* Rank 19: coarser than fs_lock (20) / ext2_lock (50) / fat_lock (50),
   * never acquired under proc_lock or vm_lock. */
  lock_register(l, "swap_ctl_lock", 19, LOCK_CLASS_PROCESS);
}
static void sw_ctl_lock(swap_ctl_t *l) { ylock_acquire(l); }
static void sw_ctl_unlock(swap_ctl_t *l) { ylock_release(l); }

static uint64_t sw_alloc_pages(int n) {
  if (n <= 0) return 0;
  uint64_t pa = (n == 1) ? frame_alloc() : frame_alloc_contig(n);
  if (!pa) return 0;
  volatile uint8_t *p = (volatile uint8_t *)phys_to_virt(pa);
  uint64_t bytes = (uint64_t)n * SWAP_PAGE_SIZE;
  for (uint64_t i = 0; i < bytes; i++) p[i] = 0;
  return pa;
}

static void sw_free_pages(uint64_t pa, int n) {
  if (!pa || n <= 0) return;
  for (int i = 0; i < n; i++)
    frame_free(pa + (uint64_t)i * SWAP_PAGE_SIZE);
}

static void *sw_phys_to_virt(uint64_t pa) { return phys_to_virt(pa); }

static void sw_log_line(const char *tag, uint32_t slots, uint32_t extents) {
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[SWAP] ");
  kl_s(&kl, tag);
  kl_s(&kl, " slots=");
  kl_i(&kl, (long)slots);
  kl_s(&kl, " (");
  kl_i(&kl, (long)((slots * 4u) / 1024u));
  kl_s(&kl, " MiB) extents=");
  kl_i(&kl, (long)extents);
  kl_c(&kl, '\n');
  kl_emit(&kl);
}

#endif /* HOST_TEST */

/* -------------------------------------------------------------------------
 * Linux v1 swap header layout (page 0, 4096 bytes)
 * ------------------------------------------------------------------------- */
#define SWAP_HDR_VERSION_OFF   1024u
#define SWAP_HDR_LASTPAGE_OFF  1028u
#define SWAP_HDR_NRBAD_OFF     1032u
#define SWAP_HDR_MAGIC_OFF     4086u
#define SWAP_HDR_MAGIC_LEN     10u
#define SWAP_HDR_VERSION       1u

/* Maximum coalesced disk extents per active swap area (4096 * 16B = 64 KiB). */
#define SWAP_MAX_EXTENTS       4096u
#define SWAP_EXTENT_PAGES      ((SWAP_MAX_EXTENTS * 16u + SWAP_PAGE_SIZE - 1u) / SWAP_PAGE_SIZE)

/* Metadata is paged (one 4 KiB frame per page, never a large contiguous
 * allocation) so a 32 GiB swap area's ~17 MiB of bitmap + 16-bit refcounts
 * still activates on a fragmented pool.  The page-pointer tables live in .bss
 * (~34 KiB at SWAP_MAX_SLOTS). */
#define SW_REF_SLOTS_PER_PAGE  (SWAP_PAGE_SIZE / 2u)
#define SW_BMP_WORDS_PER_PAGE  (SWAP_PAGE_SIZE / 8u)
#define SW_REF_MAX_PAGES \
  ((SWAP_MAX_SLOTS + 1u + SW_REF_SLOTS_PER_PAGE - 1u) / SW_REF_SLOTS_PER_PAGE)
#define SW_BMP_MAX_WORDS   (((SWAP_MAX_SLOTS + 1u) + 63u) / 64u)
#define SW_BMP_MAX_PAGES \
  ((SW_BMP_MAX_WORDS + SW_BMP_WORDS_PER_PAGE - 1u) / SW_BMP_WORDS_PER_PAGE)
static uint64_t sw_ref_page_pa[SW_REF_MAX_PAGES];
static uint64_t sw_bmp_page_pa[SW_BMP_MAX_PAGES];

struct swap_extent {
  uint32_t first_slot; /* 1-based first slot covered by this extent */
  uint32_t num_slots;  /* number of contiguous 4 KiB pages in this extent */
  uint64_t start_lba;  /* 512-byte disk LBA of first_slot */
};

_Static_assert(sizeof(struct swap_extent) == 16, "swap_extent must be 16 bytes");

/* Global swap state — tiny .bss footprint (< 256 bytes). */
static struct {
  int inited;
  swap_spin_t meta_lock; /* leaf irqsave spinlock: bitmap, refcnt, stats */
  swap_ctl_t  ctl_lock;  /* sleeping lock: swap_on / swap_off / create */

  int active;
  int draining;
  int dev_id;
  struct swap_blk_ops ops;
  int has_custom_ops;

  uint32_t total_slots;
  uint32_t used_slots;
  uint32_t num_extents;
  uint32_t bitmap_words;
  uint32_t alloc_cursor;
  uint32_t io_inflight;

  uint64_t hdr_lba;

  /* Frame-pool allocations owned while active (freed on swap_off). */
  uint64_t extents_pa;
  int      extents_pages;
  struct swap_extent *extents;

  uint32_t ref_pages_n;
  uint32_t bmp_pages_n;

#ifndef HOST_TEST
  struct vfs_mount *pinned_mnt;
  uint32_t          pinned_ino;
#endif

  /* Counters (protected by meta_lock). */
  uint64_t pages_out;
  uint64_t pages_in;
  uint64_t io_errors;
  uint64_t alloc_fails;
} g_swap;

/* -------------------------------------------------------------------------
 * Byte-wise little-endian helpers (ARM64 strict alignment safe)
 * ------------------------------------------------------------------------- */
static uint32_t sw_rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void sw_wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void sw_zero(void *dst, size_t n) {
  volatile uint8_t *p = (volatile uint8_t *)dst;
  for (size_t i = 0; i < n; i++) p[i] = 0;
}

/* Paged metadata accessors (callers hold meta_lock or the ctl_lock during
 * activation).  Bitmap words are stored 512 per 4 KiB page; refcounts 2048
 * uint16_t per page. */
static inline uint64_t *sw_bmp_word_ptr(uint32_t wi) {
  uint64_t *base = (uint64_t *)sw_phys_to_virt(
      sw_bmp_page_pa[wi / SW_BMP_WORDS_PER_PAGE]);
  return &base[wi % SW_BMP_WORDS_PER_PAGE];
}
static inline uint16_t *sw_ref_slot_ptr(uint32_t slot) {
  uint16_t *base = (uint16_t *)sw_phys_to_virt(
      sw_ref_page_pa[slot / SW_REF_SLOTS_PER_PAGE]);
  return &base[slot % SW_REF_SLOTS_PER_PAGE];
}

static void swap_meta_free_pages(uint32_t ref_pages, uint32_t bmp_pages) {
  for (uint32_t i = 0; i < ref_pages; i++) {
    if (sw_ref_page_pa[i]) sw_free_pages(sw_ref_page_pa[i], 1);
    sw_ref_page_pa[i] = 0;
  }
  for (uint32_t i = 0; i < bmp_pages; i++) {
    if (sw_bmp_page_pa[i]) sw_free_pages(sw_bmp_page_pa[i], 1);
    sw_bmp_page_pa[i] = 0;
  }
}

static int swap_meta_alloc_pages(uint32_t total_slots, uint32_t bitmap_words,
                                 uint32_t *ref_pages_out,
                                 uint32_t *bmp_pages_out) {
  uint32_t ref_pages =
      (total_slots + 1u + SW_REF_SLOTS_PER_PAGE - 1u) / SW_REF_SLOTS_PER_PAGE;
  uint32_t bmp_pages =
      (bitmap_words + SW_BMP_WORDS_PER_PAGE - 1u) / SW_BMP_WORDS_PER_PAGE;
  if (ref_pages > SW_REF_MAX_PAGES || bmp_pages > SW_BMP_MAX_PAGES)
    return -EFBIG;
  for (uint32_t i = 0; i < ref_pages; i++) {
    uint64_t pa = sw_alloc_pages(1);
    if (!pa) {
      swap_meta_free_pages(i, 0);
      return -ENOMEM;
    }
    sw_ref_page_pa[i] = pa;
  }
  for (uint32_t i = 0; i < bmp_pages; i++) {
    uint64_t pa = sw_alloc_pages(1);
    if (!pa) {
      swap_meta_free_pages(ref_pages, i);
      return -ENOMEM;
    }
    sw_bmp_page_pa[i] = pa;
  }
  *ref_pages_out = ref_pages;
  *bmp_pages_out = bmp_pages;
  return 0;
}

static void swap_format_header_page(uint8_t *page, uint32_t total_slots) {
  static const char magic[SWAP_HDR_MAGIC_LEN] = {
    'S', 'W', 'A', 'P', 'S', 'P', 'A', 'C', 'E', '2'
  };
  sw_zero(page, SWAP_PAGE_SIZE);
  sw_wr32(page + SWAP_HDR_VERSION_OFF, SWAP_HDR_VERSION);
  sw_wr32(page + SWAP_HDR_LASTPAGE_OFF, total_slots);
  sw_wr32(page + SWAP_HDR_NRBAD_OFF, 0u);
  for (uint32_t i = 0; i < SWAP_HDR_MAGIC_LEN; i++)
    page[SWAP_HDR_MAGIC_OFF + i] = (uint8_t)magic[i];
}

static int swap_validate_header_page(const uint8_t *page,
                                     uint32_t *last_page_out) {
  static const char magic[SWAP_HDR_MAGIC_LEN] = {
    'S', 'W', 'A', 'P', 'S', 'P', 'A', 'C', 'E', '2'
  };
  for (uint32_t i = 0; i < SWAP_HDR_MAGIC_LEN; i++) {
    if (page[SWAP_HDR_MAGIC_OFF + i] != (uint8_t)magic[i])
      return -EINVAL;
  }
  uint32_t ver = sw_rd32(page + SWAP_HDR_VERSION_OFF);
  uint32_t last_page = sw_rd32(page + SWAP_HDR_LASTPAGE_OFF);
  uint32_t nr_bad = sw_rd32(page + SWAP_HDR_NRBAD_OFF);
  if (ver != SWAP_HDR_VERSION || last_page == 0 || nr_bad != 0)
    return -EINVAL;
  if (last_page_out) *last_page_out = last_page;
  return 0;
}

/* -------------------------------------------------------------------------
 * Raw 4 KiB page I/O dispatch (ZERO locks held, ZERO frame allocations)
 * ------------------------------------------------------------------------- */
static int sw_raw_io(int dev_id, int has_custom, const struct swap_blk_ops *ops,
                     uint64_t lba, void *page_buf, int is_write) {
  if (has_custom) {
    if (is_write)
      return (ops && ops->write_page) ? ops->write_page(ops->ctx, lba, page_buf) : -EIO;
    return (ops && ops->read_page) ? ops->read_page(ops->ctx, lba, page_buf) : -EIO;
  }
#ifdef HOST_TEST
  (void)dev_id; (void)lba; (void)page_buf; (void)is_write;
  return -ENODEV;
#else
  if (lba == 0) return -EINVAL; /* never touch boot sector LBA 0 */
  if (dev_id == SWAP_DEV_DATA) {
    if (!blk_data_present()) return -ENODEV;
    return is_write
        ? blk_data_write(lba, page_buf, SWAP_SECTORS_PER_PAGE)
        : blk_data_read(lba, page_buf, SWAP_SECTORS_PER_PAGE);
  }
  if (dev_id == SWAP_DEV_BOOT) {
    return is_write
        ? virtio_blk_write_raw(lba, page_buf, SWAP_SECTORS_PER_PAGE)
        : virtio_blk_read_raw(lba, page_buf, SWAP_SECTORS_PER_PAGE);
  }
  return -ENODEV;
#endif
}

/* -------------------------------------------------------------------------
 * Extent coalescer & O(log E) binary search
 * ------------------------------------------------------------------------- */
struct extent_builder {
  struct swap_extent *extents;
  uint32_t max_extents;
  uint32_t num_extents;
  uint64_t hdr_lba;
  uint32_t max_pages; /* capped to SWAP_MAX_SLOTS + 1 */
  uint32_t pages_seen;
  uint64_t disk_sectors; /* 0 = unchecked */
  int      allow_lba0;   /* 1 for mock ops only */
};

static int extent_builder_push(void *cb_ctx, uint32_t page_idx,
                               uint64_t abs_lba) {
  struct extent_builder *b = (struct extent_builder *)cb_ctx;
  if (!b->allow_lba0 && abs_lba == 0) return -EINVAL;
  if (b->disk_sectors > 0 &&
      (abs_lba >= b->disk_sectors ||
       SWAP_SECTORS_PER_PAGE > b->disk_sectors - abs_lba))
    return -EINVAL;

  if (page_idx >= b->max_pages)
    return 0; /* ignore excess pages beyond SWAP_MAX_SLOTS */

  b->pages_seen = page_idx + 1u;

  if (page_idx == 0) {
    b->hdr_lba = abs_lba;
    return 0;
  }

  uint32_t slot = page_idx; /* file page 1 -> slot 1, etc. */
  if (b->num_extents > 0) {
    struct swap_extent *prev = &b->extents[b->num_extents - 1u];
    if (prev->first_slot + prev->num_slots == slot &&
        prev->start_lba + (uint64_t)prev->num_slots * SWAP_SECTORS_PER_PAGE ==
            abs_lba) {
      prev->num_slots++;
      return 0;
    }
  }
  if (b->num_extents >= b->max_extents)
    return -EFBIG;
  struct swap_extent *e = &b->extents[b->num_extents++];
  e->first_slot = slot;
  e->num_slots = 1u;
  e->start_lba = abs_lba;
  return 0;
}

/* Binary search slot -> LBA.  Caller holds meta_lock. */
static int swap_lookup_lba_locked(uint32_t slot, uint64_t *lba_out) {
  if (slot == SWAP_SLOT_INVALID || slot > g_swap.total_slots ||
      g_swap.num_extents == 0)
    return -EINVAL;
  uint32_t lo = 0;
  uint32_t hi = g_swap.num_extents;
  while (lo < hi) {
    uint32_t mid = lo + ((hi - lo) >> 1);
    const struct swap_extent *e = &g_swap.extents[mid];
    if (slot < e->first_slot) {
      hi = mid;
    } else if (slot >= e->first_slot + e->num_slots) {
      lo = mid + 1u;
    } else {
      *lba_out = e->start_lba +
                 (uint64_t)(slot - e->first_slot) * SWAP_SECTORS_PER_PAGE;
      return 0;
    }
  }
  return -EINVAL;
}

/* -------------------------------------------------------------------------
 * Initialization
 * ------------------------------------------------------------------------- */
static void swap_ensure_inited(void) {
  if (__atomic_load_n(&g_swap.inited, __ATOMIC_ACQUIRE)) return;
  static volatile int init_state;
  int expect = 0;
  if (__atomic_compare_exchange_n(&init_state, &expect, 1, 0, __ATOMIC_ACQ_REL,
                                  __ATOMIC_ACQUIRE)) {
    sw_spin_init(&g_swap.meta_lock);
    sw_ctl_init(&g_swap.ctl_lock);
    __atomic_store_n(&g_swap.inited, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&init_state, 2, __ATOMIC_RELEASE);
  } else {
    while (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) != 2) {
      __asm__ volatile("" ::: "memory");
    }
  }
}

void swap_init(void) {
  swap_ensure_inited();
}

/* -------------------------------------------------------------------------
 * Common activation core (caller holds ctl_lock)
 * ------------------------------------------------------------------------- */
static int swap_activate_common(int dev_id, int has_custom,
                                const struct swap_blk_ops *ops,
                                uint64_t hdr_lba,
                                uint64_t extents_pa, int extents_pages,
                                struct swap_extent *extents,
                                uint32_t num_extents, uint32_t avail_slots,
                                uint32_t flags
#ifndef HOST_TEST
                                , struct vfs_mount *pinned_mnt,
                                uint32_t pinned_ino
#endif
                                ) {
  if (avail_slots == 0 || num_extents == 0) return -EINVAL;
  if (avail_slots > SWAP_MAX_SLOTS) avail_slots = SWAP_MAX_SLOTS;
  if (swap_is_active()) return -EBUSY;

  /* Allocate one temporary 4 KiB scratch page for header verify/format. */
  uint64_t hdr_pa = sw_alloc_pages(1);
  if (!hdr_pa) return -ENOMEM;
  uint8_t *hdr_buf = (uint8_t *)sw_phys_to_virt(hdr_pa);

  uint32_t total_slots = avail_slots;
  int rc = 0;
  if (flags & SWAP_ON_FORMAT) {
    swap_format_header_page(hdr_buf, total_slots);
    rc = sw_raw_io(dev_id, has_custom, ops, hdr_lba, hdr_buf, 1);
    if (rc != 0) rc = -EIO;
  } else {
    rc = sw_raw_io(dev_id, has_custom, ops, hdr_lba, hdr_buf, 0);
    if (rc != 0) {
      rc = -EIO;
    } else {
      uint32_t hdr_last = 0;
      rc = swap_validate_header_page(hdr_buf, &hdr_last);
      if (rc == 0 && hdr_last < total_slots)
        total_slots = hdr_last;
    }
  }
  sw_free_pages(hdr_pa, 1);
  if (rc != 0) return rc;

  /* Allocate the slot bitmap and 16-bit refcounts as individual 4 KiB pages. */
  uint32_t bitmap_words = (total_slots + 1u + 63u) / 64u;
  uint32_t ref_pages = 0, bmp_pages = 0;
  int mrc = swap_meta_alloc_pages(total_slots, bitmap_words,
                                  &ref_pages, &bmp_pages);
  if (mrc != 0) return mrc;

  /* Bit 0 is reserved (SWAP_SLOT_INVALID); trailing bits past total_slots
   * are marked 1 so word scan (~bitmap[w] != 0) never yields out-of-range. */
  *sw_bmp_word_ptr(0) |= 1ull;
  uint32_t rem = (total_slots + 1u) & 63u;
  if (rem != 0) {
    uint32_t last_w = bitmap_words - 1u;
    *sw_bmp_word_ptr(last_w) |= (~0ull << rem);
  }

#ifndef HOST_TEST
  /* Invalidate blk_cache once over header + all swap extents so no stale
   * filesystem cache entries overlap raw swap I/O. */
  if (!has_custom && blk_cache_is_ready()) {
    int bc_dev = (dev_id == SWAP_DEV_DATA) ? BLK_CACHE_DEV_DATA
                                           : BLK_CACHE_DEV_BOOT;
    blk_cache_invalidate_dev(bc_dev, hdr_lba, SWAP_SECTORS_PER_PAGE);
    for (uint32_t i = 0; i < num_extents; i++) {
      uint64_t lba = extents[i].start_lba;
      uint64_t nsecs = (uint64_t)extents[i].num_slots * SWAP_SECTORS_PER_PAGE;
      while (nsecs > 0) {
        uint32_t chunk = (nsecs > 0x10000u) ? 0x10000u : (uint32_t)nsecs;
        blk_cache_invalidate_dev(bc_dev, lba, chunk);
        lba += chunk;
        nsecs -= chunk;
      }
    }
  }
#endif

  /* Publish active state atomically under meta_lock. */
  uint64_t f = sw_spin_lock(&g_swap.meta_lock);
  if (g_swap.active) {
    sw_spin_unlock(&g_swap.meta_lock, f);
    swap_meta_free_pages(ref_pages, bmp_pages);
    return -EBUSY;
  }
  g_swap.dev_id = dev_id;
  g_swap.has_custom_ops = has_custom;
  if (has_custom && ops) {
    g_swap.ops = *ops;
  } else {
    g_swap.ops.ctx = 0;
    g_swap.ops.read_page = 0;
    g_swap.ops.write_page = 0;
  }
  g_swap.hdr_lba = hdr_lba;
  g_swap.extents_pa = extents_pa;
  g_swap.extents_pages = extents_pages;
  g_swap.extents = extents;
  g_swap.num_extents = num_extents;
  g_swap.ref_pages_n = ref_pages;
  g_swap.bmp_pages_n = bmp_pages;
  g_swap.bitmap_words = bitmap_words;
  g_swap.total_slots = total_slots;
  g_swap.used_slots = 0;
  g_swap.alloc_cursor = 0;
  g_swap.io_inflight = 0;
  g_swap.draining = 0;
  g_swap.pages_out = 0;
  g_swap.pages_in = 0;
  g_swap.io_errors = 0;
  g_swap.alloc_fails = 0;
#ifndef HOST_TEST
  g_swap.pinned_mnt = pinned_mnt;
  g_swap.pinned_ino = pinned_ino;
#endif
  g_swap.active = 1;
  sw_spin_unlock(&g_swap.meta_lock, f);

  sw_log_line("activated", total_slots, num_extents);
  return 0;
}

/* -------------------------------------------------------------------------
 * Public activation / deactivation APIs
 * ------------------------------------------------------------------------- */
int swap_on_raw(int dev_id, uint64_t start_lba, uint32_t num_pages,
                uint32_t flags, const struct swap_blk_ops *ops) {
  swap_ensure_inited();
  int has_custom = (ops != 0);
  if (!has_custom) {
    if (start_lba == 0) return -EINVAL;
#ifdef HOST_TEST
    return -ENODEV;
#else
    uint64_t cap = (dev_id == SWAP_DEV_DATA) ? blk_data_sectors()
                                             : virtio_blk_sectors();
    if (cap == 0) return -ENODEV;
    uint64_t need = (uint64_t)num_pages * SWAP_SECTORS_PER_PAGE;
    if (start_lba >= cap || need > cap - start_lba) return -EINVAL;
#endif
  } else {
    if (!ops->read_page || !ops->write_page) return -EINVAL;
  }
  if (num_pages < 2u) return -EINVAL;
  if (num_pages > SWAP_MAX_SLOTS + 1u) num_pages = SWAP_MAX_SLOTS + 1u;

  sw_ctl_lock(&g_swap.ctl_lock);
  if (swap_is_active()) {
    sw_ctl_unlock(&g_swap.ctl_lock);
    return -EBUSY;
  }

  uint64_t ext_pa = sw_alloc_pages(1);
  if (!ext_pa) {
    sw_ctl_unlock(&g_swap.ctl_lock);
    return -ENOMEM;
  }
  struct swap_extent *exts = (struct swap_extent *)sw_phys_to_virt(ext_pa);
  uint32_t avail_slots = num_pages - 1u;
  exts[0].first_slot = 1u;
  exts[0].num_slots = avail_slots;
  exts[0].start_lba = start_lba + SWAP_SECTORS_PER_PAGE;

  int rc = swap_activate_common(dev_id, has_custom, ops, start_lba,
                                ext_pa, 1, exts, 1u, avail_slots, flags
#ifndef HOST_TEST
                                , 0, 0
#endif
                                );
  if (rc != 0)
    sw_free_pages(ext_pa, 1);

  sw_ctl_unlock(&g_swap.ctl_lock);
  return rc;
}

int swap_on(const char *path, uint32_t flags) {
  swap_ensure_inited();
  if (!path || !path[0]) return -EINVAL;
#ifdef HOST_TEST
  (void)flags;
  return -ENOSYS;
#else
  char abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, abs, sizeof abs) != 0) return -ENAMETOOLONG;

  sw_ctl_lock(&g_swap.ctl_lock);
  if (swap_is_active()) {
    sw_ctl_unlock(&g_swap.ctl_lock);
    return -EBUSY;
  }

  const char *rel = 0;
  struct vfs_mount *mnt = vfs_resolve_mount(abs, &rel);
  if (!mnt || !rel) {
    sw_ctl_unlock(&g_swap.ctl_lock);
    return -ENOENT;
  }
  if (mnt->flags & VFS_MNT_RO) {
    sw_ctl_unlock(&g_swap.ctl_lock);
    return -EROFS;
  }

  uint64_t ext_pa = sw_alloc_pages((int)SWAP_EXTENT_PAGES);
  if (!ext_pa) {
    sw_ctl_unlock(&g_swap.ctl_lock);
    return -ENOMEM;
  }
  struct swap_extent *exts = (struct swap_extent *)sw_phys_to_virt(ext_pa);

  struct extent_builder b;
  b.extents = exts;
  b.max_extents = SWAP_MAX_EXTENTS;
  b.num_extents = 0;
  b.hdr_lba = 0;
  b.max_pages = SWAP_MAX_SLOTS + 1u;
  b.pages_seen = 0;
  b.disk_sectors = 0;
  b.allow_lba0 = 0;

  int dev_id = SWAP_DEV_BOOT;
  uint32_t num_pages = 0;
  struct vfs_mount *pinned_mnt = 0;
  uint32_t pinned_ino = 0;
  int rc = -ENOTSUP;

  if (mnt->type == VFS_FS_EXT2) {
    b.disk_sectors = (mnt == ext2v_ext_mount()) ? blk_data_sectors()
                                                : virtio_blk_sectors();
    rc = ext2v_pin_file_extents(mnt, rel, extent_builder_push, &b,
                                &num_pages, &dev_id, &pinned_ino);
    if (rc == 0) pinned_mnt = mnt;
  } else if (mnt->type == VFS_FS_FAT16) {
    b.disk_sectors = virtio_blk_sectors();
    dev_id = SWAP_DEV_BOOT;
    rc = fat16_map_file_extents(rel, extent_builder_push, &b, &num_pages);
  }

  if (rc == 0 && (b.pages_seen < 2u || b.num_extents == 0 || b.hdr_lba == 0))
    rc = -EINVAL;

  if (rc == 0) {
    rc = swap_activate_common(dev_id, 0, 0, b.hdr_lba,
                              ext_pa, (int)SWAP_EXTENT_PAGES, exts,
                              b.num_extents, b.pages_seen - 1u, flags,
                              pinned_mnt, pinned_ino);
  }

  if (rc != 0) {
    if (pinned_mnt && pinned_ino)
      ext2v_unpin_file(pinned_mnt, pinned_ino);
    sw_free_pages(ext_pa, (int)SWAP_EXTENT_PAGES);
  }

  sw_ctl_unlock(&g_swap.ctl_lock);
  return rc;
#endif
}

int swap_off(void) {
  swap_ensure_inited();
  sw_ctl_lock(&g_swap.ctl_lock);

  uint64_t f = sw_spin_lock(&g_swap.meta_lock);
  if (!g_swap.active) {
    sw_spin_unlock(&g_swap.meta_lock, f);
    sw_ctl_unlock(&g_swap.ctl_lock);
    return -EINVAL;
  }
  if (g_swap.used_slots > 0 || g_swap.io_inflight > 0) {
    sw_spin_unlock(&g_swap.meta_lock, f);
    sw_ctl_unlock(&g_swap.ctl_lock);
    return -EBUSY;
  }
  g_swap.active = 0;
  g_swap.draining = 1;
  uint64_t ext_pa = g_swap.extents_pa;
  int ext_pages = g_swap.extents_pages;
  uint32_t ref_pages = g_swap.ref_pages_n;
  uint32_t bmp_pages = g_swap.bmp_pages_n;
  uint32_t old_slots = g_swap.total_slots;
  uint32_t old_extents = g_swap.num_extents;
#ifndef HOST_TEST
  struct vfs_mount *pmnt = g_swap.pinned_mnt;
  uint32_t pino = g_swap.pinned_ino;
  g_swap.pinned_mnt = 0;
  g_swap.pinned_ino = 0;
#endif
  g_swap.extents_pa = 0;
  g_swap.extents_pages = 0;
  g_swap.extents = 0;
  g_swap.ref_pages_n = 0;
  g_swap.bmp_pages_n = 0;
  g_swap.total_slots = 0;
  g_swap.used_slots = 0;
  g_swap.num_extents = 0;
  g_swap.bitmap_words = 0;
  g_swap.hdr_lba = 0;
  sw_spin_unlock(&g_swap.meta_lock, f);

#ifndef HOST_TEST
  if (pmnt && pino)
    ext2v_unpin_file(pmnt, pino);
#endif
  sw_free_pages(ext_pa, ext_pages);
  swap_meta_free_pages(ref_pages, bmp_pages);

  sw_log_line("deactivated", old_slots, old_extents);
  sw_ctl_unlock(&g_swap.ctl_lock);
  return 0;
}

int swap_create_file(const char *path, uint64_t size_bytes) {
  swap_ensure_inited();
  if (!path || !path[0]) return -EINVAL;
  if (size_bytes < 2u * SWAP_PAGE_SIZE || (size_bytes & (SWAP_PAGE_SIZE - 1u)) != 0)
    return -EINVAL;
  uint64_t total_pages = size_bytes >> 12;
  if (total_pages > SWAP_MAX_SLOTS + 1u) return -EFBIG;

#ifdef HOST_TEST
  return -ENOSYS;
#else
  sw_ctl_lock(&g_swap.ctl_lock);

  /* Allocate 1 frame for struct file (avoid putting ~1.5 KiB on stack) and
   * 1 frame for page I/O buffer. */
  int f_pages = (int)((sizeof(struct file) + SWAP_PAGE_SIZE - 1u) / SWAP_PAGE_SIZE);
  uint64_t f_pa = sw_alloc_pages(f_pages);
  uint64_t buf_pa = sw_alloc_pages(1);
  if (!f_pa || !buf_pa) {
    if (f_pa) sw_free_pages(f_pa, f_pages);
    if (buf_pa) sw_free_pages(buf_pa, 1);
    sw_ctl_unlock(&g_swap.ctl_lock);
    return -ENOMEM;
  }

  struct file *fp = (struct file *)sw_phys_to_virt(f_pa);
  uint8_t *buf = (uint8_t *)sw_phys_to_virt(buf_pa);

  /* O_RDWR (0x2) | O_CREAT (0x40) | O_TRUNC (0x200) */
  int oflags = 0x2 | 0x40 | 0x200;
  fp->open_flags = (uint32_t)oflags;
  fp->ref_count = 1;

  int rc = vfs_open(path, oflags, 0600, fp);
  if (rc == 0) {
    struct vfs_mount *mnt = fp->vfs_mnt;
    if (!mnt || !mnt->ops || !mnt->ops->write) {
      rc = -ENOTSUP;
    } else {
      /* Page 0: Linux v1 SWAPSPACE2 header */
      swap_format_header_page(buf, (uint32_t)(total_pages - 1u));
      int w = mnt->ops->write(mnt, fp, buf, (int)SWAP_PAGE_SIZE);
      if (w != (int)SWAP_PAGE_SIZE) {
        rc = (w < 0) ? w : -ENOSPC;
      } else {
        /* Pages 1..total_pages-1: real zero bytes so blocks are allocated
         * (no sparse holes). */
        sw_zero(buf, SWAP_PAGE_SIZE);
        for (uint64_t pg = 1; pg < total_pages; pg++) {
          w = mnt->ops->write(mnt, fp, buf, (int)SWAP_PAGE_SIZE);
          if (w != (int)SWAP_PAGE_SIZE) {
            rc = (w < 0) ? w : -ENOSPC;
            break;
          }
        }
      }
      if (rc == 0 && mnt->ops->fsync) {
        int frc = mnt->ops->fsync(mnt, fp);
        if (frc < 0) rc = frc;
      }
    }
    if (fp->vfs_mnt && fp->vfs_mnt->ops && fp->vfs_mnt->ops->close)
      (void)fp->vfs_mnt->ops->close(fp->vfs_mnt, fp);
    if (rc != 0)
      (void)vfs_unlink(path);
  }

  sw_free_pages(buf_pa, 1);
  sw_free_pages(f_pa, f_pages);
  sw_ctl_unlock(&g_swap.ctl_lock);
  return rc;
#endif
}

#ifndef HOST_TEST
static int swap_part_read_cb(void *ctx, uint64_t sector, void *buf, uint32_t count) {
  (void)ctx;
  return virtio_blk_read_raw(sector, buf, count);
}
#endif

int swap_init_auto(void) {
  swap_ensure_inited();
#ifdef HOST_TEST
  return -ENOENT;
#else
  if (swap_is_active()) return 0;

  /* 1. Try preallocated formatted /swapfile on mounted root filesystem. */
  if (swap_on("/swapfile", 0) == 0)
    return 0;

  /* 2. Try formatted GPT/MBR Linux Swap partition on boot disk. */
  struct part_table pt;
  uint64_t disk_secs = virtio_blk_sectors();
  if (disk_secs > 0 &&
      part_probe(swap_part_read_cb, 0, disk_secs, &pt) == 0 &&
      pt.swap_idx >= 0 && pt.swap_idx < pt.count) {
    const struct part_entry *sp = &pt.entries[pt.swap_idx];
    uint64_t pages = sp->lba_count / SWAP_SECTORS_PER_PAGE;
    if (sp->valid && sp->lba_start > 0 && pages >= 2u) {
      if (pages > SWAP_MAX_SLOTS + 1u) pages = SWAP_MAX_SLOTS + 1u;
      if (swap_on_raw(SWAP_DEV_BOOT, sp->lba_start, (uint32_t)pages, 0, 0) == 0)
        return 0;
    }
  }
  return -ENOENT;
#endif
}

/* -------------------------------------------------------------------------
 * Hot-path slot allocator & refcounting (O(1) amortized, vm_lock-safe)
 * ------------------------------------------------------------------------- */
int swap_is_active(void) {
  if (!__atomic_load_n(&g_swap.inited, __ATOMIC_ACQUIRE)) return 0;
  return __atomic_load_n(&g_swap.active, __ATOMIC_ACQUIRE);
}

uint32_t swap_total_slots(void) {
  if (!swap_is_active()) return 0;
  uint64_t f = sw_spin_lock(&g_swap.meta_lock);
  uint32_t n = g_swap.active ? g_swap.total_slots : 0u;
  sw_spin_unlock(&g_swap.meta_lock, f);
  return n;
}

uint32_t swap_free_slots(void) {
  if (!swap_is_active()) return 0;
  uint64_t f = sw_spin_lock(&g_swap.meta_lock);
  uint32_t n = (g_swap.active && g_swap.total_slots >= g_swap.used_slots)
                   ? (g_swap.total_slots - g_swap.used_slots)
                   : 0u;
  sw_spin_unlock(&g_swap.meta_lock, f);
  return n;
}

void swap_get_stats(struct swap_stats *out) {
  if (!out) return;
  sw_zero(out, sizeof *out);
  if (!__atomic_load_n(&g_swap.inited, __ATOMIC_ACQUIRE)) return;
  uint64_t f = sw_spin_lock(&g_swap.meta_lock);
  out->active = g_swap.active;
  out->total_slots = g_swap.total_slots;
  out->used_slots = g_swap.used_slots;
  out->free_slots = (g_swap.total_slots >= g_swap.used_slots)
                        ? (g_swap.total_slots - g_swap.used_slots)
                        : 0u;
  out->num_extents = g_swap.num_extents;
  out->pages_out = g_swap.pages_out;
  out->pages_in = g_swap.pages_in;
  out->io_errors = g_swap.io_errors;
  out->alloc_fails = g_swap.alloc_fails;
  sw_spin_unlock(&g_swap.meta_lock, f);
}

uint32_t swap_alloc_slot(void) {
  if (!__atomic_load_n(&g_swap.inited, __ATOMIC_ACQUIRE)) return SWAP_SLOT_INVALID;
  uint64_t f = sw_spin_lock(&g_swap.meta_lock);
  if (!g_swap.active || g_swap.draining ||
      g_swap.used_slots >= g_swap.total_slots || g_swap.bitmap_words == 0) {
    g_swap.alloc_fails++;
    sw_spin_unlock(&g_swap.meta_lock, f);
    return SWAP_SLOT_INVALID;
  }

  uint32_t nw = g_swap.bitmap_words;
  uint32_t start = g_swap.alloc_cursor % nw;
  uint32_t chosen = SWAP_SLOT_INVALID;

  for (uint32_t step = 0; step < nw; step++) {
    uint32_t wi = start + step;
    if (wi >= nw) wi -= nw;
    uint64_t *wp = sw_bmp_word_ptr(wi);
    uint64_t w = *wp;
    if (w != ~0ull) {
      uint32_t bit = (uint32_t)__builtin_ctzll(~w);
      uint32_t slot = (wi << 6) + bit;
      if (slot >= 1u && slot <= g_swap.total_slots) {
        *wp = w | (1ull << bit);
        *sw_ref_slot_ptr(slot) = 1u;
        g_swap.used_slots++;
        g_swap.alloc_cursor = wi;
        chosen = slot;
        break;
      }
    }
  }

  if (chosen == SWAP_SLOT_INVALID)
    g_swap.alloc_fails++;

  sw_spin_unlock(&g_swap.meta_lock, f);
  return chosen;
}

int swap_slot_dup(uint32_t slot) {
  if (!__atomic_load_n(&g_swap.inited, __ATOMIC_ACQUIRE) ||
      slot == SWAP_SLOT_INVALID)
    return -EINVAL;
  uint64_t f = sw_spin_lock(&g_swap.meta_lock);
  if (!g_swap.active || slot > g_swap.total_slots) {
    sw_spin_unlock(&g_swap.meta_lock, f);
    return -EINVAL;
  }
  uint16_t *rc = sw_ref_slot_ptr(slot);
  if (*rc == 0) {
    sw_spin_unlock(&g_swap.meta_lock, f);
    return -EINVAL;
  }
  if (*rc == 0xFFFFu) {
    sw_spin_unlock(&g_swap.meta_lock, f);
    return -ERANGE;
  }
  (*rc)++;
  sw_spin_unlock(&g_swap.meta_lock, f);
  return 0;
}

void swap_free_slot(uint32_t slot) {
  if (!__atomic_load_n(&g_swap.inited, __ATOMIC_ACQUIRE) ||
      slot == SWAP_SLOT_INVALID)
    return;
  uint64_t f = sw_spin_lock(&g_swap.meta_lock);
  if (g_swap.active && slot <= g_swap.total_slots) {
    uint16_t *rc = sw_ref_slot_ptr(slot);
    if (*rc > 0) {
      (*rc)--;
      if (*rc == 0) {
        uint32_t wi = slot >> 6;
        uint32_t bit = slot & 63u;
        *sw_bmp_word_ptr(wi) &= ~(1ull << bit);
        if (g_swap.used_slots > 0) g_swap.used_slots--;
        if (wi < g_swap.alloc_cursor) g_swap.alloc_cursor = wi;
      }
    }
  }
  sw_spin_unlock(&g_swap.meta_lock, f);
}

void swap_free_slot_u64(uint64_t slot) {
  if (slot == 0 || slot > 0xFFFFFFFFull) return;
  swap_free_slot((uint32_t)slot);
}

uint32_t swap_slot_refcount(uint32_t slot) {
  if (!__atomic_load_n(&g_swap.inited, __ATOMIC_ACQUIRE) ||
      slot == SWAP_SLOT_INVALID)
    return 0;
  uint64_t f = sw_spin_lock(&g_swap.meta_lock);
  uint32_t rc = (g_swap.active && slot <= g_swap.total_slots)
                    ? (uint32_t)*sw_ref_slot_ptr(slot)
                    : 0u;
  sw_spin_unlock(&g_swap.meta_lock, f);
  return rc;
}

/* -------------------------------------------------------------------------
 * Blocking 4 KiB raw page I/O (NO spinlocks held, ZERO frame allocations)
 * ------------------------------------------------------------------------- */
static int swap_io_page(uint32_t slot, uint64_t phys_addr, int is_write) {
  if (!__atomic_load_n(&g_swap.inited, __ATOMIC_ACQUIRE)) return -ENODEV;
  if (slot == SWAP_SLOT_INVALID || phys_addr == 0 ||
      (phys_addr & (SWAP_PAGE_SIZE - 1u)) != 0)
    return -EINVAL;

  uint64_t lba = 0;
  int dev_id = 0;
  int has_custom = 0;
  struct swap_blk_ops ops;

  uint64_t f = sw_spin_lock(&g_swap.meta_lock);
  if (!g_swap.active || (is_write && g_swap.draining)) {
    sw_spin_unlock(&g_swap.meta_lock, f);
    return -ENODEV;
  }
  if (slot > g_swap.total_slots || *sw_ref_slot_ptr(slot) == 0) {
    sw_spin_unlock(&g_swap.meta_lock, f);
    return -EINVAL;
  }
  if (swap_lookup_lba_locked(slot, &lba) != 0) {
    sw_spin_unlock(&g_swap.meta_lock, f);
    return -EINVAL;
  }
  dev_id = g_swap.dev_id;
  has_custom = g_swap.has_custom_ops;
  ops = g_swap.ops;
  g_swap.io_inflight++;
  sw_spin_unlock(&g_swap.meta_lock, f);

  /* Perform raw 4 KiB I/O with NO locks held. */
  void *buf = sw_phys_to_virt(phys_addr);
  int io_rc = sw_raw_io(dev_id, has_custom, &ops, lba, buf, is_write);

  f = sw_spin_lock(&g_swap.meta_lock);
  if (g_swap.io_inflight > 0) g_swap.io_inflight--;
  if (io_rc == 0) {
    if (is_write) g_swap.pages_out++;
    else g_swap.pages_in++;
  } else {
    g_swap.io_errors++;
  }
  sw_spin_unlock(&g_swap.meta_lock, f);

  return (io_rc == 0) ? 0 : -EIO;
}

int swap_write_page(uint32_t slot, uint64_t phys_addr) {
  return swap_io_page(slot, phys_addr, 1);
}

int swap_read_page(uint32_t slot, uint64_t phys_addr) {
  return swap_io_page(slot, phys_addr, 0);
}

#ifdef HOST_TEST
int swap_host_on_pages(const uint64_t *page_lbas, uint32_t num_pages,
                       uint32_t flags, const struct swap_blk_ops *ops) {
  swap_ensure_inited();
  if (!page_lbas || num_pages < 2u || !ops) return -EINVAL;
  sw_ctl_lock(&g_swap.ctl_lock);
  if (swap_is_active()) {
    sw_ctl_unlock(&g_swap.ctl_lock);
    return -EBUSY;
  }
  uint64_t ext_pa = sw_alloc_pages((int)SWAP_EXTENT_PAGES);
  if (!ext_pa) {
    sw_ctl_unlock(&g_swap.ctl_lock);
    return -ENOMEM;
  }
  struct swap_extent *exts = (struct swap_extent *)sw_phys_to_virt(ext_pa);
  struct extent_builder b;
  b.extents = exts;
  b.max_extents = SWAP_MAX_EXTENTS;
  b.num_extents = 0;
  b.hdr_lba = 0;
  b.max_pages = SWAP_MAX_SLOTS + 1u;
  b.pages_seen = 0;
  b.disk_sectors = 0;
  b.allow_lba0 = 0;
  int rc = 0;
  for (uint32_t i = 0; i < num_pages; i++) {
    rc = extent_builder_push(&b, i, page_lbas[i]);
    if (rc != 0) break;
  }
  if (rc == 0) {
    rc = swap_activate_common(SWAP_DEV_BOOT, 1, ops, b.hdr_lba, ext_pa,
                              (int)SWAP_EXTENT_PAGES, exts, b.num_extents,
                              b.pages_seen - 1u, flags);
  }
  if (rc != 0) sw_free_pages(ext_pa, (int)SWAP_EXTENT_PAGES);
  sw_ctl_unlock(&g_swap.ctl_lock);
  return rc;
}
#endif
