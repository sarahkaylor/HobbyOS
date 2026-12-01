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
};

struct hbrdp_client {
  int used;
  int pinned_slot;
  uint32_t started_refs;
  uint64_t last_acked_seq;
};

struct hbrdp_wait_deadline {
  int active;
  int pid;
  uint32_t slot_seq;
  uint64_t uarg;
  uint64_t last_seq;
  uint64_t deadline_us;
};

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
  uint32_t active_writers;
  int latest_slot;
  uint64_t latest_seq;
  uint32_t content_w;
  uint32_t content_h;
  struct vm_object *retired_objs[HBRDP_MAX_RETIRED_OBJS];
  int retired_count;
  struct hbrdp_client clients[HBRDP_MAX_CLIENTS];
  struct hbrdp_wait_deadline wait_deadlines[HBRDP_MAX_WAIT_DEADLINES];
#ifndef HBRDP_HOST_TEST
  struct pid_mask waiters;
  struct pid_mask parked;
#endif
} g_hbrdp = {
  .latest_slot = -1,
};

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

static void hbrdp_wake_waiters(void) {
#ifndef HBRDP_HOST_TEST
  int woke = 0;
  if (!pid_mask_empty(&g_hbrdp.waiters)) {
    uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
    for (int wi = 0; wi < PID_MASK_WORDS; wi++) {
      uint64_t x = g_hbrdp.waiters.w[wi];
      g_hbrdp.waiters.w[wi] = 0;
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
  int free_cnt = 0;
  int do_wake = 0;

  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  if (g_hbrdp.slot_writing[slot] > 0)
    g_hbrdp.slot_writing[slot]--;
  if (g_hbrdp.active_writers > 0)
    g_hbrdp.active_writers--;

  if (commit && meta && gen == g_hbrdp.ring_gen &&
      g_hbrdp.capture_refs > 0 && g_hbrdp.ring_obj) {
    uint64_t seq = __atomic_add_fetch(&g_hbrdp.latest_seq, 1, __ATOMIC_SEQ_CST);
    g_hbrdp.slot_meta[slot] = *meta;
    g_hbrdp.slot_meta[slot].seq = seq;
    __atomic_store_n(&g_hbrdp.latest_slot, slot, __ATOMIC_RELEASE);
    do_wake = 1;
  }
  hbrdp_drain_retired_locked(to_free, &free_cnt);
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);

  hbrdp_free_retired_list(to_free, free_cnt);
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
    }
    g_hbrdp.ring_gen++;
    __atomic_store_n(&g_hbrdp.latest_slot, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_hbrdp.capture_refs, 1, __ATOMIC_RELEASE);
    c->started_refs++;
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);

    hbrdp_seed_initial_desktop();
    return 0;
  }
}

static void hbrdp_drop_capture_locked(uint32_t drop,
                                      struct vm_object **free_now,
                                      int *free_cnt, int *stopped_out) {
  if (g_hbrdp.capture_refs >= drop)
    __atomic_sub_fetch(&g_hbrdp.capture_refs, drop, __ATOMIC_RELEASE);
  else
    __atomic_store_n(&g_hbrdp.capture_refs, 0, __ATOMIC_RELEASE);

  if (g_hbrdp.capture_refs == 0 && g_hbrdp.ring_obj) {
    struct vm_object *old = g_hbrdp.ring_obj;
    g_hbrdp.ring_obj = 0;
    g_hbrdp.ring_gen++;
    for (uint32_t s = 0; s < HBRDP_NUM_SLOTS; s++)
      g_hbrdp.slot_contig_virt[s] = 0;
    __atomic_store_n(&g_hbrdp.latest_slot, -1, __ATOMIC_RELEASE);
    hbrdp_retire_obj_locked(old, free_now, free_cnt);
    *stopped_out = 1;
  }
}

static int hbrdp_stop_capture_refs(struct hbrdp_client *c, uint32_t drop) {
  if (drop == 0) return 0;
  struct vm_object *to_free[HBRDP_MAX_RETIRED_OBJS];
  int free_cnt = 0;
  int stopped = 0;

  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  if (c->started_refs < drop) {
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);
    return -EINVAL;
  }
  c->started_refs -= drop;
  hbrdp_drop_capture_locked(drop, to_free, &free_cnt, &stopped);
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);

  hbrdp_free_retired_list(to_free, free_cnt);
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

/* --- Public capture hooks (virtio_gpu_x64.c / nv_drm.c) ----------------- */

int hbrdp_capture_active(void) {
  return __atomic_load_n(&g_hbrdp.capture_refs, __ATOMIC_RELAXED) > 0;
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

  uint32_t gen = 0;
  struct vm_object *obj = 0;
  uint32_t *contig = 0;
  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  int slot = hbrdp_acquire_write_slot_locked(&gen, &obj, &contig);
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);
  if (slot < 0)
    return;

  if (w == DISPLAY_WIDTH) {
    hbrdp_write_slot_bytes(slot, obj, contig, 0, fb, w * h, 0);
  } else {
    for (uint32_t y = 0; y < h; y++) {
      hbrdp_write_slot_bytes(slot, obj, contig, (uint64_t)y * w * 4u,
                             fb + (uint64_t)y * DISPLAY_WIDTH, w, 0);
    }
  }

  struct hbrdp_slot_meta meta = {
    .seq = 0,
    .timestamp_ns = timer_get_us() * 1000ULL,
    .width = w,
    .height = h,
    .stride = w * 4u,
    .dirty_x = dirty_x,
    .dirty_y = dirty_y,
    .dirty_w = dirty_w,
    .dirty_h = dirty_h,
    .is_3d = 0,
  };
  hbrdp_finish_write(slot, 1, gen, &meta);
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

void hbrdp_write_3d_pixels(int slot, uint64_t byte_off, const uint32_t *src,
                           uint32_t count, int swap_rb) {
  if (slot < 0 || slot >= (int)HBRDP_NUM_SLOTS) return;
  hbrdp_write_slot_bytes(slot, g_3d_inflight[slot].obj,
                         g_3d_inflight[slot].contig, byte_off,
                         src, count, swap_rb);
}

void hbrdp_commit_3d_slot(int slot, uint32_t w, uint32_t h, uint64_t ts_ns) {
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
  };
  hbrdp_finish_write(slot, 1, g_3d_inflight[slot].gen, &meta);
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
      chosen->used = 1;
      chosen->pinned_slot = -1;
      chosen->started_refs = 0;
      chosen->last_acked_seq = 0;
      break;
    }
  }
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);
  if (!chosen)
    return -EMFILE;
  if (priv_out)
    *priv_out = chosen;
  return 0;
}

void hbrdp_file_release(void *priv) {
  struct hbrdp_client *c = (struct hbrdp_client *)priv;
  if (!c) return;
  hbrdp_ensure_init();

  struct vm_object *to_free[HBRDP_MAX_RETIRED_OBJS];
  int free_cnt = 0;
  int stopped = 0;

  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  hbrdp_unpin_client_locked(c);
  uint32_t drop = c->started_refs;
  c->started_refs = 0;
  c->used = 0;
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
    hbrdp_drop_capture_locked(drop, to_free, &free_cnt, &stopped);
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);

  hbrdp_free_retired_list(to_free, free_cnt);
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
  if (slot >= 0 && seq != 0 && seq != c->last_acked_seq)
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
  int lslot = g_hbrdp.latest_slot;
  if (lslot >= 0 && lslot < (int)HBRDP_NUM_SLOTS && g_hbrdp.slot_meta[lslot].width > 0) {
    cw = g_hbrdp.slot_meta[lslot].width;
    ch = g_hbrdp.slot_meta[lslot].height;
  } else {
    (void)hbrdp_get_content_size(&cw, &ch);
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

static int hbrdp_wait_frame(struct process *p, struct hbrdp_client *c,
                            uint64_t arg) {
  if (!arg) return -EFAULT;
  struct hbrdp_frame_req req;
  if (vm_user_read(p, arg, &req, (int)sizeof(req)) != 0)
    return -EFAULT;

  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  hbrdp_unpin_client_locked(c);
  if (g_hbrdp.capture_refs == 0 || !g_hbrdp.ring_obj) {
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);
    hbrdp_deadline_clear(p ? p->pid : 0);
    return -ENODEV;
  }

  int slot = g_hbrdp.latest_slot;
  uint64_t seq = g_hbrdp.latest_seq;
  if (slot >= 0 && seq != 0 && seq != req.last_seq) {
    const struct hbrdp_slot_meta *m = &g_hbrdp.slot_meta[slot];
    g_hbrdp.slot_pins[slot]++;
    c->pinned_slot = slot;
    c->last_acked_seq = m->seq;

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

    hbrdp_deadline_clear(p ? p->pid : 0);
    return vm_kwrite(p, arg, &req, (int)sizeof(req)) == 0 ? 0 : -EFAULT;
  }
  spinlock_release_irqrestore(&g_hbrdp.lock, fl);

  if (req.timeout_ms == 0) {
    hbrdp_deadline_clear(p ? p->pid : 0);
    return -EAGAIN;
  }

#ifdef HBRDP_HOST_TEST
  return -ETIMEDOUT;
#else
  struct process *cur = current_process();
  if (!cur || cur->pid <= 0 || cur->pid >= MAX_PROCESSES)
    return -EAGAIN;

  uint64_t now = timer_get_us();
  uint64_t dl_us = hbrdp_deadline_get_or_set(cur, arg, req.last_seq,
                                             req.timeout_ms, now);
  if (now >= dl_us) {
    hbrdp_deadline_clear(cur->pid);
    return -ETIMEDOUT;
  }

  uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
  if (__atomic_load_n(&g_hbrdp.latest_seq, __ATOMIC_SEQ_CST) == seq &&
      __atomic_load_n(&g_hbrdp.capture_refs, __ATOMIC_SEQ_CST) > 0 &&
      process_park_ok_locked(cur)) {
    pid_mask_set(&g_hbrdp.waiters, cur->pid);
    pid_mask_set(&g_hbrdp.parked, cur->pid);
    uint64_t wake_at = dl_us;
    uint64_t cap = now + HBRDP_WAIT_SLICE_US;
    if (wake_at > cap) wake_at = cap;
    proc_set_deadline_us(cur, wake_at);
    cur->state = PROC_STATE_BLOCKED;
  }
  spinlock_release_irqrestore(&proc_lock, pf);
  return HBRDP_PARKED;
#endif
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
    int active = (g_hbrdp.capture_refs > 0 && g_hbrdp.ring_obj != 0) ? 1 : 0;
    spinlock_release_irqrestore(&g_hbrdp.lock, fl);
    if (active)
      hbrdp_seed_initial_desktop();
    return 0;
  }
  default:
    return -ENOTTY;
  }
}

#ifdef HBRDP_HOST_TEST
void hbrdp_host_reset(void) {
  uint64_t fl = spinlock_acquire_irqsave(&g_hbrdp.lock);
  struct vm_object *old = g_hbrdp.ring_obj;
  g_hbrdp.ring_obj = NULL;
  g_hbrdp.capture_refs = 0;
  g_hbrdp.allocating = 0;
  g_hbrdp.ring_gen = 0;
  g_hbrdp.active_writers = 0;
  g_hbrdp.latest_slot = -1;
  g_hbrdp.latest_seq = 0;
  g_hbrdp.content_w = 0;
  g_hbrdp.content_h = 0;
  g_hbrdp.retired_count = 0;
  for (int i = 0; i < (int)HBRDP_NUM_SLOTS; i++) {
    g_hbrdp.slot_contig_virt[i] = NULL;
    g_hbrdp.slot_pins[i] = 0;
    g_hbrdp.slot_writing[i] = 0;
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
#endif
