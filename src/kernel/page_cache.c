/* src/kernel/page_cache.c — Unified VFS + VM Page Cache.
 *
 * Implements one canonical struct vm_object per (mount_id, file_key) shared
 * uniformly across read()/write()/pread()/pwrite(), mmap(MAP_SHARED|PRIVATE),
 * and demand-paged binaries/libraries.
 *
 * Frame-backed hash/slot tables are allocated lazily in pcache_init() to
 * respect the ARM64 .bss budget and leave early pristine-pool frame tests
 * untouched.
 *
 * Freestanding, -mgeneral-regs-only (byte loops only, no FP/SIMD).
 */

#include "page_cache.h"

#include <stdint.h>

#include "arch/cpu.h"
#include "errno.h"
#include "ext2_vfs.h"
#include "file_obj.h"
#include "frame.h"
#include "kmem.h"
#include "lock.h"
#include "process.h"
#include "vfs.h"
#include "vm.h"

extern const struct vfs_fs_ops *fat16_get_vfs_ops(void);
extern void uart_puts(const char *s);
extern struct process *current_process(void);

/* Cap page cache below VM_OBJ_MAX (8192) so cached ext2 files can never
 * starve VM_OBJ_MEMFD / tmpfs /dev/shm shared memory allocations. */
#define PCACHE_MAX_ENTRIES 4096
#define PCACHE_BUCKETS     1024u
#define PCACHE_NIL         0xFFFFFFFFu

struct pcache_slot {
  uint32_t mount_id;
  uint32_t next;
  uint64_t file_key;
  struct vm_object *obj;
  uint32_t hold;
  uint8_t used;
  uint8_t _pad[3];
};

typedef char pcache_slot_size_ok[
    (int)sizeof(struct pcache_slot) == 32 ? 1 : -1];

#define PCACHE_SLOTS_FRAMES \
  ((PCACHE_MAX_ENTRIES * (uint32_t)sizeof(struct pcache_slot) + \
    (FRAME_SIZE - 1u)) / FRAME_SIZE)

#define PCACHE_BUCKETS_FRAMES \
  ((PCACHE_BUCKETS * (uint32_t)sizeof(uint32_t) + (FRAME_SIZE - 1u)) / \
   FRAME_SIZE)

/* Tables allocated lazily from frame pool in pcache_init() (not in .bss). */
static struct pcache_slot *pc_slots;
static uint32_t *pc_buckets;
static uint32_t pc_free_head;
static uint32_t pc_evict_slot;
static uint64_t pc_evict_pidx;
static uint32_t pc_slot_reclaim_hand;
static volatile int pc_ready;

static spinlock_t pcache_lock;

/* Protected by pcache_lock (approximate read-only snapshot in get_stats). */
static uint64_t st_objects;
static uint64_t st_hits;
static uint64_t st_misses;
static uint64_t st_busy_waits;
static uint64_t st_writebacks;
static uint64_t st_evictions;
static uint64_t st_invalidations;
static uint64_t st_hit_sectors;

/* ---- low-level helpers -------------------------------------------------- */

static void pc_copy_bytes(void *dst, const void *src, uint64_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint8_t *s = (const uint8_t *)src;
  if ((((uintptr_t)d | (uintptr_t)s) & 7u) == 0) {
    uint64_t *dw = (uint64_t *)d;
    const uint64_t *sw = (const uint64_t *)s;
    uint64_t words = n >> 3;
    for (uint64_t i = 0; i < words; i++)
      dw[i] = sw[i];
    uint64_t done = words << 3;
    for (uint64_t i = done; i < n; i++)
      d[i] = s[i];
    return;
  }
  for (uint64_t i = 0; i < n; i++)
    d[i] = s[i];
}

static void pc_zero_bytes(void *dst, uint64_t n) {
  uint8_t *d = (uint8_t *)dst;
  if (((uintptr_t)d & 7u) == 0) {
    uint64_t *dw = (uint64_t *)d;
    uint64_t words = n >> 3;
    for (uint64_t i = 0; i < words; i++)
      dw[i] = 0;
    uint64_t done = words << 3;
    for (uint64_t i = done; i < n; i++)
      d[i] = 0;
    return;
  }
  for (uint64_t i = 0; i < n; i++)
    d[i] = 0;
}

static uint32_t pc_bucket_of(uint32_t mount_id, uint64_t file_key) {
  uint64_t h = ((uint64_t)mount_id * 0x9E3779B97F4A7C15ULL) ^ file_key;
  h ^= (h >> 33);
  h *= 0xFF51AFD7ED558CCDULL;
  h ^= (h >> 33);
  return (uint32_t)(h % PCACHE_BUCKETS);
}

static void pc_busy_pause(uint32_t spin_iter) {
  struct process *cur = current_process();
  if (cur && cur->pid > 0 && (spin_iter & 63u) == 63u)
    arch_yield();
  else
    cpu_relax();
}

static uint32_t pc_find_slot_locked(uint32_t mount_id, uint64_t file_key,
                                    uint32_t *bucket_out,
                                    uint32_t *prev_out) {
  uint32_t b = pc_bucket_of(mount_id, file_key);
  if (bucket_out)
    *bucket_out = b;
  uint32_t prev = PCACHE_NIL;
  uint32_t cur = pc_buckets[b];
  while (cur != PCACHE_NIL) {
    if (pc_slots[cur].used && pc_slots[cur].mount_id == mount_id &&
        pc_slots[cur].file_key == file_key) {
      if (prev_out)
        *prev_out = prev;
      return cur;
    }
    prev = cur;
    cur = pc_slots[cur].next;
  }
  if (prev_out)
    *prev_out = PCACHE_NIL;
  return PCACHE_NIL;
}

/* Dispatch a single 4 KiB page read into `phys_frame` with NO locks held.
 * Returns 0 on success (zero-extending short/EOF reads), or -errno. */
static int pc_backend_read_page(struct vm_object *obj, uint64_t page_idx,
                                uint64_t phys_frame) {
  uint64_t off = page_idx * FRAME_SIZE;
  void *kbuf = phys_to_virt(phys_frame);
  pc_zero_bytes(kbuf, FRAME_SIZE);

  struct vfs_mount *mnt = obj->pc_mnt;
  if (mnt && mnt->ops && mnt->ops->read_page) {
    struct vfs_vnode vn;
    pc_zero_bytes(&vn, sizeof(vn));
    vn.mnt = mnt;
    vn.ino = obj->pc_file_key ? obj->pc_file_key : (uint64_t)obj->ext2_ino;
    vn.size = obj->size;
    int rc = mnt->ops->read_page(mnt, &vn, off, kbuf);
    return rc < 0 ? rc : 0;
  }
  if (obj->kind == VM_OBJ_FILE && obj->file_start_cluster) {
    uint32_t fsz = (uint32_t)obj->size;
    if (off >= fsz)
      return 0;
    return fat16_pcache_read_page(obj->file_start_cluster, fsz, off, kbuf);
  }
  if (obj->kind == VM_OBJ_NFS && obj->nfs_fh_len) {
    return nfs_obj_read_page(obj, off, kbuf);
  }
  return 0;
}

/* Dispatch a single 4 KiB page write from `phys_frame` with NO locks held.
 * Returns 0 on success, or -errno. */
static int pc_backend_write_page(struct vm_object *obj, uint64_t page_idx,
                                 uint64_t phys_frame, uint64_t file_size) {
  uint64_t off = page_idx * FRAME_SIZE;
  if (off >= file_size)
    return 0;
  const void *kbuf = (const void *)phys_to_virt(phys_frame);

  struct vfs_mount *mnt = obj->pc_mnt;
  if (!mnt && obj->kind == VM_OBJ_EXT2)
    mnt = ext2v_ext_mount();
  if (mnt && mnt->ops && mnt->ops->write_page) {
    struct vfs_vnode vn;
    pc_zero_bytes(&vn, sizeof(vn));
    vn.mnt = mnt;
    vn.ino = obj->pc_file_key ? obj->pc_file_key : (uint64_t)obj->ext2_ino;
    vn.size = file_size;
    int rc = mnt->ops->write_page(mnt, &vn, off, kbuf);
    return rc < 0 ? rc : 0;
  }
  if (obj->kind == VM_OBJ_FILE && obj->file_start_cluster) {
    return fat16_pcache_write_page(obj->file_start_cluster,
                                   (uint32_t)file_size, off, kbuf);
  }
  return -EROFS;
}

/* Ensure `obj` has frames[] & pc_meta[] capacity >= min_frames.
 * MUST be called with NO pcache_lock held. */
static int pc_ensure_obj_cap(struct vm_object *obj, uint64_t page_idx) {
  if (page_idx + 1 > (uint64_t)(VM_OBJ_MAX_BYTES / FRAME_SIZE))
    return -EFBIG;
  int need = (int)(page_idx + 1);
  return vm_object_grow_cap(obj, need, 1);
}

/* Acquire page `page_idx` into obj->frames[page_idx], handling PC_BUSY
 * coalescing cleanly without holding pcache_lock across waits or disk I/O.
 * If pin_out != 0, increments PC_PIN_ONE before dropping pcache_lock. */
static int pc_get_or_fill_page(struct vm_object *obj, uint64_t page_idx,
                               int pin_page, int mark_dirty_after,
                               int skip_disk_read, uint64_t *phys_out,
                               int *was_hit_out) {
  if (was_hit_out)
    *was_hit_out = 0;
  if (!obj || !pc_ready)
    return -EINVAL;
  int rc = 0;
  if (page_idx >= (uint64_t)__atomic_load_n(&obj->nr_frames, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&obj->pc_meta, __ATOMIC_ACQUIRE) == 0) {
    rc = pc_ensure_obj_cap(obj, page_idx);
    if (rc != 0)
      return rc;
  }

  uint32_t spin = 0;
  for (;;) {
    spinlock_acquire(&pcache_lock);
    if (!obj->used || page_idx >= (uint64_t)obj->nr_frames || !obj->pc_meta) {
      spinlock_release(&pcache_lock);
      rc = pc_ensure_obj_cap(obj, page_idx);
      if (rc != 0)
        return rc;
      continue;
    }
    uint32_t m = obj->pc_meta[page_idx];
    if (m & PC_PAGE_BUSY) {
      st_busy_waits++;
      spinlock_release(&pcache_lock);
      pc_busy_pause(spin++);
      continue;
    }
    uint64_t fr = obj->frames[page_idx];
    if (fr && (m & PC_PAGE_PRESENT)) {
      m |= PC_PAGE_REF;
      if (mark_dirty_after && !(m & PC_PAGE_DIRTY)) {
        m |= PC_PAGE_DIRTY;
        obj->pc_dirty_pages++;
      }
      if (pin_page)
        m += PC_PIN_ONE;
      obj->pc_meta[page_idx] = m;
      st_hits++;
      spinlock_release(&pcache_lock);
      if (was_hit_out)
        *was_hit_out = 1;
      if (phys_out)
        *phys_out = fr;
      return 0;
    }
    spinlock_release(&pcache_lock);

    /* Cache miss: allocate frame WITHOUT holding pcache_lock! */
    uint64_t new_fr = frame_alloc_zeroed();
    if (!new_fr)
      return -ENOMEM;

    spinlock_acquire(&pcache_lock);
    if (!obj->used || page_idx >= (uint64_t)obj->nr_frames || !obj->pc_meta) {
      spinlock_release(&pcache_lock);
      frame_free(new_fr);
      rc = pc_ensure_obj_cap(obj, page_idx);
      if (rc != 0)
        return rc;
      continue;
    }
    m = obj->pc_meta[page_idx];
    if (m & PC_PAGE_BUSY) {
      st_busy_waits++;
      spinlock_release(&pcache_lock);
      frame_free(new_fr);
      pc_busy_pause(spin++);
      continue;
    }
    if (obj->frames[page_idx] && (m & PC_PAGE_PRESENT)) {
      /* Peer filled it while we allocated! */
      uint64_t peer = obj->frames[page_idx];
      m |= PC_PAGE_REF;
      if (mark_dirty_after && !(m & PC_PAGE_DIRTY)) {
        m |= PC_PAGE_DIRTY;
        obj->pc_dirty_pages++;
      }
      if (pin_page)
        m += PC_PIN_ONE;
      obj->pc_meta[page_idx] = m;
      st_hits++;
      spinlock_release(&pcache_lock);
      frame_free(new_fr);
      if (was_hit_out)
        *was_hit_out = 1;
      if (phys_out)
        *phys_out = peer;
      return 0;
    }

    /* Claim PC_BUSY ownership for this page fill. */
    obj->frames[page_idx] = new_fr;
    obj->pc_meta[page_idx] = PC_PAGE_BUSY;
    st_misses++;
    spinlock_release(&pcache_lock);

    int io_rc = 0;
    if (!skip_disk_read) {
      io_rc = pc_backend_read_page(obj, page_idx, new_fr);
      if (io_rc == 0)
        __builtin___clear_cache((char *)phys_to_virt(new_fr),
                                (char *)phys_to_virt(new_fr) + FRAME_SIZE);
    }

    spinlock_acquire(&pcache_lock);
    if (io_rc != 0) {
      obj->frames[page_idx] = 0;
      obj->pc_meta[page_idx] = PC_PAGE_ERROR;
      spinlock_release(&pcache_lock);
      frame_free(new_fr);
      return io_rc;
    }
    uint32_t pub = PC_PAGE_PRESENT | PC_PAGE_REF;
    if (mark_dirty_after) {
      pub |= PC_PAGE_DIRTY;
      obj->pc_dirty_pages++;
    }
    if (pin_page)
      pub += PC_PIN_ONE;
    obj->pc_meta[page_idx] = pub;
    spinlock_release(&pcache_lock);
    if (phys_out)
      *phys_out = new_fr;
    return 0;
  }
}

/* ---- public lifecycle --------------------------------------------------- */

void pcache_init(void) {
  if (pc_ready)
    return;

  if (!pc_slots) {
    uint64_t sp = frame_alloc_contig((int)PCACHE_SLOTS_FRAMES);
    pc_slots = sp ? (struct pcache_slot *)phys_to_virt(sp) : 0;
  }
  if (!pc_buckets) {
    uint64_t bp = frame_alloc_contig((int)PCACHE_BUCKETS_FRAMES);
    pc_buckets = bp ? (uint32_t *)phys_to_virt(bp) : 0;
  }
  if (!pc_slots || !pc_buckets) {
    uart_puts("[PCACHE] frame-pool table allocation failed; cache disabled\n");
    return;
  }

  spinlock_init(&pcache_lock);
  lock_register(&pcache_lock, "pcache_lock", LOCK_RANK_PCACHE,
                LOCK_CLASS_PROCESS);

  for (uint32_t i = 0; i < PCACHE_BUCKETS; i++)
    pc_buckets[i] = PCACHE_NIL;
  for (uint32_t i = 0; i < PCACHE_MAX_ENTRIES; i++) {
    pc_slots[i].used = 0;
    pc_slots[i].hold = 0;
    pc_slots[i].mount_id = 0;
    pc_slots[i].file_key = 0;
    pc_slots[i].obj = 0;
    pc_slots[i].next = (i + 1u < PCACHE_MAX_ENTRIES) ? (i + 1u) : PCACHE_NIL;
  }
  pc_free_head = 0;
  pc_evict_slot = 0;
  pc_evict_pidx = 0;
  st_objects = 0;
  st_hits = 0;
  st_misses = 0;
  st_busy_waits = 0;
  st_writebacks = 0;
  st_evictions = 0;
  st_invalidations = 0;
  st_hit_sectors = 0;

  __atomic_store_n(&pc_ready, 1, __ATOMIC_RELEASE);
}

int pcache_is_ready(void) {
  return __atomic_load_n(&pc_ready, __ATOMIC_ACQUIRE);
}

void pcache_lock_acquire(void) {
  if (!pcache_is_ready())
    return;
  spinlock_acquire(&pcache_lock);
}

void pcache_lock_release(void) {
  if (!pcache_is_ready())
    return;
  spinlock_release(&pcache_lock);
}

uint32_t pcache_mount_id(struct vfs_mount *mnt) {
  if (!mnt)
    return PCACHE_DOM_NONE;
  if (mnt->ops == fat16_get_vfs_ops())
    return PCACHE_DOM_FAT16;
  return PCACHE_DOM_VFS_BASE + (uint32_t)mnt->id;
}

/* Reclaim one idle, clean, unreferenced page-cache slot (refs == 1, hold == 0,
 * zero dirty/busy/pinned pages) when pc_free_head == PCACHE_NIL so touching
 * >PCACHE_MAX_ENTRIES (4096) unique files over long uptime never permanently
 * breaks mmap/exec.  Pass 0 prefers unreferenced slots (clearing PC_PAGE_REF
 * as second-chance clock); Pass 1 evicts the first clean idle slot.
 * Called with NO spinlocks held; lock order stays pcache_lock -> vm_lock. */
static int pc_reclaim_one_slot(void) {
  if (!pc_ready || lock_audit_in_irq())
    return 0;

  for (int pass = 0; pass < 2; pass++) {
    uint32_t scanned = 0;
    while (scanned < PCACHE_MAX_ENTRIES) {
      struct vm_object *victim = 0;
      spinlock_acquire(&pcache_lock);
      uint32_t chunk = PCACHE_MAX_ENTRIES - scanned;
      if (chunk > 64u)
        chunk = 64u;
      for (uint32_t step = 0; step < chunk; step++, scanned++) {
        uint32_t s = pc_slot_reclaim_hand;
        pc_slot_reclaim_hand = (s + 1u) % PCACHE_MAX_ENTRIES;
        if (!pc_slots[s].used || pc_slots[s].hold > 0)
          continue;
        struct vm_object *obj = pc_slots[s].obj;
        if (!obj || !obj->used)
          continue;
        if (obj->pc_dirty_pages != 0)
          continue;
        if (__atomic_load_n(&obj->refs, __ATOMIC_ACQUIRE) > 1)
          continue;

        int blocked = 0;
        int any_ref = 0;
        uint64_t res_cnt = 0;
        if (obj->pc_meta && obj->frames) {
          int nf = obj->nr_frames;
          for (int i = 0; i < nf; i++) {
            uint32_t m = obj->pc_meta[i];
            if ((m & (PC_PAGE_BUSY | PC_PAGE_DIRTY)) || (m & PC_PIN_MASK) != 0) {
              blocked = 1;
              break;
            }
            if (obj->frames[i]) {
              res_cnt++;
              if (m & PC_PAGE_REF)
                any_ref = 1;
            }
          }
        }
        if (blocked)
          continue;
        if (pass == 0 && any_ref) {
          /* Second-chance clock: clear PC_PAGE_REF and keep looking for a
             colder idle slot first. */
          int nf = obj->nr_frames;
          for (int i = 0; i < nf; i++)
            obj->pc_meta[i] &= ~PC_PAGE_REF;
          continue;
        }

        /* Unlink and reclaim slot `s`. */
        uint32_t b = pc_bucket_of(pc_slots[s].mount_id, pc_slots[s].file_key);
        uint32_t prev = PCACHE_NIL;
        uint32_t cur = pc_buckets[b];
        while (cur != PCACHE_NIL) {
          if (cur == s) {
            if (prev == PCACHE_NIL)
              pc_buckets[b] = pc_slots[cur].next;
            else
              pc_slots[prev].next = pc_slots[cur].next;
            break;
          }
          prev = cur;
          cur = pc_slots[cur].next;
        }
        pc_slots[s].used = 0;
        pc_slots[s].hold = 0;
        pc_slots[s].mount_id = 0;
        pc_slots[s].file_key = 0;
        pc_slots[s].obj = 0;
        pc_slots[s].next = pc_free_head;
        pc_free_head = s;
        if (pc_evict_slot == s)
          pc_evict_pidx = 0;
        obj->pc_slot = -1;
        obj->pc_mount_id = 0;
        obj->pc_file_key = 0;
        if (st_objects > 0)
          st_objects--;
        st_evictions += res_cnt;
        victim = obj;
        break;
      }
      spinlock_release(&pcache_lock);
      if (victim) {
        vm_object_unref(victim);
        return 1;
      }
    }
  }
  return 0;
}

struct vm_object *pcache_get(uint32_t mount_id, uint64_t file_key,
                             struct vfs_mount *mnt, uint64_t initial_size,
                             int kind, int create) {
  if (!pc_ready || mount_id == PCACHE_DOM_NONE)
    return 0;

  spinlock_acquire(&pcache_lock);
  uint32_t b = 0, prev = 0;
  uint32_t s = pc_find_slot_locked(mount_id, file_key, &b, &prev);
  if (s != PCACHE_NIL && pc_slots[s].obj && pc_slots[s].obj->used) {
    struct vm_object *hit = pc_slots[s].obj;
    if (mnt && !hit->pc_mnt)
      hit->pc_mnt = mnt;
    pc_slots[s].hold++;
    spinlock_release(&pcache_lock);
    vm_object_ref(hit);
    spinlock_acquire(&pcache_lock);
    if (pc_slots[s].hold > 0)
      pc_slots[s].hold--;
    spinlock_release(&pcache_lock);
    return hit;
  }
  spinlock_release(&pcache_lock);

  if (!create)
    return 0;

  /* Create candidate vm_object BEFORE pcache_lock (vm_object_create takes
     vm_lock and allocates frame arrays). */
  struct vm_object *cand = vm_object_create(kind, initial_size);
  if (!cand && pc_reclaim_one_slot())
    cand = vm_object_create(kind, initial_size);
  if (!cand)
    return 0;
  if (vm_object_grow_cap(cand, (int)((initial_size + FRAME_SIZE - 1u) / FRAME_SIZE),
                         1) != 0) {
    vm_object_unref(cand);
    return 0;
  }
  cand->pc_mount_id = mount_id;
  cand->pc_file_key = file_key;
  cand->pc_mnt = mnt;
  if (kind == VM_OBJ_EXT2)
    cand->ext2_ino = (uint32_t)file_key;
  else if (kind == VM_OBJ_FILE)
    cand->file_start_cluster = (uint16_t)file_key;

  /* Take the pcache table's ref BEFORE publishing cand into pc_slots so
     cand->refs == 2 atomically as soon as any peer can observe it. */
  vm_object_ref(cand);

  for (int attempt = 0; attempt < 4; attempt++) {
    spinlock_acquire(&pcache_lock);
    s = pc_find_slot_locked(mount_id, file_key, &b, &prev);
    if (s != PCACHE_NIL && pc_slots[s].obj && pc_slots[s].obj->used) {
      struct vm_object *peer = pc_slots[s].obj;
      if (mnt && !peer->pc_mnt)
        peer->pc_mnt = mnt;
      pc_slots[s].hold++;
      spinlock_release(&pcache_lock);
      vm_object_ref(peer);
      spinlock_acquire(&pcache_lock);
      if (pc_slots[s].hold > 0)
        pc_slots[s].hold--;
      spinlock_release(&pcache_lock);
      vm_object_unref(cand);
      vm_object_unref(cand);
      return peer;
    }

    uint32_t ns = pc_free_head;
    if (ns == PCACHE_NIL) {
      spinlock_release(&pcache_lock);
      if (attempt < 3 && pc_reclaim_one_slot())
        continue;
      vm_object_unref(cand);
      vm_object_unref(cand);
      return 0;
    }
    pc_free_head = pc_slots[ns].next;
    pc_slots[ns].used = 1;
    pc_slots[ns].hold = 0;
    pc_slots[ns].mount_id = mount_id;
    pc_slots[ns].file_key = file_key;
    pc_slots[ns].obj = cand;
    pc_slots[ns].next = pc_buckets[b];
    pc_buckets[b] = ns;
    cand->pc_slot = (int)ns;
    st_objects++;
    spinlock_release(&pcache_lock);
    return cand;
  }
  vm_object_unref(cand);
  vm_object_unref(cand);
  return 0;
}

struct vm_object *pcache_lookup(uint32_t mount_id, uint64_t file_key) {
  return pcache_get(mount_id, file_key, 0, 0, 0, 0);
}

int pcache_lookup_size(uint32_t mount_id, uint64_t file_key, uint64_t *size_out) {
  if (!pc_ready || mount_id == PCACHE_DOM_NONE)
    return -1;
  spinlock_acquire(&pcache_lock);
  uint32_t b = 0, prev = 0;
  uint32_t s = pc_find_slot_locked(mount_id, file_key, &b, &prev);
  if (s == PCACHE_NIL || !pc_slots[s].obj || !pc_slots[s].obj->used) {
    spinlock_release(&pcache_lock);
    return -1;
  }
  uint64_t sz = __atomic_load_n(&pc_slots[s].obj->size, __ATOMIC_ACQUIRE);
  spinlock_release(&pcache_lock);
  if (size_out)
    *size_out = sz;
  return 0;
}

uint64_t pcache_obj_size(struct vm_object *obj) {
  if (!obj || !obj->used)
    return 0;
  return __atomic_load_n(&obj->size, __ATOMIC_ACQUIRE);
}

int pcache_fault_page(struct vm_object *obj, uint64_t page_idx, int for_write,
                      uint64_t *phys_out) {
  return pc_get_or_fill_page(obj, page_idx, 1 /* pin */, for_write, 0,
                             phys_out, 0);
}

void pcache_unpin_page(struct vm_object *obj, uint64_t page_idx) {
  if (!pc_ready || !obj)
    return;
  spinlock_acquire(&pcache_lock);
  if (obj->used && page_idx < (uint64_t)obj->nr_frames && obj->pc_meta) {
    uint32_t m = obj->pc_meta[page_idx];
    if ((m & PC_PIN_MASK) >= PC_PIN_ONE)
      obj->pc_meta[page_idx] = m - PC_PIN_ONE;
  }
  spinlock_release(&pcache_lock);
}

int pcache_pin_resident_batch(struct vm_object *obj, uint64_t start_pidx,
                              uint32_t count, uint32_t skip_idx,
                              uint64_t *out_phys) {
  if (!out_phys || count == 0)
    return 0;
  for (uint32_t k = 0; k < count; k++)
    out_phys[k] = 0;
  if (!pc_ready || !obj)
    return 0;
  int pinned = 0;
  spinlock_acquire(&pcache_lock);
  if (obj->used && obj->frames && obj->pc_meta) {
    uint64_t nf = (uint64_t)obj->nr_frames;
    for (uint32_t k = 0; k < count; k++) {
      if (k == skip_idx)
        continue;
      uint64_t pidx = start_pidx + (uint64_t)k;
      if (pidx >= nf)
        break;
      uint32_t m = obj->pc_meta[pidx];
      uint64_t fr = obj->frames[pidx];
      if (!fr || !(m & PC_PAGE_PRESENT) || (m & PC_PAGE_BUSY))
        continue;
      if ((m & PC_PIN_MASK) == PC_PIN_MASK)
        continue;
      obj->pc_meta[pidx] = (m | PC_PAGE_REF) + PC_PIN_ONE;
      out_phys[k] = fr;
      pinned++;
    }
  }
  spinlock_release(&pcache_lock);
  return pinned;
}

void pcache_unpin_batch(struct vm_object *obj, uint64_t start_pidx,
                        uint32_t count, const uint64_t *phys,
                        uint64_t extra_pidx) {
  if (!pc_ready || !obj)
    return;
  spinlock_acquire(&pcache_lock);
  if (obj->used && obj->pc_meta) {
    uint64_t nf = (uint64_t)obj->nr_frames;
    if (extra_pidx < nf) {
      uint32_t m = obj->pc_meta[extra_pidx];
      if ((m & PC_PIN_MASK) >= PC_PIN_ONE)
        obj->pc_meta[extra_pidx] = m - PC_PIN_ONE;
    }
    if (phys) {
      for (uint32_t k = 0; k < count; k++) {
        if (!phys[k])
          continue;
        uint64_t pidx = start_pidx + (uint64_t)k;
        if (pidx >= nf)
          break;
        uint32_t m = obj->pc_meta[pidx];
        if ((m & PC_PIN_MASK) >= PC_PIN_ONE)
          obj->pc_meta[pidx] = m - PC_PIN_ONE;
      }
    }
  }
  spinlock_release(&pcache_lock);
}

int pcache_read_page(struct vm_object *obj, uint64_t page_idx, uint64_t *phys_out) {
  return pc_get_or_fill_page(obj, page_idx, 0 /* no pin */, 0, 0, phys_out, 0);
}

int64_t pcache_read(struct vm_object *obj, uint64_t offset, void *buf, uint64_t len) {
  if (!pc_ready || !obj || !obj->used)
    return -EINVAL;
  if (len == 0)
    return 0;
  if (!buf)
    return -EFAULT;

  uint64_t fsz = pcache_obj_size(obj);
  if (offset >= fsz)
    return 0;
  uint64_t avail = fsz - offset;
  uint64_t want = len < avail ? len : avail;

  uint8_t *dst = (uint8_t *)buf;
  uint64_t done = 0;
  while (done < want) {
    uint64_t cur = offset + done;
    uint64_t pidx = cur / FRAME_SIZE;
    uint64_t pg_off = cur & (FRAME_SIZE - 1u);
    uint64_t chunk = FRAME_SIZE - pg_off;
    if (chunk > want - done)
      chunk = want - done;

    uint64_t fr = 0;
    int was_hit = 0;
    int rc = pc_get_or_fill_page(obj, pidx, 1 /* pin */, 0, 0, &fr, &was_hit);
    if (rc != 0)
      return done > 0 ? (int64_t)done : (int64_t)rc;
    if (was_hit)
      __atomic_fetch_add(&st_hit_sectors, (chunk + 511u) / 512u,
                         __ATOMIC_RELAXED);

    pc_copy_bytes(dst + done, (const uint8_t *)phys_to_virt(fr) + pg_off, chunk);
    pcache_unpin_page(obj, pidx);
    done += chunk;
  }
  return (int64_t)done;
}

int64_t pcache_write(struct vm_object *obj, uint64_t offset, const void *buf,
                     uint64_t len) {
  if (!pc_ready || !obj || !obj->used)
    return -EINVAL;
  if (len == 0)
    return 0;
  if (!buf)
    return -EFAULT;
  if (offset > VM_OBJ_MAX_BYTES || len > VM_OBJ_MAX_BYTES - offset)
    return -EFBIG;

  const uint8_t *src = (const uint8_t *)buf;
  uint64_t done = 0;
  while (done < len) {
    uint64_t cur = offset + done;
    uint64_t pidx = cur / FRAME_SIZE;
    uint64_t pg_off = cur & (FRAME_SIZE - 1u);
    uint64_t chunk = FRAME_SIZE - pg_off;
    if (chunk > len - done)
      chunk = len - done;

    uint64_t cur_sz = pcache_obj_size(obj);
    /* Whole-page overwrite or write entirely beyond current EOF skips disk RMW. */
    int skip_rmw = ((pg_off == 0 && chunk == FRAME_SIZE) ||
                    (pidx * FRAME_SIZE >= cur_sz));

    uint64_t fr = 0;
    int rc = pc_get_or_fill_page(obj, pidx, 1 /* pin */, 1 /* dirty */,
                                 skip_rmw, &fr, 0);
    if (rc != 0)
      return done > 0 ? (int64_t)done : (int64_t)rc;

    pc_copy_bytes((uint8_t *)phys_to_virt(fr) + pg_off, src + done, chunk);

    /* Ensure obj->size advances coherently before releasing pin. */
    uint64_t new_end = cur + chunk;
    if (new_end > pcache_obj_size(obj))
      vm_object_set_size(obj, new_end);

    pcache_unpin_page(obj, pidx);
    done += chunk;
  }
  return (int64_t)done;
}

void pcache_mark_dirty(struct vm_object *obj, uint64_t page_idx) {
  if (!pc_ready || !obj)
    return;
  spinlock_acquire(&pcache_lock);
  if (obj->used && page_idx < (uint64_t)obj->nr_frames && obj->pc_meta) {
    uint32_t m = obj->pc_meta[page_idx];
    if (m & PC_PAGE_PRESENT) {
      if (!(m & PC_PAGE_DIRTY))
        obj->pc_dirty_pages++;
      obj->pc_meta[page_idx] = m | PC_PAGE_DIRTY | PC_PAGE_REF;
    }
  }
  spinlock_release(&pcache_lock);
}

int pcache_page_is_dirty(struct vm_object *obj, uint64_t page_idx) {
  if (!pc_ready || !obj)
    return 0;
  int d = 0;
  spinlock_acquire(&pcache_lock);
  if (obj->used && page_idx < (uint64_t)obj->nr_frames && obj->pc_meta)
    d = (obj->pc_meta[page_idx] & PC_PAGE_DIRTY) != 0;
  spinlock_release(&pcache_lock);
  return d;
}

uint64_t pcache_dirty_count(struct vm_object *obj) {
  if (!pc_ready || !obj)
    return 0;
  spinlock_acquire(&pcache_lock);
  uint64_t d = obj->used ? obj->pc_dirty_pages : 0;
  spinlock_release(&pcache_lock);
  return d;
}

int pcache_sync_range(struct vm_object *obj, uint64_t off, uint64_t len) {
  if (!pc_ready || !obj || !obj->used)
    return 0;

  uint64_t cur_sz = pcache_obj_size(obj);
  uint64_t start_pg = off / FRAME_SIZE;
  uint64_t end_pg = 0;
  if (len == 0) {
    end_pg = (uint64_t)obj->nr_frames;
  } else {
    uint64_t end_byte = off + len;
    if (end_byte < off)
      end_byte = (uint64_t)obj->nr_frames * FRAME_SIZE;
    end_pg = (end_byte + FRAME_SIZE - 1u) / FRAME_SIZE;
  }

  int first_err = 0;
  for (uint64_t pidx = start_pg; pidx < end_pg; pidx++) {
    uint64_t fr = 0;
    uint32_t spin = 0;
    for (;;) {
      spinlock_acquire(&pcache_lock);
      if (!obj->used || pidx >= (uint64_t)obj->nr_frames || !obj->pc_meta) {
        spinlock_release(&pcache_lock);
        fr = 0;
        break;
      }
      uint32_t m = obj->pc_meta[pidx];
      if (!(m & PC_PAGE_DIRTY)) {
        spinlock_release(&pcache_lock);
        fr = 0;
        break;
      }
      if (m & PC_PAGE_BUSY) {
        spinlock_release(&pcache_lock);
        pc_busy_pause(spin++);
        continue;
      }
      fr = obj->frames[pidx];
      if (!fr || !(m & PC_PAGE_PRESENT)) {
        if (m & PC_PAGE_DIRTY) {
          obj->pc_meta[pidx] = m & ~PC_PAGE_DIRTY;
          if (obj->pc_dirty_pages > 0)
            obj->pc_dirty_pages--;
        }
        spinlock_release(&pcache_lock);
        fr = 0;
        break;
      }
      /* Hold PC_PAGE_BUSY while write-protecting MAP_SHARED PTEs and
         writing back to disk. Clear PC_PAGE_DIRTY AFTER wrprotect? No: if
         we clear dirty AFTER wrprotect (before write_page), any store BEFORE
         wrprotect is flushed by write_page, and any store AFTER wrprotect
         faults and re-sets PC_PAGE_DIRTY! */
      obj->pc_meta[pidx] = m | PC_PAGE_BUSY;
      spinlock_release(&pcache_lock);
      break;
    }
    if (!fr)
      continue;

    /* Downgrade MAP_SHARED writable PTEs back to read-only so future stores
       after writeback fault and mark PC_PAGE_DIRTY again. */
    vm_object_wrprotect_page(obj, pidx * FRAME_SIZE, fr);

    spinlock_acquire(&pcache_lock);
    if (obj->used && pidx < (uint64_t)obj->nr_frames && obj->pc_meta &&
        (obj->pc_meta[pidx] & PC_PAGE_DIRTY)) {
      obj->pc_meta[pidx] &= ~PC_PAGE_DIRTY;
      if (obj->pc_dirty_pages > 0)
        obj->pc_dirty_pages--;
    }
    cur_sz = obj->size;
    spinlock_release(&pcache_lock);

    int wrc = pc_backend_write_page(obj, pidx, fr, cur_sz);

    spinlock_acquire(&pcache_lock);
    if (obj->used && pidx < (uint64_t)obj->nr_frames && obj->pc_meta) {
      if (wrc != 0) {
        /* Restore dirty bit on writeback failure so data is not lost. */
        if (!(obj->pc_meta[pidx] & PC_PAGE_DIRTY)) {
          obj->pc_meta[pidx] |= PC_PAGE_DIRTY;
          obj->pc_dirty_pages++;
        }
        if (first_err == 0)
          first_err = wrc;
      } else {
        st_writebacks++;
      }
      obj->pc_meta[pidx] &= ~PC_PAGE_BUSY;
    }
    spinlock_release(&pcache_lock);
  }
  return first_err;
}

int pcache_sync(struct vm_object *obj) {
  return pcache_sync_range(obj, 0, 0);
}

int pcache_sync_mount(uint32_t mount_id) {
  if (!pc_ready)
    return 0;
  int rc = 0;
  for (uint32_t i = 0; i < PCACHE_MAX_ENTRIES; i++) {
    spinlock_acquire(&pcache_lock);
    struct vm_object *obj = 0;
    if (pc_slots[i].used && pc_slots[i].mount_id == mount_id &&
        pc_slots[i].obj && pc_slots[i].obj->used &&
        pc_slots[i].obj->pc_dirty_pages > 0) {
      obj = pc_slots[i].obj;
    }
    spinlock_release(&pcache_lock);
    if (obj) {
      vm_object_ref(obj);
      if (obj->used) {
        int r = pcache_sync(obj);
        if (r != 0 && rc == 0)
          rc = r;
      }
      vm_object_unref(obj);
    }
  }
  return rc;
}

int pcache_sync_all(void) {
  if (!pc_ready)
    return 0;
  int rc = 0;
  for (uint32_t i = 0; i < PCACHE_MAX_ENTRIES; i++) {
    spinlock_acquire(&pcache_lock);
    struct vm_object *obj = 0;
    if (pc_slots[i].used && pc_slots[i].obj && pc_slots[i].obj->used &&
        pc_slots[i].obj->pc_dirty_pages > 0) {
      obj = pc_slots[i].obj;
    }
    spinlock_release(&pcache_lock);
    if (obj) {
      vm_object_ref(obj);
      if (obj->used) {
        int r = pcache_sync(obj);
        if (r != 0 && rc == 0)
          rc = r;
      }
      vm_object_unref(obj);
    }
  }
  return rc;
}

int pcache_truncate(struct vm_object *obj, uint64_t new_size) {
  if (!pc_ready || !obj || !obj->used)
    return -EINVAL;
  if (new_size > VM_OBJ_MAX_BYTES)
    return -EFBIG;

  uint64_t old_sz = pcache_obj_size(obj);
  uint64_t new_nf = (new_size + FRAME_SIZE - 1u) / FRAME_SIZE;

  /* Wait for any PC_BUSY or pinned pages at or beyond new_nf (and the partial
     tail page if shrinking within a page) before tearing them down. */
  uint32_t spin = 0;
  for (;;) {
    int busy = 0;
    spinlock_acquire(&pcache_lock);
    if (!obj->used) {
      spinlock_release(&pcache_lock);
      return -EINVAL;
    }
    uint64_t old_nf = (uint64_t)obj->nr_frames;
    uint64_t check_lo = (new_size < old_sz && (new_size & (FRAME_SIZE - 1u)))
                            ? (new_size / FRAME_SIZE)
                            : new_nf;
    if (obj->pc_meta) {
      for (uint64_t i = check_lo; i < old_nf; i++) {
        uint32_t m = obj->pc_meta[i];
        if ((m & PC_PAGE_BUSY) || (m & PC_PIN_MASK) != 0) {
          busy = 1;
          break;
        }
      }
      if (!busy) {
        /* If shrinking inside a page, zero the partial tail bytes cleanly. */
        if (new_size < old_sz && (new_size & (FRAME_SIZE - 1u))) {
          uint64_t tp = new_size / FRAME_SIZE;
          if (tp < old_nf && obj->frames[tp] &&
              (obj->pc_meta[tp] & PC_PAGE_PRESENT)) {
            uint64_t tail_off = new_size & (FRAME_SIZE - 1u);
            pc_zero_bytes((uint8_t *)phys_to_virt(obj->frames[tp]) + tail_off,
                          FRAME_SIZE - tail_off);
            if (!(obj->pc_meta[tp] & PC_PAGE_DIRTY)) {
              obj->pc_meta[tp] |= PC_PAGE_DIRTY;
              obj->pc_dirty_pages++;
            }
          }
        }
        /* Clear dirty/present metadata for dropped tail pages. */
        for (uint64_t i = new_nf; i < old_nf; i++) {
          if (obj->pc_meta[i] & PC_PAGE_DIRTY) {
            if (obj->pc_dirty_pages > 0)
              obj->pc_dirty_pages--;
          }
          obj->pc_meta[i] = 0;
        }
      }
    }
    spinlock_release(&pcache_lock);
    if (!busy)
      break;
    pc_busy_pause(spin++);
  }

  /* Unmap PTEs past new_size, TLB-shootdown, resize/free frames under vm_lock. */
  return vm_object_truncate(obj, new_size);
}

uint64_t pcache_invalidate_obj(struct vm_object *obj, int force_drop_dirty) {
  if (!pc_ready || !obj)
    return 0;

  uint64_t dropped = 0;
  uint64_t unlinked_obj = 0;

  spinlock_acquire(&pcache_lock);
  if (!obj->used) {
    spinlock_release(&pcache_lock);
    return 0;
  }

  /* If object is unlinked / idle (only pcache holds ref), unlink its slot. */
  int slot = obj->pc_slot;
  int idle = (__atomic_load_n(&obj->refs, __ATOMIC_ACQUIRE) <= 1);
  if (idle && slot >= 0 && slot < (int)PCACHE_MAX_ENTRIES &&
      pc_slots[slot].used && pc_slots[slot].obj == obj &&
      pc_slots[slot].hold == 0) {
    /* Wait? No spin-wait under lock: skip if any page is PC_BUSY or pinned. */
    int busy = 0;
    if (obj->pc_meta) {
      for (int i = 0; i < obj->nr_frames; i++) {
        uint32_t m = obj->pc_meta[i];
        if ((m & PC_PAGE_BUSY) || (m & PC_PIN_MASK) != 0) {
          busy = 1;
          break;
        }
        if ((m & PC_PAGE_DIRTY) && !force_drop_dirty) {
          busy = 1;
          break;
        }
      }
    }
    if (!busy) {
      uint32_t b = pc_bucket_of(pc_slots[slot].mount_id, pc_slots[slot].file_key);
      uint32_t prev = PCACHE_NIL;
      uint32_t cur = pc_buckets[b];
      while (cur != PCACHE_NIL) {
        if (cur == (uint32_t)slot) {
          if (prev == PCACHE_NIL)
            pc_buckets[b] = pc_slots[cur].next;
          else
            pc_slots[prev].next = pc_slots[cur].next;
          break;
        }
        prev = cur;
        cur = pc_slots[cur].next;
      }
      pc_slots[slot].used = 0;
      pc_slots[slot].obj = 0;
      pc_slots[slot].next = pc_free_head;
      pc_free_head = (uint32_t)slot;
      obj->pc_slot = -1;
      if (st_objects > 0)
        st_objects--;
      unlinked_obj = 1;
      dropped = (uint64_t)obj->nr_frames;
      st_invalidations += dropped;
    }
  }
  spinlock_release(&pcache_lock);

  if (unlinked_obj) {
    vm_object_unref(obj);
    return dropped;
  }

  /* Object still has external references: drop only clean unmapped pages. */
  uint32_t nf = (uint32_t)__atomic_load_n(&obj->nr_frames, __ATOMIC_ACQUIRE);
  for (uint32_t pidx = 0; pidx < nf; pidx++) {
    spinlock_acquire(&pcache_lock);
    if (!obj->used || pidx >= (uint32_t)obj->nr_frames || !obj->pc_meta) {
      spinlock_release(&pcache_lock);
      break;
    }
    uint32_t m = obj->pc_meta[pidx];
    uint64_t fr = obj->frames[pidx];
    if (!fr || !(m & PC_PAGE_PRESENT) || (m & PC_PAGE_BUSY) ||
        (m & PC_PIN_MASK) != 0 ||
        ((m & PC_PAGE_DIRTY) && !force_drop_dirty)) {
      spinlock_release(&pcache_lock);
      continue;
    }
    obj->pc_meta[pidx] = m | PC_PAGE_BUSY;
    spinlock_release(&pcache_lock);

    int mapped = vm_object_page_is_mapped(obj, (uint64_t)pidx * FRAME_SIZE, fr);

    spinlock_acquire(&pcache_lock);
    if (!obj->used || pidx >= (uint32_t)obj->nr_frames || !obj->pc_meta) {
      spinlock_release(&pcache_lock);
      break;
    }
    if (mapped) {
      obj->pc_meta[pidx] &= ~PC_PAGE_BUSY;
      spinlock_release(&pcache_lock);
      continue;
    }
    if (obj->pc_meta[pidx] & PC_PAGE_DIRTY) {
      if (obj->pc_dirty_pages > 0)
        obj->pc_dirty_pages--;
    }
    obj->frames[pidx] = 0;
    obj->pc_meta[pidx] = 0;
    st_invalidations++;
    spinlock_release(&pcache_lock);
    frame_free(fr);
    dropped++;
  }
  return dropped;
}

uint64_t pcache_invalidate_mount(uint32_t mount_id, int force_drop_dirty) {
  if (!pc_ready)
    return 0;
  uint64_t dropped = 0;
  for (uint32_t i = 0; i < PCACHE_MAX_ENTRIES; i++) {
    spinlock_acquire(&pcache_lock);
    struct vm_object *obj = 0;
    if (pc_slots[i].used && pc_slots[i].mount_id == mount_id &&
        pc_slots[i].obj && pc_slots[i].obj->used) {
      obj = pc_slots[i].obj;
    }
    spinlock_release(&pcache_lock);
    if (obj)
      dropped += pcache_invalidate_obj(obj, force_drop_dirty);
  }
  return dropped;
}

int pcache_key_in_use(uint32_t mount_id, uint64_t file_key) {
  if (!pc_ready || mount_id == PCACHE_DOM_NONE)
    return 0;
  spinlock_acquire(&pcache_lock);
  uint32_t b = 0, prev = PCACHE_NIL;
  uint32_t s = pc_find_slot_locked(mount_id, file_key, &b, &prev);
  int busy = 0;
  if (s != PCACHE_NIL) {
    struct vm_object *obj = pc_slots[s].obj;
    if (pc_slots[s].hold > 0 ||
        (obj && obj->used && __atomic_load_n(&obj->refs, __ATOMIC_ACQUIRE) > 1))
      busy = 1;
  }
  spinlock_release(&pcache_lock);
  return busy;
}

void pcache_drop_key(uint32_t mount_id, uint64_t file_key, int force_drop_dirty) {
  if (!pc_ready || mount_id == PCACHE_DOM_NONE)
    return;

  struct vm_object *drop_obj = 0;
  uint32_t spin = 0;
  for (;;) {
    spinlock_acquire(&pcache_lock);
    uint32_t b = 0, prev = PCACHE_NIL;
    uint32_t s = pc_find_slot_locked(mount_id, file_key, &b, &prev);
    if (s == PCACHE_NIL) {
      spinlock_release(&pcache_lock);
      return;
    }
    if (pc_slots[s].hold > 0) {
      spinlock_release(&pcache_lock);
      pc_busy_pause(spin++);
      continue;
    }
    if (pc_slots[s].obj && pc_slots[s].obj->used) {
      struct vm_object *obj = pc_slots[s].obj;
      if (__atomic_load_n(&obj->refs, __ATOMIC_ACQUIRE) > 1) {
        /* Live mmap/execve mapping still holds this object: keep pc_slot intact
           so subsequent page faults stay on the page-cache path. */
        spinlock_release(&pcache_lock);
        return;
      }
      if (!force_drop_dirty) {
        int busy = (obj->pc_dirty_pages != 0);
        if (!busy && obj->pc_meta) {
          for (int i = 0; i < obj->nr_frames; i++) {
            uint32_t m = obj->pc_meta[i];
            if ((m & PC_PAGE_BUSY) || (m & PC_PIN_MASK) != 0 ||
                (m & PC_PAGE_DIRTY)) {
              busy = 1;
              break;
            }
          }
        }
        if (busy) {
          spinlock_release(&pcache_lock);
          return;
        }
      }
    }
    if (prev == PCACHE_NIL)
      pc_buckets[b] = pc_slots[s].next;
    else
      pc_slots[prev].next = pc_slots[s].next;

    drop_obj = pc_slots[s].obj;
    pc_slots[s].used = 0;
    pc_slots[s].hold = 0;
    pc_slots[s].mount_id = 0;
    pc_slots[s].file_key = 0;
    pc_slots[s].obj = 0;
    pc_slots[s].next = pc_free_head;
    pc_free_head = s;
    if (st_objects > 0)
      st_objects--;
    if (drop_obj) {
      drop_obj->pc_slot = -1;
      drop_obj->pc_mount_id = 0;
      drop_obj->pc_file_key = 0;
      if (force_drop_dirty && drop_obj->used && drop_obj->pc_meta) {
        for (int i = 0; i < drop_obj->nr_frames; i++)
          drop_obj->pc_meta[i] &= ~PC_PAGE_DIRTY;
        drop_obj->pc_dirty_pages = 0;
      }
      st_invalidations += (uint64_t)drop_obj->nr_frames;
    }
    spinlock_release(&pcache_lock);
    break;
  }

  if (drop_obj)
    vm_object_unref(drop_obj);
}

void pcache_rekey(struct vm_object *obj, uint32_t new_mount_id,
                  uint64_t new_file_key) {
  if (!pc_ready || !obj || new_mount_id == PCACHE_DOM_NONE)
    return;
  spinlock_acquire(&pcache_lock);
  int slot = obj->pc_slot;
  if (obj->used && slot >= 0 && slot < (int)PCACHE_MAX_ENTRIES &&
      pc_slots[slot].used && pc_slots[slot].obj == obj) {
    uint32_t old_b = pc_bucket_of(pc_slots[slot].mount_id, pc_slots[slot].file_key);
    uint32_t prev = PCACHE_NIL;
    uint32_t cur = pc_buckets[old_b];
    while (cur != PCACHE_NIL) {
      if (cur == (uint32_t)slot) {
        if (prev == PCACHE_NIL)
          pc_buckets[old_b] = pc_slots[cur].next;
        else
          pc_slots[prev].next = pc_slots[cur].next;
        break;
      }
      prev = cur;
      cur = pc_slots[cur].next;
    }
    uint32_t new_b = pc_bucket_of(new_mount_id, new_file_key);
    pc_slots[slot].mount_id = new_mount_id;
    pc_slots[slot].file_key = new_file_key;
    pc_slots[slot].next = pc_buckets[new_b];
    pc_buckets[new_b] = (uint32_t)slot;
    obj->pc_mount_id = new_mount_id;
    obj->pc_file_key = new_file_key;
  }
  spinlock_release(&pcache_lock);
}

/* Second-chance clock reclamation over clean, unmapped, unpinned frames.
 * Called from frame.c with NO locks held. */
uint64_t pcache_evict_pages(uint64_t want) {
  if (!pc_ready || want == 0)
    return 0;

  uint64_t evicted = 0;
  /* Bound work to 2 full laps across the slot table so eviction always
     terminates cleanly even when every page is dirty or mapped. */
  uint32_t max_slot_steps = PCACHE_MAX_ENTRIES * 2u;
  uint32_t slot_steps = 0;

  while (evicted < want && slot_steps < max_slot_steps) {
    spinlock_acquire(&pcache_lock);
    uint32_t s = pc_evict_slot;
    if (!pc_slots[s].used || !pc_slots[s].obj || !pc_slots[s].obj->used ||
        !pc_slots[s].obj->frames || !pc_slots[s].obj->pc_meta) {
      pc_evict_slot = (s + 1u) % PCACHE_MAX_ENTRIES;
      pc_evict_pidx = 0;
      slot_steps++;
      spinlock_release(&pcache_lock);
      continue;
    }

    struct vm_object *obj = pc_slots[s].obj;
    uint64_t nf = (uint64_t)obj->nr_frames;
    uint64_t pidx = pc_evict_pidx;
    if (pidx >= nf) {
      /* Sweep finished for this object: if it's idle with 0 resident clean
         or dirty pages left, reap the empty cache shell too so VM_OBJ_MAX
         slots never leak under churn. */
      int has_res = 0;
      for (uint64_t i = 0; i < nf; i++) {
        if (obj->frames[i]) {
          has_res = 1;
          break;
        }
      }
      int can_reap =
          !has_res && obj->pc_dirty_pages == 0 &&
          pc_slots[s].hold == 0 &&
          __atomic_load_n(&obj->refs, __ATOMIC_ACQUIRE) <= 1;
      pc_evict_slot = (s + 1u) % PCACHE_MAX_ENTRIES;
      pc_evict_pidx = 0;
      slot_steps++;
      if (can_reap) {
        uint32_t b = pc_bucket_of(pc_slots[s].mount_id, pc_slots[s].file_key);
        uint32_t prev = PCACHE_NIL;
        uint32_t cur = pc_buckets[b];
        while (cur != PCACHE_NIL) {
          if (cur == s) {
            if (prev == PCACHE_NIL)
              pc_buckets[b] = pc_slots[cur].next;
            else
              pc_slots[prev].next = pc_slots[cur].next;
            break;
          }
          prev = cur;
          cur = pc_slots[cur].next;
        }
        pc_slots[s].used = 0;
        pc_slots[s].obj = 0;
        pc_slots[s].next = pc_free_head;
        pc_free_head = s;
        obj->pc_slot = -1;
        if (st_objects > 0)
          st_objects--;
        spinlock_release(&pcache_lock);
        vm_object_unref(obj);
        continue;
      }
      spinlock_release(&pcache_lock);
      continue;
    }

    uint64_t cand_fr = 0;
    uint64_t cand_pidx = 0;
    int need_map_check = 0;
    uint32_t scan = 0;
    /* Scan a bounded chunk of pages inside this object before advancing. */
    while (pidx < nf && scan < 128u) {
      uint64_t fr = obj->frames[pidx];
      uint32_t m = obj->pc_meta[pidx];
      if (!fr || !(m & PC_PAGE_PRESENT) ||
          (m & (PC_PAGE_DIRTY | PC_PAGE_BUSY)) || (m & PC_PIN_MASK) != 0) {
        pidx++;
        scan++;
        continue;
      }
      if (m & PC_PAGE_REF) {
        /* Second chance: clear ref bit and continue clock hand. */
        obj->pc_meta[pidx] = m & ~PC_PAGE_REF;
        pidx++;
        scan++;
        continue;
      }
      /* Candidate clean unreferenced page! Mark PC_BUSY across potential
         unlocked map check / free. */
      obj->pc_meta[pidx] = m | PC_PAGE_BUSY;
      cand_fr = fr;
      cand_pidx = pidx;
      need_map_check = (__atomic_load_n(&obj->refs, __ATOMIC_ACQUIRE) > 1);
      pidx++;
      break;
    }
    /* Leave pc_evict_slot on `s` when pidx reaches nf so the next iteration
       enters the `pidx >= nf` empty-shell reap path instead of skipping it. */
    pc_evict_pidx = pidx;
    spinlock_release(&pcache_lock);

    if (!cand_fr)
      continue;

    int mapped = 0;
    if (need_map_check)
      mapped = vm_object_page_is_mapped(obj, cand_pidx * FRAME_SIZE, cand_fr);

    uint64_t free_fr = 0;
    spinlock_acquire(&pcache_lock);
    if (obj->used && cand_pidx < (uint64_t)obj->nr_frames && obj->pc_meta &&
        obj->frames[cand_pidx] == cand_fr) {
      uint32_t m = obj->pc_meta[cand_pidx];
      if (mapped || (m & PC_PAGE_DIRTY) || (m & PC_PIN_MASK) != 0) {
        obj->pc_meta[cand_pidx] = (m & ~PC_PAGE_BUSY) | PC_PAGE_REF;
      } else {
        obj->frames[cand_pidx] = 0;
        obj->pc_meta[cand_pidx] = 0;
        free_fr = cand_fr;
        st_evictions++;
      }
    }
    spinlock_release(&pcache_lock);

    if (free_fr) {
      frame_free(free_fr);
      evicted++;
    }
  }
  return evicted;
}

void pcache_get_stats(struct pcache_stats *out) {
  if (!out)
    return;
  out->objects = 0;
  out->resident_pages = 0;
  out->dirty_pages = 0;
  out->hits = 0;
  out->misses = 0;
  out->busy_waits = 0;
  out->writebacks = 0;
  out->evictions = 0;
  out->invalidations = 0;
  if (!pc_ready)
    return;

  spinlock_acquire(&pcache_lock);
  out->objects = st_objects;
  out->hits = st_hits;
  out->misses = st_misses;
  out->busy_waits = st_busy_waits;
  out->writebacks = st_writebacks;
  out->evictions = st_evictions;
  out->invalidations = st_invalidations;
  for (uint32_t i = 0; i < PCACHE_MAX_ENTRIES; i++) {
    if (!pc_slots[i].used || !pc_slots[i].obj || !pc_slots[i].obj->used)
      continue;
    struct vm_object *o = pc_slots[i].obj;
    out->dirty_pages += o->pc_dirty_pages;
    if (o->frames) {
      for (int k = 0; k < o->nr_frames; k++) {
        if (o->frames[k])
          out->resident_pages++;
      }
    }
  }
  spinlock_release(&pcache_lock);
}

uint64_t pcache_get_hit_sectors(void) {
  return pc_ready ? __atomic_load_n(&st_hit_sectors, __ATOMIC_RELAXED) : 0;
}

void pcache_free_meta_arr(uint32_t *meta, int meta_frames) {
  if (!meta)
    return;
  for (int i = 0; i < meta_frames; i++)
    frame_free(virt_to_phys(meta) + (uint64_t)i * FRAME_SIZE);
}
