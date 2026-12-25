#ifndef SWAP_H
#define SWAP_H

#include <stdint.h>
#include <stddef.h>

/*
 * swap.h - Portable page-file / swap backing subsystem (ARM64 + x86_64).
 *
 * Design:
 *   - Backing extents (ext2 regular file, FAT16 regular file, or raw disk
 *     LBA range / swap partition) are resolved ONCE at swap_on() time into
 *     a compact sorted extent array, with blk_cache invalidated once and the
 *     backing ext2 inode pinned via ext2_iget() until swap_off().
 *   - Runtime swap_write_page() / swap_read_page() perform O(log E) extent
 *     lookup and issue raw 4 KiB (8-sector) I/O directly via virtio_blk_*_raw
 *     (VirtIO MMIO on ARM64, PCI NVMe on x86_64) with ZERO frame allocations,
 *     ZERO blk_cache traffic, and ZERO filesystem/VM locks held.
 *   - Slot IDs are 1-based (0 = SWAP_SLOT_INVALID); valid slots are
 *     1..total_slots (<= SWAP_MAX_SLOTS).  Per-slot 16-bit refcounts support
 *     fork() / COW shared swapped pages.
 *   - Lock discipline:
 *       * swap_meta_lock (unregistered leaf irqsave spinlock, same discipline
 *         as frame_lock/cowt_lock): protects slot bitmap/refcounts/stats.
 *         Safe to call swap_alloc_slot / swap_slot_dup / swap_free_slot /
 *         swap_slot_refcount / swap_get_stats either unlocked OR while holding
 *         vm_lock (rank 60, LOCK_CLASS_IRQ).
 *       * swap_ctl_lock (ylock_t, rank 19, LOCK_CLASS_PROCESS): serializes
 *         swap_on / swap_off / swap_create_file / swap_init_auto. Never taken
 *         on hot paths.
 *       * swap_write_page / swap_read_page MUST be called with NO spinlocks
 *         held, with the caller holding a valid reference on `slot`.
 */

#define SWAP_SLOT_INVALID      0u
/* Up to 32 GiB per swap area (8,388,608 4 KiB usable slots; a 32 GiB swap
 * file/partition has one 4 KiB header page plus 8,388,607 usable slots).
 * Slot IDs and the Linux v1 last_page field are 32-bit; the per-slot 16-bit
 * refcounts and bitmap are held in frame-pool pages (about 17 MiB at max). */
#define SWAP_MAX_SLOTS         8388608u
#define SWAP_PAGE_SIZE         4096u
#define SWAP_SECTORS_PER_PAGE  8u

/* Backing device IDs */
#define SWAP_DEV_BOOT          0 /* virtio_blk_read_raw / virtio_blk_write_raw */
#define SWAP_DEV_DATA          1 /* blk_data_read / blk_data_write (x86_64 ns2) */

/* Flags for swap_on() / swap_on_raw() */
#define SWAP_ON_FORMAT         0x01u /* write Linux v1 SWAPSPACE2 header to page 0 */

/* Optional custom 4 KiB block backend (unit & host tests). */
struct swap_blk_ops {
  void *ctx;
  int (*read_page)(void *ctx, uint64_t lba, void *page_buf);
  int (*write_page)(void *ctx, uint64_t lba, const void *page_buf);
};

struct swap_stats {
  int      active;
  uint32_t total_slots;
  uint32_t used_slots;
  uint32_t free_slots;
  uint32_t num_extents;
  uint64_t pages_out;
  uint64_t pages_in;
  uint64_t io_errors;
  uint64_t alloc_fails;
};

/* One-time subsystem init (locks + state; zero disk I/O, zero allocations). */
void     swap_init(void);

/* Boot-time auto-activation: activates /swapfile (if present & formatted with
 * SWAPSPACE2) or a formatted GPT/MBR Linux swap partition. Returns 0 if swap
 * became active, -ENOENT if no formatted swap source was found. */
int      swap_init_auto(void);

/* Activate swap on a preallocated, non-sparse regular file (ext2 or FAT16).
 * Requires valid SWAPSPACE2 header on page 0 unless SWAP_ON_FORMAT is set. */
int      swap_on(const char *path, uint32_t flags);

/* Activate swap on a raw disk LBA range (e.g. swap partition or test range).
 * If `ops == NULL`, uses raw virtio_blk (SWAP_DEV_BOOT) or blk_data (SWAP_DEV_DATA).
 * Requires valid SWAPSPACE2 header on page 0 unless SWAP_ON_FORMAT is set. */
int      swap_on_raw(int dev_id, uint64_t start_lba, uint32_t num_pages,
                     uint32_t flags, const struct swap_blk_ops *ops);

/* Deactivate swap and release all metadata frames / inode pins.
 * Returns -EBUSY if any swap slots are still allocated or I/O is in flight. */
int      swap_off(void);

/* Create & zero-fill a non-sparse regular swapfile with a Linux v1 SWAPSPACE2
 * header via VFS and flush it to disk.  `size_bytes` must be >= 8192 and
 * page-aligned. Returns 0 or -errno. */
int      swap_create_file(const char *path, uint64_t size_bytes);

/* Non-blocking queries (safe for /proc/meminfo, OOM heuristics, diagnostics). */
int      swap_is_active(void);
uint32_t swap_total_slots(void);
uint32_t swap_free_slots(void);
void     swap_get_stats(struct swap_stats *out);

/* O(1) non-blocking, vm_lock-safe slot refcount API (1-based slots; 0=invalid). */
uint32_t swap_alloc_slot(void);
int      swap_slot_dup(uint32_t slot);
void     swap_free_slot(uint32_t slot);
void     swap_free_slot_u64(uint64_t slot); /* matches vm_arch_register_swap_free_cb */
uint32_t swap_slot_refcount(uint32_t slot);

/* Blocking 4 KiB raw page I/O to/from physical frame `phys_addr` (4 KiB aligned).
 * Zero frame allocations, zero blk_cache/FS locks, bypasses blk_cache.
 * Caller MUST hold NO spinlocks and MUST hold a live ref on `slot`. */
int      swap_write_page(uint32_t slot, uint64_t phys_addr);
int      swap_read_page(uint32_t slot, uint64_t phys_addr);

/* Kernel unit test suite entry point. */
void     swap_test_suite(void);

#endif /* SWAP_H */
