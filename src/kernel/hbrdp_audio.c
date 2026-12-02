/*
 * hbrdp_audio.c - /dev/hbrdp kernel audio capture ring (Locked Contract A).
 *
 * Modular audio counterpart to src/kernel/hbrdp.c:
 *   - Dynamically allocates a 256 KiB circular PCM ring on HBRDP_IOC_AUDIO_START
 *     (zero .bss footprint when idle; single relaxed atomic check on the ALSA
 *     hot path when active_refs == 0).
 *   - Dedicated LOCK_CLASS_IRQ leaf spinlock (rank 70), completely decoupled
 *     from video g_hbrdp.lock and never held across proc_lock, vm_user_read,
 *     vm_kwrite, or page allocation/free.
 *   - Blocking ioctl pull (HBRDP_IOC_AUDIO_READ) using HBRDP_PARKED with a
 *     dedicated audio waiter mask and deadline table.
 *   - Compiles cleanly on x86_64, ARM64 (-mgeneral-regs-only), and HBRDP_HOST_TEST.
 */

#include "hbrdp.h"

#ifdef HBRDP_HOST_TEST

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef pthread_mutex_t audio_spinlock_t;
static inline void audio_lock_init(audio_spinlock_t *l) { pthread_mutex_init(l, NULL); }
static inline uint64_t audio_lock_irqsave(audio_spinlock_t *l) {
  pthread_mutex_lock(l);
  return 0;
}
static inline void audio_lock_irqrestore(audio_spinlock_t *l, uint64_t f) {
  (void)f;
  pthread_mutex_unlock(l);
}

struct process {
  int pid;
};

extern void hbrdp_host_poll_notify(void);

static inline uint64_t audio_timer_get_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}
static inline int audio_user_read(struct process *p, uint64_t va, void *dst, int len) {
  (void)p;
  if (!va) return -1;
  memcpy(dst, (const void *)(uintptr_t)va, (size_t)len);
  return 0;
}
static inline int audio_user_write(struct process *p, uint64_t va, const void *src, int len) {
  (void)p;
  if (!va) return -1;
  memcpy((void *)(uintptr_t)va, src, (size_t)len);
  return 0;
}
static inline int audio_vsnd_present(void) { return 0; }
static inline void audio_poll_notify(void) { hbrdp_host_poll_notify(); }

#else /* !HBRDP_HOST_TEST */

#include <stddef.h>
#include "errno.h"
#include "frame.h"
#include "kmem.h"
#include "lock.h"
#include "process.h"
#include "timer.h"
#include "virtio_snd.h"
#include "vm.h"

typedef spinlock_t audio_spinlock_t;
static inline void audio_lock_init(audio_spinlock_t *l) {
  spinlock_init(l);
  lock_register(l, "hbrdp_audio", 70, LOCK_CLASS_IRQ);
}
static inline uint64_t audio_lock_irqsave(audio_spinlock_t *l) {
  return spinlock_acquire_irqsave(l);
}
static inline void audio_lock_irqrestore(audio_spinlock_t *l, uint64_t f) {
  spinlock_release_irqrestore(l, f);
}
static inline uint64_t audio_timer_get_us(void) { return timer_get_us(); }
static inline int audio_user_read(struct process *p, uint64_t va, void *dst, int len) {
  return vm_user_read(p, va, dst, len);
}
static inline int audio_user_write(struct process *p, uint64_t va, const void *src, int len) {
  return vm_kwrite(p, va, src, len);
}
static inline int audio_vsnd_present(void) { return virtio_snd_present(); }
static inline void audio_poll_notify(void) { poll_notify_obj(hbrdp_poll_key()); }

#endif /* HBRDP_HOST_TEST */

#define HBRDP_AUDIO_MAX_CLIENTS    8
#define HBRDP_AUDIO_RING_PAGES     (HBRDP_AUDIO_RING_BYTES / 4096u)
#define HBRDP_AUDIO_RING_MASK      (HBRDP_AUDIO_RING_BYTES - 1u)
#define HBRDP_AUDIO_BOUNCE_BYTES   2048u
#define HBRDP_AUDIO_MAX_DEADLINES  16
#define HBRDP_AUDIO_WAIT_SLICE_US  250000ULL

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert((HBRDP_AUDIO_RING_BYTES & (HBRDP_AUDIO_RING_BYTES - 1u)) == 0u,
               "HBRDP_AUDIO_RING_BYTES must be a power of two");
#endif

struct hbrdp_audio_client {
  uint32_t started_refs;
  int      cursor_valid;
  uint32_t last_gen;
  uint32_t pending_flags;
  uint64_t read_pos;
  uint64_t dropped_bytes;
};

struct hbrdp_audio_deadline {
  int      active;
  int      pid;
  uint32_t slot_seq;
  uint64_t uarg;
  uint64_t deadline_us;
};

struct hbrdp_audio_ring_mem {
  uint8_t  *contig;
  uint64_t  pages_pa[HBRDP_AUDIO_RING_PAGES];
  int       allocated;
};

static struct {
  int init_done;
  audio_spinlock_t lock;
#ifdef HBRDP_HOST_TEST
  pthread_cond_t cv;
#endif
  uint32_t active_refs;
  int      allocating;

  struct hbrdp_audio_ring_mem ring;

  uint32_t sample_rate;
  uint16_t channels;
  uint16_t format;
  uint32_t stream_gen;
  int      last_is_virtual;

  uint64_t write_pos;
  uint64_t valid_start;
  uint64_t write_seq;
  uint64_t end_ts_ns;
  uint64_t total_frames;

  struct hbrdp_audio_client   clients[HBRDP_AUDIO_MAX_CLIENTS];
  struct hbrdp_audio_deadline deadlines[HBRDP_AUDIO_MAX_DEADLINES];
#ifndef HBRDP_HOST_TEST
  struct pid_mask waiters;
  struct pid_mask parked;
#endif
} g_hbrdp_audio;

static void audio_ensure_init(void) {
  if (__atomic_load_n(&g_hbrdp_audio.init_done, __ATOMIC_ACQUIRE))
    return;
  audio_lock_init(&g_hbrdp_audio.lock);
#ifdef HBRDP_HOST_TEST
  pthread_cond_init(&g_hbrdp_audio.cv, NULL);
#endif
  g_hbrdp_audio.sample_rate = 48000u;
  g_hbrdp_audio.channels = 2u;
  g_hbrdp_audio.format = HBRDP_AUDIO_FMT_S16LE;
  g_hbrdp_audio.stream_gen = 1u;
  __atomic_store_n(&g_hbrdp_audio.init_done, 1, __ATOMIC_RELEASE);
}

static uint32_t audio_frame_bytes(uint16_t channels, uint16_t format) {
  uint32_t bps = (format == HBRDP_AUDIO_FMT_F32LE) ? 4u : 2u;
  uint32_t ch = channels ? (uint32_t)channels : 2u;
  return ch * bps;
}

static void audio_memcpy(void *dst, const void *src, size_t n) {
#if defined(__x86_64__) && !defined(HBRDP_HOST_TEST)
  if (((uintptr_t)dst & 7u) == 0 && ((uintptr_t)src & 7u) == 0 && (n & 7u) == 0) {
    uint64_t qw = n >> 3;
    void *d = dst;
    const void *s = src;
    __asm__ volatile("rep movsq" : "+D"(d), "+S"(s), "+c"(qw) : : "memory");
    return;
  }
#endif
  uint8_t *d8 = (uint8_t *)dst;
  const uint8_t *s8 = (const uint8_t *)src;
  for (size_t i = 0; i < n; i++)
    d8[i] = s8[i];
}

static void audio_ring_write_locked(uint64_t pos, const uint8_t *src, uint32_t len) {
  uint32_t off = (uint32_t)(pos & HBRDP_AUDIO_RING_MASK);
  if (g_hbrdp_audio.ring.contig) {
    uint32_t first = HBRDP_AUDIO_RING_BYTES - off;
    if (first > len) first = len;
    audio_memcpy(g_hbrdp_audio.ring.contig + off, src, first);
    if (len > first)
      audio_memcpy(g_hbrdp_audio.ring.contig, src + first, len - first);
    return;
  }
#ifndef HBRDP_HOST_TEST
  uint32_t done = 0;
  while (done < len) {
    uint32_t cur = (off + done) & HBRDP_AUDIO_RING_MASK;
    uint32_t pg = cur >> 12;
    uint32_t pgoff = cur & 0xFFFu;
    uint32_t chunk = 4096u - pgoff;
    if (chunk > len - done) chunk = len - done;
    if (pg < HBRDP_AUDIO_RING_PAGES && g_hbrdp_audio.ring.pages_pa[pg]) {
      uint8_t *dst = (uint8_t *)phys_to_virt(g_hbrdp_audio.ring.pages_pa[pg]) + pgoff;
      audio_memcpy(dst, src + done, chunk);
    }
    done += chunk;
  }
#endif
}

static void audio_ring_read_locked(uint64_t pos, uint8_t *dst, uint32_t len) {
  uint32_t off = (uint32_t)(pos & HBRDP_AUDIO_RING_MASK);
  if (g_hbrdp_audio.ring.contig) {
    uint32_t first = HBRDP_AUDIO_RING_BYTES - off;
    if (first > len) first = len;
    audio_memcpy(dst, g_hbrdp_audio.ring.contig + off, first);
    if (len > first)
      audio_memcpy(dst + first, g_hbrdp_audio.ring.contig, len - first);
    return;
  }
#ifndef HBRDP_HOST_TEST
  uint32_t done = 0;
  while (done < len) {
    uint32_t cur = (off + done) & HBRDP_AUDIO_RING_MASK;
    uint32_t pg = cur >> 12;
    uint32_t pgoff = cur & 0xFFFu;
    uint32_t chunk = 4096u - pgoff;
    if (chunk > len - done) chunk = len - done;
    if (pg < HBRDP_AUDIO_RING_PAGES && g_hbrdp_audio.ring.pages_pa[pg]) {
      const uint8_t *src =
          (const uint8_t *)phys_to_virt(g_hbrdp_audio.ring.pages_pa[pg]) + pgoff;
      audio_memcpy(dst + done, src, chunk);
    }
    done += chunk;
  }
#endif
}

static int audio_ring_alloc_mem(struct hbrdp_audio_ring_mem *m) {
  m->contig = 0;
  m->allocated = 0;
  for (uint32_t i = 0; i < HBRDP_AUDIO_RING_PAGES; i++)
    m->pages_pa[i] = 0;

#ifdef HBRDP_HOST_TEST
  m->contig = (uint8_t *)calloc(1, HBRDP_AUDIO_RING_BYTES);
  if (!m->contig) return -ENOMEM;
  m->allocated = 1;
  return 0;
#else
  uint64_t cpa = frame_alloc_contig((int)HBRDP_AUDIO_RING_PAGES);
  if (cpa) {
    m->contig = (uint8_t *)phys_to_virt(cpa);
    for (uint32_t i = 0; i < HBRDP_AUDIO_RING_PAGES; i++) {
      uint64_t pa = cpa + (uint64_t)i * 4096ULL;
      m->pages_pa[i] = pa;
      uint64_t *z = (uint64_t *)phys_to_virt(pa);
      for (size_t k = 0; k < 4096u / sizeof(uint64_t); k++) z[k] = 0;
    }
    m->allocated = 1;
    return 0;
  }
  for (uint32_t i = 0; i < HBRDP_AUDIO_RING_PAGES; i++) {
    uint64_t pa = frame_alloc();
    if (!pa) {
      for (uint32_t j = 0; j < i; j++) {
        frame_free(m->pages_pa[j]);
        m->pages_pa[j] = 0;
      }
      return -ENOMEM;
    }
    m->pages_pa[i] = pa;
    uint64_t *z = (uint64_t *)phys_to_virt(pa);
    for (size_t k = 0; k < 4096u / sizeof(uint64_t); k++) z[k] = 0;
  }
  m->allocated = 1;
  return 0;
#endif
}

static void audio_ring_free_mem(struct hbrdp_audio_ring_mem *m) {
  if (!m || !m->allocated) return;
#ifdef HBRDP_HOST_TEST
  free(m->contig);
  m->contig = 0;
#else
  for (uint32_t i = 0; i < HBRDP_AUDIO_RING_PAGES; i++) {
    if (m->pages_pa[i]) {
      frame_free(m->pages_pa[i]);
      m->pages_pa[i] = 0;
    }
  }
  m->contig = 0;
#endif
  m->allocated = 0;
}

static void audio_deadline_clear(int pid) {
  if (pid <= 0) return;
  uint64_t fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
  for (int i = 0; i < HBRDP_AUDIO_MAX_DEADLINES; i++) {
    if (g_hbrdp_audio.deadlines[i].active && g_hbrdp_audio.deadlines[i].pid == pid)
      g_hbrdp_audio.deadlines[i].active = 0;
  }
  audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
}

#ifndef HBRDP_HOST_TEST
static uint64_t audio_deadline_get_or_set(struct process *cur, uint64_t uarg,
                                          uint32_t timeout_ms, uint64_t now) {
  int pid = cur ? cur->pid : 0;
  if (pid <= 0) return now;
  uint32_t sseq = process_slot_seq(pid);
  uint64_t fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
  int free_idx = -1;
  for (int i = 0; i < HBRDP_AUDIO_MAX_DEADLINES; i++) {
    struct hbrdp_audio_deadline *d = &g_hbrdp_audio.deadlines[i];
    if (d->active && d->pid == pid) {
      if (d->slot_seq == sseq && d->uarg == uarg) {
        uint64_t dl = d->deadline_us;
        audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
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
  g_hbrdp_audio.deadlines[free_idx].active = 1;
  g_hbrdp_audio.deadlines[free_idx].pid = pid;
  g_hbrdp_audio.deadlines[free_idx].slot_seq = sseq;
  g_hbrdp_audio.deadlines[free_idx].uarg = uarg;
  g_hbrdp_audio.deadlines[free_idx].deadline_us = dl;
  audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
  return dl;
}
#endif

/* --- Public Kernel Tap Hooks (linux_snd.c) ------------------------------ */

int hbrdp_audio_active(void) {
  return __atomic_load_n(&g_hbrdp_audio.active_refs, __ATOMIC_RELAXED) > 0;
}

void hbrdp_audio_push_nowake(const void *pcm, uint32_t bytes,
                             uint32_t sample_rate, uint16_t channels,
                             uint16_t format, uint64_t ts_ns,
                             int is_virtual) {
  if (!hbrdp_audio_active() || !pcm || bytes == 0)
    return;
  if (sample_rate == 0) sample_rate = 48000u;
  if (channels == 0) channels = 2u;
  if (format == 0) format = HBRDP_AUDIO_FMT_S16LE;

  uint32_t fb = audio_frame_bytes(channels, format);
  bytes = (bytes / fb) * fb;
  if (bytes == 0) return;

  const uint8_t *src = (const uint8_t *)pcm;
  uint64_t fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
  if (g_hbrdp_audio.active_refs == 0 || !g_hbrdp_audio.ring.allocated) {
    audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
    return;
  }

  if (sample_rate != g_hbrdp_audio.sample_rate ||
      channels != g_hbrdp_audio.channels ||
      format != g_hbrdp_audio.format) {
    g_hbrdp_audio.sample_rate = sample_rate;
    g_hbrdp_audio.channels = channels;
    g_hbrdp_audio.format = format;
    g_hbrdp_audio.stream_gen++;
    g_hbrdp_audio.valid_start = g_hbrdp_audio.write_pos;
    for (int i = 0; i < HBRDP_AUDIO_MAX_CLIENTS; i++) {
      if (g_hbrdp_audio.clients[i].started_refs > 0)
        g_hbrdp_audio.clients[i].pending_flags |=
            (HBRDP_AUDIO_FLAG_FMT_CHANGE | HBRDP_AUDIO_FLAG_DISCONT);
    }
  }

  if (bytes > HBRDP_AUDIO_RING_BYTES) {
    uint32_t keep = (HBRDP_AUDIO_RING_BYTES / fb) * fb;
    uint32_t skip = bytes - keep;
    src += skip;
    bytes = keep;
    uint64_t skip_ns = ((uint64_t)(skip / fb) * 1000000000ULL) / sample_rate;
    ts_ns += skip_ns;
    g_hbrdp_audio.write_pos += skip;
  }

  audio_ring_write_locked(g_hbrdp_audio.write_pos, src, bytes);
  g_hbrdp_audio.write_pos += bytes;
  uint64_t frames = bytes / fb;
  g_hbrdp_audio.total_frames += frames;
  g_hbrdp_audio.end_ts_ns = ts_ns + (frames * 1000000000ULL) / sample_rate;
  g_hbrdp_audio.last_is_virtual = is_virtual ? 1 : 0;
  __atomic_add_fetch(&g_hbrdp_audio.write_seq, 1, __ATOMIC_SEQ_CST);
  audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
}

void hbrdp_audio_notify_reset(uint32_t sample_rate, uint16_t channels,
                              uint16_t format) {
  if (!hbrdp_audio_active())
    return;
  audio_ensure_init();
  if (sample_rate == 0) sample_rate = 48000u;
  if (channels == 0) channels = 2u;
  if (format == 0) format = HBRDP_AUDIO_FMT_S16LE;

  uint64_t fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
  if (g_hbrdp_audio.active_refs > 0) {
    int fmt_changed = (sample_rate != g_hbrdp_audio.sample_rate ||
                       channels != g_hbrdp_audio.channels ||
                       format != g_hbrdp_audio.format);
    g_hbrdp_audio.sample_rate = sample_rate;
    g_hbrdp_audio.channels = channels;
    g_hbrdp_audio.format = format;
    g_hbrdp_audio.stream_gen++;
    g_hbrdp_audio.valid_start = g_hbrdp_audio.write_pos;
    uint32_t flag = HBRDP_AUDIO_FLAG_DISCONT |
                    (fmt_changed ? HBRDP_AUDIO_FLAG_FMT_CHANGE : 0u);
    for (int i = 0; i < HBRDP_AUDIO_MAX_CLIENTS; i++) {
      if (g_hbrdp_audio.clients[i].started_refs > 0)
        g_hbrdp_audio.clients[i].pending_flags |= flag;
    }
    __atomic_add_fetch(&g_hbrdp_audio.write_seq, 1, __ATOMIC_SEQ_CST);
  }
  audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
  hbrdp_audio_wake();
}

#ifndef HBRDP_HOST_TEST
static int audio_waiters_any(void) {
  /* Full barrier pairs with Dekker publish in audio_do_read() so an updated
   * write_seq / active_refs cannot miss a concurrent waiter. */
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  for (int wi = 0; wi < PID_MASK_WORDS; wi++) {
    if (__atomic_load_n(&g_hbrdp_audio.waiters.w[wi], __ATOMIC_RELAXED) != 0)
      return 1;
  }
  return 0;
}
#endif

void hbrdp_audio_wake(void) {
  if (!__atomic_load_n(&g_hbrdp_audio.init_done, __ATOMIC_ACQUIRE))
    return;
#ifdef HBRDP_HOST_TEST
  uint64_t fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
  pthread_cond_broadcast(&g_hbrdp_audio.cv);
  audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
#else
  int woke = 0;
  if (audio_waiters_any()) {
    uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
    for (int wi = 0; wi < PID_MASK_WORDS; wi++) {
      uint64_t x = __atomic_exchange_n(&g_hbrdp_audio.waiters.w[wi], 0, __ATOMIC_ACQ_REL);
      while (x) {
        int pid = (wi << 6) + __builtin_ctzll(x);
        x &= x - 1;
        if (pid >= MAX_PROCESSES || !pid_mask_test(&g_hbrdp_audio.parked, pid))
          continue;
        g_hbrdp_audio.parked.w[pid >> 6] &= ~(1ull << (pid & 63));
        if (process_try_wake_locked(pid) == 1)
          woke = 1;
      }
    }
    spinlock_release_irqrestore(&proc_lock, pf);
  }
  if (woke)
    sched_wake_idle_cpu();
#endif
  audio_poll_notify();
}

/* --- Per-Client Lifecycle (called from hbrdp.c) ------------------------- */

void hbrdp_audio_client_init(int client_idx) {
  audio_ensure_init();
  if (client_idx < 0 || client_idx >= HBRDP_AUDIO_MAX_CLIENTS)
    return;
  uint64_t fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
  struct hbrdp_audio_client *ac = &g_hbrdp_audio.clients[client_idx];
  ac->started_refs = 0;
  ac->cursor_valid = 0;
  ac->last_gen = 0;
  ac->pending_flags = 0;
  ac->read_pos = 0;
  ac->dropped_bytes = 0;
  audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
}

static int audio_stop_refs(int client_idx, uint32_t drop) {
  if (client_idx < 0 || client_idx >= HBRDP_AUDIO_MAX_CLIENTS)
    return -EBADF;
  if (drop == 0) return 0;

  struct hbrdp_audio_ring_mem to_free;
  to_free.allocated = 0;
  int stopped = 0;

  uint64_t fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
  struct hbrdp_audio_client *ac = &g_hbrdp_audio.clients[client_idx];
  if (ac->started_refs < drop) {
    audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
    return -EINVAL;
  }
  ac->started_refs -= drop;
  if (ac->started_refs == 0) {
    ac->cursor_valid = 0;
    ac->pending_flags = 0;
  }
  if (g_hbrdp_audio.active_refs >= drop)
    __atomic_sub_fetch(&g_hbrdp_audio.active_refs, drop, __ATOMIC_RELEASE);
  else
    __atomic_store_n(&g_hbrdp_audio.active_refs, 0, __ATOMIC_RELEASE);

  if (g_hbrdp_audio.active_refs == 0 && g_hbrdp_audio.ring.allocated) {
    to_free = g_hbrdp_audio.ring;
    g_hbrdp_audio.ring.allocated = 0;
    g_hbrdp_audio.ring.contig = 0;
    for (uint32_t i = 0; i < HBRDP_AUDIO_RING_PAGES; i++)
      g_hbrdp_audio.ring.pages_pa[i] = 0;
    stopped = 1;
  }
  audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);

  if (to_free.allocated)
    audio_ring_free_mem(&to_free);
  if (stopped)
    hbrdp_audio_wake();
  return 0;
}

void hbrdp_audio_client_release(int client_idx) {
  if (!__atomic_load_n(&g_hbrdp_audio.init_done, __ATOMIC_ACQUIRE))
    return;
  if (client_idx < 0 || client_idx >= HBRDP_AUDIO_MAX_CLIENTS)
    return;
  uint64_t fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
  uint32_t drop = g_hbrdp_audio.clients[client_idx].started_refs;
  audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
  if (drop > 0)
    (void)audio_stop_refs(client_idx, drop);
#ifndef HBRDP_HOST_TEST
  struct process *cur = current_process();
  if (cur) audio_deadline_clear(cur->pid);
#endif
}

int hbrdp_audio_client_readable(int client_idx) {
  if (!hbrdp_audio_active() || client_idx < 0 || client_idx >= HBRDP_AUDIO_MAX_CLIENTS)
    return 0;
  int ready = 0;
  uint64_t fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
  struct hbrdp_audio_client *ac = &g_hbrdp_audio.clients[client_idx];
  if (ac->started_refs > 0 && g_hbrdp_audio.ring.allocated) {
    uint64_t rpos = ac->cursor_valid ? ac->read_pos : g_hbrdp_audio.valid_start;
    if (ac->last_gen != g_hbrdp_audio.stream_gen)
      rpos = g_hbrdp_audio.valid_start;
    if (g_hbrdp_audio.write_pos > rpos)
      ready = 1;
  }
  audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
  return ready;
}

/* --- ioctl Handlers ----------------------------------------------------- */

static int audio_start(int client_idx) {
  audio_ensure_init();
  if (client_idx < 0 || client_idx >= HBRDP_AUDIO_MAX_CLIENTS)
    return -EBADF;

  uint64_t fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
  struct hbrdp_audio_client *ac = &g_hbrdp_audio.clients[client_idx];
  if (g_hbrdp_audio.active_refs > 0 && g_hbrdp_audio.ring.allocated) {
    __atomic_add_fetch(&g_hbrdp_audio.active_refs, 1, __ATOMIC_RELEASE);
    if (ac->started_refs == 0) {
      ac->cursor_valid = 1;
      ac->last_gen = g_hbrdp_audio.stream_gen;
      ac->read_pos = g_hbrdp_audio.write_pos;
      ac->pending_flags = 0;
    }
    ac->started_refs++;
    audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
    return 0;
  }
  if (g_hbrdp_audio.allocating) {
    audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
    return -EBUSY;
  }
  g_hbrdp_audio.allocating = 1;
  audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);

  struct hbrdp_audio_ring_mem mem;
  int rc = audio_ring_alloc_mem(&mem);

  fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
  g_hbrdp_audio.allocating = 0;
  if (rc != 0) {
    audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
    return rc;
  }
  g_hbrdp_audio.ring = mem;
  g_hbrdp_audio.write_pos = 0;
  g_hbrdp_audio.valid_start = 0;
  g_hbrdp_audio.total_frames = 0;
  g_hbrdp_audio.end_ts_ns = 0;
  g_hbrdp_audio.stream_gen++;
  ac->started_refs++;
  ac->cursor_valid = 1;
  ac->last_gen = g_hbrdp_audio.stream_gen;
  ac->read_pos = 0;
  ac->pending_flags = 0;
  ac->dropped_bytes = 0;
  __atomic_store_n(&g_hbrdp_audio.active_refs, 1, __ATOMIC_RELEASE);
  audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
  return 0;
}

static uint64_t audio_sync_cursor_locked(struct hbrdp_audio_client *ac) {
  if (!ac->cursor_valid) {
    ac->cursor_valid = 1;
    ac->last_gen = g_hbrdp_audio.stream_gen;
    ac->read_pos = g_hbrdp_audio.valid_start;
  }
  if (ac->last_gen != g_hbrdp_audio.stream_gen) {
    ac->pending_flags |= HBRDP_AUDIO_FLAG_DISCONT;
    ac->read_pos = g_hbrdp_audio.valid_start;
    ac->last_gen = g_hbrdp_audio.stream_gen;
  }
  uint64_t oldest = (g_hbrdp_audio.write_pos > HBRDP_AUDIO_RING_BYTES)
                        ? (g_hbrdp_audio.write_pos - HBRDP_AUDIO_RING_BYTES)
                        : 0;
  if (oldest < g_hbrdp_audio.valid_start)
    oldest = g_hbrdp_audio.valid_start;
  if (ac->read_pos < oldest) {
    ac->dropped_bytes += (oldest - ac->read_pos);
    ac->read_pos = oldest;
    ac->pending_flags |= HBRDP_AUDIO_FLAG_DISCONT;
  }
  return g_hbrdp_audio.write_pos - ac->read_pos;
}

static int audio_do_read(struct process *p, int client_idx, uint64_t arg) {
  if (!arg) return -EFAULT;
  struct hbrdp_audio_read req;
  if (audio_user_read(p, arg, &req, (int)sizeof(req)) != 0)
    return -EFAULT;
  if (!req.buf_ptr || req.buf_bytes == 0)
    return -EINVAL;

#ifndef HBRDP_HOST_TEST
  struct process *cur = current_process();
  int cur_pid = cur ? cur->pid : 0;
#else
  int cur_pid = 1;
#endif

  uint64_t now_us = audio_timer_get_us();
  uint64_t dl_us = now_us;
#ifndef HBRDP_HOST_TEST
  int have_dl = 0;
#else
  if (req.timeout_ms > 0) {
    dl_us = (req.timeout_ms == 0xFFFFFFFFu)
                ? UINT64_MAX
                : (now_us + (uint64_t)req.timeout_ms * 1000ULL);
  }
#endif

  for (;;) {
    uint64_t fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
    struct hbrdp_audio_client *ac = &g_hbrdp_audio.clients[client_idx];
    if (g_hbrdp_audio.active_refs == 0 || !g_hbrdp_audio.ring.allocated ||
        ac->started_refs == 0) {
      audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
      audio_deadline_clear(cur_pid);
      return -ENODEV;
    }

    uint64_t avail = audio_sync_cursor_locked(ac);
    uint32_t rate = g_hbrdp_audio.sample_rate ? g_hbrdp_audio.sample_rate : 48000u;
    uint16_t ch = g_hbrdp_audio.channels ? g_hbrdp_audio.channels : 2u;
    uint16_t fmt = g_hbrdp_audio.format ? g_hbrdp_audio.format : HBRDP_AUDIO_FMT_S16LE;
    uint32_t fb = audio_frame_bytes(ch, fmt);
    uint32_t need = req.min_bytes;
    if (need > req.buf_bytes) need = req.buf_bytes;
    if (need > HBRDP_AUDIO_RING_BYTES / 2u) need = HBRDP_AUDIO_RING_BYTES / 2u;
    if (need < fb) need = fb;
    need = ((need + fb - 1u) / fb) * fb;
    if (need > req.buf_bytes) need = (req.buf_bytes / fb) * fb;
    if (need == 0) {
      audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
      audio_deadline_clear(cur_pid);
      return -EINVAL;
    }

    int expired = 0;
    if (avail < need && req.timeout_ms > 0) {
#ifndef HBRDP_HOST_TEST
      audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
      now_us = audio_timer_get_us();
      if (!have_dl) {
        dl_us = audio_deadline_get_or_set(cur, arg, req.timeout_ms, now_us);
        have_dl = 1;
      }
      expired = (now_us >= dl_us);
      fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
      if (g_hbrdp_audio.active_refs == 0 || !g_hbrdp_audio.ring.allocated ||
          ac->started_refs == 0) {
        audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
        audio_deadline_clear(cur_pid);
        return -ENODEV;
      }
      avail = audio_sync_cursor_locked(ac);
#else
      now_us = audio_timer_get_us();
      expired = (now_us >= dl_us);
#endif
    }

    int can_drain = (avail >= need) || (expired && avail >= fb);
    if (!can_drain) {
      uint64_t seen_seq = __atomic_load_n(&g_hbrdp_audio.write_seq, __ATOMIC_SEQ_CST);
      if (req.timeout_ms == 0) {
        audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
        audio_deadline_clear(cur_pid);
        return -EAGAIN;
      }
      if (expired) {
        audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
        audio_deadline_clear(cur_pid);
        return -ETIMEDOUT;
      }
#ifdef HBRDP_HOST_TEST
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      uint64_t rem_us = (dl_us > now_us) ? (dl_us - now_us) : 0;
      if (rem_us > 50000ULL) rem_us = 50000ULL;
      ts.tv_sec += (time_t)(rem_us / 1000000ULL);
      ts.tv_nsec += (long)((rem_us % 1000000ULL) * 1000ULL);
      if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
      }
      (void)seen_seq;
      pthread_cond_timedwait(&g_hbrdp_audio.cv, &g_hbrdp_audio.lock, &ts);
      audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
      continue;
#else
      audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
      if (!cur || cur->pid <= 0 || cur->pid >= MAX_PROCESSES)
        return -EAGAIN;
      uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
      if (process_park_ok_locked(cur)) {
        uint64_t wbit = 1ull << (cur->pid & 63);
        __atomic_fetch_or(&g_hbrdp_audio.waiters.w[cur->pid >> 6], wbit, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&g_hbrdp_audio.write_seq, __ATOMIC_SEQ_CST) == seen_seq &&
            __atomic_load_n(&g_hbrdp_audio.active_refs, __ATOMIC_SEQ_CST) > 0) {
          pid_mask_set(&g_hbrdp_audio.parked, cur->pid);
          uint64_t wake_at = dl_us;
          uint64_t cap = now_us + HBRDP_AUDIO_WAIT_SLICE_US;
          if (wake_at > cap) wake_at = cap;
          proc_set_deadline_us(cur, wake_at);
          cur->state = PROC_STATE_BLOCKED;
        } else {
          __atomic_fetch_and(&g_hbrdp_audio.waiters.w[cur->pid >> 6], ~wbit, __ATOMIC_RELEASE);
        }
      }
      spinlock_release_irqrestore(&proc_lock, pf);
      return HBRDP_PARKED;
#endif
    }

    /* Data is ready: capture metadata and copy out in lock-short bounce chunks. */
    uint32_t max_copy = req.buf_bytes;
    if ((uint64_t)max_copy > avail) max_copy = (uint32_t)avail;
    max_copy = (max_copy / fb) * fb;

    uint32_t start_gen = g_hbrdp_audio.stream_gen;
    uint32_t out_flags = ac->pending_flags;
    ac->pending_flags = 0;
    if (g_hbrdp_audio.last_is_virtual)
      out_flags |= HBRDP_AUDIO_FLAG_VIRTUAL;

    uint64_t chunk_start = ac->read_pos;
    uint64_t delta_frames = (g_hbrdp_audio.write_pos - chunk_start) / fb;
    uint64_t delta_ns = (delta_frames * 1000000000ULL) / rate;
    uint64_t ts_ns = (g_hbrdp_audio.end_ts_ns > delta_ns)
                         ? (g_hbrdp_audio.end_ts_ns - delta_ns)
                         : (audio_timer_get_us() * 1000ULL);
    uint64_t seq = g_hbrdp_audio.write_seq;
    uint64_t dropped = ac->dropped_bytes;

    uint32_t copied = 0;
    uint8_t bounce[HBRDP_AUDIO_BOUNCE_BYTES];

    while (copied < max_copy) {
      if (copied > 0) {
        fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
        if (g_hbrdp_audio.active_refs == 0 || !g_hbrdp_audio.ring.allocated ||
            ac->started_refs == 0 || g_hbrdp_audio.stream_gen != start_gen) {
          audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
          break;
        }
        uint64_t rem_avail = audio_sync_cursor_locked(ac);
        if (rem_avail < fb || (ac->pending_flags & HBRDP_AUDIO_FLAG_DISCONT)) {
          audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
          break;
        }
        if ((uint64_t)(max_copy - copied) > rem_avail)
          max_copy = copied + (uint32_t)((rem_avail / fb) * fb);
      }

      uint32_t piece = max_copy - copied;
      if (piece > HBRDP_AUDIO_BOUNCE_BYTES)
        piece = (HBRDP_AUDIO_BOUNCE_BYTES / fb) * fb;
      if (piece == 0) {
        audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
        break;
      }
      audio_ring_read_locked(ac->read_pos, bounce, piece);
      ac->read_pos += piece;
      audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);

      if (audio_user_write(p, req.buf_ptr + copied, bounce, (int)piece) != 0) {
        audio_deadline_clear(cur_pid);
        return -EFAULT;
      }
      copied += piece;
    }

    req.bytes_read = copied;
    req.sample_rate = rate;
    req.channels = ch;
    req.format = fmt;
    req.out_flags = out_flags;
    req.seq = seq;
    req.timestamp_ns = ts_ns;
    req.dropped_bytes = dropped;

    audio_deadline_clear(cur_pid);
    return audio_user_write(p, arg, &req, (int)sizeof(req)) == 0 ? 0 : -EFAULT;
  }
}

int hbrdp_audio_ioctl(struct process *p, int client_idx,
                      uint32_t req, uint64_t arg) {
  audio_ensure_init();
  switch (req) {
  case HBRDP_IOC_AUDIO_GET_INFO: {
    if (!arg) return -EFAULT;
    uint64_t fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
    struct hbrdp_audio_info info;
    info.version = HBRDP_ABI_VERSION;
    info.sample_rate = g_hbrdp_audio.sample_rate ? g_hbrdp_audio.sample_rate : 48000u;
    info.channels = g_hbrdp_audio.channels ? g_hbrdp_audio.channels : 2u;
    info.format = g_hbrdp_audio.format ? g_hbrdp_audio.format : HBRDP_AUDIO_FMT_S16LE;
    info.ring_bytes = HBRDP_AUDIO_RING_BYTES;
    info.flags = (audio_vsnd_present() ? HBRDP_AUDIO_INFO_HW_VSND : 0u) |
#if defined(__x86_64__) || defined(HBRDP_HOST_TEST)
                 HBRDP_AUDIO_INFO_VIRT_SINK
#else
                 0u
#endif
        ;
    info.active_clients = g_hbrdp_audio.active_refs;
    info.total_frames = g_hbrdp_audio.total_frames;
    audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
    return audio_user_write(p, arg, &info, (int)sizeof(info)) == 0 ? 0 : -EFAULT;
  }
  case HBRDP_IOC_AUDIO_START:
    return audio_start(client_idx);
  case HBRDP_IOC_AUDIO_STOP:
    return audio_stop_refs(client_idx, 1u);
  case HBRDP_IOC_AUDIO_READ:
    return audio_do_read(p, client_idx, arg);
  default:
    return -ENOTTY;
  }
}

#ifdef HBRDP_HOST_TEST
void hbrdp_audio_host_reset(void) {
  audio_ensure_init();
  struct hbrdp_audio_ring_mem old;
  old.allocated = 0;
  uint64_t fl = audio_lock_irqsave(&g_hbrdp_audio.lock);
  if (g_hbrdp_audio.ring.allocated) {
    old = g_hbrdp_audio.ring;
    g_hbrdp_audio.ring.allocated = 0;
    g_hbrdp_audio.ring.contig = 0;
  }
  g_hbrdp_audio.active_refs = 0;
  g_hbrdp_audio.allocating = 0;
  g_hbrdp_audio.sample_rate = 48000u;
  g_hbrdp_audio.channels = 2u;
  g_hbrdp_audio.format = HBRDP_AUDIO_FMT_S16LE;
  g_hbrdp_audio.stream_gen = 1u;
  g_hbrdp_audio.last_is_virtual = 0;
  g_hbrdp_audio.write_pos = 0;
  g_hbrdp_audio.valid_start = 0;
  g_hbrdp_audio.write_seq = 0;
  g_hbrdp_audio.end_ts_ns = 0;
  g_hbrdp_audio.total_frames = 0;
  memset(g_hbrdp_audio.clients, 0, sizeof(g_hbrdp_audio.clients));
  memset(g_hbrdp_audio.deadlines, 0, sizeof(g_hbrdp_audio.deadlines));
  audio_lock_irqrestore(&g_hbrdp_audio.lock, fl);
  if (old.allocated) audio_ring_free_mem(&old);
}
#endif
