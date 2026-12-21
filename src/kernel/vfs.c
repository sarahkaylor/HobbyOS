/*
 * vfs.c - Unified Kernel Virtual Filesystem, mount table, cross-mount
 * symlink dispatch, and frame-backed dentry cache.
 */

#include "vfs.h"
#include "vfs_bind.h"
#include "fs.h"
#include "fat16.h"
#include "ext2_vfs.h"
#include "tmpfs.h"
#include "nfs.h"
#include "process.h"
#include "frame.h"
#include "lock.h"
#include "kline.h"
#include "errno.h"

extern struct process *current_process(void);
extern uint64_t hb_clock_realtime_ms(void);

extern const struct vfs_fs_ops *fat16_get_vfs_ops(void);
extern const struct vfs_fs_ops *tmpfs_get_vfs_ops(void);

/* Linux O_* flag bits used by VFS open fast-paths */
#define VFS_O_CREAT    0x40
#define VFS_O_TRUNC    0x200
#define VFS_O_NOFOLLOW 0x20000

/* ==================================================================== */
/* small freestanding string helpers                                    */
/* ==================================================================== */

static int v_strlen(const char *s) {
  int n = 0;
  while (s[n]) n++;
  return n;
}

static void v_strcpy(char *dst, int cap, const char *src) {
  if (!dst || cap <= 0) return;
  int i = 0;
  if (src) {
    while (src[i] && i < cap - 1) {
      dst[i] = src[i];
      i++;
    }
  }
  dst[i] = '\0';
}

static int v_tolower(int c) {
  return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}

static int v_streq(const char *a, const char *b, int ci) {
  int i = 0;
  while (a[i] && b[i]) {
    int ca = (unsigned char)a[i];
    int cb = (unsigned char)b[i];
    if (ci) {
      ca = v_tolower(ca);
      cb = v_tolower(cb);
    }
    if (ca != cb) return 0;
    i++;
  }
  return a[i] == b[i];
}

static int v_contains_inject(const char *rel) {
  static const char key[] = "/.cp-nfs-inject.";
  if (!rel) return 0;
  for (int i = 0; rel[i]; i++) {
    int j = 0;
    while (key[j] && rel[i + j] == key[j]) j++;
    if (!key[j]) return 1;
  }
  return 0;
}

/* ==================================================================== */
/* mount table                                                          */
/* ==================================================================== */

static struct vfs_mount vfs_mounts[VFS_MAX_MOUNTS];
static spinlock_t vfs_mnt_lock;
static volatile int vfs_mnt_ready;
static int vfs_next_mount_id = 1;

static void vfs_mnt_init_once(void) {
  if (__atomic_load_n(&vfs_mnt_ready, __ATOMIC_ACQUIRE)) return;
  static volatile int state;
  int expect = 0;
  if (__atomic_compare_exchange_n(&state, &expect, 1, 0, __ATOMIC_ACQ_REL,
                                  __ATOMIC_ACQUIRE)) {
    spinlock_init(&vfs_mnt_lock);
    lock_register(&vfs_mnt_lock, "vfs_mnt_lock", 18, LOCK_CLASS_PROCESS);
    __atomic_store_n(&vfs_mnt_ready, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&state, 2, __ATOMIC_RELEASE);
  } else {
    while (__atomic_load_n(&state, __ATOMIC_ACQUIRE) != 2)
      ;
  }
}

static int mount_matches_prefix(const struct vfs_mount *m, const char *abs,
                                int *len_out) {
  const char *mp = m->mountpoint;
  if (mp[0] != '/') return 0;
  if (mp[1] == '\0') {
    *len_out = 1;
    return 1;
  }
  int ci = (m->flags & VFS_MNT_CI) != 0;
  int i = 0;
  while (mp[i]) {
    if (!abs[i]) return 0;
    int ca = (unsigned char)abs[i];
    int cm = (unsigned char)mp[i];
    if (ci) {
      ca = v_tolower(ca);
      cm = v_tolower(cm);
    }
    if (ca != cm) return 0;
    i++;
  }
  if (abs[i] != '\0' && abs[i] != '/') return 0;
  *len_out = i;
  return 1;
}

struct vfs_mount *vfs_mount_register(enum vfs_fs_type type,
                                     const char *mountpoint,
                                     const char *source, uint32_t flags,
                                     const struct vfs_fs_ops *ops,
                                     void *fs_data) {
  vfs_mnt_init_once();
  if (!mountpoint || mountpoint[0] != '/' || !ops) return 0;

  char norm[256];
  v_strcpy(norm, sizeof norm, mountpoint);
  int nlen = v_strlen(norm);
  while (nlen > 1 && norm[nlen - 1] == '/') {
    norm[--nlen] = '\0';
  }
  if (nlen >= (int)sizeof norm) return 0;

  spinlock_acquire(&vfs_mnt_lock);
  /* Reject duplicate mountpoint with identical visibility class. */
  for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
    if (!vfs_mounts[i].active) continue;
    int ci = ((vfs_mounts[i].flags | flags) & VFS_MNT_CI) != 0;
    if (v_streq(vfs_mounts[i].mountpoint, norm, ci) &&
        (vfs_mounts[i].flags & VFS_MNT_LINUX_ONLY) ==
            (flags & VFS_MNT_LINUX_ONLY)) {
      spinlock_release(&vfs_mnt_lock);
      return 0;
    }
  }

  int slot = -1;
  for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
    if (!vfs_mounts[i].active) {
      slot = i;
      break;
    }
  }
  if (slot < 0) {
    spinlock_release(&vfs_mnt_lock);
    return 0;
  }

  struct vfs_mount *m = &vfs_mounts[slot];
  m->id = vfs_next_mount_id++;
  m->flags = flags;
  m->type = type;
  v_strcpy(m->mountpoint, sizeof m->mountpoint, norm);
  v_strcpy(m->source, sizeof m->source, source ? source : "");
  m->ops = ops;
  m->fs_data = fs_data;
  __atomic_store_n(&m->gen, 1, __ATOMIC_RELEASE);
  __atomic_store_n(&m->active, 1, __ATOMIC_RELEASE);
  spinlock_release(&vfs_mnt_lock);
  return m;
}

int vfs_mount_unregister(struct vfs_mount *mnt) {
  vfs_mnt_init_once();
  if (!mnt) return -EINVAL;
  spinlock_acquire(&vfs_mnt_lock);
  if (mnt < &vfs_mounts[0] || mnt >= &vfs_mounts[VFS_MAX_MOUNTS] ||
      !mnt->active) {
    spinlock_release(&vfs_mnt_lock);
    return -ENOENT;
  }
  __atomic_store_n(&mnt->active, 0, __ATOMIC_RELEASE);
  __atomic_fetch_add(&mnt->gen, 1, __ATOMIC_ACQ_REL);
  const struct vfs_fs_ops *ops = mnt->ops;
  spinlock_release(&vfs_mnt_lock);
  vfs_dcache_invalidate_mount(mnt);
  if (ops && ops->unmount) {
    int rc = ops->unmount(mnt);
    if (rc != 0) return rc;
  }
  return 0;
}

struct vfs_mount *vfs_resolve_mount(const char *abs, const char **rel) {
  vfs_mnt_init_once();
  if (!abs || abs[0] != '/') return 0;

  struct process *cur = current_process();
  struct process *g = cur ? process_group(cur) : 0;
  int is_linux = (g && (g->abi_flags & PROC_FLAG_LINUX_ABI)) ? 1 : 0;

  struct vfs_mount *best = 0;
  int best_len = -1;

  spinlock_acquire(&vfs_mnt_lock);
  for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
    struct vfs_mount *m = &vfs_mounts[i];
    if (!m->active) continue;
    if ((m->flags & VFS_MNT_LINUX_ONLY) && !is_linux) continue;
    int mlen = 0;
    if (!mount_matches_prefix(m, abs, &mlen)) continue;
    if (mlen > best_len ||
        (mlen == best_len && (m->flags & VFS_MNT_LINUX_ONLY))) {
      best = m;
      best_len = mlen;
    }
  }
  spinlock_release(&vfs_mnt_lock);

  if (!best) return 0;
  if (rel) {
    if (best_len == 1) {
      *rel = abs;
    } else {
      const char *r = abs + best_len;
      *rel = (*r == '\0') ? "/" : r;
    }
  }
  return best;
}

struct vfs_mount *vfs_mount_by_id(int id) {
  vfs_mnt_init_once();
  spinlock_acquire(&vfs_mnt_lock);
  struct vfs_mount *found = 0;
  for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
    if (vfs_mounts[i].active && vfs_mounts[i].id == id) {
      found = &vfs_mounts[i];
      break;
    }
  }
  spinlock_release(&vfs_mnt_lock);
  return found;
}

struct vfs_mount *vfs_mount_at(int idx) {
  if (idx < 0 || idx >= VFS_MAX_MOUNTS) return 0;
  return vfs_mounts[idx].active ? &vfs_mounts[idx] : 0;
}

int vfs_rel_from_mount(const struct vfs_mount *mnt, const char *abs,
                       const char **rel_out) {
  if (!mnt || !abs || abs[0] != '/') return -1;
  int mlen = 0;
  if (!mount_matches_prefix(mnt, abs, &mlen)) return -1;
  if (rel_out) {
    if (mlen == 1) *rel_out = abs;
    else *rel_out = (abs[mlen] == '\0') ? "/" : (abs + mlen);
  }
  return 0;
}

/* ==================================================================== */
/* VFS-level dentry cache (frame-backed, PROCESS-class spinlock)        */
/* ==================================================================== */

#define VFS_DCACHE_BUCKETS  256u
#define VFS_DCACHE_WAYS     4u
#define VFS_DCACHE_ENTRIES  (VFS_DCACHE_BUCKETS * VFS_DCACHE_WAYS)
#define VFS_DCACHE_PATH_MAX 376

struct vfs_dcache_entry {
  uint32_t valid;
  uint32_t hash;
  int32_t mount_id;
  uint8_t is_dir;
  uint8_t negative;
  uint8_t follow;
  uint8_t pad0;
  uint64_t gen;
  uint64_t lru_seq;
  uint64_t ino;
  struct k_stat st;
  char rel[VFS_DCACHE_PATH_MAX];
};

static struct vfs_dcache_entry *dcache_entries;
static spinlock_t dcache_lock;
static volatile int dcache_ready;
static uint64_t dcache_lru_seq;

static uint64_t dc_hits;
static uint64_t dc_misses;
static uint64_t dc_neg_hits;
static uint64_t dc_inserts;
static uint64_t dc_evictions;
static uint64_t dc_invalidations;

void vfs_cache_init(void) {
  if (__atomic_load_n(&dcache_ready, __ATOMIC_ACQUIRE)) return;
  uint64_t bytes = (uint64_t)VFS_DCACHE_ENTRIES *
                   (uint64_t)sizeof(struct vfs_dcache_entry);
  int nframes = (int)((bytes + FRAME_SIZE - 1) / FRAME_SIZE);
  uint64_t pa = frame_alloc_contig(nframes);
  if (!pa) return;

  volatile uint8_t *z = (volatile uint8_t *)phys_to_virt(pa);
  for (uint64_t i = 0; i < (uint64_t)nframes * FRAME_SIZE; i++) z[i] = 0;

  dcache_entries = (struct vfs_dcache_entry *)phys_to_virt(pa);
  spinlock_init(&dcache_lock);
  lock_register(&dcache_lock, "vfs_dcache_lock", 65, LOCK_CLASS_PROCESS);
  dcache_lru_seq = 0;
  dc_hits = dc_misses = dc_neg_hits = dc_inserts = dc_evictions = dc_invalidations = 0;
  __atomic_store_n(&dcache_ready, 1, __ATOMIC_RELEASE);
}

static uint32_t dc_hash(int32_t mount_id, int follow, const char *rel, int ci) {
  uint32_t h = 2166136261u;
  h ^= (uint32_t)mount_id;
  h *= 16777619u;
  h ^= (uint32_t)(follow ? 1u : 0u);
  h *= 16777619u;
  for (int i = 0; rel[i]; i++) {
    int c = (unsigned char)rel[i];
    if (ci) c = v_tolower(c);
    h ^= (uint32_t)c;
    h *= 16777619u;
  }
  return h;
}

int vfs_dcache_lookup(struct vfs_mount *mnt, const char *rel, int follow,
                      struct k_stat *st_out, int *neg_out) {
  if (!__atomic_load_n(&dcache_ready, __ATOMIC_ACQUIRE) || !mnt || !rel)
    return 0;
  if (v_contains_inject(rel)) return 0;
  int rlen = v_strlen(rel);
  if (rlen >= VFS_DCACHE_PATH_MAX) return 0;

  int ci = (mnt->flags & VFS_MNT_CI) != 0;
  int flw = follow ? 1 : 0;
  uint32_t h = dc_hash(mnt->id, flw, rel, ci);
  uint32_t base = (h & (VFS_DCACHE_BUCKETS - 1u)) * VFS_DCACHE_WAYS;
  uint64_t mgen = __atomic_load_n(&mnt->gen, __ATOMIC_ACQUIRE);

  spinlock_acquire(&dcache_lock);
  for (uint32_t w = 0; w < VFS_DCACHE_WAYS; w++) {
    struct vfs_dcache_entry *e = &dcache_entries[base + w];
    if (!e->valid || e->hash != h || e->mount_id != mnt->id ||
        e->follow != (uint8_t)flw || e->gen != mgen)
      continue;
    if (!v_streq(e->rel, rel, ci)) continue;

    dc_hits++;
    if (e->negative) dc_neg_hits++;
    e->lru_seq = ++dcache_lru_seq;
    if (neg_out) *neg_out = (int)e->negative;
    if (!e->negative && st_out) *st_out = e->st;
    spinlock_release(&dcache_lock);
    return 1;
  }
  dc_misses++;
  spinlock_release(&dcache_lock);
  return 0;
}

void vfs_dcache_insert(struct vfs_mount *mnt, const char *rel, int follow,
                       const struct k_stat *st, int is_neg) {
  if (!__atomic_load_n(&dcache_ready, __ATOMIC_ACQUIRE) || !mnt || !rel)
    return;
  if (v_contains_inject(rel)) return;
  int rlen = v_strlen(rel);
  if (rlen >= VFS_DCACHE_PATH_MAX) return;

  int ci = (mnt->flags & VFS_MNT_CI) != 0;
  int flw = follow ? 1 : 0;
  uint32_t h = dc_hash(mnt->id, flw, rel, ci);
  uint32_t base = (h & (VFS_DCACHE_BUCKETS - 1u)) * VFS_DCACHE_WAYS;
  uint64_t mgen = __atomic_load_n(&mnt->gen, __ATOMIC_ACQUIRE);

  spinlock_acquire(&dcache_lock);
  struct vfs_dcache_entry *victim = 0;
  struct vfs_dcache_entry *free_slot = 0;
  struct vfs_dcache_entry *stale_slot = 0;
  struct vfs_dcache_entry *oldest = 0;

  for (uint32_t w = 0; w < VFS_DCACHE_WAYS; w++) {
    struct vfs_dcache_entry *e = &dcache_entries[base + w];
    if (!e->valid) {
      if (!free_slot) free_slot = e;
      continue;
    }
    if (e->hash == h && e->mount_id == mnt->id && e->follow == (uint8_t)flw &&
        v_streq(e->rel, rel, ci)) {
      victim = e;
      break;
    }
    if (e->mount_id == mnt->id && e->gen != mgen && !stale_slot) {
      stale_slot = e;
    }
    if (!oldest || e->lru_seq < oldest->lru_seq) {
      oldest = e;
    }
  }

  if (!victim) {
    if (free_slot) victim = free_slot;
    else if (stale_slot) victim = stale_slot;
    else {
      victim = oldest;
      if (victim && victim->valid) dc_evictions++;
    }
  }

  if (victim) {
    victim->valid = 1;
    victim->hash = h;
    victim->mount_id = mnt->id;
    victim->follow = (uint8_t)flw;
    victim->negative = is_neg ? 1 : 0;
    victim->gen = mgen;
    victim->lru_seq = ++dcache_lru_seq;
    v_strcpy(victim->rel, VFS_DCACHE_PATH_MAX, rel);
    if (!is_neg && st) {
      victim->ino = st->st_ino;
      victim->is_dir = ((st->st_mode & K_S_IFMT) == K_S_IFDIR) ? 1 : 0;
      victim->st = *st;
    } else {
      victim->ino = 0;
      victim->is_dir = 0;
      volatile uint8_t *zs = (volatile uint8_t *)&victim->st;
      for (unsigned k = 0; k < sizeof victim->st; k++) zs[k] = 0;
    }
    dc_inserts++;
  }
  spinlock_release(&dcache_lock);
}

static void dc_inv_one_locked(struct vfs_mount *mnt, const char *rel, int follow) {
  int ci = (mnt->flags & VFS_MNT_CI) != 0;
  uint32_t h = dc_hash(mnt->id, follow, rel, ci);
  uint32_t base = (h & (VFS_DCACHE_BUCKETS - 1u)) * VFS_DCACHE_WAYS;
  for (uint32_t w = 0; w < VFS_DCACHE_WAYS; w++) {
    struct vfs_dcache_entry *e = &dcache_entries[base + w];
    if (e->valid && e->hash == h && e->mount_id == mnt->id &&
        e->follow == (uint8_t)follow && v_streq(e->rel, rel, ci)) {
      e->valid = 0;
      dc_invalidations++;
    }
  }
}

void vfs_dcache_invalidate_path(struct vfs_mount *mnt, const char *rel) {
  if (!__atomic_load_n(&dcache_ready, __ATOMIC_ACQUIRE) || !mnt || !rel)
    return;
  int rlen = v_strlen(rel);
  if (rlen >= VFS_DCACHE_PATH_MAX) {
    vfs_dcache_invalidate_mount(mnt);
    return;
  }

  char parent[VFS_DCACHE_PATH_MAX];
  int last_slash = -1;
  for (int i = 0; rel[i]; i++) {
    if (rel[i] == '/') last_slash = i;
  }
  if (last_slash <= 0) {
    parent[0] = '/';
    parent[1] = '\0';
  } else {
    for (int i = 0; i < last_slash; i++) parent[i] = rel[i];
    parent[last_slash] = '\0';
  }

  spinlock_acquire(&dcache_lock);
  dc_inv_one_locked(mnt, rel, 0);
  dc_inv_one_locked(mnt, rel, 1);
  if (!v_streq(parent, rel, (mnt->flags & VFS_MNT_CI) != 0)) {
    dc_inv_one_locked(mnt, parent, 0);
    dc_inv_one_locked(mnt, parent, 1);
  }
  spinlock_release(&dcache_lock);
}

void vfs_dcache_invalidate_ino(struct vfs_mount *mnt, uint64_t ino) {
  if (!__atomic_load_n(&dcache_ready, __ATOMIC_ACQUIRE) || !mnt || ino == 0)
    return;
  spinlock_acquire(&dcache_lock);
  for (uint32_t i = 0; i < VFS_DCACHE_ENTRIES; i++) {
    struct vfs_dcache_entry *e = &dcache_entries[i];
    if (e->valid && e->mount_id == mnt->id && e->ino == ino) {
      e->valid = 0;
      dc_invalidations++;
    }
  }
  spinlock_release(&dcache_lock);
}

void vfs_dcache_invalidate_mount(struct vfs_mount *mnt) {
  if (!mnt) return;
  __atomic_fetch_add(&mnt->gen, 1, __ATOMIC_ACQ_REL);
  if (!__atomic_load_n(&dcache_ready, __ATOMIC_ACQUIRE)) return;
  spinlock_acquire(&dcache_lock);
  dc_invalidations++;
  spinlock_release(&dcache_lock);
}

void vfs_dcache_invalidate_file(struct vfs_mount *mnt, const char *abs_path) {
  if (!mnt) return;
  const char *rel = 0;
  if (abs_path && abs_path[0] && vfs_rel_from_mount(mnt, abs_path, &rel) == 0) {
    vfs_dcache_invalidate_path(mnt, rel);
  } else {
    vfs_dcache_invalidate_mount(mnt);
  }
}

void vfs_dcache_flush(void) {
  if (!__atomic_load_n(&dcache_ready, __ATOMIC_ACQUIRE)) return;
  spinlock_acquire(&dcache_lock);
  for (uint32_t i = 0; i < VFS_DCACHE_ENTRIES; i++) {
    dcache_entries[i].valid = 0;
  }
  dc_invalidations++;
  spinlock_release(&dcache_lock);
}

void vfs_cache_stats(struct vfs_cache_stats *out) {
  if (!out) return;
  if (!__atomic_load_n(&dcache_ready, __ATOMIC_ACQUIRE)) {
    out->hits = out->misses = out->neg_hits = 0;
    out->inserts = out->evictions = out->invalidations = 0;
    out->capacity = 0;
    out->live = 0;
    return;
  }
  /* Snapshot active mount generations before taking dcache_lock so
     lock ordering stays leaf-only (never take vfs_mnt_lock under dcache_lock). */
  int ids[VFS_MAX_MOUNTS];
  uint64_t gens[VFS_MAX_MOUNTS];
  int nm = 0;
  spinlock_acquire(&vfs_mnt_lock);
  for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
    if (vfs_mounts[i].active) {
      ids[nm] = vfs_mounts[i].id;
      gens[nm] = __atomic_load_n(&vfs_mounts[i].gen, __ATOMIC_ACQUIRE);
      nm++;
    }
  }
  spinlock_release(&vfs_mnt_lock);

  spinlock_acquire(&dcache_lock);
  uint32_t live = 0;
  for (uint32_t i = 0; i < VFS_DCACHE_ENTRIES; i++) {
    struct vfs_dcache_entry *e = &dcache_entries[i];
    if (!e->valid) continue;
    for (int k = 0; k < nm; k++) {
      if (ids[k] == e->mount_id && gens[k] == e->gen) {
        live++;
        break;
      }
    }
  }
  out->hits = dc_hits;
  out->misses = dc_misses;
  out->neg_hits = dc_neg_hits;
  out->inserts = dc_inserts;
  out->evictions = dc_evictions;
  out->invalidations = dc_invalidations;
  out->capacity = VFS_DCACHE_ENTRIES;
  out->live = live;
  spinlock_release(&dcache_lock);
}

/* ==================================================================== */
/* initialisation                                                       */
/* ==================================================================== */

void vfs_init(void) {
  vfs_mnt_init_once();
  nfs_init();
  /* Root FAT-16 volume (Phase 2 will switch root to ext2). */
  (void)vfs_mount_register(VFS_FS_FAT16, "/", "fat16_boot", VFS_MNT_CI,
                           fat16_get_vfs_ops(), 0);
  /* Linux-ABI compat /tmp and /dev/shm (allocate frame table lazily on first use). */
  (void)vfs_mount_register(VFS_FS_TMPFS, TMPFS_MNT, "tmpfs",
                           VFS_MNT_LINUX_ONLY, tmpfs_get_vfs_ops(), 0);
  (void)vfs_mount_register(VFS_FS_TMPFS, TMPFS_SHM_MNT, "tmpfs",
                           VFS_MNT_LINUX_ONLY, tmpfs_get_vfs_ops(), 0);
  /* /run tmpfs: shared between native XSESSION.BIN and Linux daemons (dbus,
   * pulseaudio, cupsd, gnome-keyring), clean across reboots. */
  (void)vfs_mount_register(VFS_FS_TMPFS, TMPFS_RUN_MNT, "tmpfs",
                           0, tmpfs_get_vfs_ops(), 0);
  /* cp/ext2: mount the optional data disk at /EXT (a no-op without one). */
  ext2v_init();
}

/* ==================================================================== */
/* path canonicalisation                                                */
/* ==================================================================== */

static int vfs_clean_into(const char *path, char *out, int cap) {
  uint16_t starts[VFS_PATH_MAX / 2];
  int top = 0;
  int pos = 1;
  if (cap < 2) return -1;
  if (cap > VFS_PATH_MAX) cap = VFS_PATH_MAX;
  out[0] = '/';
  const char *p = path;
  for (;;) {
    while (*p == '/') p++;
    if (!*p) break;
    const char *c = p;
    while (*p && *p != '/') p++;
    int n = (int)(p - c);
    if (n == 1 && c[0] == '.') continue;
    if (n == 2 && c[0] == '.' && c[1] == '.') {
      if (top > 0) pos = starts[--top];
      continue;
    }
    if (top >= (int)(sizeof starts / sizeof starts[0])) return -1;
    starts[top++] = (uint16_t)pos;
    if (pos > 1) {
      if (pos >= cap - 1) return -1;
      out[pos++] = '/';
    }
    if (n >= cap - pos) return -1;
    for (int i = 0; i < n; i++) out[pos++] = c[i];
  }
  out[pos] = '\0';
  return 0;
}

static int vfs_clean(const char *path, char *out, int cap) {
  int r = vfs_clean_into(path, out, cap);
  if (r != 0 && cap > 0) out[0] = '\0';
  return r;
}

static int vfs_bind_apply(char *path, int cap) {
  char bound[VFS_PATH_MAX];
  int t = vfs_bind_translate(path, bound, sizeof bound);
  if (t <= 0) return t == 0 ? 0 : -1;

  int n = 0;
  while (bound[n]) n++;
  if (n >= cap) return -1;
  for (int i = 0; i <= n; i++) path[i] = bound[i];
  return 0;
}

int vfs_abs_path(const char *path, char *out, int cap) {
  if (!path || cap <= 0) return -1;
  if (path[0] == '/') {
    if (vfs_clean(path, out, cap) != 0) return -1;
    return vfs_bind_apply(out, cap);
  }

  struct process *cur = process_group(current_process());
  const char *cwd = (cur && cur->cwd[0]) ? cur->cwd : "/";
  char raw[2 * VFS_PATH_MAX];
  int pos = 0;
  while (cwd[pos]) {
    if (pos >= (int)sizeof raw - 2) return -1;
    raw[pos] = cwd[pos];
    pos++;
  }
  if (pos > 0 && raw[pos - 1] != '/') raw[pos++] = '/';
  for (int k = 0; path[k]; k++) {
    if (pos >= (int)sizeof raw - 1) return -1;
    raw[pos++] = path[k];
  }
  raw[pos] = '\0';
  if (vfs_clean(raw, out, cap) != 0) return -1;
  return vfs_bind_apply(out, cap);
}

int vfs_route(const char *abs, int *mount_idx, const char **rel) {
  return nfs_route(abs, mount_idx, rel);
}

/* ==================================================================== */
/* mounts (legacy NFS mount/umount + info wrappers)                     */
/* ==================================================================== */

int vfs_mount(const char *source, const char *target) {
  if (!source || !target) return -1;
  char abs[VFS_PATH_MAX];
  if (vfs_abs_path(target, abs, sizeof abs) != 0) return -1;

  if (abs[1] == '\0') return -1; /* never mount over "/" */
  const char *rel = 0;
  struct vfs_mount *existing = vfs_resolve_mount(abs, &rel);
  if (existing && existing->mountpoint[1] != '\0') return -1;
  int midx = -1;
  if (vfs_route(abs, &midx, &rel)) return -1;

  (void)vfs_mkdir(abs);
  int rc = nfs_mount_add(source, abs);
  if (rc == 0) {
    struct vfs_mount *root = vfs_resolve_mount("/", &rel);
    if (root) vfs_dcache_invalidate_mount(root);
  }
  return rc;
}

int vfs_umount(const char *target) {
  if (!target) return -1;
  char abs[VFS_PATH_MAX];
  if (vfs_abs_path(target, abs, sizeof abs) != 0) return -1;
  if (abs[1] == '\0') return -1;

  int rc = nfs_mount_remove(abs);
  if (rc != 0) {
    /* Also allow unmounting non-NFS non-root VFS mounts by target path. */
    const char *rel = 0;
    struct vfs_mount *m = vfs_resolve_mount(abs, &rel);
    if (!m || m->mountpoint[1] == '\0' ||
        !v_streq(m->mountpoint, abs, (m->flags & VFS_MNT_CI) != 0))
      return -1;
    if (m->ops && m->ops->unmount) {
      if (m->ops->unmount(m) != 0) return -1;
    }
    if (m->active) (void)vfs_mount_unregister(m);
  }

  struct process *cur = process_group(current_process());
  if (cur && cur->cwd[0] == '/') {
    const char *cwd = cur->cwd;
    int i = 0;
    while (abs[i] && cwd[i] && cwd[i] == abs[i]) i++;
    if (abs[i] == '\0' && (cwd[i] == '\0' || cwd[i] == '/'))
      cur->cwd[0] = '/', cur->cwd[1] = '\0';
  }
  return 0;
}

int vfs_mount_count(void) {
  return nfs_mount_count();
}

int vfs_mount_info(int idx, struct vfs_mountinfo *out) {
  if (!out) return -1;
  char point[NFS_PATH_MAX];
  char source[NFS_SRC_MAX];
  int type = 0;
  if (nfs_mount_info(idx, point, sizeof point, source, sizeof source, &type) != 0)
    return -1;
  v_strcpy(out->point, sizeof out->point, point);
  v_strcpy(out->source, sizeof out->source, source);
  out->type = type;
  return 0;
}

/* ==================================================================== */
/* unified VFS path operations with cross-mount VFS_REDIRECT loop       */
/* ==================================================================== */

static int vfs_chroot_ok(const char *abs) {
  struct process *cur = current_process();
  if (!cur || !(cur->abi_flags & PROC_FLAG_LINUX_ABI)) return 1;
  extern int linux_ns_has_chroot(struct process *p) __attribute__((weak));
  extern int linux_ns_chroot_allows(struct process *p, const char *p_abs)
      __attribute__((weak));
  if (!linux_ns_has_chroot || !linux_ns_has_chroot(cur)) return 1;
  if (!linux_ns_chroot_allows) return 1;
  return linux_ns_chroot_allows(cur, abs);
}

static int vfs_redirect_step(char *cur_abs, const char *redir) {
  if (!redir || !redir[0]) return -EIO;
  struct process *cur = current_process();
  if (cur && (cur->abi_flags & PROC_FLAG_LINUX_ABI)) {
    extern int linux_ns_has_chroot(struct process *p) __attribute__((weak));
    extern int linux_ns_chroot_symlink(struct process *p,
                                       const char *link_host_path,
                                       const char *target, char *out, int cap)
        __attribute__((weak));
    if (linux_ns_has_chroot && linux_ns_has_chroot(cur) &&
        linux_ns_chroot_symlink) {
      char next[VFS_PATH_MAX];
      int cr = linux_ns_chroot_symlink(cur, cur_abs, redir, next, sizeof next);
      if (cr != 0) return cr;
      v_strcpy(cur_abs, VFS_PATH_MAX, next);
      return 0;
    }
  }
  char next[VFS_PATH_MAX];
  if (vfs_abs_path(redir, next, sizeof next) != 0) return -ENAMETOOLONG;
  v_strcpy(cur_abs, VFS_PATH_MAX, next);
  return 0;
}

int vfs_open(const char *path, int flags, int mode, struct file *f) {
  if (!path || !f) return -EINVAL;
  char cur_abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, cur_abs, sizeof cur_abs) != 0) return -ENAMETOOLONG;
  if (!vfs_chroot_ok(cur_abs)) return -ENOENT;

  for (int hop = 0; hop < VFS_MAX_SYMLINK_HOPS; hop++) {
    const char *rel = 0;
    struct vfs_mount *mnt = vfs_resolve_mount(cur_abs, &rel);
    if (!mnt || !mnt->ops || !mnt->ops->open) return -ENOENT;

    /* Negative dentry fast-path when not creating/truncating and following links. */
    if (!(flags & (VFS_O_CREAT | VFS_O_TRUNC | VFS_O_NOFOLLOW))) {
      struct k_stat st;
      int neg = 0;
      if (vfs_dcache_lookup(mnt, rel, 1, &st, &neg) && neg) return -ENOENT;
    }

    v_strcpy(f->path, VFS_PATH_MAX, cur_abs);
    char redir[VFS_PATH_MAX];
    redir[0] = '\0';
    int rc = mnt->ops->open(mnt, rel, flags, mode, f, redir, sizeof redir);
    if (rc == VFS_REDIRECT) {
      int sr = vfs_redirect_step(cur_abs, redir);
      if (sr != 0) return sr;
      continue;
    }
    if (rc == 0) {
      f->vfs_mnt = mnt;
      if (flags & (VFS_O_CREAT | VFS_O_TRUNC)) {
        vfs_dcache_invalidate_path(mnt, rel);
      }
      return 0;
    }
    return rc;
  }
  return -ELOOP;
}

int vfs_stat(const char *path, int follow, struct k_stat *st) {
  if (!path || !st) return -EINVAL;
  char cur_abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, cur_abs, sizeof cur_abs) != 0) return -ENAMETOOLONG;
  if (!vfs_chroot_ok(cur_abs)) return -ENOENT;

  for (int hop = 0; hop < VFS_MAX_SYMLINK_HOPS; hop++) {
    const char *rel = 0;
    struct vfs_mount *mnt = vfs_resolve_mount(cur_abs, &rel);
    if (!mnt || !mnt->ops || !mnt->ops->stat) return -ENOENT;

    int neg = 0;
    if (vfs_dcache_lookup(mnt, rel, follow, st, &neg)) {
      return neg ? -ENOENT : 0;
    }

    char redir[VFS_PATH_MAX];
    redir[0] = '\0';
    int rc = mnt->ops->stat(mnt, rel, follow, st, redir, sizeof redir);
    if (rc == VFS_REDIRECT) {
      int sr = vfs_redirect_step(cur_abs, redir);
      if (sr != 0) return sr;
      continue;
    }
    if (rc == 0) {
      vfs_dcache_insert(mnt, rel, follow, st, 0);
    } else if (rc == -ENOENT) {
      vfs_dcache_insert(mnt, rel, follow, 0, 1);
    }
    return rc;
  }
  return -ELOOP;
}

int vfs_access(const char *path, int mode, int follow) {
  if (!path) return -EINVAL;
  char cur_abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, cur_abs, sizeof cur_abs) != 0) return -ENAMETOOLONG;
  if (!vfs_chroot_ok(cur_abs)) return -ENOENT;

  for (int hop = 0; hop < VFS_MAX_SYMLINK_HOPS; hop++) {
    const char *rel = 0;
    struct vfs_mount *mnt = vfs_resolve_mount(cur_abs, &rel);
    if (!mnt || !mnt->ops) return -ENOENT;

    struct k_stat st;
    int neg = 0;
    if (vfs_dcache_lookup(mnt, rel, follow, &st, &neg)) {
      if (neg) return -ENOENT;
      if ((mode & 2) && (mnt->flags & VFS_MNT_RO)) return -EROFS;
      if ((mode & 1) && (st.st_mode & K_S_IFMT) != K_S_IFDIR &&
          !(st.st_mode & 0111u))
        return -EACCES;
      return 0;
    }

    if (!mnt->ops->access) {
      if (!mnt->ops->stat) return -ENOSYS;
      char redir[VFS_PATH_MAX];
      redir[0] = '\0';
      int rc = mnt->ops->stat(mnt, rel, follow, &st, redir, sizeof redir);
      if (rc == VFS_REDIRECT) {
        int sr = vfs_redirect_step(cur_abs, redir);
        if (sr != 0) return sr;
        continue;
      }
      if (rc == 0) {
        vfs_dcache_insert(mnt, rel, follow, &st, 0);
        if ((mode & 2) && (mnt->flags & VFS_MNT_RO)) return -EROFS;
        if ((mode & 1) && (st.st_mode & K_S_IFMT) != K_S_IFDIR &&
            !(st.st_mode & 0111u))
          return -EACCES;
      } else if (rc == -ENOENT) {
        vfs_dcache_insert(mnt, rel, follow, 0, 1);
      }
      return rc;
    }

    char redir[VFS_PATH_MAX];
    redir[0] = '\0';
    int rc = mnt->ops->access(mnt, rel, mode, follow, redir, sizeof redir);
    if (rc == VFS_REDIRECT) {
      int sr = vfs_redirect_step(cur_abs, redir);
      if (sr != 0) return sr;
      continue;
    }
    return rc;
  }
  return -ELOOP;
}

int vfs_chdir(const char *path, char *out_new_cwd, int cap) {
  if (!path || !out_new_cwd || cap <= 0) return -1;
  char cur_abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, cur_abs, sizeof cur_abs) != 0) return -1;
  if (!vfs_chroot_ok(cur_abs)) return -1;

  for (int hop = 0; hop < VFS_MAX_SYMLINK_HOPS; hop++) {
    const char *rel = 0;
    struct vfs_mount *mnt = vfs_resolve_mount(cur_abs, &rel);
    if (!mnt || !mnt->ops || !mnt->ops->chdir) return -1;

    char redir[VFS_PATH_MAX];
    redir[0] = '\0';
    int rc = mnt->ops->chdir(mnt, rel, out_new_cwd, cap, redir, sizeof redir);
    if (rc == VFS_REDIRECT) {
      if (vfs_redirect_step(cur_abs, redir) != 0) return -1;
      continue;
    }
    return rc == 0 ? 0 : -1;
  }
  return -1;
}

int vfs_read_dir(const char *path, int index, char *name, int ncap,
                 uint8_t *attr, uint32_t *size) {
  if (!path) return -1;
  char cur_abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, cur_abs, sizeof cur_abs) != 0) return -1;

  for (int hop = 0; hop < VFS_MAX_SYMLINK_HOPS; hop++) {
    const char *rel = 0;
    struct vfs_mount *mnt = vfs_resolve_mount(cur_abs, &rel);
    if (!mnt || !mnt->ops || !mnt->ops->read_dir) return -1;

    char redir[VFS_PATH_MAX];
    redir[0] = '\0';
    int rc = mnt->ops->read_dir(mnt, rel, index, name, ncap, attr, size,
                                redir, sizeof redir);
    if (rc == VFS_REDIRECT) {
      if (vfs_redirect_step(cur_abs, redir) != 0) return -1;
      continue;
    }
    return rc < 0 ? -1 : rc;
  }
  return -1;
}

int vfs_unlink(const char *path) {
  if (!path) return -EINVAL;
  char cur_abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, cur_abs, sizeof cur_abs) != 0) return -1;
  if (!vfs_chroot_ok(cur_abs)) return -1;

  for (int hop = 0; hop < VFS_MAX_SYMLINK_HOPS; hop++) {
    const char *rel = 0;
    struct vfs_mount *mnt = vfs_resolve_mount(cur_abs, &rel);
    if (!mnt || !mnt->ops || !mnt->ops->unlink) return -1;

    char redir[VFS_PATH_MAX];
    redir[0] = '\0';
    int rc = mnt->ops->unlink(mnt, rel, redir, sizeof redir);
    if (rc == VFS_REDIRECT) {
      if (vfs_redirect_step(cur_abs, redir) != 0) return -1;
      continue;
    }
    if (rc == 0) {
      extern int usock_path_unlink(const char *abs_path) __attribute__((weak));
      if (usock_path_unlink) (void)usock_path_unlink(cur_abs);
      vfs_dcache_invalidate_path(mnt, rel);
      if (mnt->ops && mnt->ops->link)
        vfs_dcache_invalidate_mount(mnt);
      return 0;
    }
    {
      extern int usock_path_unlink(const char *abs_path) __attribute__((weak));
      if (usock_path_unlink && usock_path_unlink(cur_abs)) {
        vfs_notify_event(cur_abs, VFS_EV_DELETE, 0);
        return 0;
      }
    }
    return -1;
  }
  return -1;
}

int vfs_rmdir(const char *path) {
  if (!path) return -ENOENT;
  char cur_abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, cur_abs, sizeof cur_abs) != 0) return -ENOENT;
  if (!vfs_chroot_ok(cur_abs)) return -ENOENT;

  for (int hop = 0; hop < VFS_MAX_SYMLINK_HOPS; hop++) {
    const char *rel = 0;
    struct vfs_mount *mnt = vfs_resolve_mount(cur_abs, &rel);
    if (!mnt || !mnt->ops || !mnt->ops->rmdir) return -ENOENT;

    char redir[VFS_PATH_MAX];
    redir[0] = '\0';
    int rc = mnt->ops->rmdir(mnt, rel, redir, sizeof redir);
    if (rc == VFS_REDIRECT) {
      if (vfs_redirect_step(cur_abs, redir) != 0) return -ENAMETOOLONG;
      continue;
    }
    if (rc == 0) vfs_dcache_invalidate_path(mnt, rel);
    return rc;
  }
  return -ELOOP;
}

int vfs_rename_flags(const char *oldp, const char *newp, int flags) {
  if (!oldp || !newp) return -1;
  char abs_old[VFS_PATH_MAX];
  char abs_new[VFS_PATH_MAX];
  if (vfs_abs_path(oldp, abs_old, sizeof abs_old) != 0) return -1;
  if (vfs_abs_path(newp, abs_new, sizeof abs_new) != 0) return -1;
  if (!vfs_chroot_ok(abs_old) || !vfs_chroot_ok(abs_new)) return -ENOENT;

  const char *rel_old = 0;
  const char *rel_new = 0;
  struct vfs_mount *mnt_old = vfs_resolve_mount(abs_old, &rel_old);
  struct vfs_mount *mnt_new = vfs_resolve_mount(abs_new, &rel_new);
  if (!mnt_old || !mnt_new) return -ENOENT;
  if (mnt_old != mnt_new) return -EXDEV;
  if (!mnt_old->ops || !mnt_old->ops->rename) return -EPERM;

  int rc = mnt_old->ops->rename(mnt_old, rel_old, rel_new, flags);
  if (rc == VFS_REDIRECT) return -EXDEV;
  if (rc == 0) vfs_dcache_invalidate_mount(mnt_old);
  return rc;
}

int vfs_rename(const char *oldp, const char *newp) {
  return vfs_rename_flags(oldp, newp, 0);
}

int vfs_link(const char *oldp, const char *newp) {
  if (!oldp || !newp) return -EINVAL;
  char abs_old[VFS_PATH_MAX];
  char abs_new[VFS_PATH_MAX];
  if (vfs_abs_path(oldp, abs_old, sizeof abs_old) != 0) return -ENAMETOOLONG;
  if (vfs_abs_path(newp, abs_new, sizeof abs_new) != 0) return -ENAMETOOLONG;

  const char *rel_old = 0;
  const char *rel_new = 0;
  struct vfs_mount *mnt_old = vfs_resolve_mount(abs_old, &rel_old);
  struct vfs_mount *mnt_new = vfs_resolve_mount(abs_new, &rel_new);
  if (!mnt_old || !mnt_new) return -ENOENT;
  if (mnt_old != mnt_new) return -EXDEV;
  if (!mnt_old->ops || !mnt_old->ops->link) return -EPERM;

  int rc = mnt_old->ops->link(mnt_old, rel_old, rel_new);
  if (rc == VFS_REDIRECT) return -EXDEV;
  if (rc == 0) {
    vfs_dcache_invalidate_path(mnt_old, rel_old);
    vfs_dcache_invalidate_path(mnt_old, rel_new);
  }
  return rc;
}

int vfs_symlink(const char *target, const char *linkpath) {
  if (!target || !linkpath) return -EINVAL;
  char cur_abs[VFS_PATH_MAX];
  if (vfs_abs_path(linkpath, cur_abs, sizeof cur_abs) != 0) return -ENAMETOOLONG;

  for (int hop = 0; hop < VFS_MAX_SYMLINK_HOPS; hop++) {
    const char *rel = 0;
    struct vfs_mount *mnt = vfs_resolve_mount(cur_abs, &rel);
    if (!mnt || !mnt->ops || !mnt->ops->symlink) return -EPERM;

    char redir[VFS_PATH_MAX];
    redir[0] = '\0';
    int rc = mnt->ops->symlink(mnt, target, rel, redir, sizeof redir);
    if (rc == VFS_REDIRECT) {
      int sr = vfs_redirect_step(cur_abs, redir);
      if (sr != 0) return sr;
      continue;
    }
    if (rc == 0) vfs_dcache_invalidate_path(mnt, rel);
    return rc;
  }
  return -ELOOP;
}

int vfs_readlink(const char *path, char *buf, int cap) {
  if (!path || !buf || cap <= 0) return -EINVAL;
  char cur_abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, cur_abs, sizeof cur_abs) != 0) return -ENAMETOOLONG;

  for (int hop = 0; hop < VFS_MAX_SYMLINK_HOPS; hop++) {
    const char *rel = 0;
    struct vfs_mount *mnt = vfs_resolve_mount(cur_abs, &rel);
    if (!mnt || !mnt->ops || !mnt->ops->readlink) return -EINVAL;

    char redir[VFS_PATH_MAX];
    redir[0] = '\0';
    int len_out = 0;
    int rc = mnt->ops->readlink(mnt, rel, buf, cap, &len_out, redir, sizeof redir);
    if (rc == VFS_REDIRECT) {
      int sr = vfs_redirect_step(cur_abs, redir);
      if (sr != 0) return sr;
      continue;
    }
    return rc == 0 ? len_out : rc;
  }
  return -ELOOP;
}

int vfs_truncate(const char *path, int64_t len) {
  if (!path) return -EINVAL;
  if (len < 0) return -EINVAL;
  char cur_abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, cur_abs, sizeof cur_abs) != 0) return -ENAMETOOLONG;

  for (int hop = 0; hop < VFS_MAX_SYMLINK_HOPS; hop++) {
    const char *rel = 0;
    struct vfs_mount *mnt = vfs_resolve_mount(cur_abs, &rel);
    if (!mnt || !mnt->ops || !mnt->ops->truncate) return -EINVAL;

    char redir[VFS_PATH_MAX];
    redir[0] = '\0';
    int rc = mnt->ops->truncate(mnt, rel, len, redir, sizeof redir);
    if (rc == VFS_REDIRECT) {
      int sr = vfs_redirect_step(cur_abs, redir);
      if (sr != 0) return sr;
      continue;
    }
    if (rc == 0) vfs_dcache_invalidate_path(mnt, rel);
    return rc;
  }
  return -ELOOP;
}

int vfs_mkdir_mode(const char *path, int mode) {
  if (!path) return -EINVAL;
  char cur_abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, cur_abs, sizeof cur_abs) != 0) return -ENAMETOOLONG;
  if (!vfs_chroot_ok(cur_abs)) return -ENOENT;

  for (int hop = 0; hop < VFS_MAX_SYMLINK_HOPS; hop++) {
    const char *rel = 0;
    struct vfs_mount *mnt = vfs_resolve_mount(cur_abs, &rel);
    if (!mnt || !mnt->ops || !mnt->ops->mkdir) return -ENOENT;

    char redir[VFS_PATH_MAX];
    redir[0] = '\0';
    int rc = mnt->ops->mkdir(mnt, rel, mode, redir, sizeof redir);
    if (rc == VFS_REDIRECT) {
      if (vfs_redirect_step(cur_abs, redir) != 0) return -ENAMETOOLONG;
      continue;
    }
    if (rc == 0) vfs_dcache_invalidate_path(mnt, rel);
    return rc;
  }
  return -ELOOP;
}

int vfs_mkdir(const char *path) {
  return vfs_mkdir_mode(path, 0777) == 0 ? 0 : -1;
}

int vfs_mknod(const char *path, int mode) {
  if (!path) return -EINVAL;
  char cur_abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, cur_abs, sizeof cur_abs) != 0) return -ENAMETOOLONG;
  if (!vfs_chroot_ok(cur_abs)) return -ENOENT;

  for (int hop = 0; hop < VFS_MAX_SYMLINK_HOPS; hop++) {
    const char *rel = 0;
    struct vfs_mount *mnt = vfs_resolve_mount(cur_abs, &rel);
    if (!mnt || !mnt->ops || !mnt->ops->mknod) return -EPERM;

    char redir[VFS_PATH_MAX];
    redir[0] = '\0';
    int rc = mnt->ops->mknod(mnt, rel, mode, redir, sizeof redir);
    if (rc == VFS_REDIRECT) {
      if (vfs_redirect_step(cur_abs, redir) != 0) return -ENAMETOOLONG;
      continue;
    }
    if (rc == 0) vfs_dcache_invalidate_path(mnt, rel);
    return rc;
  }
  return -ELOOP;
}

int vfs_statfs_path(const char *path, struct vfs_statfs *out) {
  if (!path || !out) return -EINVAL;
  char abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, abs, sizeof abs) != 0) return -ENAMETOOLONG;
  const char *rel = 0;
  struct vfs_mount *mnt = vfs_resolve_mount(abs, &rel);
  if (!mnt || !mnt->ops || !mnt->ops->statfs) return -ENOENT;
  return mnt->ops->statfs(mnt, rel, out);
}

int vfs_read_image(const char *path, uint8_t **buf_out, uint32_t *size_out,
                   uint32_t *pages_out, uint32_t max) {
  if (!path || !buf_out || !size_out || !pages_out) return -EINVAL;
  char cur_abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, cur_abs, sizeof cur_abs) != 0) return -ENAMETOOLONG;

  for (int hop = 0; hop < VFS_MAX_SYMLINK_HOPS; hop++) {
    const char *rel = 0;
    struct vfs_mount *mnt = vfs_resolve_mount(cur_abs, &rel);
    if (!mnt || !mnt->ops || !mnt->ops->read_image) return -ENOENT;

    char redir[VFS_PATH_MAX];
    redir[0] = '\0';
    int rc = mnt->ops->read_image(mnt, rel, buf_out, size_out, pages_out, max,
                                  redir, sizeof redir);
    if (rc == VFS_REDIRECT) {
      int sr = vfs_redirect_step(cur_abs, redir);
      if (sr != 0) return sr;
      continue;
    }
    return rc;
  }
  return -ELOOP;
}

int vfs_cwd_writable(void) {
  struct process *cur = process_group(current_process());
  const char *cwd = (cur && cur->cwd[0]) ? cur->cwd : "/";
  const char *rel = 0;
  struct vfs_mount *mnt = vfs_resolve_mount(cwd, &rel);
  if (!mnt) return 0;
  return (mnt->flags & VFS_MNT_RO) ? 0 : 1;
}

int vfs_stats(uint64_t *total, uint64_t *free_bytes) {
  if (!total || !free_bytes) return -1;
  struct process *cur = process_group(current_process());
  const char *cwd = (cur && cur->cwd[0]) ? cur->cwd : "/";
  const char *rel = 0;
  struct vfs_mount *mnt = vfs_resolve_mount(cwd, &rel);
  if (!mnt || !mnt->ops || !mnt->ops->statfs) return -1;
  struct vfs_statfs sf;
  if (mnt->ops->statfs(mnt, rel, &sf) != 0) return -1;
  *total = sf.blocks * sf.bsize;
  *free_bytes = sf.bavail * sf.bsize;
  return 0;
}

int vfs_open_routed(const char *path, struct file *f) {
  if (!path || !f) return -1;

  char abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, abs, sizeof abs) != 0) return -1;

  int midx = -1;
  const char *rel = 0;
  if (!vfs_route(abs, &midx, &rel)) return 0; /* not an NFS mount */

  const struct nfs_mount *m = nfs_mount_at(midx);
  if (!m) return -1;

  struct nfs_attr attr;
  if (nfs_lookup(m, rel, &f->nfs.fh, &attr) != 0) return -1;

  /* L58: XML open log under NFS mount. */
  {
    int rl = 0;
    while (rel[rl]) rl++;
    if (rl > 4 && rel[rl - 4] == '.' &&
        (rel[rl - 3] == 'x' || rel[rl - 3] == 'X') &&
        (rel[rl - 2] == 'm' || rel[rl - 2] == 'M') &&
        (rel[rl - 1] == 'l' || rel[rl - 1] == 'L')) {
      static int xo_rows;
      if (xo_rows < 2400) {
        xo_rows++;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[XO] ");
        kl_s(&kl, rel);
        kl_c(&kl, '\n');
        kl_emit(&kl);
      } else if (xo_rows == 2400) {
        xo_rows++;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[XO] CAPPED at 2400\n");
        kl_emit(&kl);
      }
    }
  }

  f->type = FILE_TYPE_NFS;
  f->nfs.size = attr.size;
  f->nfs.cursor = 0;
  f->nfs.is_dir = (attr.type == NF3DIR);
  f->nfs.mount_idx = midx;
  struct vfs_mount *vm = vfs_resolve_mount(abs, 0);
  f->vfs_mnt = (vm && vm->type == VFS_FS_NFS) ? vm : 0;
  return 1;
}

/* ==================================================================== */
/* cp/ext2b: setattr (chmod / chown / utimensat), the vfs.h contract     */
/* ==================================================================== */

static int vfs_setattr_unstored(const struct vfs_setattr *sa) {
  if ((sa->valid & VFS_SA_UID) && sa->uid != 0) return -EPERM;
  if ((sa->valid & VFS_SA_GID) && sa->gid != 0) return -EPERM;
  return 0;
}

int vfs_setattr_path(const char *path, int follow, const struct vfs_setattr *sa) {
  if (!path || !sa) return -EFAULT;
  char cur_abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, cur_abs, sizeof cur_abs) != 0) return -ENAMETOOLONG;

  /* Virtual PTY slaves (/dev/pts/<N>) have no on-disk inode: sshd's
   * pty_setowner() chown/chmods the slave pathname directly. */
  {
    extern int l_pty_setattr_path(const char *abs_path,
                                  const struct vfs_setattr *sa)
        __attribute__((weak));
    if (l_pty_setattr_path) {
      int pr = l_pty_setattr_path(cur_abs, sa);
      if (pr != -ENOENT) return pr;
    }
  }

  for (int hop = 0; hop < VFS_MAX_SYMLINK_HOPS; hop++) {
    const char *rel = 0;
    struct vfs_mount *mnt = vfs_resolve_mount(cur_abs, &rel);
    if (!mnt || !mnt->ops) return -ENOENT;
    if (!mnt->ops->setattr) {
      extern int usock_path_setattr(const char *abs_path,
                                    const struct vfs_setattr *sa)
          __attribute__((weak));
      struct k_stat ks;
      int err = 0;
      if (file_stat_path(current_process(), cur_abs, &ks, &err) != 0)
        return -(err ? err : ENOENT);
      if ((ks.st_mode & K_S_IFMT) == K_S_IFSOCK && usock_path_setattr) {
        int ur = usock_path_setattr(cur_abs, sa);
        if (ur != -ENOENT) return ur;
      }
      if (mnt->flags & VFS_MNT_RO) return -EROFS;
      return vfs_setattr_unstored(sa);
    }

    char redir[VFS_PATH_MAX];
    redir[0] = '\0';
    int rc = mnt->ops->setattr(mnt, rel, follow, sa, redir, sizeof redir);
    if (rc == VFS_REDIRECT) {
      int sr = vfs_redirect_step(cur_abs, redir);
      if (sr != 0) return sr;
      continue;
    }
    if (rc == -ENOENT) {
      extern int usock_path_setattr(const char *abs_path,
                                    const struct vfs_setattr *sa)
          __attribute__((weak));
      if (usock_path_setattr) {
        int ur = usock_path_setattr(cur_abs, sa);
        if (ur != -ENOENT) return ur;
      }
    }
    if (rc == 0) {
      vfs_dcache_invalidate_path(mnt, rel);
      if (mnt->ops && mnt->ops->link)
        vfs_dcache_invalidate_mount(mnt);
    }
    return rc;
  }
  return -ELOOP;
}

int vfs_setattr_file(struct file *f, const struct vfs_setattr *sa) {
  if (!f || !sa) return -EBADF;
  if (f->type == FILE_TYPE_EMPTY || f->type == FILE_TYPE_UNINIT) return -EBADF;
  if (f->type == FILE_TYPE_PTY) {
    extern int l_pty_setattr_file(struct process *p, struct file *f,
                                  const struct vfs_setattr *sa)
        __attribute__((weak));
    if (l_pty_setattr_file)
      return l_pty_setattr_file(current_process(), f, sa);
  }
  if (f->type == FILE_TYPE_FIFO && f->path[0] == '/')
    return vfs_setattr_path(f->path, 0, sa);
  if (f->vfs_mnt && f->vfs_mnt->ops && f->vfs_mnt->ops->fsetattr) {
    int rc = f->vfs_mnt->ops->fsetattr(f->vfs_mnt, f, sa);
    if (rc == 0) {
      vfs_dcache_invalidate_file(f->vfs_mnt, f->path);
      if (f->type == FILE_TYPE_FAT16 && f->path[0] == '/')
        vfs_notify_event(f->path, VFS_EV_ATTRIB, 0);
    }
    return rc;
  }
  return vfs_setattr_unstored(sa);
}

__attribute__((weak)) void vfs_notify_event(const char *abs_path,
                                            uint32_t events, int is_dir) {
  (void)abs_path;
  (void)events;
  (void)is_dir;
}

__attribute__((weak)) void vfs_notify_rename(const char *old_abs,
                                             const char *new_abs, int is_dir) {
  (void)old_abs;
  (void)new_abs;
  (void)is_dir;
}
