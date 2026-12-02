/*
 * linux_compat_inotify.c - Linux inotify(7) subsystem (Gate C2).
 *
 * Implements inotify_init / inotify_init1 / inotify_add_watch /
 * inotify_rm_watch, read(2), poll(2)/epoll(7), and FIONREAD(ioctl), driven
 * by minimal OS-neutral VFS hooks (vfs_notify_event / vfs_notify_rename).
 *
 * Design:
 * - Each open inotify instance allocates a 1-page (4096-byte) circular ring
 *   holding exact wire-format Linux struct inotify_event records (16-byte
 *   header + 4-byte-aligned NUL-padded name).  Zero static BSS for queues;
 *   FIONREAD is O(1) (= inst->used bytes).
 * - Fast path in vfs_notify_event / vfs_notify_rename checks atomic
 *   g_inotify_watch_count == 0 before taking any lock (single atomic load).
 * - Lock discipline: inotify_lock is LOCK_CLASS_PROCESS (spinlock_acquire,
 *   never irqsave) and is always dropped before frame_alloc/frame_free,
 *   vfs_stat, poll_notify_obj, or user memory copies.
 */

#ifndef INOTIFY_HOST_TEST
#include <stddef.h>
#include "linux_compat_inotify.h"
#include "errno.h"
#include "frame.h"
#include "fs.h"
#include "linux_compat.h"
#include "lock.h"
#include "process.h"
#include "timer.h"
#include "vfs.h"
#else
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "linux_compat_inotify.h"
#ifndef EBADF
#define EBADF 9
#endif
#ifndef ENOMEM
#define ENOMEM 12
#endif
#ifndef EFAULT
#define EFAULT 14
#endif
#ifndef EEXIST
#define EEXIST 17
#endif
#ifndef ENOTDIR
#define ENOTDIR 20
#endif
#ifndef EINVAL
#define EINVAL 22
#endif
#ifndef ENFILE
#define ENFILE 23
#endif
#ifndef EMFILE
#define EMFILE 24
#endif
#ifndef ENOSPC
#define ENOSPC 28
#endif
#ifndef ENAMETOOLONG
#define ENAMETOOLONG 36
#endif
#ifndef ENOENT
#define ENOENT 2
#endif
#ifndef EAGAIN
#define EAGAIN 11
#endif
#ifndef EINTR
#define EINTR 4
#endif
#ifndef VFS_EV_MODIFY
#define VFS_EV_MODIFY      0x00000002u
#define VFS_EV_ATTRIB      0x00000004u
#define VFS_EV_CLOSE_WRITE 0x00000008u
#define VFS_EV_MOVED_FROM  0x00000040u
#define VFS_EV_MOVED_TO    0x00000080u
#define VFS_EV_CREATE      0x00000100u
#define VFS_EV_DELETE      0x00000200u
#define VFS_EV_DELETE_SELF 0x00000400u
#define VFS_EV_MOVE_SELF   0x00000800u
#endif
#endif

#if defined(__x86_64__) || defined(INOTIFY_HOST_TEST)
#define INOTIFY_MAX_INST    32
#define INOTIFY_MAX_WATCHES 256
#else
#define INOTIFY_MAX_INST    8
#define INOTIFY_MAX_WATCHES 32
#endif

#define INOTIFY_RING_BYTES  4096u
#define INOTIFY_RING_MASK   (INOTIFY_RING_BYTES - 1u)
#define INOTIFY_PATH_MAX    384
#define INOTIFY_NAME_MAX    255u

/* Watchable event bits accepted in inotify_add_watch(). */
#define INOTIFY_WATCH_EVENTS                                             \
  (L_IN_ACCESS | L_IN_MODIFY | L_IN_ATTRIB | L_IN_CLOSE_WRITE |          \
   L_IN_CLOSE_NOWRITE | L_IN_OPEN | L_IN_MOVED_FROM | L_IN_MOVED_TO |    \
   L_IN_CREATE | L_IN_DELETE | L_IN_DELETE_SELF | L_IN_MOVE_SELF)

#define INOTIFY_ADD_MODIFIERS                                            \
  (L_IN_ONLYDIR | L_IN_DONT_FOLLOW | L_IN_EXCL_UNLINK |                  \
   L_IN_MASK_CREATE | L_IN_MASK_ADD | L_IN_ONESHOT)

struct inotify_inst {
  int used;
  int next_wd;
  uint8_t *ring;         /* INOTIFY_RING_BYTES page */
  uint64_t ring_pa;      /* physical frame address (kernel only) */
  uint32_t head;         /* byte offset of oldest queued event */
  uint32_t tail;         /* byte offset of next write */
  uint32_t used_bytes;   /* total queued bytes (exact FIONREAD value) */
  uint32_t last_off;     /* ring offset of newest queued event (coalescing) */
  uint32_t last_len;     /* byte length of newest queued event (0 if none) */
  int overflowed;        /* 1 after IN_Q_OVERFLOW appended while full */
  uint32_t rx_gen;       /* monotonic push counter for EPOLLET */
};

struct inotify_watch {
  int used;
  int inst;
  int wd;
  int is_dir;
  uint32_t mask;         /* INOTIFY_WATCH_EVENTS [| L_IN_ONESHOT] */
  uint16_t path_len;
  char path[INOTIFY_PATH_MAX];
};

static struct inotify_inst g_inst[INOTIFY_MAX_INST];
static struct inotify_watch g_watch[INOTIFY_MAX_WATCHES];
static int g_inotify_watch_count = 0;
static uint32_t g_inotify_cookie = 0;

#ifndef INOTIFY_HOST_TEST
static spinlock_t inotify_lock;
static volatile int g_inotify_inited = 0; /* 0=uninit, 1=initing, 2=ready */

static void inotify_init_once(void) {
  if (__atomic_load_n(&g_inotify_inited, __ATOMIC_ACQUIRE) == 2) return;
  int expect = 0;
  if (__atomic_compare_exchange_n(&g_inotify_inited, &expect, 1, 0,
                                  __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    spinlock_init(&inotify_lock);
    lock_register(&inotify_lock, "inotify_lock", LOCK_RANK_BACKEND,
                  LOCK_CLASS_PROCESS);
    __atomic_store_n(&g_inotify_inited, 2, __ATOMIC_RELEASE);
  } else {
    while (__atomic_load_n(&g_inotify_inited, __ATOMIC_ACQUIRE) != 2) {
      /* spin until init owner completes spinlock_init/lock_register */
    }
  }
}

static inline void in_lock(void) {
  inotify_init_once();
  spinlock_acquire(&inotify_lock);
}
static inline void in_unlock(void) { spinlock_release(&inotify_lock); }
static inline void in_notify_inst(int slot) {
  if (slot >= 0 && slot < INOTIFY_MAX_INST) poll_notify_obj(&g_inst[slot]);
}
#else
static int g_host_notify_count[INOTIFY_MAX_INST];
static inline void in_lock(void) {}
static inline void in_unlock(void) {}
static inline void in_notify_inst(int slot) {
  if (slot >= 0 && slot < INOTIFY_MAX_INST) g_host_notify_count[slot]++;
}
#endif

/* ---- byte-wise LE wire helpers (ARM64 alignment-safe) ------------------ */

static inline void in_put32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint32_t in_ring_get32(const uint8_t *ring, uint32_t off) {
  uint32_t b0 = ring[off & INOTIFY_RING_MASK];
  uint32_t b1 = ring[(off + 1u) & INOTIFY_RING_MASK];
  uint32_t b2 = ring[(off + 2u) & INOTIFY_RING_MASK];
  uint32_t b3 = ring[(off + 3u) & INOTIFY_RING_MASK];
  return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
}

static void in_ring_write(uint8_t *ring, uint32_t off, const uint8_t *src,
                          uint32_t n) {
  for (uint32_t i = 0; i < n; i++)
    ring[(off + i) & INOTIFY_RING_MASK] = src[i];
}

static void in_ring_read(const uint8_t *ring, uint32_t off, uint8_t *dst,
                         uint32_t n) {
  for (uint32_t i = 0; i < n; i++)
    dst[i] = ring[(off + i) & INOTIFY_RING_MASK];
}

static int in_ring_eq(const uint8_t *ring, uint32_t off, const uint8_t *rec,
                      uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    if (ring[(off + i) & INOTIFY_RING_MASK] != rec[i]) return 0;
  }
  return 1;
}

/* Encode one Linux struct inotify_event into `out` (must hold >= 272 bytes).
 * Returns total record length (always 4-byte aligned, >= 16). */
static uint32_t in_encode_rec(uint8_t *out, int32_t wd, uint32_t mask,
                              uint32_t cookie, const char *name,
                              uint32_t name_len) {
  if (name_len > INOTIFY_NAME_MAX) name_len = INOTIFY_NAME_MAX;
  uint32_t aligned_len = 0;
  if (name && name_len > 0) {
    aligned_len = (name_len + 1u + 3u) & ~3u;
  }
  in_put32(out + 0, (uint32_t)wd);
  in_put32(out + 4, mask);
  in_put32(out + 8, cookie);
  in_put32(out + 12, aligned_len);
  if (aligned_len > 0) {
    for (uint32_t i = 0; i < name_len; i++) out[16u + i] = (uint8_t)name[i];
    for (uint32_t i = name_len; i < aligned_len; i++) out[16u + i] = 0;
  }
  return L_INOTIFY_HDR_SIZE + aligned_len;
}

/* Enqueue one event into inst (caller holds inotify_lock).
 * Returns 1 if an event was added (caller should notify after unlock). */
static int in_push_locked(struct inotify_inst *inst, int32_t wd, uint32_t mask,
                          uint32_t cookie, const char *name,
                          uint32_t name_len) {
  if (!inst->used || !inst->ring) return 0;
  uint8_t rec[L_INOTIFY_HDR_SIZE + INOTIFY_NAME_MAX + 5u];
  uint32_t rlen = in_encode_rec(rec, wd, mask, cookie, name, name_len);

  /* Coalesce exact duplicate of newest queued event (Linux inotify rule;
   * never coalesce IN_Q_OVERFLOW or IN_IGNORED). */
  if (inst->used_bytes > 0 && inst->last_len == rlen &&
      !(mask & (L_IN_Q_OVERFLOW | L_IN_IGNORED)) &&
      in_ring_eq(inst->ring, inst->last_off, rec, rlen)) {
    return 0;
  }

  /* Reserve 16 bytes at the end of the ring so IN_Q_OVERFLOW always fits. */
  uint32_t soft_cap = INOTIFY_RING_BYTES - L_INOTIFY_HDR_SIZE;
  if (inst->used_bytes + rlen > soft_cap) {
    if (!inst->overflowed &&
        inst->used_bytes + L_INOTIFY_HDR_SIZE <= INOTIFY_RING_BYTES) {
      uint8_t ov[L_INOTIFY_HDR_SIZE];
      in_encode_rec(ov, -1, L_IN_Q_OVERFLOW, 0, 0, 0);
      inst->last_off = inst->tail;
      inst->last_len = L_INOTIFY_HDR_SIZE;
      in_ring_write(inst->ring, inst->tail, ov, L_INOTIFY_HDR_SIZE);
      inst->tail = (inst->tail + L_INOTIFY_HDR_SIZE) & INOTIFY_RING_MASK;
      inst->used_bytes += L_INOTIFY_HDR_SIZE;
      inst->overflowed = 1;
      inst->rx_gen++;
      return 1;
    }
    return 0;
  }

  inst->last_off = inst->tail;
  inst->last_len = rlen;
  in_ring_write(inst->ring, inst->tail, rec, rlen);
  inst->tail = (inst->tail + rlen) & INOTIFY_RING_MASK;
  inst->used_bytes += rlen;
  inst->rx_gen++;
  return 1;
}

/* ---- path normalization & splitting ------------------------------------ */

/* Normalize absolute path: collapse repeated '/', strip trailing '/' except
 * for root "/".  Returns length or -ENAMETOOLONG. */
static int in_norm_path(const char *src, char *dst, int cap) {
  if (!src || src[0] != '/') return -EINVAL;
  int out = 0;
  for (int i = 0; src[i]; i++) {
    char c = src[i];
    if (c == '/' && out > 0 && dst[out - 1] == '/') continue;
    if (out >= cap - 1) return -ENAMETOOLONG;
    dst[out++] = c;
  }
  while (out > 1 && dst[out - 1] == '/') out--;
  dst[out] = '\0';
  return out;
}

/* Split normalized absolute path `norm` into parent directory and basename.
 * Returns 1 if it has a parent + basename, 0 for root "/". */
static int in_split_parent(const char *norm, int nlen, char *parent, int pcap,
                           const char **base_out, uint32_t *blen_out) {
  if (nlen <= 1) return 0; /* "/" has no parent */
  int slash = nlen - 1;
  while (slash > 0 && norm[slash] != '/') slash--;
  int plen = (slash == 0) ? 1 : slash;
  if (plen >= pcap) return 0;
  for (int i = 0; i < plen; i++) parent[i] = norm[i];
  parent[plen] = '\0';
  *base_out = norm + slash + 1;
  *blen_out = (uint32_t)(nlen - (slash + 1));
  return (*blen_out > 0);
}

static int in_path_eq(const char *a, int alen, const char *b, int blen) {
  if (alen != blen) return 0;
  for (int i = 0; i < alen; i++)
    if (a[i] != b[i]) return 0;
  return 1;
}

/* ---- instance & watch management --------------------------------------- */

int l_inotify_new(int flags) {
  if (flags & ~(L_IN_NONBLOCK | L_IN_CLOEXEC)) return -EINVAL;

#ifndef INOTIFY_HOST_TEST
  uint64_t pa = frame_alloc_zeroed();
  if (!pa) return -ENOMEM;
  uint8_t *ring = (uint8_t *)phys_to_virt(pa);
#else
  uint64_t pa = 0;
  uint8_t *ring = (uint8_t *)calloc(1, INOTIFY_RING_BYTES);
  if (!ring) return -ENOMEM;
#endif

  in_lock();
  int slot = -1;
  for (int i = 0; i < INOTIFY_MAX_INST; i++) {
    if (!g_inst[i].used) {
      g_inst[i].used = 1;
      g_inst[i].next_wd = 1;
      g_inst[i].ring = ring;
      g_inst[i].ring_pa = pa;
      g_inst[i].head = 0;
      g_inst[i].tail = 0;
      g_inst[i].used_bytes = 0;
      g_inst[i].last_off = 0;
      g_inst[i].last_len = 0;
      g_inst[i].overflowed = 0;
      g_inst[i].rx_gen = 0;
      slot = i;
      break;
    }
  }
  in_unlock();

  if (slot < 0) {
#ifndef INOTIFY_HOST_TEST
    frame_free(pa);
#else
    free(ring);
#endif
    return -EMFILE;
  }
  return slot;
}

void l_inotify_release(int slot) {
  if (slot < 0 || slot >= INOTIFY_MAX_INST) return;
  uint64_t pa = 0;
  uint8_t *ring = 0;

  in_lock();
  if (g_inst[slot].used) {
    int removed = 0;
    for (int i = 0; i < INOTIFY_MAX_WATCHES; i++) {
      if (g_watch[i].used && g_watch[i].inst == slot) {
        g_watch[i].used = 0;
        removed++;
      }
    }
    if (removed > 0)
      __atomic_fetch_sub(&g_inotify_watch_count, removed, __ATOMIC_RELAXED);
    pa = g_inst[slot].ring_pa;
    ring = g_inst[slot].ring;
    g_inst[slot].ring = 0;
    g_inst[slot].ring_pa = 0;
    g_inst[slot].used = 0;
    g_inst[slot].used_bytes = 0;
  }
  in_unlock();

#ifndef INOTIFY_HOST_TEST
  if (pa) frame_free(pa);
  (void)ring;
#else
  free(ring);
  (void)pa;
#endif
}

int l_inotify_add_watch(int slot, const char *abs_path, uint32_t mask,
                        int is_dir) {
  if (slot < 0 || slot >= INOTIFY_MAX_INST) return -EINVAL;
  if ((mask & INOTIFY_WATCH_EVENTS) == 0) return -EINVAL;
  if ((mask & (L_IN_MASK_ADD | L_IN_MASK_CREATE)) ==
      (L_IN_MASK_ADD | L_IN_MASK_CREATE))
    return -EINVAL;
  if ((mask & L_IN_ONLYDIR) && !is_dir) return -ENOTDIR;

  char norm[INOTIFY_PATH_MAX];
  int nlen = in_norm_path(abs_path, norm, sizeof norm);
  if (nlen < 0) return nlen;

  uint32_t stored_mask =
      (mask & INOTIFY_WATCH_EVENTS) | (mask & L_IN_ONESHOT);

  in_lock();
  if (!g_inst[slot].used) {
    in_unlock();
    return -EBADF;
  }

  /* Check for an existing watch on the same path in this instance. */
  int free_idx = -1;
  for (int i = 0; i < INOTIFY_MAX_WATCHES; i++) {
    if (!g_watch[i].used) {
      if (free_idx < 0) free_idx = i;
      continue;
    }
    if (g_watch[i].inst == slot &&
        in_path_eq(g_watch[i].path, (int)g_watch[i].path_len, norm, nlen)) {
      if (mask & L_IN_MASK_CREATE) {
        in_unlock();
        return -EEXIST;
      }
      if (mask & L_IN_MASK_ADD)
        g_watch[i].mask |= stored_mask;
      else
        g_watch[i].mask = stored_mask;
      g_watch[i].is_dir = is_dir ? 1 : 0;
      int wd = g_watch[i].wd;
      in_unlock();
      return wd;
    }
  }

  if (free_idx < 0) {
    in_unlock();
    return -ENOSPC;
  }

  int wd = g_inst[slot].next_wd++;
  if (g_inst[slot].next_wd <= 0) g_inst[slot].next_wd = 1;
  struct inotify_watch *w = &g_watch[free_idx];
  w->used = 1;
  w->inst = slot;
  w->wd = wd;
  w->is_dir = is_dir ? 1 : 0;
  w->mask = stored_mask;
  w->path_len = (uint16_t)nlen;
  for (int i = 0; i <= nlen; i++) w->path[i] = norm[i];
  __atomic_fetch_add(&g_inotify_watch_count, 1, __ATOMIC_RELAXED);
  in_unlock();
  return wd;
}

int l_inotify_rm_watch(int slot, int wd) {
  if (slot < 0 || slot >= INOTIFY_MAX_INST || wd <= 0) return -EINVAL;
  int found = 0;
  int notify = 0;

  in_lock();
  if (!g_inst[slot].used) {
    in_unlock();
    return -EBADF;
  }
  for (int i = 0; i < INOTIFY_MAX_WATCHES; i++) {
    if (g_watch[i].used && g_watch[i].inst == slot && g_watch[i].wd == wd) {
      g_watch[i].used = 0;
      __atomic_fetch_sub(&g_inotify_watch_count, 1, __ATOMIC_RELAXED);
      notify = in_push_locked(&g_inst[slot], wd, L_IN_IGNORED, 0, 0, 0);
      found = 1;
      break;
    }
  }
  in_unlock();

  if (!found) return -EINVAL;
  if (notify) in_notify_inst(slot);
  return 0;
}

int l_inotify_avail(int slot) {
  if (slot < 0 || slot >= INOTIFY_MAX_INST) return 0;
  in_lock();
  int n = g_inst[slot].used ? (int)g_inst[slot].used_bytes : 0;
  in_unlock();
  return n;
}

int l_inotify_ready(int slot) {
  if (slot < 0 || slot >= INOTIFY_MAX_INST) return 0;
  return __atomic_load_n(&g_inst[slot].used_bytes, __ATOMIC_ACQUIRE) > 0;
}

const void *l_inotify_key(int slot) {
  if (slot < 0 || slot >= INOTIFY_MAX_INST) return 0;
  return &g_inst[slot];
}

uint32_t l_inotify_rx_gen(int slot) {
  if (slot < 0 || slot >= INOTIFY_MAX_INST) return 0;
  return __atomic_load_n(&g_inst[slot].rx_gen, __ATOMIC_ACQUIRE);
}

/* Dequeue as many whole events as fit in `cap` bytes into kernel/host `dst`.
 * Returns bytes copied (>0), 0 if queue empty, or -EINVAL if cap is smaller
 * than the head event (without consuming the head event!). */
static int in_dequeue_chunk(int slot, uint8_t *dst, int cap) {
  in_lock();
  struct inotify_inst *inst = &g_inst[slot];
  if (!inst->used || !inst->ring) {
    in_unlock();
    return -EBADF;
  }
  if (inst->used_bytes == 0) {
    in_unlock();
    return 0;
  }
  uint32_t head_len = in_ring_get32(inst->ring, inst->head + 12u);
  uint32_t rec_len = L_INOTIFY_HDR_SIZE + head_len;
  if (rec_len > (uint32_t)cap) {
    in_unlock();
    return -EINVAL;
  }
  int copied = 0;
  while (inst->used_bytes >= L_INOTIFY_HDR_SIZE) {
    uint32_t nl = in_ring_get32(inst->ring, inst->head + 12u);
    uint32_t rl = L_INOTIFY_HDR_SIZE + nl;
    if (rl > inst->used_bytes) break;
    if (copied + (int)rl > cap) break;
    in_ring_read(inst->ring, inst->head, dst + copied, rl);
    inst->head = (inst->head + rl) & INOTIFY_RING_MASK;
    inst->used_bytes -= rl;
    copied += (int)rl;
  }
  if (inst->used_bytes == 0) {
    inst->last_len = 0;
    inst->overflowed = 0;
  }
  in_unlock();
  return copied;
}

/* ---- VFS event delivery hooks ------------------------------------------ */

void vfs_notify_event(const char *abs_path, uint32_t events, int is_dir) {
  if (__atomic_load_n(&g_inotify_watch_count, __ATOMIC_RELAXED) <= 0) return;
  if (!abs_path || abs_path[0] != '/' || events == 0) return;

  char norm[INOTIFY_PATH_MAX];
  int nlen = in_norm_path(abs_path, norm, sizeof norm);
  if (nlen < 0) return;

  char parent[INOTIFY_PATH_MAX];
  const char *base = 0;
  uint32_t blen = 0;
  int has_parent = in_split_parent(norm, nlen, parent, sizeof parent, &base, &blen);
  int plen = 0;
  if (has_parent) {
    while (parent[plen]) plen++;
  }

  uint32_t notify_mask = 0; /* bitmask of instances (INOTIFY_MAX_INST <= 32) */
  uint32_t dir_bit = is_dir ? L_IN_ISDIR : 0;

  in_lock();
  for (int i = 0; i < INOTIFY_MAX_WATCHES; i++) {
    struct inotify_watch *w = &g_watch[i];
    if (!w->used) continue;
    int slot = w->inst;
    if (slot < 0 || slot >= INOTIFY_MAX_INST || !g_inst[slot].used) continue;

    /* 1. Direct watch on `norm` itself (no filename). */
    if (in_path_eq(w->path, (int)w->path_len, norm, nlen)) {
      uint32_t self_ev = events & (L_IN_MODIFY | L_IN_ATTRIB | L_IN_CLOSE_WRITE |
                                   L_IN_DELETE_SELF | L_IN_MOVE_SELF);
      int deleted = (events & (VFS_EV_DELETE | VFS_EV_DELETE_SELF)) != 0;
      if (deleted) self_ev |= L_IN_DELETE_SELF;
      uint32_t hit = self_ev & w->mask;
      if (hit) {
        if (in_push_locked(&g_inst[slot], w->wd, hit, 0, 0, 0))
          notify_mask |= (1u << slot);
      }
      if (deleted || (hit && (w->mask & L_IN_ONESHOT))) {
        int wd = w->wd;
        w->used = 0;
        __atomic_fetch_sub(&g_inotify_watch_count, 1, __ATOMIC_RELAXED);
        if (in_push_locked(&g_inst[slot], wd, L_IN_IGNORED, 0, 0, 0))
          notify_mask |= (1u << slot);
      }
      continue;
    }

    /* 2. Parent directory watch (carries child basename + IN_ISDIR if dir). */
    if (has_parent &&
        in_path_eq(w->path, (int)w->path_len, parent, plen)) {
      uint32_t child_ev = events & (L_IN_CREATE | L_IN_DELETE | L_IN_MODIFY |
                                    L_IN_ATTRIB | L_IN_CLOSE_WRITE);
      uint32_t hit = child_ev & w->mask;
      if (hit) {
        if (in_push_locked(&g_inst[slot], w->wd, hit | dir_bit, 0, base, blen))
          notify_mask |= (1u << slot);
        if (w->mask & L_IN_ONESHOT) {
          int wd = w->wd;
          w->used = 0;
          __atomic_fetch_sub(&g_inotify_watch_count, 1, __ATOMIC_RELAXED);
          if (in_push_locked(&g_inst[slot], wd, L_IN_IGNORED, 0, 0, 0))
            notify_mask |= (1u << slot);
        }
      }
    }
  }
  in_unlock();

  for (int s = 0; s < INOTIFY_MAX_INST; s++) {
    if (notify_mask & (1u << s)) in_notify_inst(s);
  }
}

void vfs_notify_rename(const char *old_abs, const char *new_abs, int is_dir) {
  if (__atomic_load_n(&g_inotify_watch_count, __ATOMIC_RELAXED) <= 0) return;
  if (!old_abs || !new_abs || old_abs[0] != '/' || new_abs[0] != '/') return;

  char norm_old[INOTIFY_PATH_MAX], norm_new[INOTIFY_PATH_MAX];
  int olen = in_norm_path(old_abs, norm_old, sizeof norm_old);
  int nlen = in_norm_path(new_abs, norm_new, sizeof norm_new);
  if (olen < 0 || nlen < 0) return;

  char old_par[INOTIFY_PATH_MAX], new_par[INOTIFY_PATH_MAX];
  const char *old_base = 0, *new_base = 0;
  uint32_t old_blen = 0, new_blen = 0;
  int has_old_par = in_split_parent(norm_old, olen, old_par, sizeof old_par,
                                    &old_base, &old_blen);
  int has_new_par = in_split_parent(norm_new, nlen, new_par, sizeof new_par,
                                    &new_base, &new_blen);
  int old_plen = 0, new_plen = 0;
  if (has_old_par) while (old_par[old_plen]) old_plen++;
  if (has_new_par) while (new_par[new_plen]) new_plen++;

  uint32_t cookie = __atomic_add_fetch(&g_inotify_cookie, 1u, __ATOMIC_RELAXED);
  if (cookie == 0)
    cookie = __atomic_add_fetch(&g_inotify_cookie, 1u, __ATOMIC_RELAXED);

  uint32_t dir_bit = is_dir ? L_IN_ISDIR : 0;
  uint32_t notify_mask = 0;

  in_lock();
  for (int i = 0; i < INOTIFY_MAX_WATCHES; i++) {
    struct inotify_watch *w = &g_watch[i];
    if (!w->used) continue;
    int slot = w->inst;
    if (slot < 0 || slot >= INOTIFY_MAX_INST || !g_inst[slot].used) continue;

    /* 1. Direct watch on renamed object: emit IN_MOVE_SELF & track new path. */
    if (in_path_eq(w->path, (int)w->path_len, norm_old, olen)) {
      int hit = (w->mask & L_IN_MOVE_SELF) != 0;
      if (hit) {
        if (in_push_locked(&g_inst[slot], w->wd, L_IN_MOVE_SELF, 0, 0, 0))
          notify_mask |= (1u << slot);
      }
      w->path_len = (uint16_t)nlen;
      for (int k = 0; k <= nlen; k++) w->path[k] = norm_new[k];
      if (hit && (w->mask & L_IN_ONESHOT)) {
        int wd = w->wd;
        w->used = 0;
        __atomic_fetch_sub(&g_inotify_watch_count, 1, __ATOMIC_RELAXED);
        if (in_push_locked(&g_inst[slot], wd, L_IN_IGNORED, 0, 0, 0))
          notify_mask |= (1u << slot);
      }
      continue;
    }

    int fired = 0;
    /* 2. Old parent receives IN_MOVED_FROM with cookie. */
    if (has_old_par && (w->mask & L_IN_MOVED_FROM) &&
        in_path_eq(w->path, (int)w->path_len, old_par, old_plen)) {
      if (in_push_locked(&g_inst[slot], w->wd, L_IN_MOVED_FROM | dir_bit,
                         cookie, old_base, old_blen))
        notify_mask |= (1u << slot);
      fired = 1;
    }

    /* 3. New parent receives IN_MOVED_TO with the SAME cookie (even when
     *    old_par == new_par, both IN_MOVED_FROM and IN_MOVED_TO are emitted!). */
    if (has_new_par && (w->mask & L_IN_MOVED_TO) &&
        in_path_eq(w->path, (int)w->path_len, new_par, new_plen)) {
      if (in_push_locked(&g_inst[slot], w->wd, L_IN_MOVED_TO | dir_bit,
                         cookie, new_base, new_blen))
        notify_mask |= (1u << slot);
      fired = 1;
    }

    if (fired && (w->mask & L_IN_ONESHOT)) {
      int wd = w->wd;
      w->used = 0;
      __atomic_fetch_sub(&g_inotify_watch_count, 1, __ATOMIC_RELAXED);
      if (in_push_locked(&g_inst[slot], wd, L_IN_IGNORED, 0, 0, 0))
        notify_mask |= (1u << slot);
    }
  }
  in_unlock();

  for (int s = 0; s < INOTIFY_MAX_INST; s++) {
    if (notify_mask & (1u << s)) in_notify_inst(s);
  }
}

#ifndef INOTIFY_HOST_TEST

/* ---- Kernel read(2) & syscall glue ------------------------------------- */

static int in_copy_out(struct process *cur, void *dst, int off,
                       const uint8_t *src, int n) {
  if (cur && cur->as) {
    return l_copy_to_user(cur, (uint64_t)(uintptr_t)dst + (uint64_t)off, src,
                          (size_t)n);
  }
  uint8_t *d = (uint8_t *)dst + off;
  for (int i = 0; i < n; i++) d[i] = src[i];
  return 0;
}

int l_inotify_read(struct file *f, void *buf, int size) {
  if (!f || f->type != FILE_TYPE_INOTIFY) return -EBADF;
  if (size < (int)L_INOTIFY_HDR_SIZE) return -EINVAL;
  int slot = f->inotify.slot;
  if (slot < 0 || slot >= INOTIFY_MAX_INST) return -EBADF;

  struct process *cur = current_process();
  if (cur && cur->as &&
      !l_user_ok(cur, (uint64_t)(uintptr_t)buf, (uint64_t)size, 1))
    return -EFAULT;

  for (;;) {
    uint64_t seen = poll_seq_snapshot();
    uint8_t kbuf[512];
    int total = 0;
    while (total < size) {
      int rem = size - total;
      if (rem > (int)sizeof kbuf) rem = (int)sizeof kbuf;
      int r = in_dequeue_chunk(slot, kbuf, rem);
      if (r < 0) {
        if (total > 0) return total;
        return r; /* -EINVAL on short buffer, -EBADF */
      }
      if (r == 0) break;
      if (in_copy_out(cur, buf, total, kbuf, r) != 0)
        return total > 0 ? total : -EFAULT;
      total += r;
      /* Stop if remaining space cannot even hold a minimal 16-byte header. */
      if (size - total < (int)L_INOTIFY_HDR_SIZE) break;
    }
    if (total > 0) return total;
    if (f->open_flags & L_IN_NONBLOCK) return -EAGAIN;
    if (!cur) return -EAGAIN;

    uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
    if (linux_compat_sig_deliverable(cur)) {
      spinlock_release_irqrestore(&proc_lock, pf);
      return -EINTR;
    }
    if (!process_park_ok_locked(cur)) {
      spinlock_release_irqrestore(&proc_lock, pf);
      return -EINTR;
    }
    if (poll_park_bloom_locked(cur, seen, 1ull << poll_key_bit(&g_inst[slot]))) {
      spinlock_release_irqrestore(&proc_lock, pf);
      continue;
    }
    proc_set_deadline_us(cur, timer_get_us() + 250000);
    cur->state = PROC_STATE_BLOCKED;
    spinlock_release_irqrestore(&proc_lock, pf);
    return -2; /* parked: syscall restarts on wake */
  }
}

int l_inotify_sys_init1(struct process *p, int flags) {
  if (flags & ~(L_IN_NONBLOCK | L_IN_CLOEXEC)) return -EINVAL;
  return file_inotify_create(p, flags);
}

int l_inotify_sys_add_watch(struct process *p, int fd, const char *path,
                            uint32_t mask) {
  int slot = file_inotify_slot(p, fd);
  if (slot < 0) return slot; /* -EBADF or -EINVAL */
  if (!path || path[0] == '\0') return -ENOENT;
  if ((mask & INOTIFY_WATCH_EVENTS) == 0) return -EINVAL;
  if ((mask & (L_IN_MASK_ADD | L_IN_MASK_CREATE)) ==
      (L_IN_MASK_ADD | L_IN_MASK_CREATE))
    return -EINVAL;

  char abs[VFS_PATH_MAX];
  {
    extern int linux_ns_has_chroot(struct process *p) __attribute__((weak));
    extern int linux_ns_resolve_path(struct process *p, int dirfd,
                                     const char *user_path, char *host_abs,
                                     int cap) __attribute__((weak));
    if (p && linux_ns_has_chroot && linux_ns_has_chroot(p)) {
      if (!linux_ns_resolve_path) return -EACCES;
      int rr = linux_ns_resolve_path(p, -100 /* AT_FDCWD */, path, abs,
                                     (int)sizeof abs);
      if (rr != 0) return rr;
    } else {
      if (vfs_abs_path(path, abs, sizeof abs) != 0) return -ENAMETOOLONG;
    }
  }

  struct k_stat st;
  int follow = (mask & L_IN_DONT_FOLLOW) == 0;
  int sr = vfs_stat(abs, follow, &st);
  if (sr != 0) {
    /* Fallback to file_stat_path_ex for virtual /dev or /proc paths if needed. */
    int err = 0;
    if (file_stat_path_ex(p, abs, follow, &st, &err) != 0)
      return sr < 0 ? sr : -(err ? err : ENOENT);
  }
  int is_dir = ((st.st_mode & K_S_IFMT) == K_S_IFDIR);
  if ((mask & L_IN_ONLYDIR) && !is_dir) return -ENOTDIR;

  return l_inotify_add_watch(slot, abs, mask, is_dir);
}

int l_inotify_sys_rm_watch(struct process *p, int fd, int wd) {
  int slot = file_inotify_slot(p, fd);
  if (slot < 0) return slot;
  return l_inotify_rm_watch(slot, wd);
}

/* ---- Kernel unit tests ------------------------------------------------- */
#ifdef KERNEL_MODE_UNIT_TEST
#include "unit_test.h"
#include "tmpfs.h"
extern int process_kill(int pid);

static uint32_t ut_get32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static int ut_str_eq(const char *a, const char *b) {
  while (*a && *b && *a == *b) { a++; b++; }
  return *a == 0 && *b == 0;
}

void inotify_test_suite(void) {
  uart_puts("inotify_test_suite:\n");
  uart_puts("  Running test_inotify_vfs_roundtrip...\n");
  tests_run++;

  int pid = process_create();
  ASSERT(pid >= 0);
  struct process *cur = process_get_pcb(pid);
  cur->is_kernel_process = 1;
  /* Route /tmp through tmpfs (VFS_MNT_LINUX_ONLY) so disk block-cache warming
   * does not skew the exact ring-frame leak assertion below. */
  cur->abi_flags |= PROC_FLAG_LINUX_ABI;
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);

  /* Warm up tmpfs mount/node table AND lazy global file table / pipe pools
   * before capturing frame baseline so one-time chunk growth does not mask
   * or mimic ring-frame leaks. */
  (void)vfs_unlink("/tmp/in_ut/a.txt");
  (void)vfs_unlink("/tmp/in_ut/b.txt");
  (void)vfs_rmdir("/tmp/in_ut/sub");
  (void)vfs_rmdir("/tmp/in_ut");
  EXPECT_EQ(vfs_mkdir_mode("/tmp/in_ut", 0755), 0);
  {
    int wp[2];
    if (file_pipe(cur, wp) == 0) {
      int wi = l_inotify_sys_init1(cur, L_IN_NONBLOCK);
      if (wi >= 0) file_close(cur, wi);
      file_close(cur, wp[0]);
      file_close(cur, wp[1]);
    }
  }

  int frames_before = frame_free_count();
  int fds_before = cur->num_open_fds;

  /* 1. Invalid flags -> -EINVAL; invalid/non-inotify fds -> -EBADF / -EINVAL */
  EXPECT_EQ(l_inotify_sys_init1(cur, 0x1234), -EINVAL);
  EXPECT_EQ(l_inotify_sys_add_watch(cur, 99, "/tmp", L_IN_CREATE), -EBADF);
  int pfd[2];
  EXPECT_EQ(file_pipe(cur, pfd), 0);
  EXPECT_EQ(l_inotify_sys_add_watch(cur, pfd[0], "/tmp", L_IN_CREATE), -EINVAL);
  EXPECT_EQ(l_inotify_sys_rm_watch(cur, pfd[0], 1), -EINVAL);
  EXPECT_EQ(file_close(cur, pfd[0]), 0);
  EXPECT_EQ(file_close(cur, pfd[1]), 0);

  /* 2. Create non-blocking inotify instance + watch /tmp/in_ut. */
  int ifd = l_inotify_sys_init1(cur, L_IN_NONBLOCK | L_IN_CLOEXEC);
  ASSERT(ifd >= 0);
  EXPECT_EQ(file_fcntl(cur, ifd, K_F_GETFD, 0), K_FD_CLOEXEC);
  EXPECT_EQ(file_available(cur, ifd), 0);

  /* Empty non-blocking read -> -EAGAIN; short buffer -> -EINVAL. */
  uint8_t evbuf[512];
  EXPECT_EQ(file_read(cur, ifd, evbuf, 8, 0), -EINVAL);
  EXPECT_EQ(file_read(cur, ifd, evbuf, sizeof evbuf, 0), -EAGAIN);

  int wd = l_inotify_sys_add_watch(
      cur, ifd, "/tmp/in_ut",
      L_IN_CREATE | L_IN_DELETE | L_IN_MODIFY | L_IN_CLOSE_WRITE |
          L_IN_MOVED_FROM | L_IN_MOVED_TO | L_IN_ATTRIB);
  ASSERT(wd >= 1);

  /* Duplicate add with IN_MASK_CREATE -> -EEXIST; empty mask -> -EINVAL. */
  EXPECT_EQ(l_inotify_sys_add_watch(cur, ifd, "/tmp/in_ut",
                                    L_IN_CREATE | L_IN_MASK_CREATE),
            -EEXIST);
  EXPECT_EQ(l_inotify_sys_add_watch(cur, ifd, "/tmp/in_ut", 0), -EINVAL);

  /* 3. Create, write, chmod, close_write -> verify events + FIONREAD + poll. */
  int fd = file_open(cur, "/tmp/in_ut/a.txt", 0x40 /* O_CREAT */ | 0x2 /* O_RDWR */);
  ASSERT(fd >= 0);
  EXPECT_EQ(file_write(cur, fd, "hello", 5, 0), 5);
  struct vfs_setattr sa;
  for (size_t k = 0; k < sizeof sa; k++) ((uint8_t *)&sa)[k] = 0;
  sa.valid = VFS_SA_MODE;
  sa.mode = 0600;
  EXPECT_EQ(vfs_setattr_path("/tmp/in_ut/a.txt", 1, &sa), 0);
  EXPECT_EQ(file_close(cur, fd), 0);

  /* IN_ONLYDIR on regular file -> -ENOTDIR. */
  EXPECT_EQ(l_inotify_sys_add_watch(cur, ifd, "/tmp/in_ut/a.txt",
                                    L_IN_ATTRIB | L_IN_ONLYDIR),
            -ENOTDIR);

  /* FIONREAD must be > 0 and match total read bytes. */
  int avail = file_available(cur, ifd);
  ASSERT(avail >= 4 * (16 + 8));
  /* Short buffer smaller than first named record (16 + 8 = 24) -> -EINVAL
   * without consuming the queue! */
  EXPECT_EQ(file_read(cur, ifd, evbuf, 20, 0), -EINVAL);
  EXPECT_EQ(file_available(cur, ifd), avail);

  int got = file_read(cur, ifd, evbuf, sizeof evbuf, 0);
  EXPECT_EQ(got, avail);
  EXPECT_EQ(file_available(cur, ifd), 0);

  /* Walk events: CREATE, MODIFY, ATTRIB, CLOSE_WRITE on "a.txt". */
  uint32_t seen_mask = 0;
  int off = 0, ev_cnt = 0;
  while (off < got) {
    int32_t ewd = (int32_t)ut_get32(evbuf + off + 0);
    uint32_t em = ut_get32(evbuf + off + 4);
    uint32_t elen = ut_get32(evbuf + off + 12);
    EXPECT_EQ(ewd, wd);
    EXPECT_EQ((elen & 3u), 0u);
    ASSERT(elen >= 8u);
    EXPECT_EQ(ut_str_eq((const char *)(evbuf + off + 16), "a.txt"), 1);
    seen_mask |= em;
    off += (int)(16u + elen);
    ev_cnt++;
  }
  EXPECT_EQ(ev_cnt, 4);
  EXPECT_EQ(seen_mask,
            L_IN_CREATE | L_IN_MODIFY | L_IN_ATTRIB | L_IN_CLOSE_WRITE);

  /* 4. Rename -> IN_MOVED_FROM + IN_MOVED_TO with identical non-zero cookie. */
  EXPECT_EQ(vfs_rename("/tmp/in_ut/a.txt", "/tmp/in_ut/b.txt"), 0);
  got = file_read(cur, ifd, evbuf, sizeof evbuf, 0);
  ASSERT(got > 0);
  uint32_t c_from = 0, c_to = 0;
  off = 0;
  while (off < got) {
    uint32_t em = ut_get32(evbuf + off + 4);
    uint32_t ec = ut_get32(evbuf + off + 8);
    uint32_t elen = ut_get32(evbuf + off + 12);
    const char *nm = (const char *)(evbuf + off + 16);
    if (em & L_IN_MOVED_FROM) {
      c_from = ec;
      EXPECT_EQ(ut_str_eq(nm, "a.txt"), 1);
    } else if (em & L_IN_MOVED_TO) {
      c_to = ec;
      EXPECT_EQ(ut_str_eq(nm, "b.txt"), 1);
    }
    off += (int)(16u + elen);
  }
  ASSERT(c_from != 0);
  EXPECT_EQ(c_from, c_to);

  /* 5. Direct watch on file + unlink -> IN_DELETE (parent) + IN_DELETE_SELF +
   *    IN_IGNORED (direct watch). */
  int wfile = l_inotify_sys_add_watch(cur, ifd, "/tmp/in_ut/b.txt",
                                      L_IN_DELETE_SELF);
  ASSERT(wfile > wd);
  EXPECT_EQ(vfs_unlink("/tmp/in_ut/b.txt"), 0);
  got = file_read(cur, ifd, evbuf, sizeof evbuf, 0);
  ASSERT(got > 0);
  int saw_del = 0, saw_dself = 0, saw_ign = 0;
  off = 0;
  while (off < got) {
    int32_t ewd = (int32_t)ut_get32(evbuf + off + 0);
    uint32_t em = ut_get32(evbuf + off + 4);
    uint32_t elen = ut_get32(evbuf + off + 12);
    if (ewd == wd && (em & L_IN_DELETE)) saw_del = 1;
    if (ewd == wfile && (em & L_IN_DELETE_SELF)) saw_dself = 1;
    if (ewd == wfile && (em & L_IN_IGNORED)) saw_ign = 1;
    off += (int)(16u + elen);
  }
  EXPECT_EQ(saw_del, 1);
  EXPECT_EQ(saw_dself, 1);
  EXPECT_EQ(saw_ign, 1);

  /* 6. mkdir / rmdir -> IN_CREATE|IN_ISDIR and IN_DELETE|IN_ISDIR. */
  EXPECT_EQ(vfs_mkdir_mode("/tmp/in_ut/sub", 0755), 0);
  EXPECT_EQ(vfs_rmdir("/tmp/in_ut/sub"), 0);
  got = file_read(cur, ifd, evbuf, sizeof evbuf, 0);
  ASSERT(got > 0);
  int saw_cdir = 0, saw_ddir = 0;
  off = 0;
  while (off < got) {
    uint32_t em = ut_get32(evbuf + off + 4);
    uint32_t elen = ut_get32(evbuf + off + 12);
    if (em == (L_IN_CREATE | L_IN_ISDIR)) saw_cdir = 1;
    if (em == (L_IN_DELETE | L_IN_ISDIR)) saw_ddir = 1;
    off += (int)(16u + elen);
  }
  EXPECT_EQ(saw_cdir, 1);
  EXPECT_EQ(saw_ddir, 1);

  /* 7. inotify_rm_watch emits IN_IGNORED and rejects second removal. */
  EXPECT_EQ(l_inotify_sys_rm_watch(cur, ifd, wd), 0);
  EXPECT_EQ(l_inotify_sys_rm_watch(cur, ifd, wd), -EINVAL);
  got = file_read(cur, ifd, evbuf, sizeof evbuf, 0);
  EXPECT_EQ(got, 16);
  EXPECT_EQ((int32_t)ut_get32(evbuf + 0), wd);
  EXPECT_EQ(ut_get32(evbuf + 4), L_IN_IGNORED);
  EXPECT_EQ(ut_get32(evbuf + 12), 0u);

  EXPECT_EQ(file_close(cur, ifd), 0);
  EXPECT_EQ(vfs_rmdir("/tmp/in_ut"), 0);
  EXPECT_EQ(cur->num_open_fds, fds_before);
  EXPECT_EQ(frame_free_count(), frames_before);

  set_current_process_pid(0, old_pid);
  process_kill(pid);
}
#endif /* KERNEL_MODE_UNIT_TEST */
#else /* INOTIFY_HOST_TEST */

int l_inotify_host_read(int slot, void *buf, int size) {
  if (size < (int)L_INOTIFY_HDR_SIZE) return -EINVAL;
  if (slot < 0 || slot >= INOTIFY_MAX_INST) return -EBADF;
  int r = in_dequeue_chunk(slot, (uint8_t *)buf, size);
  if (r == 0) return -EAGAIN;
  return r;
}

int l_inotify_host_notify_count(int slot) {
  if (slot < 0 || slot >= INOTIFY_MAX_INST) return 0;
  return g_host_notify_count[slot];
}

int l_inotify_host_watch_count(void) {
  return g_inotify_watch_count;
}

#endif /* !INOTIFY_HOST_TEST */
