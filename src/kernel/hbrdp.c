/*
 * hbrdp.c - /dev/hbrdp kernel frame capture & input injection subsystem.
 *
 * Implements Locked Contract A (src/include/hbrdp.h):
 *   - Triple-buffered normal WB cacheable RAM ring backed by a shared vm_object
 *     dynamically allocated from the kernel frame pool on HBRDP_IOC_START_CAPTURE
 *     (zero .bss footprint for frames; zero hook overhead when capture_refs == 0).
 *   - Lock-free / leaf-lock slot rotation with reader pinning so a slot returned
 *     by HBRDP_IOC_WAIT_FRAME is never overwritten until the next WAIT_FRAME or
 *     RELEASE_FRAME (or fd close).
 *   - Waiter parking via HBRDP_PARKED + poll_notify_obj() for poll()/epoll().
 *   - Atomic SYN-terminated input packet injection via virtio_input_inject_events().
 */

#include "hbrdp.h"

#ifdef HBRDP_HOST_TEST

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef DISPLAY_WIDTH
#define DISPLAY_WIDTH 1920
#endif
#ifndef DISPLAY_HEIGHT
#define DISPLAY_HEIGHT 1080
#endif
#ifndef DISPLAY_STRIDE_BYTES
#define DISPLAY_STRIDE_BYTES (DISPLAY_WIDTH * 4)
#endif
#define FRAME_SIZE 4096ULL
#define VM_OBJ_MEMFD 1
#define VM_SEAL_WRITE 0x0008ULL
#define VM_SEAL_SHRINK 0x0002ULL
#define VM_SEAL_GROW 0x0004ULL

typedef pthread_mutex_t spinlock_t;
static inline void spinlock_init(spinlock_t *l) { pthread_mutex_init(l, NULL); }
static inline uint64_t spinlock_acquire_irqsave(spinlock_t *l) {
  pthread_mutex_lock(l);
  return 0;
}
static inline void spinlock_release_irqrestore(spinlock_t *l, uint64_t f) {
  (void)f;
  pthread_mutex_unlock(l);
}

struct vm_object {
  int refs;
  uint64_t size;
  uint64_t seals;
  int nr_frames;
  uint64_t *frames;
  uint8_t *backing;
};

struct virtio_input_event {
  uint16_t type;
  uint16_t code;
  uint32_t value;
};
#define EV_SYN 0x00
#define EV_ABS 0x03
#define ABS_X  0x00
#define ABS_Y  0x01

struct process {
  int pid;
};

/* Host-test hooks provided by src/host/hbrdp_test.c */
extern int hbrdp_host_inject_events(const struct virtio_input_event *evs, int count);
extern uint32_t *hbrdp_host_get_fb(void);
extern void hbrdp_host_poll_notify(void);

static inline struct vm_object *vm_object_create(int kind, uint64_t size) {
  (void)kind;
  struct vm_object *o = (struct vm_object *)calloc(1, sizeof(*o));
  if (!o) return NULL;
  o->refs = 1;
  o->size = size;
  o->nr_frames = (int)((size + FRAME_SIZE - 1) / FRAME_SIZE);
  o->frames = (uint64_t *)calloc((size_t)o->nr_frames, sizeof(uint64_t));
  o->backing = (uint8_t *)calloc(1, (size_t)size);
  if (!o->frames || !o->backing) {
    free(o->frames);
    free(o->backing);
    free(o);
    return NULL;
  }
  return o;
}
static inline void vm_object_add_seals(struct vm_object *o, uint64_t s) {
  if (o) o->seals |= s;
}
static inline void vm_object_unref(struct vm_object *o) {
  if (!o) return;
  if (__atomic_sub_fetch(&o->refs, 1, __ATOMIC_ACQ_REL) == 0) {
    free(o->frames);
    free(o->backing);
    free(o);
  }
}
static inline void *phys_to_virt(uint64_t p) { return (void *)(uintptr_t)p; }
static inline uint64_t vm_object_install_page(struct vm_object *o, uint64_t off, uint64_t fr) {
  uint64_t idx = off / FRAME_SIZE;
  if (!o || idx >= (uint64_t)o->nr_frames) return 0;
  o->frames[idx] = fr;
  return fr;
}
static inline uint64_t timer_get_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}
static inline uint32_t *virtio_gpu_get_framebuffer(void) {
  return hbrdp_host_get_fb();
}
static inline int virtio_input_inject_events(const struct virtio_input_event *evs, int count) {
  return hbrdp_host_inject_events(evs, count);
}
static inline void poll_notify_obj(const void *obj) {
  (void)obj;
  hbrdp_host_poll_notify();
}
static inline int vm_user_read(struct process *p, uint64_t va, void *dst, int len) {
  (void)p;
  if (!va) return -1;
  memcpy(dst, (const void *)(uintptr_t)va, (size_t)len);
  return 0;
}
static inline int vm_kwrite(struct process *p, uint64_t va, const void *src, int len) {
  (void)p;
  if (!va) return -1;
  memcpy((void *)(uintptr_t)va, src, (size_t)len);
  return 0;
}
static inline struct process *current_process(void) {
  static struct process fake_proc = {1};
  return &fake_proc;
}

#else /* !HBRDP_HOST_TEST */

#include <stddef.h>
#include "display_mode.h"
#include "errno.h"
#include "frame.h"
#include "kline.h"
#include "kmem.h"
#include "lock.h"
#include "process.h"
#include "timer.h"
#include "virtio_gpu.h"
#include "virtio_input.h"
#include "vm.h"

extern int virtio_input_inject_events(const struct virtio_input_event *evs, int count);

#endif /* HBRDP_HOST_TEST */

#define HBRDP_MAX_CLIENTS        8
#define HBRDP_MAX_RETIRED_OBJS   4
#define HBRDP_MAX_WAIT_DEADLINES 16
#define HBRDP_WAIT_SLICE_US      250000ULL
#define HBRDP_ZC_REF_MAX         16

struct hbrdp_slot_meta {
  uint64_t seq;
  uint64_t timestamp_ns;
  uint32_t width;
  uint32_t height;
  uint32_t stride;
  uint32_t dirty_x;
  uint32_t dirty_y;
  uint32_t dirty_w;
  uint32_t dirty_h;
  uint32_t is_3d;
  uint32_t frame_flags;
};

struct hbrdp_zc_meta {
  uint64_t seq;
  uint64_t timestamp_ns;
  uint64_t bo_id;
  uint32_t bo_offset;
  uint32_t bo_size;
  uint32_t width;
  uint32_t height;
  uint32_t stride;
  uint32_t is_rgba;
};

struct hbrdp_zc_ref {
  uint64_t bo_id;
  uint32_t pins;
};

struct hbrdp_client {
  int used;
  int pinned_slot;
  uint32_t started_refs;
  uint64_t last_acked_seq;
  /* Dirty-rect & zero-copy per-client state */
  uint64_t pinned_zc_bo_id;
  uint8_t  has_waited;
  uint8_t  allow_zc;
  uint8_t  prefer_ce;
  uint8_t  dirty_full;
  uint8_t  dirty_rects_overflow;
  uint32_t last_w;
  uint32_t last_h;
  uint16_t dirty_rect_count;
  struct hbrdp_rect dirty_rects[HBRDP_MAX_DIRTY_RECTS];
  uint64_t dirty_tiles[HBRDP_TILE_WORDS];
};

struct hbrdp_wait_deadline {
  int active;
  int pid;
  uint32_t slot_seq;
  uint64_t uarg;
  uint64_t last_seq;
  uint64_t deadline_us;
};

static struct hbrdp_gpu_ops g_gpu_ops;

static struct {
  int init_done;
  spinlock_t lock;
  uint32_t capture_refs;
  int allocating;
  uint32_t ring_gen;
  struct vm_object *ring_obj;
  uint32_t *slot_contig_virt[HBRDP_NUM_SLOTS];
  struct hbrdp_slot_meta slot_meta[HBRDP_NUM_SLOTS];
  uint32_t slot_pins[HBRDP_NUM_SLOTS];
  uint32_t slot_writing[HBRDP_NUM_SLOTS];
  uint64_t slot_stale_tiles[HBRDP_NUM_SLOTS][HBRDP_TILE_WORDS];
  uint32_t slot_last_w[HBRDP_NUM_SLOTS];
  uint32_t slot_last_h[HBRDP_NUM_SLOTS];
  uint32_t cur_w;
  uint32_t cur_h;
  uint32_t active_writers;
  int latest_slot;
  int latest_is_zc;
  uint64_t latest_seq;
  struct hbrdp_zc_meta zc_latest;
  struct hbrdp_zc_ref zc_refs[HBRDP_ZC_REF_MAX];
  int zc_active;
  int prefer_ce_active;
  uint32_t content_w;
  uint32_t content_h;
  struct vm_object *retired_objs[HBRDP_MAX_RETIRED_OBJS];
  int retired_count;
  struct hbrdp_client clients[HBRDP_MAX_CLIENTS];
  struct hbrdp_wait_deadline wait_deadlines[HBRDP_MAX_WAIT_DEADLINES];
#ifdef HBRDP_HOST_TEST
  uint64_t host_last_copy_bytes;
#endif
#ifndef HBRDP_HOST_TEST
  struct pid_mask waiters;
  struct pid_mask parked;
#endif
} g_hbrdp = {
  .latest_slot = -1,
};

/* --- Tile-mask, dirty-rect coalescing & zero-copy BO ref helpers -------- */

static inline uint32_t hbrdp_tile_cols(uint32_t w) {
  uint32_t c = (w + HBRDP_TILE_SIZE - 1u) / HBRDP_TILE_SIZE;
  return c > 32u ? 32u : c;
}

static inline uint32_t hbrdp_tile_rows(uint32_t h) {
  uint32_t r = (h + HBRDP_TILE_SIZE - 1u) / HBRDP_TILE_SIZE;
  return r > 32u ? 32u : r;
}

static void hbrdp_tile_mask_clear(uint64_t mask[HBRDP_TILE_WORDS]) {
  for (uint32_t i = 0; i < HBRDP_TILE_WORDS; i++) mask[i] = 0ULL;
}

static void hbrdp_tile_mask_fill_all(uint64_t mask[HBRDP_TILE_WORDS],
                                     uint32_t w, uint32_t h) {
  uint32_t total = hbrdp_tile_cols(w) * hbrdp_tile_rows(h);
  if (total > HBRDP_TILE_WORDS * 64u) total = HBRDP_TILE_WORDS * 64u;
  for (uint32_t i = 0; i < HBRDP_TILE_WORDS; i++) {
    uint32_t base = i * 64u;
    if (base >= total) {
      mask[i] = 0ULL;
    } else if (total - base >= 64u) {
      mask[i] = ~0ULL;
    } else {
      mask[i] = (1ULL << (total - base)) - 1ULL;
    }
  }
}

static void hbrdp_tile_mask_set_all_ones(uint64_t mask[HBRDP_TILE_WORDS]) {
  for (uint32_t i = 0; i < HBRDP_TILE_WORDS; i++) mask[i] = ~0ULL;
}

static void hbrdp_tile_mask_or(uint64_t dst[HBRDP_TILE_WORDS],
                               const uint64_t src[HBRDP_TILE_WORDS]) {
  for (uint32_t i = 0; i < HBRDP_TILE_WORDS; i++) dst[i] |= src[i];
}

static int hbrdp_tile_mask_is_empty(const uint64_t mask[HBRDP_TILE_WORDS]) {
  for (uint32_t i = 0; i < HBRDP_TILE_WORDS; i++) {
    if (mask[i] != 0ULL) return 0;
  }
  return 1;
}

static int hbrdp_tile_mask_is_all(const uint64_t mask[HBRDP_TILE_WORDS],
                                  uint32_t w, uint32_t h) {
  uint32_t total = hbrdp_tile_cols(w) * hbrdp_tile_rows(h);
  if (total == 0) return 1;
  if (total > HBRDP_TILE_WORDS * 64u) total = HBRDP_TILE_WORDS * 64u;
  for (uint32_t i = 0; i < HBRDP_TILE_WORDS; i++) {
    uint32_t base = i * 64u;
    if (base >= total) break;
    uint64_t expect = (total - base >= 64u) ? ~0ULL
                                            : ((1ULL << (total - base)) - 1ULL);
    if ((mask[i] & expect) != expect) return 0;
  }
  return 1;
}

static void hbrdp_tile_mask_add_rect(uint64_t mask[HBRDP_TILE_WORDS],
                                     uint32_t w, uint32_t h,
                                     const struct hbrdp_rect *r) {
  if (!r || r->w == 0 || r->h == 0 || w == 0 || h == 0) return;
  uint32_t cols = hbrdp_tile_cols(w);
  uint32_t rows = hbrdp_tile_rows(h);
  uint32_t tx0 = r->x / HBRDP_TILE_SIZE;
  uint32_t ty0 = r->y / HBRDP_TILE_SIZE;
  uint32_t tx1 = ((uint32_t)r->x + (uint32_t)r->w - 1u) / HBRDP_TILE_SIZE;
  uint32_t ty1 = ((uint32_t)r->y + (uint32_t)r->h - 1u) / HBRDP_TILE_SIZE;
  if (tx1 >= cols) tx1 = cols - 1u;
  if (ty1 >= rows) ty1 = rows - 1u;
  for (uint32_t ty = ty0; ty <= ty1; ty++) {
    for (uint32_t tx = tx0; tx <= tx1; tx++) {
      uint32_t idx = ty * cols + tx;
      if (idx < HBRDP_TILE_WORDS * 64u)
        mask[idx >> 6] |= (1ULL << (idx & 63u));
    }
  }
}

static int hbrdp_coalesce_rect_into(struct hbrdp_rect *arr, uint16_t *cnt,
                                    const struct hbrdp_rect *r) {
  if (!r || r->w == 0 || r->h == 0) return 1;
  uint32_t rx0 = r->x, ry0 = r->y;
  uint32_t rx1 = rx0 + r->w, ry1 = ry0 + r->h;
  int merged_idx = -1;
  /* Merge with all existing rects that overlap or sit within 16px margin. */
  for (uint16_t i = 0; i < *cnt; i++) {
    uint32_t ax0 = arr[i].x, ay0 = arr[i].y;
    uint32_t ax1 = ax0 + arr[i].w, ay1 = ay0 + arr[i].h;
    if (rx0 <= ax1 + 16u && ax0 <= rx1 + 16u &&
        ry0 <= ay1 + 16u && ay0 <= ry1 + 16u) {
      if (ax0 < rx0) rx0 = ax0;
      if (ay0 < ry0) ry0 = ay0;
      if (ax1 > rx1) rx1 = ax1;
      if (ay1 > ry1) ry1 = ay1;
      if (merged_idx < 0) {
        merged_idx = (int)i;
        arr[i].x = (uint16_t)rx0;
        arr[i].y = (uint16_t)ry0;
        arr[i].w = (uint16_t)(rx1 - rx0);
        arr[i].h = (uint16_t)(ry1 - ry0);
      } else {
        arr[merged_idx].x = (uint16_t)rx0;
        arr[merged_idx].y = (uint16_t)ry0;
        arr[merged_idx].w = (uint16_t)(rx1 - rx0);
        arr[merged_idx].h = (uint16_t)(ry1 - ry0);
        arr[i] = arr[*cnt - 1u];
        (*cnt)--;
        i--;
      }
    }
  }
  if (merged_idx >= 0) {
    /* Transitive pass in case the expanded rect now bridges an earlier entry. */
    int changed = 1;
    while (changed) {
      changed = 0;
      uint32_t mx0 = arr[merged_idx].x, my0 = arr[merged_idx].y;
      uint32_t mx1 = mx0 + arr[merged_idx].w, my1 = my0 + arr[merged_idx].h;
      for (uint16_t i = 0; i < *cnt; i++) {
        if ((int)i == merged_idx) continue;
        uint32_t ax0 = arr[i].x, ay0 = arr[i].y;
        uint32_t ax1 = ax0 + arr[i].w, ay1 = ay0 + arr[i].h;
        if (mx0 <= ax1 + 16u && ax0 <= mx1 + 16u &&
            my0 <= ay1 + 16u && ay0 <= my1 + 16u) {
          if (ax0 < mx0) mx0 = ax0;
          if (ay0 < my0) my0 = ay0;
          if (ax1 > mx1) mx1 = ax1;
          if (ay1 > my1) my1 = ay1;
          arr[merged_idx].x = (uint16_t)mx0;
          arr[merged_idx].y = (uint16_t)my0;
          arr[merged_idx].w = (uint16_t)(mx1 - mx0);
          arr[merged_idx].h = (uint16_t)(my1 - my0);
          uint16_t last = (uint16_t)(*cnt - 1u);
          if ((int)last == merged_idx) {
            arr[i] = arr[merged_idx];
            merged_idx = (int)i;
          } else {
            arr[i] = arr[last];
          }
          (*cnt)--;
          changed = 1;
          break;
        }
      }
    }
    return 1;
  }
  if (*cnt < HBRDP_MAX_DIRTY_RECTS) {
    arr[(*cnt)++] = *r;
    return 1;
  }
  return 0;
}

static void hbrdp_unref_bo_list(const uint64_t *ids, int n) {
  void (*unref_fn)(uint64_t) = __atomic_load_n(&g_gpu_ops.bo_unref, __ATOMIC_ACQUIRE);
  if (!unref_fn) return;
  for (int i = 0; i < n; i++) {
    if (ids[i] != 0)
      unref_fn(ids[i]);
  }
}

static int hbrdp_zc_ref_add_locked(uint64_t bo_id, uint64_t *unref_list,
                                   int *unref_cnt, int unref_cap) {
  if (bo_id == 0) return -EINVAL;
  int empty = -1;
  for (int i = 0; i < HBRDP_ZC_REF_MAX; i++) {
    if (g_hbrdp.zc_refs[i].pins > 0 && g_hbrdp.zc_refs[i].bo_id == bo_id) {
      g_hbrdp.zc_refs[i].pins++;
      /* Table already holds the single GPU ref; drop caller's redundant ref outside lock. */
      if (*unref_cnt < unref_cap) unref_list[(*unref_cnt)++] = bo_id;
      return 0;
    }
    if (g_hbrdp.zc_refs[i].pins == 0 && empty < 0)
      empty = i;
  }
  if (empty < 0) {
    if (*unref_cnt < unref_cap) unref_list[(*unref_cnt)++] = bo_id;
    return -ENOSPC;
  }
  g_hbrdp.zc_refs[empty].bo_id = bo_id;
  g_hbrdp.zc_refs[empty].pins = 1;
  return 0;
}

static int hbrdp_zc_ref_pin_existing_locked(uint64_t bo_id) {
  if (bo_id == 0) return -EINVAL;
  for (int i = 0; i < HBRDP_ZC_REF_MAX; i++) {
    if (g_hbrdp.zc_refs[i].pins > 0 && g_hbrdp.zc_refs[i].bo_id == bo_id) {
      g_hbrdp.zc_refs[i].pins++;
      return 0;
    }
  }
  return -ENOENT;
}

static void hbrdp_zc_ref_drop_locked(uint64_t bo_id, uint64_t *unref_list,
                                     int *unref_cnt, int unref_cap) {
  if (bo_id == 0) return;
  for (int i = 0; i < HBRDP_ZC_REF_MAX; i++) {
    if (g_hbrdp.zc_refs[i].pins > 0 && g_hbrdp.zc_refs[i].bo_id == bo_id) {
      g_hbrdp.zc_refs[i].pins--;
      if (g_hbrdp.zc_refs[i].pins == 0) {
        g_hbrdp.zc_refs[i].bo_id = 0;
        if (*unref_cnt < unref_cap) unref_list[(*unref_cnt)++] = bo_id;
      }
      return;
    }
  }
}

static void hbrdp_unpin_client_zc_locked(struct hbrdp_client *c,
                                         uint64_t *unref_list,
                                         int *unref_cnt, int unref_cap) {
  if (!c || c->pinned_zc_bo_id == 0) return;
  uint64_t id = c->pinned_zc_bo_id;
  c->pinned_zc_bo_id = 0;
  hbrdp_zc_ref_drop_locked(id, unref_list, unref_cnt, unref_cap);
}

static void hbrdp_clear_zc_latest_locked(uint64_t *unref_list,
                                         int *unref_cnt, int unref_cap) {
  if (g_hbrdp.zc_latest.bo_id != 0) {
    uint64_t old_id = g_hbrdp.zc_latest.bo_id;
    g_hbrdp.zc_latest.bo_id = 0;
    g_hbrdp.zc_latest.seq = 0;
    hbrdp_zc_ref_drop_locked(old_id, unref_list, unref_cnt, unref_cap);
  }
  __atomic_store_n(&g_hbrdp.latest_is_zc, 0, __ATOMIC_RELEASE);
}

static void hbrdp_recompute_modes_locked(void) {
  uint32_t zc_ok = 0, non_zc = 0, pref_ce = 0;
  for (int i = 0; i < HBRDP_MAX_CLIENTS; i++) {
    struct hbrdp_client *c = &g_hbrdp.clients[i];
    if (!c->used || !c->has_waited) continue;
    if (c->prefer_ce) pref_ce++;
    if (c->allow_zc) zc_ok++;
    else non_zc++;
  }
  int zc_on = (g_hbrdp.capture_refs > 0 && zc_ok > 0 && non_zc == 0 && pref_ce == 0) ? 1 : 0;
  int ce_on = (g_hbrdp.capture_refs > 0 && pref_ce > 0) ? 1 : 0;
  __atomic_store_n(&g_hbrdp.zc_active, zc_on, __ATOMIC_RELEASE);
  __atomic_store_n(&g_hbrdp.prefer_ce_active, ce_on, __ATOMIC_RELEASE);
}

static void hbrdp_ensure_init(void) {
  if (__atomic_load_n(&g_hbrdp.init_done, __ATOMIC_ACQUIRE))
    return;
  spinlock_init(&g_hbrdp.lock);
  g_hbrdp.latest_slot = -1;
  __atomic_store_n(&g_hbrdp.init_done, 1, __ATOMIC_RELEASE);
}

static uint32_t hbrdp_slot_bytes(void) {
  uint32_t raw = (uint32_t)DISPLAY_WIDTH * (uint32_t)DISPLAY_HEIGHT * 4u;
  return (raw + 4095u) & ~4095u;
}

#ifndef HBRDP_HOST_TEST
static void hbrdp_zero_page(void *dst) {
  uint64_t *p = (uint64_t *)dst;
  for (size_t i = 0; i < 4096u / sizeof(uint64_t); i++)
    p[i] = 0;
}
#endif

static void hbrdp_memcpy_fast(void *dst, const void *src, size_t bytes) {
#if defined(__x86_64__) && !defined(HBRDP_HOST_TEST)
  if (((uintptr_t)dst & 7u) == 0 && ((uintptr_t)src & 7u) == 0 &&
      (bytes & 7u) == 0) {
    uint64_t qwords = bytes >> 3;
    void *d = dst;
    const void *s = src;
    __asm__ volatile("rep movsq"
                     : "+D"(d), "+S"(s), "+c"(qwords)
                     :
                     : "memory");
    return;
  }
#endif
  if (((uintptr_t)dst & 7u) == 0 && ((uintptr_t)src & 7u) == 0) {
    uint64_t *d64 = (uint64_t *)dst;
    const uint64_t *s64 = (const uint64_t *)src;
    size_t n64 = bytes >> 3;
    for (size_t i = 0; i < n64; i++)
      d64[i] = s64[i];
    size_t rem = n64 << 3;
    uint8_t *d8 = (uint8_t *)dst;
    const uint8_t *s8 = (const uint8_t *)src;
    for (size_t i = rem; i < bytes; i++)
      d8[i] = s8[i];
    return;
  }
  uint8_t *d8 = (uint8_t *)dst;
  const uint8_t *s8 = (const uint8_t *)src;
  for (size_t i = 0; i < bytes; i++)
    d8[i] = s8[i];
}

static void hbrdp_copy_pixels_swizzle(uint32_t *dst, const uint32_t *src,
                                      uint32_t count, int swap_rb) {
  if (!swap_rb) {
    hbrdp_memcpy_fast(dst, src, (size_t)count * sizeof(uint32_t));
    return;
  }
  for (uint32_t i = 0; i < count; i++) {
    uint32_t px = src[i];
    dst[i] = (px & 0xFF00FF00u) |
             ((px & 0x000000FFu) << 16) |
             ((px >> 16) & 0x000000FFu);
  }
}

static void hbrdp_free_retired_list(struct vm_object **objs, int n) {
  for (int i = 0; i < n; i++) {
    if (objs[i])
      vm_object_unref(objs[i]);
  }
}

static void hbrdp_retire_obj_locked(struct vm_object *obj,
                                    struct vm_object **free_now,
                                    int *free_cnt) {
  if (!obj) return;
  if (g_hbrdp.active_writers == 0) {
    if (*free_cnt < HBRDP_MAX_RETIRED_OBJS)
      free_now[(*free_cnt)++] = obj;
    return;
  }
  if (g_hbrdp.retired_count < HBRDP_MAX_RETIRED_OBJS) {
    g_hbrdp.retired_objs[g_hbrdp.retired_count++] = obj;
  }
}

static void hbrdp_drain_retired_locked(struct vm_object **free_now,
                                       int *free_cnt) {
  if (g_hbrdp.active_writers != 0) return;
  for (int i = 0; i < g_hbrdp.retired_count; i++) {
    if (g_hbrdp.retired_objs[i] && *free_cnt < HBRDP_MAX_RETIRED_OBJS)
      free_now[(*free_cnt)++] = g_hbrdp.retired_objs[i];
    g_hbrdp.retired_objs[i] = 0;
  }
  g_hbrdp.retired_count = 0;
}

#ifndef HBRDP_HOST_TEST
static int hbrdp_waiters_any(void) {
  /* Full barrier pairs with Dekker publish in hbrdp_park_waiter() so an
   * updated latest_seq / capture_refs cannot miss a concurrent waiter. */
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  for (int wi = 0; wi < PID_MASK_WORDS; wi++) {
    if (__atomic_load_n(&g_hbrdp.waiters.w[wi], __ATOMIC_RELAXED) != 0)
      return 1;
  }
  return 0;
}
#endif

static void hbrdp_wake_waiters(void) {
#ifndef HBRDP_HOST_TEST
  int woke = 0;
  if (hbrdp_waiters_any()) {
    uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
    for (int wi = 0; wi < PID_MASK_WORDS; wi++) {
      uint64_t x = __atomic_exchange_n(&g_hbrdp.waiters.w[wi], 0, __ATOMIC_ACQ_REL);
      while (x) {
        int pid = (wi << 6) + __builtin_ctzll(x);
        x &= x - 1;
        if (pid >= MAX_PROCESSES || !pid_mask_test(&g_hbrdp.parked, pid))
          continue;
        g_hbrdp.parked.w[pid >> 6] &= ~(1ull << (pid & 63));
        if (process_try_wake_locked(pid) == 1)
          woke = 1;
      }
    }
    spinlock_release_irqrestore(&proc_lock, pf);
  }
  if (woke)
    sched_wake_idle_cpu();
#endif
  poll_notify_obj(&g_hbrdp);
}

static void hbrdp_unpin_client_locked(struct hbrdp_client *c) {
  if (!c || c->pinned_slot < 0) return;
  int s = c->pinned_slot;
  if (s >= 0 && s < (int)HBRDP_NUM_SLOTS && g_hbrdp.slot_pins[s] > 0)
    g_hbrdp.slot_pins[s]--;
  c->pinned_slot = -1;
}

static int hbrdp_acquire_write_slot_locked(uint32_t *gen_out,
                                           struct vm_object **obj_out,
                                           uint32_t **contig_out) {
  if (g_hbrdp.capture_refs == 0 || !g_hbrdp.ring_obj || g_hbrdp.allocating)
    return -1;
  int chosen = -1;
  for (int s = 0; s < (int)HBRDP_NUM_SLOTS; s++) {
    if (!g_hbrdp.slot_writing[s] && g_hbrdp.slot_pins[s] == 0 &&
        s != g_hbrdp.latest_slot) {
      chosen = s;
      break;
    }
  }
  if (chosen < 0) {
    for (int s = 0; s < (int)HBRDP_NUM_SLOTS; s++) {
      if (!g_hbrdp.slot_writing[s] && g_hbrdp.slot_pins[s] == 0) {
        chosen = s;
        break;
      }
    }
  }
  if (chosen < 0)
    return -1;

  g_hbrdp.slot_writing[chosen] = 1;
  g_hbrdp.active_writers++;
  if (gen_out) *gen_out = g_hbrdp.ring_gen;
  if (obj_out) *obj_out = g_hbrdp.ring_obj;
  if (contig_out) *contig_out = g_hbrdp.slot_contig_virt[chosen];
  return chosen;
}

static void hbrdp_finish_write(int slot, int commit, uint32_t gen,
                               const struct hbrdp_slot_meta *meta) {
  if (slot < 0 || slot >= (int)HBRDP_NUM_SLOTS) return;
  struct vm_object *to_free[HBRDP_MAX_RETIRED_OBJS];
  uint64_t bo_unref[2];
  int free_cnt = 0;
  int bo_unref_cnt = 0;
  int do_wake = 0;

  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  if (g_hbrdp.slot_writing[slot] > 0)
    g_hbrdp.slot_writing[slot]--;
  if (g_hbrdp.active_writers > 0)
    g_hbrdp.active_writers--;

  if (!commit) {
    /* Aborted write may have partially clobbered slot; force full refresh next time. */
    hbrdp_tile_mask_set_all_ones(g_hbrdp.slot_stale_tiles[slot]);
    g_hbrdp.slot_last_w[slot] = 0;
    g_hbrdp.slot_last_h[slot] = 0;
  } else if (meta && gen == g_hbrdp.ring_gen &&
             g_hbrdp.capture_refs > 0 && g_hbrdp.ring_obj) {
    uint64_t seq = __atomic_add_fetch(&g_hbrdp.latest_seq, 1, __ATOMIC_SEQ_CST);
    g_hbrdp.slot_meta[slot] = *meta;
    g_hbrdp.slot_meta[slot].seq = seq;
    if (meta->is_3d) {
      /* 3D overwrite invalidates 2D tile cache for this slot and all clients. */
      hbrdp_tile_mask_set_all_ones(g_hbrdp.slot_stale_tiles[slot]);
      g_hbrdp.slot_last_w[slot] = 0;
      g_hbrdp.slot_last_h[slot] = 0;
      for (int i = 0; i < HBRDP_MAX_CLIENTS; i++) {
        if (g_hbrdp.clients[i].used) {
          g_hbrdp.clients[i].dirty_full = 1;
          g_hbrdp.clients[i].dirty_rects_overflow = 0;
          g_hbrdp.clients[i].dirty_rect_count = 0;
        }
      }
    }
    hbrdp_clear_zc_latest_locked(bo_unref, &bo_unref_cnt, 2);
    __atomic_store_n(&g_hbrdp.latest_slot, slot, __ATOMIC_RELEASE);
    do_wake = 1;
  }
  hbrdp_drain_retired_locked(to_free, &free_cnt);
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);

  hbrdp_free_retired_list(to_free, free_cnt);
  hbrdp_unref_bo_list(bo_unref, bo_unref_cnt);
  if (do_wake)
    hbrdp_wake_waiters();
}

static void hbrdp_write_slot_bytes(int slot, struct vm_object *obj,
                                   uint32_t *contig, uint64_t byte_off,
                                   const uint32_t *src, uint32_t px_count,
                                   int swap_rb) {
  if (!px_count || !src) return;
  if (contig) {
    hbrdp_copy_pixels_swizzle(contig + (byte_off >> 2), src, px_count, swap_rb);
    return;
  }
  if (!obj || !obj->frames) return;
  uint64_t slot_base_off = (uint64_t)slot * (uint64_t)hbrdp_slot_bytes();
  uint32_t done = 0;
  while (done < px_count) {
    uint64_t cur_off = slot_base_off + byte_off + (uint64_t)done * 4u;
    uint64_t pg_idx = cur_off >> 12;
    uint64_t pg_off = cur_off & 0xFFFULL;
    uint32_t chunk_px = (uint32_t)((4096ULL - pg_off) >> 2);
    if (chunk_px > px_count - done)
      chunk_px = px_count - done;
    if ((int)pg_idx < obj->nr_frames && obj->frames[pg_idx]) {
      uint32_t *dst = (uint32_t *)((uint8_t *)phys_to_virt(obj->frames[pg_idx]) + pg_off);
      hbrdp_copy_pixels_swizzle(dst, src + done, chunk_px, swap_rb);
    }
    done += chunk_px;
  }
}

static int hbrdp_alloc_ring_object(struct vm_object **obj_out,
                                   uint32_t *contig_out[HBRDP_NUM_SLOTS]) {
  uint32_t slot_sz = hbrdp_slot_bytes();
  uint64_t map_sz = (uint64_t)HBRDP_NUM_SLOTS * (uint64_t)slot_sz;
  struct vm_object *obj = vm_object_create(VM_OBJ_MEMFD, map_sz);
  if (!obj)
    return -ENOMEM;
  vm_object_add_seals(obj, VM_SEAL_WRITE | VM_SEAL_SHRINK | VM_SEAL_GROW);

#ifdef HBRDP_HOST_TEST
  for (uint32_t s = 0; s < HBRDP_NUM_SLOTS; s++) {
    contig_out[s] = (uint32_t *)(obj->backing + (uint64_t)s * slot_sz);
    uint32_t slot_pages = slot_sz >> 12;
    for (uint32_t p = 0; p < slot_pages; p++) {
      uint64_t off = (uint64_t)s * slot_sz + (uint64_t)p * 4096ULL;
      uint64_t va = (uint64_t)(uintptr_t)(obj->backing + off);
      vm_object_install_page(obj, off, va);
    }
  }
#else
  uint32_t slot_pages = slot_sz >> 12;
  uint32_t contig_slots = 0;
  for (uint32_t s = 0; s < HBRDP_NUM_SLOTS; s++) {
    uint64_t cpa = frame_alloc_contig((int)slot_pages);
    if (cpa) {
      contig_slots++;
      contig_out[s] = (uint32_t *)phys_to_virt(cpa);
      for (uint32_t p = 0; p < slot_pages; p++) {
        uint64_t pa = cpa + (uint64_t)p * 4096ULL;
        uint64_t off = (uint64_t)s * slot_sz + (uint64_t)p * 4096ULL;
        hbrdp_zero_page(phys_to_virt(pa));
        if (!vm_object_install_page(obj, off, pa)) {
          for (uint32_t r = p + 1; r < slot_pages; r++)
            frame_free(cpa + (uint64_t)r * 4096ULL);
          vm_object_unref(obj);
          return -ENOMEM;
        }
      }
    } else {
      contig_out[s] = 0;
      for (uint32_t p = 0; p < slot_pages; p++) {
        uint64_t pa = frame_alloc();
        if (!pa) {
          vm_object_unref(obj);
          return -ENOMEM;
        }
        uint64_t off = (uint64_t)s * slot_sz + (uint64_t)p * 4096ULL;
        hbrdp_zero_page(phys_to_virt(pa));
        if (!vm_object_install_page(obj, off, pa)) {
          vm_object_unref(obj);
          return -ENOMEM;
        }
      }
    }
  }
  {
    static int ring_logged = 0;
    if (!ring_logged) {
      ring_logged = 1;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[HBRDP] ring allocated: slots=");
      kl_i(&kl, HBRDP_NUM_SLOTS);
      kl_s(&kl, " contig=");
      kl_i(&kl, (long)contig_slots);
      kl_s(&kl, "/");
      kl_i(&kl, HBRDP_NUM_SLOTS);
      kl_s(&kl, " slot_bytes=");
      kl_i(&kl, (long)slot_sz);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
#endif
  *obj_out = obj;
  return 0;
}

int hbrdp_get_content_size(uint32_t *w_out, uint32_t *h_out) {
  uint32_t cw = __atomic_load_n(&g_hbrdp.content_w, __ATOMIC_RELAXED);
  uint32_t ch = __atomic_load_n(&g_hbrdp.content_h, __ATOMIC_RELAXED);
  if (cw == 0 || ch == 0 || cw > DISPLAY_WIDTH || ch > DISPLAY_HEIGHT)
    return 0;
  if (w_out) *w_out = cw;
  if (h_out) *h_out = ch;
  return 1;
}

static void hbrdp_seed_initial_desktop(void) {
  uint32_t *fb = virtio_gpu_get_framebuffer();
  if (!fb) return;
  uint32_t cw = DISPLAY_WIDTH, ch = DISPLAY_HEIGHT;
  if (!hbrdp_get_content_size(&cw, &ch)) {
#if defined(__x86_64__) && !defined(HBRDP_HOST_TEST)
    extern void virtio_gpu_x64_active_content_size(uint32_t *w_out, uint32_t *h_out);
    virtio_gpu_x64_active_content_size(&cw, &ch);
#endif
  }
  hbrdp_capture_fb_rects(fb, cw, ch, 0, 0, cw, ch);
}

static int hbrdp_start_capture(struct hbrdp_client *c) {
  hbrdp_ensure_init();
  for (;;) {
    uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
    if (g_hbrdp.capture_refs > 0 && g_hbrdp.ring_obj) {
      g_hbrdp.capture_refs++;
      c->started_refs++;
      c->dirty_full = 1;
      c->dirty_rects_overflow = 0;
      c->dirty_rect_count = 0;
      hbrdp_recompute_modes_locked();
      spinlock_release_irqrestore(&g_hbrdp.lock, fl);
      return 0;
    }
    if (g_hbrdp.allocating) {
      spinlock_release_irqrestore(&g_hbrdp.lock, fl);
      return -EBUSY;
    }
    g_hbrdp.allocating = 1;
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);

    struct vm_object *new_obj = 0;
    uint32_t *new_contig[HBRDP_NUM_SLOTS] = {0, 0, 0};
    int rc = hbrdp_alloc_ring_object(&new_obj, new_contig);

    fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
    g_hbrdp.allocating = 0;
    if (rc != 0) {
      spinlock_release_irqrestore(&g_hbrdp.lock, fl);
      return rc;
    }
    g_hbrdp.ring_obj = new_obj;
    for (uint32_t s = 0; s < HBRDP_NUM_SLOTS; s++) {
      g_hbrdp.slot_contig_virt[s] = new_contig[s];
      g_hbrdp.slot_pins[s] = 0;
      g_hbrdp.slot_writing[s] = 0;
      hbrdp_tile_mask_set_all_ones(g_hbrdp.slot_stale_tiles[s]);
      g_hbrdp.slot_last_w[s] = 0;
      g_hbrdp.slot_last_h[s] = 0;
    }
    g_hbrdp.cur_w = 0;
    g_hbrdp.cur_h = 0;
    g_hbrdp.ring_gen++;
    __atomic_store_n(&g_hbrdp.latest_slot, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_hbrdp.latest_is_zc, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_hbrdp.capture_refs, 1, __ATOMIC_RELEASE);
    c->started_refs++;
    c->dirty_full = 1;
    c->dirty_rects_overflow = 0;
    c->dirty_rect_count = 0;
    hbrdp_recompute_modes_locked();
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);

    hbrdp_seed_initial_desktop();
    return 0;
  }
}

static void hbrdp_drop_capture_locked(uint32_t drop,
                                      struct vm_object **free_now,
                                      int *free_cnt, uint64_t *bo_unref,
                                      int *bo_unref_cnt, int bo_unref_cap,
                                      int *stopped_out) {
  if (g_hbrdp.capture_refs >= drop)
    __atomic_sub_fetch(&g_hbrdp.capture_refs, drop, __ATOMIC_RELEASE);
  else
    __atomic_store_n(&g_hbrdp.capture_refs, 0, __ATOMIC_RELEASE);

  if (g_hbrdp.capture_refs == 0 && g_hbrdp.ring_obj) {
    struct vm_object *old = g_hbrdp.ring_obj;
    g_hbrdp.ring_obj = 0;
    g_hbrdp.ring_gen++;
    for (uint32_t s = 0; s < HBRDP_NUM_SLOTS; s++) {
      g_hbrdp.slot_contig_virt[s] = 0;
      g_hbrdp.slot_last_w[s] = 0;
      g_hbrdp.slot_last_h[s] = 0;
    }
    g_hbrdp.cur_w = 0;
    g_hbrdp.cur_h = 0;
    __atomic_store_n(&g_hbrdp.latest_slot, -1, __ATOMIC_RELEASE);
    hbrdp_clear_zc_latest_locked(bo_unref, bo_unref_cnt, bo_unref_cap);
    hbrdp_retire_obj_locked(old, free_now, free_cnt);
    *stopped_out = 1;
  }
  hbrdp_recompute_modes_locked();
}

static int hbrdp_stop_capture_refs(struct hbrdp_client *c, uint32_t drop) {
  if (drop == 0) return 0;
  struct vm_object *to_free[HBRDP_MAX_RETIRED_OBJS];
  uint64_t bo_unref[4];
  int free_cnt = 0;
  int bo_unref_cnt = 0;
  int stopped = 0;

  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  if (c->started_refs < drop) {
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);
    return -EINVAL;
  }
  c->started_refs -= drop;
  hbrdp_drop_capture_locked(drop, to_free, &free_cnt, bo_unref, &bo_unref_cnt,
                            4, &stopped);
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);

  hbrdp_free_retired_list(to_free, free_cnt);
  hbrdp_unref_bo_list(bo_unref, bo_unref_cnt);
  if (stopped)
    hbrdp_wake_waiters();
  return 0;
}

static void hbrdp_deadline_clear(int pid) {
  if (pid <= 0) return;
  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  for (int i = 0; i < HBRDP_MAX_WAIT_DEADLINES; i++) {
    if (g_hbrdp.wait_deadlines[i].active && g_hbrdp.wait_deadlines[i].pid == pid)
      g_hbrdp.wait_deadlines[i].active = 0;
  }
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);
}

#ifndef HBRDP_HOST_TEST
static uint64_t hbrdp_deadline_get_or_set(struct process *cur, uint64_t uarg,
                                          uint64_t last_seq,
                                          uint32_t timeout_ms, uint64_t now) {
  int pid = cur ? cur->pid : 0;
  if (pid <= 0) return now;
  uint32_t sseq = process_slot_seq(pid);
  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  int free_idx = -1;
  for (int i = 0; i < HBRDP_MAX_WAIT_DEADLINES; i++) {
    struct hbrdp_wait_deadline *d = &g_hbrdp.wait_deadlines[i];
    if (d->active && d->pid == pid) {
      if (d->slot_seq == sseq && d->uarg == uarg && d->last_seq == last_seq) {
        uint64_t dl = d->deadline_us;
        spinlock_release_irqrestore(&g_hbrdp.lock, fl);
        return dl;
      }
      d->active = 0;
    }
    if (!d->active && free_idx < 0)
      free_idx = i;
  }
  if (free_idx < 0) free_idx = 0;
  uint64_t dl = (timeout_ms == 0xFFFFFFFFu)
                    ? UINT64_MAX
                    : (now + (uint64_t)timeout_ms * 1000ULL);
  g_hbrdp.wait_deadlines[free_idx].active = 1;
  g_hbrdp.wait_deadlines[free_idx].pid = pid;
  g_hbrdp.wait_deadlines[free_idx].slot_seq = sseq;
  g_hbrdp.wait_deadlines[free_idx].uarg = uarg;
  g_hbrdp.wait_deadlines[free_idx].last_seq = last_seq;
  g_hbrdp.wait_deadlines[free_idx].deadline_us = dl;
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);
  return dl;
}
#endif

/* --- Public capture hooks (virtio_gpu_x64.c / virtio_gpu.c / nv_drm.c) -- */

int hbrdp_capture_active(void) {
  return __atomic_load_n(&g_hbrdp.capture_refs, __ATOMIC_RELAXED) > 0;
}

int hbrdp_zc_capture_active(void) {
  return __atomic_load_n(&g_hbrdp.zc_active, __ATOMIC_RELAXED) != 0;
}

int hbrdp_prefer_ce_active(void) {
  return __atomic_load_n(&g_hbrdp.prefer_ce_active, __ATOMIC_RELAXED) != 0;
}

void hbrdp_register_gpu_ops(const struct hbrdp_gpu_ops *ops) {
  hbrdp_ensure_init();
  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  if (ops) {
    g_gpu_ops = *ops;
  } else {
    g_gpu_ops.bo_export_fd = 0;
    g_gpu_ops.bo_unref = 0;
    g_gpu_ops.get_caps = 0;
  }
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);
}

int hbrdp_bo_is_pinned(uint64_t bo_id) {
  if (bo_id == 0) return 0;
  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  int pinned = 0;
  for (int i = 0; i < HBRDP_ZC_REF_MAX; i++) {
    if (g_hbrdp.zc_refs[i].pins > 0 && g_hbrdp.zc_refs[i].bo_id == bo_id) {
      uint32_t latest_pin =
          (g_hbrdp.latest_is_zc && g_hbrdp.zc_latest.bo_id == bo_id) ? 1u : 0u;
      if (g_hbrdp.zc_refs[i].pins > latest_pin)
        pinned = 1;
      break;
    }
  }
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);
  return pinned;
}

int hbrdp_publish_zc_bo(uint64_t bo_id, uint32_t bo_offset, uint32_t bo_size,
                        uint32_t w, uint32_t h, uint32_t stride,
                        int is_rgba, uint64_t ts_ns) {
  if (bo_id == 0) return -EINVAL;
  uint64_t bo_unref[4];
  int bo_unref_cnt = 0;

  if (!hbrdp_capture_active() || w == 0 || h == 0 ||
      w > DISPLAY_WIDTH || h > DISPLAY_HEIGHT || stride < w * 4u) {
    bo_unref[0] = bo_id;
    hbrdp_unref_bo_list(bo_unref, 1);
    return -EINVAL;
  }

  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  if (g_hbrdp.capture_refs == 0 || !g_hbrdp.ring_obj || g_hbrdp.allocating) {
    bo_unref[bo_unref_cnt++] = bo_id;
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);
    hbrdp_unref_bo_list(bo_unref, bo_unref_cnt);
    return -ENODEV;
  }

  int rc = hbrdp_zc_ref_add_locked(bo_id, bo_unref, &bo_unref_cnt, 4);
  if (rc != 0) {
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);
    hbrdp_unref_bo_list(bo_unref, bo_unref_cnt);
    return rc;
  }

  if (g_hbrdp.zc_latest.bo_id != 0) {
    hbrdp_zc_ref_drop_locked(g_hbrdp.zc_latest.bo_id, bo_unref, &bo_unref_cnt, 4);
  }

  uint64_t seq = __atomic_add_fetch(&g_hbrdp.latest_seq, 1, __ATOMIC_SEQ_CST);
  g_hbrdp.zc_latest.seq = seq;
  g_hbrdp.zc_latest.timestamp_ns = ts_ns;
  g_hbrdp.zc_latest.bo_id = bo_id;
  g_hbrdp.zc_latest.bo_offset = bo_offset;
  g_hbrdp.zc_latest.bo_size = bo_size;
  g_hbrdp.zc_latest.width = w;
  g_hbrdp.zc_latest.height = h;
  g_hbrdp.zc_latest.stride = stride;
  g_hbrdp.zc_latest.is_rgba = is_rgba ? 1u : 0u;
  __atomic_store_n(&g_hbrdp.latest_is_zc, 1, __ATOMIC_RELEASE);

  for (uint32_t s = 0; s < HBRDP_NUM_SLOTS; s++) {
    hbrdp_tile_mask_set_all_ones(g_hbrdp.slot_stale_tiles[s]);
    g_hbrdp.slot_last_w[s] = 0;
    g_hbrdp.slot_last_h[s] = 0;
  }
  for (int i = 0; i < HBRDP_MAX_CLIENTS; i++) {
    if (g_hbrdp.clients[i].used) {
      g_hbrdp.clients[i].dirty_full = 1;
      g_hbrdp.clients[i].dirty_rects_overflow = 0;
      g_hbrdp.clients[i].dirty_rect_count = 0;
    }
  }
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);

  hbrdp_unref_bo_list(bo_unref, bo_unref_cnt);
  hbrdp_wake_waiters();
  return 0;
}

void hbrdp_capture_fb_rects_batch(const uint32_t *fb, uint32_t w, uint32_t h,
                                  const struct hbrdp_rect *rects,
                                  uint32_t count) {
  if (!hbrdp_capture_active() || !fb || w == 0 || h == 0)
    return;
  if (w > DISPLAY_WIDTH) w = DISPLAY_WIDTH;
  if (h > DISPLAY_HEIGHT) h = DISPLAY_HEIGHT;

  uint64_t batch_mask[HBRDP_TILE_WORDS];
  hbrdp_tile_mask_clear(batch_mask);

  struct hbrdp_rect k_rects[HBRDP_MAX_DIRTY_RECTS];
  uint16_t k_cnt = 0;
  int k_rects_overflow = 0;
  int batch_full = 0;
  uint32_t min_x = w, min_y = h, max_x = 0, max_y = 0;

  if (!rects || count == 0) {
    batch_full = 1;
    min_x = 0; min_y = 0; max_x = w; max_y = h;
    hbrdp_tile_mask_fill_all(batch_mask, w, h);
  } else {
    uint32_t valid = 0;
    for (uint32_t i = 0; i < count; i++) {
      uint32_t rx = rects[i].x;
      uint32_t ry = rects[i].y;
      uint32_t rw = rects[i].w;
      uint32_t rh = rects[i].h;
      if (rx >= w || ry >= h || rw == 0 || rh == 0) continue;
      if (rw > w - rx) rw = w - rx;
      if (rh > h - ry) rh = h - ry;
      valid++;
      if (rx < min_x) min_x = rx;
      if (ry < min_y) min_y = ry;
      if (rx + rw > max_x) max_x = rx + rw;
      if (ry + rh > max_y) max_y = ry + rh;

      struct hbrdp_rect cl = {
        (uint16_t)rx, (uint16_t)ry, (uint16_t)rw, (uint16_t)rh
      };
      hbrdp_tile_mask_add_rect(batch_mask, w, h, &cl);
      if (!batch_full && !k_rects_overflow &&
          !hbrdp_coalesce_rect_into(k_rects, &k_cnt, &cl)) {
        /* >16 disjoint rects: keep exact 64x64 tile_mask instead of exploding
         * to a full-frame copy & full-frame encode. */
        k_rects_overflow = 1;
        k_cnt = 0;
      }
    }
    if (valid == 0)
      return;
    if (hbrdp_tile_mask_is_all(batch_mask, w, h))
      batch_full = 1;
  }

  uint32_t gen = 0;
  struct vm_object *obj = 0;
  uint32_t *contig = 0;
  uint64_t copy_mask[HBRDP_TILE_WORDS];
  int copy_all = 1;

  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  if (g_hbrdp.capture_refs == 0 || !g_hbrdp.ring_obj || g_hbrdp.allocating) {
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);
    return;
  }

  if (w != g_hbrdp.cur_w || h != g_hbrdp.cur_h) {
    batch_full = 1;
    g_hbrdp.cur_w = w;
    g_hbrdp.cur_h = h;
    for (uint32_t s = 0; s < HBRDP_NUM_SLOTS; s++) {
      hbrdp_tile_mask_set_all_ones(g_hbrdp.slot_stale_tiles[s]);
      g_hbrdp.slot_last_w[s] = 0;
      g_hbrdp.slot_last_h[s] = 0;
    }
  }

  for (uint32_t s = 0; s < HBRDP_NUM_SLOTS; s++) {
    if (batch_full)
      hbrdp_tile_mask_set_all_ones(g_hbrdp.slot_stale_tiles[s]);
    else
      hbrdp_tile_mask_or(g_hbrdp.slot_stale_tiles[s], batch_mask);
  }

  for (int ci = 0; ci < HBRDP_MAX_CLIENTS; ci++) {
    struct hbrdp_client *cl = &g_hbrdp.clients[ci];
    if (!cl->used) continue;
    if (batch_full || cl->dirty_full) {
      cl->dirty_full = 1;
      cl->dirty_rects_overflow = 0;
      cl->dirty_rect_count = 0;
      hbrdp_tile_mask_fill_all(cl->dirty_tiles, w, h);
    } else {
      hbrdp_tile_mask_or(cl->dirty_tiles, batch_mask);
      if (hbrdp_tile_mask_is_all(cl->dirty_tiles, w, h)) {
        cl->dirty_full = 1;
        cl->dirty_rects_overflow = 0;
        cl->dirty_rect_count = 0;
      } else if (k_rects_overflow || cl->dirty_rects_overflow) {
        cl->dirty_rects_overflow = 1;
        cl->dirty_rect_count = 0;
      } else {
        for (uint16_t r = 0; r < k_cnt; r++) {
          if (!hbrdp_coalesce_rect_into(cl->dirty_rects, &cl->dirty_rect_count,
                                        &k_rects[r])) {
            cl->dirty_rects_overflow = 1;
            cl->dirty_rect_count = 0;
            break;
          }
        }
      }
    }
  }

  int slot = hbrdp_acquire_write_slot_locked(&gen, &obj, &contig);
  if (slot >= 0) {
    if (g_hbrdp.slot_last_w[slot] != w || g_hbrdp.slot_last_h[slot] != h ||
        hbrdp_tile_mask_is_all(g_hbrdp.slot_stale_tiles[slot], w, h)) {
      copy_all = 1;
    } else {
      copy_all = 0;
      for (uint32_t i = 0; i < HBRDP_TILE_WORDS; i++)
        copy_mask[i] = g_hbrdp.slot_stale_tiles[slot][i];
    }
    hbrdp_tile_mask_clear(g_hbrdp.slot_stale_tiles[slot]);
    g_hbrdp.slot_last_w[slot] = w;
    g_hbrdp.slot_last_h[slot] = h;
  }
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);

  if (slot < 0)
    return;

  uint64_t copied_bytes = 0;
  if (copy_all) {
    if (w == DISPLAY_WIDTH) {
      hbrdp_write_slot_bytes(slot, obj, contig, 0, fb, w * h, 0);
    } else {
      for (uint32_t y = 0; y < h; y++) {
        hbrdp_write_slot_bytes(slot, obj, contig, (uint64_t)y * w * 4u,
                               fb + (uint64_t)y * DISPLAY_WIDTH, w, 0);
      }
    }
    copied_bytes = (uint64_t)w * (uint64_t)h * 4ULL;
  } else {
    uint32_t cols = hbrdp_tile_cols(w);
    uint32_t rows = hbrdp_tile_rows(h);
    for (uint32_t ty = 0; ty < rows; ty++) {
      uint32_t y0 = ty * HBRDP_TILE_SIZE;
      uint32_t y1 = y0 + HBRDP_TILE_SIZE;
      if (y1 > h) y1 = h;
      uint32_t tx = 0;
      while (tx < cols) {
        uint32_t idx = ty * cols + tx;
        if (idx >= HBRDP_TILE_WORDS * 64u ||
            ((copy_mask[idx >> 6] >> (idx & 63u)) & 1ULL) == 0ULL) {
          tx++;
          continue;
        }
        uint32_t tx0 = tx;
        while (tx < cols) {
          uint32_t cidx = ty * cols + tx;
          if (cidx >= HBRDP_TILE_WORDS * 64u ||
              ((copy_mask[cidx >> 6] >> (cidx & 63u)) & 1ULL) == 0ULL)
            break;
          tx++;
        }
        uint32_t x0 = tx0 * HBRDP_TILE_SIZE;
        uint32_t x1 = tx * HBRDP_TILE_SIZE;
        if (x1 > w) x1 = w;
        uint32_t run_px = x1 - x0;
        if (x0 == 0 && x1 == w && w == DISPLAY_WIDTH) {
          uint32_t band_px = (y1 - y0) * w;
          hbrdp_write_slot_bytes(slot, obj, contig, (uint64_t)y0 * w * 4u,
                                 fb + (uint64_t)y0 * DISPLAY_WIDTH, band_px, 0);
          copied_bytes += (uint64_t)band_px * 4ULL;
        } else {
          for (uint32_t y = y0; y < y1; y++) {
            hbrdp_write_slot_bytes(slot, obj, contig,
                                   ((uint64_t)y * w + x0) * 4u,
                                   fb + (uint64_t)y * DISPLAY_WIDTH + x0,
                                   run_px, 0);
          }
          copied_bytes += (uint64_t)(y1 - y0) * (uint64_t)run_px * 4ULL;
        }
      }
    }
  }
#ifdef HBRDP_HOST_TEST
  __atomic_store_n(&g_hbrdp.host_last_copy_bytes, copied_bytes, __ATOMIC_RELEASE);
#else
  (void)copied_bytes;
#endif

  struct hbrdp_slot_meta meta = {
    .seq = 0,
    .timestamp_ns = timer_get_us() * 1000ULL,
    .width = w,
    .height = h,
    .stride = w * 4u,
    .dirty_x = min_x,
    .dirty_y = min_y,
    .dirty_w = max_x > min_x ? (max_x - min_x) : w,
    .dirty_h = max_y > min_y ? (max_y - min_y) : h,
    .is_3d = 0,
    .frame_flags = batch_full ? HBRDP_FFLAG_FULL_FRAME : 0u,
  };
  hbrdp_finish_write(slot, 1, gen, &meta);
}

void hbrdp_capture_fb_rects(const uint32_t *fb, uint32_t w, uint32_t h,
                            uint32_t dirty_x, uint32_t dirty_y,
                            uint32_t dirty_w, uint32_t dirty_h) {
  if (!hbrdp_capture_active() || !fb || w == 0 || h == 0)
    return;
  if (w > DISPLAY_WIDTH) w = DISPLAY_WIDTH;
  if (h > DISPLAY_HEIGHT) h = DISPLAY_HEIGHT;
  if (dirty_x >= w || dirty_y >= h || dirty_w == 0 || dirty_h == 0) {
    dirty_x = 0;
    dirty_y = 0;
    dirty_w = w;
    dirty_h = h;
  } else {
    if (dirty_w > w - dirty_x) dirty_w = w - dirty_x;
    if (dirty_h > h - dirty_y) dirty_h = h - dirty_y;
  }
  struct hbrdp_rect r = {
    (uint16_t)dirty_x, (uint16_t)dirty_y, (uint16_t)dirty_w, (uint16_t)dirty_h
  };
  hbrdp_capture_fb_rects_batch(fb, w, h, &r, 1);
}

struct hbrdp_3d_inflight {
  uint32_t gen;
  struct vm_object *obj;
  uint32_t *contig;
};
static struct hbrdp_3d_inflight g_3d_inflight[HBRDP_NUM_SLOTS];

uint32_t *hbrdp_begin_3d_slot(uint32_t w, uint32_t h, int *slot_out) {
  if (slot_out) *slot_out = -1;
  if (!hbrdp_capture_active() || w == 0 || h == 0 ||
      w > DISPLAY_WIDTH || h > DISPLAY_HEIGHT)
    return 0;

  uint32_t gen = 0;
  struct vm_object *obj = 0;
  uint32_t *contig = 0;
  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  int slot = hbrdp_acquire_write_slot_locked(&gen, &obj, &contig);
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);
  if (slot < 0)
    return 0;

  g_3d_inflight[slot].gen = gen;
  g_3d_inflight[slot].obj = obj;
  g_3d_inflight[slot].contig = contig;
  if (slot_out) *slot_out = slot;
  return contig;
}

int hbrdp_3d_slot_info(int slot, uint32_t *ring_gen_out,
                       uint64_t **frames_out, uint32_t *base_page_out,
                       uint32_t *num_pages_out) {
  if (slot < 0 || slot >= (int)HBRDP_NUM_SLOTS) return -EINVAL;
  struct vm_object *obj = g_3d_inflight[slot].obj;
  if (!obj || !obj->frames) return -ENODEV;
  uint32_t slot_pages = hbrdp_slot_bytes() >> 12;
  uint32_t base_page = (uint32_t)slot * slot_pages;
  if ((int)(base_page + slot_pages) > obj->nr_frames) return -EINVAL;
  if (ring_gen_out) *ring_gen_out = g_3d_inflight[slot].gen;
  if (frames_out) *frames_out = obj->frames;
  if (base_page_out) *base_page_out = base_page;
  if (num_pages_out) *num_pages_out = slot_pages;
  return 0;
}

void hbrdp_write_3d_pixels(int slot, uint64_t byte_off, const uint32_t *src,
                           uint32_t count, int swap_rb) {
  if (slot < 0 || slot >= (int)HBRDP_NUM_SLOTS) return;
  hbrdp_write_slot_bytes(slot, g_3d_inflight[slot].obj,
                         g_3d_inflight[slot].contig, byte_off,
                         src, count, swap_rb);
}

void hbrdp_commit_3d_slot_ex(int slot, uint32_t w, uint32_t h, uint64_t ts_ns,
                             uint32_t frame_flags) {
  if (slot < 0 || slot >= (int)HBRDP_NUM_SLOTS) return;
  struct hbrdp_slot_meta meta = {
    .seq = 0,
    .timestamp_ns = ts_ns,
    .width = w,
    .height = h,
    .stride = w * 4u,
    .dirty_x = 0,
    .dirty_y = 0,
    .dirty_w = w,
    .dirty_h = h,
    .is_3d = 1,
    .frame_flags = frame_flags | HBRDP_FFLAG_FULL_FRAME,
  };
  hbrdp_finish_write(slot, 1, g_3d_inflight[slot].gen, &meta);
}

void hbrdp_commit_3d_slot(int slot, uint32_t w, uint32_t h, uint64_t ts_ns) {
  hbrdp_commit_3d_slot_ex(slot, w, h, ts_ns, HBRDP_FFLAG_FULL_FRAME);
}

void hbrdp_abort_3d_slot(int slot) {
  if (slot < 0 || slot >= (int)HBRDP_NUM_SLOTS) return;
  hbrdp_finish_write(slot, 0, g_3d_inflight[slot].gen, 0);
}

/* --- VFS / Device File Hooks (fs.c) ------------------------------------- */

int hbrdp_file_open(struct file *f, void **priv_out) {
  (void)f;
  hbrdp_ensure_init();
  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  struct hbrdp_client *chosen = 0;
  for (int i = 0; i < HBRDP_MAX_CLIENTS; i++) {
    if (!g_hbrdp.clients[i].used) {
      chosen = &g_hbrdp.clients[i];
      uint8_t *zb = (uint8_t *)chosen;
      for (size_t z = 0; z < sizeof(*chosen); z++) zb[z] = 0;
      chosen->used = 1;
      chosen->pinned_slot = -1;
      chosen->dirty_full = 1;
      break;
    }
  }
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);
  if (!chosen)
    return -EMFILE;
  hbrdp_audio_client_init((int)(chosen - g_hbrdp.clients));
  if (priv_out)
    *priv_out = chosen;
  return 0;
}

void hbrdp_file_release(void *priv) {
  struct hbrdp_client *c = (struct hbrdp_client *)priv;
  if (!c) return;
  hbrdp_ensure_init();
  hbrdp_audio_client_release((int)(c - g_hbrdp.clients));

  struct vm_object *to_free[HBRDP_MAX_RETIRED_OBJS];
  uint64_t bo_unref[4];
  int free_cnt = 0;
  int bo_unref_cnt = 0;
  int stopped = 0;

  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  hbrdp_unpin_client_locked(c);
  hbrdp_unpin_client_zc_locked(c, bo_unref, &bo_unref_cnt, 4);
  uint32_t drop = c->started_refs;
  c->started_refs = 0;
  c->used = 0;
  c->has_waited = 0;
  c->allow_zc = 0;
  c->prefer_ce = 0;
  int any_open = 0;
  for (int i = 0; i < HBRDP_MAX_CLIENTS; i++) {
    if (g_hbrdp.clients[i].used) {
      any_open = 1;
      break;
    }
  }
  if (!any_open) {
    __atomic_store_n(&g_hbrdp.content_w, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_hbrdp.content_h, 0, __ATOMIC_RELEASE);
  }
  if (drop > 0)
    hbrdp_drop_capture_locked(drop, to_free, &free_cnt, bo_unref,
                              &bo_unref_cnt, 4, &stopped);
  else
    hbrdp_recompute_modes_locked();
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);

  hbrdp_free_retired_list(to_free, free_cnt);
  hbrdp_unref_bo_list(bo_unref, bo_unref_cnt);
  if (stopped)
    hbrdp_wake_waiters();
  struct process *cur = current_process();
  if (cur) hbrdp_deadline_clear(cur->pid);
}

struct vm_object *hbrdp_file_vm_object(void *priv) {
  (void)priv;
  hbrdp_ensure_init();
  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  struct vm_object *obj = g_hbrdp.ring_obj;
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);
  return obj;
}

const void *hbrdp_poll_key(void) {
  return &g_hbrdp;
}

void hbrdp_poll_probe(void *priv, int *r, int *w, int *e) {
  struct hbrdp_client *c = (struct hbrdp_client *)priv;
  *r = 0;
  *w = 0;
  *e = 0;
  if (!c) return;
  uint64_t seq = __atomic_load_n(&g_hbrdp.latest_seq, __ATOMIC_ACQUIRE);
  int slot = __atomic_load_n(&g_hbrdp.latest_slot, __ATOMIC_ACQUIRE);
  int is_zc = __atomic_load_n(&g_hbrdp.latest_is_zc, __ATOMIC_ACQUIRE);
  if ((slot >= 0 || is_zc) && seq != 0 && seq != c->last_acked_seq)
    *r = 1;
  if (!*r && hbrdp_audio_client_readable((int)(c - g_hbrdp.clients)))
    *r = 1;
}

/* --- Input validation & dispatch ---------------------------------------- */

static uint32_t hbrdp_scale_abs(int32_t raw_val, uint32_t content_dim,
                                uint32_t fb_dim) {
  int32_t v = raw_val;
  if (v < 0) v = 0;
  if (v > 32767) v = 32767;
  if (content_dim <= 1u || fb_dim <= 1u || content_dim >= fb_dim)
    return (uint32_t)v;
  uint64_t num = (uint64_t)(uint32_t)v * (uint64_t)(content_dim - 1u) +
                 (uint64_t)(fb_dim - 1u) / 2u;
  return (uint32_t)(num / (uint64_t)(fb_dim - 1u));
}

static int hbrdp_inject_batch(const struct hbrdp_input_batch *batch) {
  if (!batch || batch->count == 0 || batch->count > HBRDP_MAX_INPUT_EVENTS)
    return -EINVAL;
  if (batch->evs[batch->count - 1].type != EV_SYN)
    return -EINVAL;

  uint32_t cw = DISPLAY_WIDTH, ch = DISPLAY_HEIGHT;
  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  if (g_hbrdp.latest_is_zc && g_hbrdp.zc_latest.width > 0) {
    cw = g_hbrdp.zc_latest.width;
    ch = g_hbrdp.zc_latest.height;
  } else {
    int lslot = g_hbrdp.latest_slot;
    if (lslot >= 0 && lslot < (int)HBRDP_NUM_SLOTS && g_hbrdp.slot_meta[lslot].width > 0) {
      cw = g_hbrdp.slot_meta[lslot].width;
      ch = g_hbrdp.slot_meta[lslot].height;
    } else {
      (void)hbrdp_get_content_size(&cw, &ch);
    }
  }
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);

  struct virtio_input_event k_evs[HBRDP_MAX_INPUT_EVENTS];
  for (uint32_t i = 0; i < batch->count; i++) {
    uint16_t t = batch->evs[i].type;
    uint16_t c = batch->evs[i].code;
    uint32_t val = (uint32_t)batch->evs[i].value;
    if (t == EV_ABS) {
      if (c == ABS_X)
        val = hbrdp_scale_abs(batch->evs[i].value, cw, DISPLAY_WIDTH);
      else if (c == ABS_Y)
        val = hbrdp_scale_abs(batch->evs[i].value, ch, DISPLAY_HEIGHT);
    }
    k_evs[i].type = t;
    k_evs[i].code = c;
    k_evs[i].value = val;
  }
  return virtio_input_inject_events(k_evs, (int)batch->count);
}

/* --- ioctl implementation ----------------------------------------------- */

#ifndef HBRDP_HOST_TEST
extern void *file_hbrdp_priv(struct process *p, int fd);
static struct hbrdp_client *hbrdp_client_from_fd(struct process *p, int fd) {
  return (struct hbrdp_client *)file_hbrdp_priv(p, fd);
}
#else
static struct hbrdp_client *g_host_fd_clients[HBRDP_MAX_CLIENTS];
void hbrdp_host_bind_fd(int fd, void *priv) {
  if (fd >= 0 && fd < HBRDP_MAX_CLIENTS)
    g_host_fd_clients[fd] = (struct hbrdp_client *)priv;
}
int file_is_hbrdp(struct process *p, int fd) {
  (void)p;
  return fd >= 0 && fd < HBRDP_MAX_CLIENTS && g_host_fd_clients[fd] != NULL;
}
static struct hbrdp_client *hbrdp_client_from_fd(struct process *p, int fd) {
  return file_is_hbrdp(p, fd) ? g_host_fd_clients[fd] : NULL;
}
#endif

static int hbrdp_park_waiter(struct process *p, uint64_t arg, uint64_t last_seq,
                             uint32_t timeout_ms, uint64_t observed_seq) {
  if (timeout_ms == 0) {
    hbrdp_deadline_clear(p ? p->pid : 0);
    return -EAGAIN;
  }
#ifdef HBRDP_HOST_TEST
  (void)arg;
  (void)last_seq;
  (void)observed_seq;
  return -ETIMEDOUT;
#else
  struct process *cur = current_process();
  if (!cur || cur->pid <= 0 || cur->pid >= MAX_PROCESSES)
    return -EAGAIN;

  uint64_t now = timer_get_us();
  uint64_t dl_us = hbrdp_deadline_get_or_set(cur, arg, last_seq, timeout_ms, now);
  if (now >= dl_us) {
    hbrdp_deadline_clear(cur->pid);
    return -ETIMEDOUT;
  }

  uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
  /* Dekker publish: set waiter bit with SEQ_CST BEFORE re-checking latest_seq
   * so hbrdp_wake_waiters() (which checks waiters after bumping latest_seq)
   * can never miss a concurrent parker. */
  if (process_park_ok_locked(cur)) {
    uint64_t wbit = 1ull << (cur->pid & 63);
    __atomic_fetch_or(&g_hbrdp.waiters.w[cur->pid >> 6], wbit, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_hbrdp.latest_seq, __ATOMIC_SEQ_CST) == observed_seq &&
        __atomic_load_n(&g_hbrdp.capture_refs, __ATOMIC_SEQ_CST) > 0) {
      pid_mask_set(&g_hbrdp.parked, cur->pid);
      uint64_t wake_at = dl_us;
      uint64_t cap = now + HBRDP_WAIT_SLICE_US;
      if (wake_at > cap) wake_at = cap;
      proc_set_deadline_us(cur, wake_at);
      cur->state = PROC_STATE_BLOCKED;
    } else {
      __atomic_fetch_and(&g_hbrdp.waiters.w[cur->pid >> 6], ~wbit, __ATOMIC_RELEASE);
    }
  }
  spinlock_release_irqrestore(&proc_lock, pf);
  return HBRDP_PARKED;
#endif
}

static int hbrdp_wait_frame(struct process *p, struct hbrdp_client *c,
                            uint64_t arg) {
  if (!arg) return -EFAULT;
  struct hbrdp_frame_req req;
  if (vm_user_read(p, arg, &req, (int)sizeof(req)) != 0)
    return -EFAULT;

  uint64_t bo_unref[2];
  int bo_unref_cnt = 0;

  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  hbrdp_unpin_client_locked(c);
  hbrdp_unpin_client_zc_locked(c, bo_unref, &bo_unref_cnt, 2);
  c->has_waited = 1;
  c->allow_zc = 0;
  c->prefer_ce = 0;
  hbrdp_recompute_modes_locked();

  if (g_hbrdp.capture_refs == 0 || !g_hbrdp.ring_obj) {
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);
    hbrdp_unref_bo_list(bo_unref, bo_unref_cnt);
    hbrdp_deadline_clear(p ? p->pid : 0);
    return -ENODEV;
  }

  int slot = g_hbrdp.latest_slot;
  uint64_t seq = g_hbrdp.latest_seq;
  if (slot >= 0 && g_hbrdp.slot_meta[slot].seq != 0 &&
      g_hbrdp.slot_meta[slot].seq != req.last_seq) {
    const struct hbrdp_slot_meta *m = &g_hbrdp.slot_meta[slot];
    g_hbrdp.slot_pins[slot]++;
    c->pinned_slot = slot;
    c->last_acked_seq = m->seq;
    c->dirty_full = 0;
    c->dirty_rects_overflow = 0;
    c->dirty_rect_count = 0;
    hbrdp_tile_mask_clear(c->dirty_tiles);

    req.seq = m->seq;
    req.timestamp_ns = m->timestamp_ns;
    req.slot_idx = (uint32_t)slot;
    req.width = m->width;
    req.height = m->height;
    req.stride = m->stride;
    req.format = HBRDP_FMT_BGRA32;
    req.dirty_x = m->dirty_x;
    req.dirty_y = m->dirty_y;
    req.dirty_w = m->dirty_w;
    req.dirty_h = m->dirty_h;
    req.is_3d = m->is_3d;
    req.pad2 = 0;
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);

    hbrdp_unref_bo_list(bo_unref, bo_unref_cnt);
    hbrdp_deadline_clear(p ? p->pid : 0);
    return vm_kwrite(p, arg, &req, (int)sizeof(req)) == 0 ? 0 : -EFAULT;
  }
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);
  hbrdp_unref_bo_list(bo_unref, bo_unref_cnt);

  return hbrdp_park_waiter(p, arg, req.last_seq, req.timeout_ms, seq);
}

static int hbrdp_wait_frame_ex(struct process *p, struct hbrdp_client *c,
                               uint64_t arg) {
  if (!arg) return -EFAULT;
  struct hbrdp_frame_ex req;
  if (vm_user_read(p, arg, &req, (int)sizeof(req)) != 0)
    return -EFAULT;

  uint32_t (*caps_fn)(void) =
      __atomic_load_n(&g_gpu_ops.get_caps, __ATOMIC_ACQUIRE);
  uint32_t gpu_caps = caps_fn ? caps_fn() : 0u;
  uint32_t wait_flags = req.wait_flags;
  int allow_zc = ((wait_flags & HBRDP_WAIT_F_ALLOW_ZC) != 0) &&
                 ((gpu_caps & HBRDP_KCAP_ZC_BO) != 0);
  int force_cur = (wait_flags & HBRDP_WAIT_F_FORCE_CUR) != 0;
  int prefer_ce = (wait_flags & HBRDP_WAIT_F_PREFER_CE) != 0;

  uint64_t bo_unref[2];
  int bo_unref_cnt = 0;

  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  hbrdp_unpin_client_locked(c);
  hbrdp_unpin_client_zc_locked(c, bo_unref, &bo_unref_cnt, 2);
  c->has_waited = 1;
  c->allow_zc = (uint8_t)(allow_zc && !prefer_ce);
  c->prefer_ce = (uint8_t)prefer_ce;
  hbrdp_recompute_modes_locked();

  if (g_hbrdp.capture_refs == 0 || !g_hbrdp.ring_obj) {
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);
    hbrdp_unref_bo_list(bo_unref, bo_unref_cnt);
    hbrdp_deadline_clear(p ? p->pid : 0);
    return -ENODEV;
  }

  uint64_t seq = g_hbrdp.latest_seq;

  /* Path 1: Latest frame is a zero-copy GPU BO and caller accepts ZC. */
  if (g_hbrdp.latest_is_zc && allow_zc && g_hbrdp.zc_latest.bo_id != 0 &&
      g_hbrdp.zc_latest.seq != 0 &&
      (force_cur || g_hbrdp.zc_latest.seq != req.last_seq)) {
    const struct hbrdp_zc_meta *zm = &g_hbrdp.zc_latest;
    if (hbrdp_zc_ref_pin_existing_locked(zm->bo_id) == 0) {
      c->pinned_zc_bo_id = zm->bo_id;
      c->last_acked_seq = zm->seq;
      c->last_w = zm->width;
      c->last_h = zm->height;
      c->dirty_full = 0;
      c->dirty_rects_overflow = 0;
      c->dirty_rect_count = 0;
      hbrdp_tile_mask_clear(c->dirty_tiles);

      req.seq = zm->seq;
      req.timestamp_ns = zm->timestamp_ns;
      req.slot_idx = 0;
      req.width = zm->width;
      req.height = zm->height;
      req.stride = zm->stride;
      req.format = HBRDP_FMT_BGRA32;
      req.is_3d = 1;
      req.frame_flags = HBRDP_FFLAG_FULL_FRAME | HBRDP_FFLAG_ZERO_COPY_BO |
                        (zm->is_rgba ? HBRDP_FFLAG_RGBA_ORDER : 0u);
      req.zc_bo_size = zm->bo_size;
      req.zc_bo_id = zm->bo_id;
      req.zc_bo_offset = zm->bo_offset;
      req.rect_count = 1;
      req.tile_cols = (uint8_t)hbrdp_tile_cols(zm->width);
      req.tile_rows = (uint8_t)hbrdp_tile_rows(zm->height);
      req.rects[0].x = 0;
      req.rects[0].y = 0;
      req.rects[0].w = (uint16_t)zm->width;
      req.rects[0].h = (uint16_t)zm->height;
      for (uint32_t i = 1; i < HBRDP_MAX_DIRTY_RECTS; i++)
        req.rects[i] = (struct hbrdp_rect){0, 0, 0, 0};
      hbrdp_tile_mask_fill_all(req.tile_mask, zm->width, zm->height);
      spinlock_release_irqrestore(&g_hbrdp.lock, fl);

      hbrdp_unref_bo_list(bo_unref, bo_unref_cnt);
      hbrdp_deadline_clear(p ? p->pid : 0);
      return vm_kwrite(p, arg, &req, (int)sizeof(req)) == 0 ? 0 : -EFAULT;
    }
  }

  /* Path 2: Ring-slot frame (2D desktop with accumulated dirty rects, or 3D/CE). */
  int slot = g_hbrdp.latest_slot;
  if ((!g_hbrdp.latest_is_zc || force_cur) && slot >= 0 &&
      g_hbrdp.slot_meta[slot].seq != 0 &&
      (force_cur || g_hbrdp.slot_meta[slot].seq != req.last_seq)) {
    const struct hbrdp_slot_meta *m = &g_hbrdp.slot_meta[slot];
    g_hbrdp.slot_pins[slot]++;
    c->pinned_slot = slot;

    int use_tile_mask = (!c->dirty_full && c->dirty_rects_overflow &&
                         !hbrdp_tile_mask_is_empty(c->dirty_tiles) &&
                         !hbrdp_tile_mask_is_all(c->dirty_tiles, m->width, m->height));
    int is_full = force_cur || c->dirty_full || m->is_3d ||
                  c->last_acked_seq == 0 ||
                  m->width != c->last_w || m->height != c->last_h ||
                  (c->dirty_rect_count == 0 && !use_tile_mask);

    req.seq = m->seq;
    req.timestamp_ns = m->timestamp_ns;
    req.slot_idx = (uint32_t)slot;
    req.width = m->width;
    req.height = m->height;
    req.stride = m->stride;
    req.format = HBRDP_FMT_BGRA32;
    req.is_3d = m->is_3d;
    req.zc_bo_size = 0;
    req.zc_bo_id = 0;
    req.zc_bo_offset = 0;
    req.tile_cols = (uint8_t)hbrdp_tile_cols(m->width);
    req.tile_rows = (uint8_t)hbrdp_tile_rows(m->height);

    if (is_full) {
      req.frame_flags = (m->frame_flags | HBRDP_FFLAG_FULL_FRAME) & ~HBRDP_FFLAG_ZERO_COPY_BO;
      req.rect_count = 1;
      req.rects[0].x = 0;
      req.rects[0].y = 0;
      req.rects[0].w = (uint16_t)m->width;
      req.rects[0].h = (uint16_t)m->height;
      for (uint32_t i = 1; i < HBRDP_MAX_DIRTY_RECTS; i++)
        req.rects[i] = (struct hbrdp_rect){0, 0, 0, 0};
      hbrdp_tile_mask_fill_all(req.tile_mask, m->width, m->height);
    } else {
      req.frame_flags = m->frame_flags & ~(HBRDP_FFLAG_FULL_FRAME | HBRDP_FFLAG_ZERO_COPY_BO);
      req.rect_count = use_tile_mask ? 0u : c->dirty_rect_count;
      for (uint32_t i = 0; i < HBRDP_MAX_DIRTY_RECTS; i++) {
        if (i < req.rect_count)
          req.rects[i] = c->dirty_rects[i];
        else
          req.rects[i] = (struct hbrdp_rect){0, 0, 0, 0};
      }
      for (uint32_t i = 0; i < HBRDP_TILE_WORDS; i++)
        req.tile_mask[i] = c->dirty_tiles[i];
    }

    c->last_acked_seq = m->seq;
    c->last_w = m->width;
    c->last_h = m->height;
    c->dirty_full = 0;
    c->dirty_rects_overflow = 0;
    c->dirty_rect_count = 0;
    hbrdp_tile_mask_clear(c->dirty_tiles);
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);

    hbrdp_unref_bo_list(bo_unref, bo_unref_cnt);
    hbrdp_deadline_clear(p ? p->pid : 0);
    return vm_kwrite(p, arg, &req, (int)sizeof(req)) == 0 ? 0 : -EFAULT;
  }

  spinlock_release_irqrestore(&g_hbrdp.lock, fl);
  hbrdp_unref_bo_list(bo_unref, bo_unref_cnt);

  return hbrdp_park_waiter(p, arg, req.last_seq, req.timeout_ms, seq);
}

static int hbrdp_export_bo_ioctl(struct process *p, struct hbrdp_client *c,
                                 uint64_t arg) {
  (void)c;
  if (!arg) return -EFAULT;
  struct hbrdp_export_bo req;
  if (vm_user_read(p, arg, &req, (int)sizeof(req)) != 0)
    return -EFAULT;
  if (req.bo_id == 0)
    return -EINVAL;

  int (*export_fn)(struct process *, uint64_t, int32_t *, uint32_t *) =
      __atomic_load_n(&g_gpu_ops.bo_export_fd, __ATOMIC_ACQUIRE);
  if (!export_fn)
    return -ENODEV;

  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  int rc = hbrdp_zc_ref_pin_existing_locked(req.bo_id);
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);
  if (rc != 0)
    return rc;

  int32_t out_fd = -1;
  uint32_t out_size = 0;
  rc = export_fn(p, req.bo_id, &out_fd, &out_size);

  uint64_t bo_unref[2];
  int bo_unref_cnt = 0;
  fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  hbrdp_zc_ref_drop_locked(req.bo_id, bo_unref, &bo_unref_cnt, 2);
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);
  hbrdp_unref_bo_list(bo_unref, bo_unref_cnt);

  if (rc != 0)
    return rc;
  req.fd = out_fd;
  req.size = out_size;
  return vm_kwrite(p, arg, &req, (int)sizeof(req)) == 0 ? 0 : -EFAULT;
}

static int hbrdp_release_bo_ioctl(struct process *p, struct hbrdp_client *c,
                                  uint64_t arg) {
  if (!arg) return -EFAULT;
  struct hbrdp_release_bo req;
  if (vm_user_read(p, arg, &req, (int)sizeof(req)) != 0)
    return -EFAULT;

  uint64_t bo_unref[2];
  int bo_unref_cnt = 0;
  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  if (c->pinned_zc_bo_id != 0 &&
      (req.bo_id == 0 || req.bo_id == c->pinned_zc_bo_id)) {
    hbrdp_unpin_client_zc_locked(c, bo_unref, &bo_unref_cnt, 2);
  }
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);
  hbrdp_unref_bo_list(bo_unref, bo_unref_cnt);
  return 0;
}

int hbrdp_ioctl(struct process *p, int fd, unsigned long req, uint64_t arg) {
  hbrdp_ensure_init();
  struct hbrdp_client *c = hbrdp_client_from_fd(p, fd);
  if (!c) return -EBADF;

  switch ((uint32_t)req) {
  case HBRDP_IOC_GET_INFO: {
    if (!arg) return -EFAULT;
    uint32_t slot_sz = hbrdp_slot_bytes();
    struct hbrdp_info info = {
      .version = HBRDP_ABI_VERSION,
      .width = DISPLAY_WIDTH,
      .height = DISPLAY_HEIGHT,
      .stride = DISPLAY_STRIDE_BYTES,
      .format = HBRDP_FMT_BGRA32,
      .num_slots = HBRDP_NUM_SLOTS,
      .slot_size = slot_sz,
      .map_size = slot_sz * HBRDP_NUM_SLOTS,
    };
    return vm_kwrite(p, arg, &info, (int)sizeof(info)) == 0 ? 0 : -EFAULT;
  }
  case HBRDP_IOC_START_CAPTURE:
    return hbrdp_start_capture(c);
  case HBRDP_IOC_STOP_CAPTURE:
    return hbrdp_stop_capture_refs(c, 1);
  case HBRDP_IOC_WAIT_FRAME:
    return hbrdp_wait_frame(p, c, arg);
  case HBRDP_IOC_RELEASE_FRAME: {
    if (!arg) return -EFAULT;
    uint32_t slot_idx = 0;
    if (vm_user_read(p, arg, &slot_idx, (int)sizeof(slot_idx)) != 0)
      return -EFAULT;
    if (slot_idx >= HBRDP_NUM_SLOTS)
      return -EINVAL;
    uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
    int rc = 0;
    if (c->pinned_slot == (int)slot_idx)
      hbrdp_unpin_client_locked(c);
    else if (c->pinned_slot >= 0)
      rc = -EINVAL;
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);
    return rc;
  }
  case HBRDP_IOC_INJECT_EVENTS: {
    if (!arg) return -EFAULT;
    struct hbrdp_input_batch batch;
    if (vm_user_read(p, arg, &batch, (int)sizeof(batch)) != 0)
      return -EFAULT;
    return hbrdp_inject_batch(&batch);
  }
  /* --- Capture / Dirty-Rect / Zero-Copy Extensions (ioctls 10..13u) ----- */
  case HBRDP_IOC_WAIT_FRAME_EX:
    return hbrdp_wait_frame_ex(p, c, arg);
  case HBRDP_IOC_EXPORT_BO:
    return hbrdp_export_bo_ioctl(p, c, arg);
  case HBRDP_IOC_GET_CAPS: {
    if (!arg) return -EFAULT;
    uint32_t (*caps_fn)(void) =
        __atomic_load_n(&g_gpu_ops.get_caps, __ATOMIC_ACQUIRE);
    struct hbrdp_cap_caps caps = {
      .caps = HBRDP_KCAP_DIRTY_RECTS | (caps_fn ? caps_fn() : 0u),
      .tile_size = HBRDP_TILE_SIZE,
      .max_rects = HBRDP_MAX_DIRTY_RECTS,
      .reserved = 0,
    };
    return vm_kwrite(p, arg, &caps, (int)sizeof(caps)) == 0 ? 0 : -EFAULT;
  }
  case HBRDP_IOC_RELEASE_BO:
    return hbrdp_release_bo_ioctl(p, c, arg);
  case HBRDP_IOC_SET_CONTENT_SIZE: {
    if (!arg) return -EFAULT;
    struct hbrdp_content_size sz;
    if (vm_user_read(p, arg, &sz, (int)sizeof(sz)) != 0)
      return -EFAULT;
    if (!(sz.width == 0 && sz.height == 0)) {
      if (sz.width < 64u || sz.height < 64u ||
          sz.width > DISPLAY_WIDTH || sz.height > DISPLAY_HEIGHT ||
          (sz.width & 1u) != 0 || (sz.height & 1u) != 0)
        return -EINVAL;
    }
    uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
    __atomic_store_n(&g_hbrdp.content_w, sz.width, __ATOMIC_RELEASE);
    __atomic_store_n(&g_hbrdp.content_h, sz.height, __ATOMIC_RELEASE);
    for (int i = 0; i < (int)HBRDP_NUM_SLOTS; i++) {
      hbrdp_tile_mask_set_all_ones(g_hbrdp.slot_stale_tiles[i]);
      g_hbrdp.slot_last_w[i] = 0;
      g_hbrdp.slot_last_h[i] = 0;
    }
    for (int i = 0; i < HBRDP_MAX_CLIENTS; i++) {
      if (g_hbrdp.clients[i].used) {
        g_hbrdp.clients[i].dirty_full = 1;
        g_hbrdp.clients[i].dirty_rects_overflow = 0;
        g_hbrdp.clients[i].dirty_rect_count = 0;
        hbrdp_tile_mask_set_all_ones(g_hbrdp.clients[i].dirty_tiles);
      }
    }
    int active = (g_hbrdp.capture_refs > 0 && g_hbrdp.ring_obj != 0) ? 1 : 0;
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);
    if (active)
      hbrdp_seed_initial_desktop();
    return 0;
  }
  /* --- Audio Streaming (Contract A, ioctls 24..27) --- */
  case HBRDP_IOC_AUDIO_GET_INFO:
  case HBRDP_IOC_AUDIO_START:
  case HBRDP_IOC_AUDIO_STOP:
  case HBRDP_IOC_AUDIO_READ:
    return hbrdp_audio_ioctl(p, (int)(c - g_hbrdp.clients), (uint32_t)req, arg);
  default:
    return -ENOTTY;
  }
}

#ifdef HBRDP_HOST_TEST
void hbrdp_host_reset(void) {
  hbrdp_audio_host_reset();
  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  struct vm_object *old = g_hbrdp.ring_obj;
  g_hbrdp.ring_obj = NULL;
  g_hbrdp.capture_refs = 0;
  g_hbrdp.allocating = 0;
  g_hbrdp.ring_gen = 0;
  g_hbrdp.active_writers = 0;
  g_hbrdp.latest_slot = -1;
  g_hbrdp.latest_is_zc = 0;
  g_hbrdp.latest_seq = 0;
  g_hbrdp.cur_w = 0;
  g_hbrdp.cur_h = 0;
  g_hbrdp.zc_active = 0;
  g_hbrdp.prefer_ce_active = 0;
  g_hbrdp.content_w = 0;
  g_hbrdp.content_h = 0;
  g_hbrdp.retired_count = 0;
  g_hbrdp.host_last_copy_bytes = 0;
  memset(&g_hbrdp.zc_latest, 0, sizeof(g_hbrdp.zc_latest));
  memset(g_hbrdp.zc_refs, 0, sizeof(g_hbrdp.zc_refs));
  memset(&g_gpu_ops, 0, sizeof(g_gpu_ops));
  for (int i = 0; i < (int)HBRDP_NUM_SLOTS; i++) {
    g_hbrdp.slot_contig_virt[i] = NULL;
    g_hbrdp.slot_pins[i] = 0;
    g_hbrdp.slot_writing[i] = 0;
    g_hbrdp.slot_last_w[i] = 0;
    g_hbrdp.slot_last_h[i] = 0;
    hbrdp_tile_mask_set_all_ones(g_hbrdp.slot_stale_tiles[i]);
  }
  memset(g_hbrdp.clients, 0, sizeof(g_hbrdp.clients));
  memset(g_hbrdp.wait_deadlines, 0, sizeof(g_hbrdp.wait_deadlines));
  memset(g_host_fd_clients, 0, sizeof(g_host_fd_clients));
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);
  if (old) vm_object_unref(old);
}

int hbrdp_host_slot_pins(int slot) {
  if (slot < 0 || slot >= (int)HBRDP_NUM_SLOTS) return -1;
  return (int)g_hbrdp.slot_pins[slot];
}

uint64_t hbrdp_host_last_copy_bytes(void) {
  return __atomic_load_n(&g_hbrdp.host_last_copy_bytes, __ATOMIC_ACQUIRE);
}
#endif
