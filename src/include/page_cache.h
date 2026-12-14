/* src/include/page_cache.h — Unified VFS + VM Page Cache.
 *
 * One canonical struct vm_object per (mount_id, file_key) is shared across
 * read()/write()/pread()/pwrite(), mmap(MAP_SHARED | MAP_PRIVATE), and
 * demand-paged ELF/DSO/asset mappings — eliminating double-buffering.
 *
 * Lock discipline:
 *   fs_ylock (rank 50) -> pcache_lock (rank 58, LOCK_CLASS_PROCESS, plain
 *   spinlock_acquire/release, NEVER irqsave) -> vm_lock (rank 60) -> frame_lock.
 *   No spinlock is ever held across disk I/O or waits.
 */
#ifndef PAGE_CACHE_H
#define PAGE_CACHE_H

#include <stdint.h>

struct vfs_mount;
struct vfs_vnode;
struct vm_object;

#define LOCK_RANK_PCACHE 58

#define PCACHE_DOM_NONE     0u
#define PCACHE_DOM_FAT16    1u
#define PCACHE_DOM_NFS_BASE 0x10u
#define PCACHE_DOM_VFS_BASE 0x100u

/* Per-page metadata word in obj->pc_meta[pidx]:
 *   bits  0..7 : PC_PAGE_* state bits
 *   bits 8..31 : active temporary pin count (prevents concurrent eviction) */
#define PC_PAGE_PRESENT (1u << 0)
#define PC_PAGE_DIRTY   (1u << 1)
#define PC_PAGE_BUSY    (1u << 2)
#define PC_PAGE_REF     (1u << 3)
#define PC_PAGE_ERROR   (1u << 4)
#define PC_PIN_SHIFT    8u
#define PC_PIN_ONE      (1u << PC_PIN_SHIFT)
#define PC_PIN_MASK     0xFFFFFF00u

struct pcache_stats {
  uint64_t objects;
  uint64_t resident_pages;
  uint64_t dirty_pages;
  uint64_t hits;
  uint64_t misses;
  uint64_t busy_waits;
  uint64_t writebacks;
  uint64_t evictions;
  uint64_t invalidations;
};

void pcache_init(void);
int pcache_is_ready(void);
void pcache_lock_acquire(void);
void pcache_lock_release(void);

uint32_t pcache_mount_id(struct vfs_mount *mnt);

/* Lookup or insert canonical object keyed by (mount_id, file_key).
 * Returns with caller reference (+1 on obj->refs). */
struct vm_object *pcache_get(uint32_t mount_id, uint64_t file_key,
                             struct vfs_mount *mnt, uint64_t initial_size,
                             int kind, int create);
struct vm_object *pcache_lookup(uint32_t mount_id, uint64_t file_key);
int pcache_lookup_size(uint32_t mount_id, uint64_t file_key, uint64_t *size_out);
uint64_t pcache_obj_size(struct vm_object *obj);

/* Demand-fill page `page_idx` into obj->frames[page_idx] and return with a
 * temporary pin (+PC_PIN_ONE) so eviction cannot reclaim it before vm_arch_map.
 * Caller MUST call pcache_unpin_page(obj, page_idx) after mapping (or failure). */
int pcache_fault_page(struct vm_object *obj, uint64_t page_idx, int for_write,
                      uint64_t *phys_out);
void pcache_unpin_page(struct vm_object *obj, uint64_t page_idx);
/* Pin up to `count` already-resident, non-busy pages in [start_pidx, start_pidx+count)
 * (skipping `skip_idx`) under one pcache_lock hold with zero disk I/O. */
int pcache_pin_resident_batch(struct vm_object *obj, uint64_t start_pidx,
                              uint32_t count, uint32_t skip_idx,
                              uint64_t *out_phys);
/* Unpin all non-zero entries in `phys[0..count)` plus optional `extra_pidx`
 * (pass UINT64_MAX if none) under one pcache_lock hold. */
void pcache_unpin_batch(struct vm_object *obj, uint64_t start_pidx,
                        uint32_t count, const uint64_t *phys,
                        uint64_t extra_pidx);

/* Populates page_idx (with PC_BUSY coalescing) and returns frame phys (no pin). */
int pcache_read_page(struct vm_object *obj, uint64_t page_idx, uint64_t *phys_out);

/* Coherent byte-level read/write directly through obj->frames[]. */
int64_t pcache_read(struct vm_object *obj, uint64_t offset, void *buf, uint64_t len);
int64_t pcache_write(struct vm_object *obj, uint64_t offset, const void *buf,
                     uint64_t len);

/* Dirty tracking & writeback (flushes ONLY dirty pages). */
void pcache_mark_dirty(struct vm_object *obj, uint64_t page_idx);
int pcache_page_is_dirty(struct vm_object *obj, uint64_t page_idx);
uint64_t pcache_dirty_count(struct vm_object *obj);
int pcache_sync(struct vm_object *obj);
int pcache_sync_range(struct vm_object *obj, uint64_t off, uint64_t len);
int pcache_sync_mount(uint32_t mount_id);
int pcache_sync_all(void);

/* Truncate object cleanly (tail zeroing, PTE unmap, frame release). */
int pcache_truncate(struct vm_object *obj, uint64_t new_size);

/* Invalidation / rekey / eviction. */
uint64_t pcache_invalidate_obj(struct vm_object *obj, int force_drop_dirty);
uint64_t pcache_invalidate_mount(uint32_t mount_id, int force_drop_dirty);
void pcache_drop_key(uint32_t mount_id, uint64_t file_key, int force_drop_dirty);
int pcache_key_in_use(uint32_t mount_id, uint64_t file_key);
void pcache_rekey(struct vm_object *obj, uint32_t new_mount_id, uint64_t new_file_key);
uint64_t pcache_evict_pages(uint64_t want);

void pcache_get_stats(struct pcache_stats *out);
uint64_t pcache_get_hit_sectors(void);
void pcache_free_meta_arr(uint32_t *meta, int meta_frames);

/* FAT16 backing helpers for raw/legacy VM_OBJ_FILE objects without VFS mnt. */
int fat16_pcache_read_page(uint16_t start_cluster, uint32_t file_size,
                           uint64_t off, void *page_buf);
int fat16_pcache_write_page(uint16_t start_cluster, uint32_t file_size,
                            uint64_t off, const void *page_buf);

#endif /* PAGE_CACHE_H */
