/*
 * nv_sync.c - Hardware 64-bit semaphore fences, MSI wakeups, and DRM syncobj
 *             / timeline / sync_file implementation for HobbyOS AD102.
 *
 * Compiles for both HobbyOS x86_64 kernel (__x86_64__) and host unit tests
 * (NV_HOST_TEST).
 *
 * Locking discipline:
 *   g_obj_lock -> g_sem_lock (never acquire g_obj_lock while holding g_sem_lock).
 *   g_waiter_lock is a leaf lock (never nested with g_obj_lock or g_sem_lock).
 */

#if defined(__x86_64__) || defined(NV_HOST_TEST)

#include "nv_core.h"
#include "nv_drm.h"
#include "errno.h"

/* Shared time conversion constant used by both host and kernel wait loops. */
static constexpr uint64_t NV_SYNC_NS_PER_US = 1000ULL;

#ifdef NV_HOST_TEST
#include <stdlib.h>
#include <string.h>
#include <time.h>

static constexpr uint64_t HOST_NS_PER_SEC   = 1000000000ULL;
/* Synthetic fd base for host unit tests (no kernel file_drm_install table). */
static constexpr int      HOST_SYNC_FD_BASE = 1000;

static uint64_t host_sem_pool[NV_SYNC_SEM_SLOTS];
static uint64_t host_now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * HOST_NS_PER_SEC + (uint64_t)ts.tv_nsec;
}
typedef volatile int spinlock_t;
static inline uint64_t spinlock_acquire_irqsave(spinlock_t *l) {
  while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) {}
  return 0;
}
static inline void spinlock_release_irqrestore(spinlock_t *l, uint64_t f) {
  (void)f;
  __atomic_store_n(l, 0, __ATOMIC_RELEASE);
}
#else /* !NV_HOST_TEST */
#include "lock.h"
#include "frame.h"
#include "kmem.h"
#include "process.h"
#include "fs.h"
extern uint64_t timer_get_us(void);
extern void uart_puts(const char *s);
extern void uart_print_hex(uint64_t v);
extern void print_int(int v);
#endif

/* Zero helper avoiding external libc dependencies in bare-metal kernel. */
static void sync_zero(void *dst, uint64_t n) {
  uint8_t *p = (uint8_t *)dst;
  for (uint64_t i = 0; i < n; i++) p[i] = 0;
}

/* ---- Global 64-bit Hardware Semaphore Pool (coherent sysmem) ------------- */
/*
 * All GPU hardware fences share a single physically contiguous coherent sysmem
 * pool of NV_SYNC_SEM_SLOTS (4096) 64-bit slots mapped at NV_SYNC_SEM_GPU_VA
 * into every client VMM. Slot 0 is reserved as an invalid sentinel.
 *
 * Allocators retry once (SYNC_ALLOC_PASSES = 2) after running eager GC so
 * already-signaled fences and their semaphore slots are reclaimed on demand
 * without requiring explicit userspace RESET/QUERY calls.
 */
static constexpr uint64_t SEM_SLOT_STRIDE_BYTES     = sizeof(uint64_t);
static constexpr uint64_t SEM_POOL_BYTES            =
    (uint64_t)NV_SYNC_SEM_SLOTS * SEM_SLOT_STRIDE_BYTES;
static constexpr uint32_t SEM_BITMAP_BITS_PER_WORD  = 64U;
static constexpr uint32_t SEM_BITMAP_WORDS          =
    NV_SYNC_SEM_SLOTS / SEM_BITMAP_BITS_PER_WORD;
static constexpr uint64_t SEM_SLOT_SENTINEL_MASK    = 1ULL;
static constexpr int      SYNC_ALLOC_PASSES         = 2;

static inline uint64_t sem_slot_gpu_va(uint32_t slot) {
  return NV_SYNC_SEM_GPU_VA + (uint64_t)slot * SEM_SLOT_STRIDE_BYTES;
}

static struct nv_gart_bo g_sem_bo;
static volatile uint64_t *g_sem_virt = 0;
static uint64_t g_sem_bitmap[SEM_BITMAP_WORDS];
static uint32_t g_sem_refs[NV_SYNC_SEM_SLOTS];
/* Highest monotonic release target ever issued per slot (never decremented). */
static uint64_t g_sem_seq[NV_SYNC_SEM_SLOTS];
static spinlock_t g_sem_lock;
static spinlock_t g_obj_lock;
static uint32_t g_sync_initialized = 0;
static int g_sync_poll_key = 0;
static volatile uint64_t g_sync_irq_seq = 0;

/*
 * Waiter registration table and restartable wait-state tracker.
 *
 * Blocking syncobj waits use HobbyOS's NV_DRM_PARKED restartable-syscall model:
 * a thread registers its PID in g_waiter_pids[], arms a bounded fallback timer
 * (SYNC_WAIT_PARK_WAKE_US = 2 ms) alongside MSI/SW wakeups, and returns
 * NV_DRM_PARKED so the syscall dispatcher re-enters nv_sync_ioctl_wait() upon
 * wakeup. g_wait_states[] preserves per-PID wait start time across restarts
 * (matched within SYNC_WAIT_RESTART_WINDOW_US = 250 ms) so only the first entry
 * runs the short kick-poll and cumulative stall/timeout diagnostics stay exact.
 */
#ifndef NV_HOST_TEST
static constexpr int      MAX_SYNC_WAITERS             = 128;
static constexpr uint64_t SYNC_WAIT_RESTART_WINDOW_US  = 250000ULL;
static constexpr uint64_t SYNC_WAIT_STALL_LOG_US       = 5000000ULL;
static constexpr uint64_t SYNC_WAIT_KICK_POLL_US       = 150ULL;
static constexpr uint64_t SYNC_WAIT_PARK_WAKE_US       = 2000ULL;
static constexpr uint64_t SYNC_WAIT_TIMEOUT_LOG_MIN_US = 1000ULL;
static constexpr int      SYNC_POLL_PAUSE_ITERS        = 64;
static constexpr uint32_t SYNC_OOM_LOG_LIMIT           = 8U;
static constexpr uint32_t SYNC_TIMEOUT_LOG_LIMIT       = 16U;
static constexpr uint32_t SYNC_LOG_MAX_HANDLES         = 4U;

/*
 * Waiter hint describing what event can satisfy a parked syncobj wait:
 *   - syncobj_idx > 0: single-handle wait watching this global syncobj slot
 *     (0 means multi-handle wait, woken conservatively on any event).
 *   - sem_slot > 0: active GPU HW semaphore slot & target value so MSI IRQs
 *     wake only waiters whose semaphore actually reached sem_target.
 *   - wake_on_attach != 0: waiter needs wakeup when a new fence is attached
 *     (WAIT_FOR_SUBMIT on unsubmitted point, WAIT_AVAILABLE, binary/multi-wait).
 */
struct sync_wait_hint {
  uint32_t syncobj_idx;
  uint32_t sem_slot;
  uint64_t sem_target;
  uint8_t  wake_on_attach;
};

struct sync_waiter {
  int      pid;
  uint32_t syncobj_idx;
  uint32_t sem_slot;
  uint64_t sem_target;
  uint8_t  wake_on_attach;
};

struct sync_wait_state {
  int      pid;
  int64_t  timeout_nsec;
  uint64_t start_us;
  uint64_t last_seen_us;
  uint8_t  logged_stall;
};

static struct sync_waiter g_waiters[MAX_SYNC_WAITERS];
static uint32_t g_waiter_count = 0;
static struct sync_wait_state g_wait_states[MAX_SYNC_WAITERS];
static uint32_t g_wait_state_active = 0;
static uint8_t g_wait_state_has[MAX_PROCESSES];
static uint32_t g_sync_fd_live = 0;
static uint32_t g_bo_fence_live = 0;
static spinlock_t g_waiter_lock;

static void wait_state_enter(int pid, int64_t timeout_nsec, uint64_t now_us,
                             int *is_restart_out, uint64_t *elapsed_us_out) {
  *is_restart_out = 0;
  *elapsed_us_out = 0;
  if (pid <= 0) return;

  uint64_t fl = spinlock_acquire_irqsave(&g_waiter_lock);
  int match = -1, free_i = -1, oldest = 0;
  for (int i = 0; i < MAX_SYNC_WAITERS; i++) {
    if (g_wait_states[i].pid == pid) {
      match = i;
      break;
    }
    if (g_wait_states[i].pid == 0 && free_i < 0)
      free_i = i;
    if (g_wait_states[i].last_seen_us < g_wait_states[oldest].last_seen_us)
      oldest = i;
  }

  if (match >= 0) {
    struct sync_wait_state *st = &g_wait_states[match];
    if (st->timeout_nsec == timeout_nsec && now_us >= st->last_seen_us &&
        (now_us - st->last_seen_us) < SYNC_WAIT_RESTART_WINDOW_US) {
      st->last_seen_us = now_us;
      *is_restart_out = 1;
      *elapsed_us_out = now_us - st->start_us;
      spinlock_release_irqrestore(&g_waiter_lock, fl);
      return;
    }
    free_i = match;
  }

  if (free_i < 0) free_i = oldest;
  if (g_wait_states[free_i].pid == 0)
    __atomic_add_fetch(&g_wait_state_active, 1U, __ATOMIC_RELAXED);
  else if (g_wait_states[free_i].pid > 0 && g_wait_states[free_i].pid < MAX_PROCESSES)
    __atomic_store_n(&g_wait_state_has[g_wait_states[free_i].pid], 0U, __ATOMIC_RELAXED);
  if (pid < MAX_PROCESSES)
    __atomic_store_n(&g_wait_state_has[pid], 1U, __ATOMIC_RELAXED);
  g_wait_states[free_i].pid = pid;
  g_wait_states[free_i].timeout_nsec = timeout_nsec;
  g_wait_states[free_i].start_us = now_us;
  g_wait_states[free_i].last_seen_us = now_us;
  g_wait_states[free_i].logged_stall = 0;
  spinlock_release_irqrestore(&g_waiter_lock, fl);
}

static int wait_state_should_log_stall(int pid, uint64_t now_us) {
  if (pid <= 0) return 0;
  int do_log = 0;
  uint64_t fl = spinlock_acquire_irqsave(&g_waiter_lock);
  for (int i = 0; i < MAX_SYNC_WAITERS; i++) {
    if (g_wait_states[i].pid == pid) {
      if (!g_wait_states[i].logged_stall &&
          now_us >= g_wait_states[i].start_us &&
          (now_us - g_wait_states[i].start_us) >= SYNC_WAIT_STALL_LOG_US) {
        g_wait_states[i].logged_stall = 1;
        do_log = 1;
      }
      break;
    }
  }
  spinlock_release_irqrestore(&g_waiter_lock, fl);
  return do_log;
}

static void wait_state_clear(int pid) {
  if (pid <= 0 || __atomic_load_n(&g_wait_state_active, __ATOMIC_RELAXED) == 0U)
    return;
  if (pid < MAX_PROCESSES && __atomic_load_n(&g_wait_state_has[pid], __ATOMIC_RELAXED) == 0U)
    return;
  uint64_t fl = spinlock_acquire_irqsave(&g_waiter_lock);
  for (int i = 0; i < MAX_SYNC_WAITERS; i++) {
    if (g_wait_states[i].pid == pid) {
      sync_zero(&g_wait_states[i], sizeof(g_wait_states[i]));
      if (g_wait_state_active > 0U)
        __atomic_sub_fetch(&g_wait_state_active, 1U, __ATOMIC_RELAXED);
    }
  }
  if (pid < MAX_PROCESSES)
    __atomic_store_n(&g_wait_state_has[pid], 0U, __ATOMIC_RELAXED);
  spinlock_release_irqrestore(&g_waiter_lock, fl);
}

static void waiter_add(int pid, const struct sync_wait_hint *h) {
  if (pid <= 0) return;
  uint64_t fl = spinlock_acquire_irqsave(&g_waiter_lock);
  int slot = -1;
  for (int i = 0; i < MAX_SYNC_WAITERS; i++) {
    if (g_waiters[i].pid == pid) {
      slot = i;
      break;
    }
    if (g_waiters[i].pid == 0 && slot < 0)
      slot = i;
  }
  if (slot >= 0) {
    if (g_waiters[slot].pid == 0)
      __atomic_add_fetch(&g_waiter_count, 1U, __ATOMIC_RELEASE);
    g_waiters[slot].pid = pid;
    g_waiters[slot].syncobj_idx = h ? h->syncobj_idx : 0U;
    g_waiters[slot].sem_slot = h ? h->sem_slot : 0U;
    g_waiters[slot].sem_target = h ? h->sem_target : 0ULL;
    g_waiters[slot].wake_on_attach = h ? h->wake_on_attach : 1U;
  }
  spinlock_release_irqrestore(&g_waiter_lock, fl);
}

static void waiter_del(int pid) {
  if (pid <= 0 || __atomic_load_n(&g_waiter_count, __ATOMIC_ACQUIRE) == 0U)
    return;
  uint64_t fl = spinlock_acquire_irqsave(&g_waiter_lock);
  for (int i = 0; i < MAX_SYNC_WAITERS; i++) {
    if (g_waiters[i].pid == pid) {
      sync_zero(&g_waiters[i], sizeof(g_waiters[i]));
      if (g_waiter_count > 0U)
        __atomic_sub_fetch(&g_waiter_count, 1U, __ATOMIC_RELEASE);
    }
  }
  spinlock_release_irqrestore(&g_waiter_lock, fl);
}

static inline void waiters_wake_snap(const int *snap, int n) {
  if (n <= 0)
    return;
  struct pid_mask wake;
  pid_mask_zero(&wake);
  for (int i = 0; i < n; i++) {
    if (snap[i] > 0 && snap[i] < MAX_PROCESSES)
      pid_mask_set(&wake, snap[i]);
  }
  process_wakeup_mask(&wake);
}

static inline int sync_poll_notify_needed(void) {
  return (__atomic_load_n(&g_sync_fd_live, __ATOMIC_RELAXED) > 0U ||
          __atomic_load_n(&g_bo_fence_live, __ATOMIC_RELAXED) > 0U);
}

static void waiters_wake_all(void) {
  int snap[MAX_SYNC_WAITERS];
  int n = 0;
  if (__atomic_load_n(&g_waiter_count, __ATOMIC_ACQUIRE) > 0U) {
    uint64_t fl = spinlock_acquire_irqsave(&g_waiter_lock);
    for (int i = 0; i < MAX_SYNC_WAITERS; i++) {
      if (g_waiters[i].pid) {
        snap[n++] = g_waiters[i].pid;
        sync_zero(&g_waiters[i], sizeof(g_waiters[i]));
      }
    }
    __atomic_store_n(&g_waiter_count, 0U, __ATOMIC_RELEASE);
    spinlock_release_irqrestore(&g_waiter_lock, fl);
  }
  waiters_wake_snap(snap, n);
  if (sync_poll_notify_needed())
    poll_notify_obj(&g_sync_poll_key);
}

/*
 * Wake only parked waiters targeting `syncobj_idx` (or multi-handle waiters
 * with syncobj_idx == 0). When `is_attach != 0` (EXEC attaching a new fence),
 * skip waiters that already have an active HW fence and did not request
 * WAIT_AVAILABLE, avoiding thundering-herd wakeups on every GPU submit.
 */
static void waiters_wake_syncobj(uint32_t syncobj_idx, int is_attach) {
  int snap[MAX_SYNC_WAITERS];
  int n = 0;
  if (__atomic_load_n(&g_waiter_count, __ATOMIC_ACQUIRE) > 0U) {
    uint64_t fl = spinlock_acquire_irqsave(&g_waiter_lock);
    uint32_t rem = 0;
    for (int i = 0; i < MAX_SYNC_WAITERS; i++) {
      struct sync_waiter *w = &g_waiters[i];
      if (!w->pid) continue;
      int match = (w->syncobj_idx == 0U || w->syncobj_idx == syncobj_idx) &&
                  (!is_attach || w->wake_on_attach != 0U);
      if (match) {
        snap[n++] = w->pid;
        sync_zero(w, sizeof(*w));
      } else {
        rem++;
      }
    }
    __atomic_store_n(&g_waiter_count, rem, __ATOMIC_RELEASE);
    spinlock_release_irqrestore(&g_waiter_lock, fl);
  }
  waiters_wake_snap(snap, n);
  if (!is_attach && sync_poll_notify_needed())
    poll_notify_obj(&g_sync_poll_key);
}

/*
 * Wake only parked waiters whose watched GPU HW semaphore reached its target
 * (or multi-handle waiters with syncobj_idx == 0). Runs from non-stall MSI IRQ
 * and nv_sync_write_sem() without touching g_obj_lock.
 */
static void waiters_wake_msi(void) {
  int snap[MAX_SYNC_WAITERS];
  int n = 0;
  if (__atomic_load_n(&g_waiter_count, __ATOMIC_ACQUIRE) > 0U) {
    uint64_t fl = spinlock_acquire_irqsave(&g_waiter_lock);
    uint32_t rem = 0;
    for (int i = 0; i < MAX_SYNC_WAITERS; i++) {
      struct sync_waiter *w = &g_waiters[i];
      if (!w->pid) continue;
      int wake = 0;
      if (w->sem_slot != 0U) {
        if (nv_sync_read_sem(w->sem_slot) >= w->sem_target)
          wake = 1;
      } else if (w->syncobj_idx == 0U) {
        wake = 1; /* Multi-handle wait: wake conservatively on MSI */
      }
      if (wake) {
        snap[n++] = w->pid;
        sync_zero(w, sizeof(*w));
      } else {
        rem++;
      }
    }
    __atomic_store_n(&g_waiter_count, rem, __ATOMIC_RELEASE);
    spinlock_release_irqrestore(&g_waiter_lock, fl);
  }
  waiters_wake_snap(snap, n);
  if (sync_poll_notify_needed())
    poll_notify_obj(&g_sync_poll_key);
}
#else
struct sync_wait_hint {
  uint32_t syncobj_idx;
  uint32_t sem_slot;
  uint64_t sem_target;
  uint8_t  wake_on_attach;
};
static uint32_t g_sync_fd_live = 0;
static uint32_t g_bo_fence_live = 0;
static void waiters_wake_all(void) {}
static void waiters_wake_syncobj(uint32_t syncobj_idx, int is_attach) {
  (void)syncobj_idx;
  (void)is_attach;
}
static void waiters_wake_msi(void) {}
#endif

void nv_sync_on_msi_irq(void) {
  __atomic_add_fetch(&g_sync_irq_seq, 1, __ATOMIC_RELEASE);
  waiters_wake_msi();
}

uint64_t nv_sync_irq_count(void) {
  return __atomic_load_n(&g_sync_irq_seq, __ATOMIC_ACQUIRE);
}

const void *nv_sync_poll_key(void) {
  return &g_sync_poll_key;
}

int nv_sync_init(void) {
  if (__atomic_load_n(&g_sync_initialized, __ATOMIC_ACQUIRE))
    return 0;

  sync_zero(g_sem_bitmap, sizeof(g_sem_bitmap));
  sync_zero(g_sem_refs, sizeof(g_sem_refs));
  sync_zero(g_sem_seq, sizeof(g_sem_seq));
#ifdef NV_HOST_TEST
  sync_zero(host_sem_pool, sizeof(host_sem_pool));
  g_sem_virt = host_sem_pool;
  g_sem_bo.size = SEM_POOL_BYTES;
  g_sem_bo.npages = SEM_POOL_BYTES / NV_PAGE_4K;
  g_sem_bo.contig = 1;
  g_sem_bo.contig_phys = (uint64_t)(uintptr_t)host_sem_pool;
#else
  int rc = nv_gart_alloc(SEM_POOL_BYTES, 1, &g_sem_bo);
  if (rc != 0)
    return rc;
  g_sem_virt = (volatile uint64_t *)phys_to_virt(g_sem_bo.contig_phys);
  for (uint32_t i = 0; i < NV_SYNC_SEM_SLOTS; i++)
    g_sem_virt[i] = 0;
  nv_msi_register_sync_cb(nv_sync_on_msi_irq);
  (void)nv_intr_enable_nonstall();
#endif

  /* Reserve slot 0 as invalid sentinel so slot > 0 is valid. */
  g_sem_bitmap[0] = SEM_SLOT_SENTINEL_MASK;
  __atomic_store_n(&g_sync_initialized, 1, __ATOMIC_RELEASE);
  return 0;
}

int nv_sync_map_into_vmm(struct nv_vmm *vmm) {
  if (!vmm || !g_sync_initialized)
    return -EINVAL;
  if (g_sem_bo.contig_phys == 0)
    return -ENODEV;
  /* priv=0 so both host channel semaphores and engine SEM_RELEASE succeed. */
  return nv_mmu_map_range(vmm, NV_SYNC_SEM_GPU_VA, SEM_POOL_BYTES, NV_PAGE_4K,
                          NV_MEM_TARGET_SYSMEM, g_sem_bo.contig_phys,
                          &g_sem_bo, 0, 0, 0, 0);
}

static void sync_gc_all_locked(void);

/*
 * Allocate a 64-bit hardware semaphore slot from the coherent sysmem pool.
 *
 * When monotonic != 0 (nv_sync_alloc_sem_seq, used for all real GPU submits):
 *   The target is computed as max(g_sem_seq[slot], g_sem_virt[slot]) + 1 and
 *   g_sem_virt[slot] is NEVER zeroed on reuse. This eliminates a TOCTOU race
 *   where a slot is freed and immediately recycled while an in-flight GPU
 *   ACQ_STRICT_GEQ or concurrent CPU wait is still observing the prior fence's
 *   target: because the memory value only advances monotonically, older waiters
 *   always see >= T_old while the new submission strictly awaits >= T_new > cur.
 *
 * When monotonic == 0 (nv_sync_alloc_sem_slot, legacy / unit-test mode):
 *   Resets both g_sem_seq[slot] and g_sem_virt[slot] to 0 for callers that
 *   supply explicit arbitrary release values.
 */
static int sem_slot_alloc_internal(uint64_t *gpu_va_out, uint32_t *slot_out,
                                   uint64_t *target_out, int monotonic) {
  if (!g_sync_initialized) {
    int r = nv_sync_init();
    if (r != 0) return r;
  }
  for (int pass = 0; pass < SYNC_ALLOC_PASSES; pass++) {
    uint64_t fl = spinlock_acquire_irqsave(&g_sem_lock);
    for (uint32_t w = 0; w < SEM_BITMAP_WORDS; w++) {
      uint64_t free_mask = ~g_sem_bitmap[w];
      if (free_mask) {
        uint32_t bit = (uint32_t)__builtin_ctzll(free_mask);
        uint32_t slot = w * SEM_BITMAP_BITS_PER_WORD + bit;
        g_sem_bitmap[w] |= (1ULL << bit);
        g_sem_refs[slot] = 1U;
        uint64_t target = 1ULL;
        if (monotonic) {
          uint64_t cur = __atomic_load_n(&g_sem_virt[slot], __ATOMIC_ACQUIRE);
          uint64_t base = (g_sem_seq[slot] > cur) ? g_sem_seq[slot] : cur;
          target = base + 1ULL;
          g_sem_seq[slot] = target;
          spinlock_release_irqrestore(&g_sem_lock, fl);
        } else {
          g_sem_seq[slot] = 0ULL;
          spinlock_release_irqrestore(&g_sem_lock, fl);
          __atomic_store_n(&g_sem_virt[slot], 0ULL, __ATOMIC_RELEASE);
        }
        if (gpu_va_out) *gpu_va_out = sem_slot_gpu_va(slot);
        if (slot_out) *slot_out = slot;
        if (target_out) *target_out = target;
        return 0;
      }
    }
    spinlock_release_irqrestore(&g_sem_lock, fl);
    if (pass == 0) {
      /* Pass 0 exhausted: release g_sem_lock first to respect g_obj_lock -> g_sem_lock order. */
      uint64_t ofl = spinlock_acquire_irqsave(&g_obj_lock);
      sync_gc_all_locked();
      spinlock_release_irqrestore(&g_obj_lock, ofl);
    }
  }
#ifndef NV_HOST_TEST
  {
    static uint32_t sem_oom_logged = 0;
    if (sem_oom_logged++ < SYNC_OOM_LOG_LIMIT)
      uart_puts("[NV SYNC] sem_slot pool exhausted (-ENOSPC)\n");
  }
#endif
  return -ENOSPC;
}

int nv_sync_alloc_sem_slot(uint64_t *gpu_va_out, uint32_t *slot_out) {
  return sem_slot_alloc_internal(gpu_va_out, slot_out, 0, 0);
}

int nv_sync_alloc_sem_seq(uint64_t *gpu_va_out, uint32_t *slot_out,
                          uint64_t *target_out) {
  return sem_slot_alloc_internal(gpu_va_out, slot_out, target_out, 1);
}

static void sem_slot_ref(uint32_t slot) {
  if (slot == 0 || slot >= NV_SYNC_SEM_SLOTS)
    return;
  uint64_t fl = spinlock_acquire_irqsave(&g_sem_lock);
  if (g_sem_refs[slot] > 0) {
    g_sem_refs[slot]++;
  } else {
    g_sem_bitmap[slot / SEM_BITMAP_BITS_PER_WORD] |=
        (1ULL << (slot % SEM_BITMAP_BITS_PER_WORD));
    g_sem_refs[slot] = 1U;
  }
  spinlock_release_irqrestore(&g_sem_lock, fl);
}

void nv_sync_free_sem_slot_seq(uint32_t slot, uint64_t last_seq) {
  if (slot == 0 || slot >= NV_SYNC_SEM_SLOTS)
    return;
  uint64_t fl = spinlock_acquire_irqsave(&g_sem_lock);
  if (last_seq > g_sem_seq[slot])
    g_sem_seq[slot] = last_seq;
  if (g_sem_refs[slot] > 1U) {
    g_sem_refs[slot]--;
  } else {
    g_sem_refs[slot] = 0U;
    g_sem_bitmap[slot / SEM_BITMAP_BITS_PER_WORD] &=
        ~(1ULL << (slot % SEM_BITMAP_BITS_PER_WORD));
  }
  spinlock_release_irqrestore(&g_sem_lock, fl);
}

void nv_sync_free_sem_slot(uint32_t slot) {
  nv_sync_free_sem_slot_seq(slot, 0ULL);
}

uint64_t nv_sync_read_sem(uint32_t slot) {
  if (!g_sem_virt || slot >= NV_SYNC_SEM_SLOTS)
    return 0;
  return __atomic_load_n(&g_sem_virt[slot], __ATOMIC_ACQUIRE);
}

void nv_sync_write_sem(uint32_t slot, uint64_t val) {
  if (!g_sem_virt || slot >= NV_SYNC_SEM_SLOTS)
    return;
  __atomic_store_n(&g_sem_virt[slot], val, __ATOMIC_RELEASE);
  waiters_wake_msi();
}

int nv_sync_wait_sem_slot(uint32_t slot, uint64_t target, uint64_t timeout_us) {
  if (slot == 0 || slot >= NV_SYNC_SEM_SLOTS)
    return -EINVAL;
#ifdef NV_HOST_TEST
  uint64_t start = host_now_ns();
  for (;;) {
    if (nv_sync_read_sem(slot) >= target)
      return 0;
    if ((host_now_ns() - start) / NV_SYNC_NS_PER_US >= timeout_us)
      return -ETIME;
  }
#else
  uint64_t start_us = timer_get_us();
  for (;;) {
    if (nv_sync_read_sem(slot) >= target)
      return 0;
    uint64_t elapsed = timer_get_us() - start_us;
    if (elapsed >= timeout_us)
      return -ETIME;
    for (int i = 0; i < SYNC_POLL_PAUSE_ITERS; i++)
      __asm__ volatile("pause");
  }
#endif
}

/* ---- Refcounted Fence Pool & Timeline Chains ------------------------------ */
/*
 * Global fixed-size pools protected by g_obj_lock (index 0 is reserved as an
 * empty/null sentinel in g_fences, g_tl_nodes, and g_syncobjs):
 *   - g_fences[8192]: refcounted HW/SW fences. A single HW fence may be shared
 *     simultaneously by a binary or timeline syncobj, a transfer target, and
 *     exported sync_file fds. Dropping the final ref releases its owned HW
 *     semaphore slot via nv_sync_free_sem_slot().
 *   - g_tl_nodes[8192]: ascending point-sorted chain nodes attached to timeline
 *     syncobjs above max_signaled_pt.
 *   - g_syncobjs[2048]: global syncobj entries shared across clients via
 *     handle_to_fd / fd_to_handle.
 *   - nv_syncobj_table: per-client DRM fd handle table (1024 x 4 B = 4 KiB,
 *     fits in a single frame_alloc_zeroed() page).
 *
 * When g_fences or g_tl_nodes fills on pass 0, allocators trigger eager GC
 * (sync_gc_all_locked) to retire any already-signaled HW fences into pure
 * sw_signaled / max_signaled_pt state before retrying on pass 1.
 */
static constexpr int32_t  NV_FENCE_POOL_MAX        = 8192;
_Static_assert(NV_FENCE_POOL_MAX <= INT16_MAX,
               "NV_FENCE_POOL_MAX must fit in int16_t BO fence slots");
static constexpr int32_t  NV_TL_POOL_MAX           = 8192;
static constexpr uint32_t NV_SYNCOBJ_MAX           = 1024U; /* per client DRM fd; fits in 1x 4K page */
static constexpr uint32_t NV_SYNCOBJ_POOL_MAX      = 4096U;
static constexpr int      NV_SYNC_FD_MAX           = 512;
static constexpr int      NV_SYNC_FD_KIND_SYNCOBJ  = 1;
static constexpr int      NV_SYNC_FD_KIND_SYNCFILE = 2;

struct nv_hw_fence {
  uint32_t in_use;
  int32_t  refs;
  uint8_t  is_hw;
  uint8_t  signaled;
  uint8_t  owns_slot;
  uint32_t sem_slot;
  uint64_t sem_target;
  int32_t  dep_fidx; /* Optional chained predecessor fence for multi-queue snapshots */
};

struct nv_tl_node {
  uint32_t in_use;
  uint64_t point;
  int32_t  fence_idx; /* > 0 or 0 if purely SW-signaled point */
  int32_t  next_idx;  /* sorted ascending by point */
};

/*
 * Dual-mode syncobj state:
 *   - Binary mode (point == 0, is_timeline == 0): either sw_signaled == 1,
 *     holding a single fence_idx > 0, or empty/unsubmitted.
 *   - Timeline mode (is_timeline == 1 once any point > 0 is attached/signaled):
 *     all points <= max_signaled_pt are signaled; pending points > max_signaled_pt
 *     live in the ascending-sorted tl_head linked list in g_tl_nodes[].
 */
struct nv_syncobj_entry {
  uint32_t in_use;
  uint32_t refs;
  uint8_t  is_timeline;
  uint8_t  sw_signaled; /* binary SW signaled (when fence_idx == 0) */
  int32_t  fence_idx;   /* binary fence, or 0 */
  uint64_t max_signaled_pt;
  int32_t  tl_head;     /* head in g_tl_nodes */
};

struct nv_syncobj_table {
  uint32_t handles[NV_SYNCOBJ_MAX]; /* index+1 into g_syncobjs, 0 = empty */
};

struct nv_sync_fd_priv {
  uint32_t in_use;
  int      kind;
  uint32_t syncobj_idx; /* for KIND_SYNCOBJ */
  int32_t  fence_idx;   /* for KIND_SYNCFILE (0 = already signaled) */
  uint8_t  sw_signaled;
};

static struct nv_hw_fence g_fences[NV_FENCE_POOL_MAX];
static struct nv_tl_node g_tl_nodes[NV_TL_POOL_MAX];
static struct nv_syncobj_entry g_syncobjs[NV_SYNCOBJ_POOL_MAX];
static struct nv_sync_fd_priv g_sync_fds[NV_SYNC_FD_MAX];
static int32_t g_fence_hint = 1;
static int32_t g_tl_hint = 1;
static uint32_t g_syncobj_hint = 1U;

/* Locked helpers (must hold g_obj_lock). */
static int32_t fence_alloc_locked(int is_hw, uint32_t slot, uint64_t target,
                                  int signaled, int owns_slot) {
  int32_t span = NV_FENCE_POOL_MAX - 1;
  for (int pass = 0; pass < SYNC_ALLOC_PASSES; pass++) {
    int32_t start = (g_fence_hint >= 1 && g_fence_hint < NV_FENCE_POOL_MAX)
                        ? (g_fence_hint - 1) : 0;
    for (int32_t n = 0; n < span; n++) {
      int32_t i = 1 + ((start + n) % span);
      if (!g_fences[i].in_use) {
        g_fences[i].in_use = 1;
        g_fences[i].refs = 1;
        g_fences[i].is_hw = (uint8_t)(is_hw ? 1 : 0);
        g_fences[i].signaled = (uint8_t)(signaled ? 1 : 0);
        g_fences[i].owns_slot = (uint8_t)(owns_slot ? 1 : 0);
        g_fences[i].sem_slot = slot;
        g_fences[i].sem_target = target;
        g_fences[i].dep_fidx = 0;
        g_fence_hint = 1 + (i % span);
        return i;
      }
    }
    if (pass == 0) sync_gc_all_locked();
  }
#ifndef NV_HOST_TEST
  {
    static uint32_t fence_oom_logged = 0;
    if (fence_oom_logged++ < SYNC_OOM_LOG_LIMIT) {
      int n_so = 0, n_tl = 0, n_fd = 0;
      for (uint32_t i = 1; i < NV_SYNCOBJ_POOL_MAX; i++)
        if (g_syncobjs[i].in_use) n_so++;
      for (int32_t i = 1; i < NV_TL_POOL_MAX; i++)
        if (g_tl_nodes[i].in_use) n_tl++;
      for (int i = 0; i < NV_SYNC_FD_MAX; i++)
        if (g_sync_fds[i].in_use) n_fd++;
      uart_puts("[NV SYNC] fence pool exhausted so="); print_int(n_so);
      uart_puts(" tl="); print_int(n_tl);
      uart_puts(" fd="); print_int(n_fd); uart_puts("\n");
    }
  }
#endif
  return -1;
}

static void fence_get_locked(int32_t idx) {
  if (idx > 0 && idx < NV_FENCE_POOL_MAX && g_fences[idx].in_use)
    g_fences[idx].refs++;
}

static void fence_put_locked(int32_t idx) {
  while (idx > 0 && idx < NV_FENCE_POOL_MAX && g_fences[idx].in_use) {
    if (--g_fences[idx].refs > 0)
      break;
    uint32_t slot = g_fences[idx].sem_slot;
    int owns = g_fences[idx].owns_slot;
    int32_t next_dep = g_fences[idx].dep_fidx;
    sync_zero(&g_fences[idx], sizeof(g_fences[idx]));
    g_fence_hint = idx;
    if (owns && slot)
      nv_sync_free_sem_slot(slot);
    idx = next_dep;
  }
}

/* Return first unsignaled fence in an optional dep_fidx chain, or 0 if all signaled. */
static int32_t fence_first_unsig_locked(int32_t idx) {
  int32_t cur = idx;
  int32_t guard = 0;
  while (cur > 0 && cur < NV_FENCE_POOL_MAX && g_fences[cur].in_use &&
         guard++ < NV_FENCE_POOL_MAX) {
    struct nv_hw_fence *f = &g_fences[cur];
    if (!f->signaled) {
      if (f->is_hw && nv_sync_read_sem(f->sem_slot) >= f->sem_target)
        f->signaled = 1;
      else
        return cur;
    }
    cur = f->dep_fidx;
  }
  return 0;
}

static int fence_signaled_locked(int32_t idx) {
  if (idx <= 0 || idx >= NV_FENCE_POOL_MAX || !g_fences[idx].in_use)
    return 0;
  return fence_first_unsig_locked(idx) == 0 ? 1 : 0;
}

static int32_t tl_node_alloc_locked(uint64_t point, int32_t fidx) {
  int32_t span = NV_TL_POOL_MAX - 1;
  for (int pass = 0; pass < SYNC_ALLOC_PASSES; pass++) {
    int32_t start = (g_tl_hint >= 1 && g_tl_hint < NV_TL_POOL_MAX)
                        ? (g_tl_hint - 1) : 0;
    for (int32_t n = 0; n < span; n++) {
      int32_t i = 1 + ((start + n) % span);
      if (!g_tl_nodes[i].in_use) {
        g_tl_nodes[i].in_use = 1;
        g_tl_nodes[i].point = point;
        g_tl_nodes[i].fence_idx = fidx;
        g_tl_nodes[i].next_idx = 0;
        g_tl_hint = 1 + (i % span);
        if (fidx > 0) fence_get_locked(fidx);
        return i;
      }
    }
    if (pass == 0) sync_gc_all_locked();
  }
#ifndef NV_HOST_TEST
  {
    static uint32_t tl_oom_logged = 0;
    if (tl_oom_logged++ < SYNC_OOM_LOG_LIMIT)
      uart_puts("[NV SYNC] tl_node pool exhausted\n");
  }
#endif
  return -1;
}

static void tl_chain_clear_locked(struct nv_syncobj_entry *so) {
  int32_t cur = so->tl_head;
  while (cur > 0 && cur < NV_TL_POOL_MAX) {
    int32_t nxt = g_tl_nodes[cur].next_idx;
    if (g_tl_nodes[cur].fence_idx > 0)
      fence_put_locked(g_tl_nodes[cur].fence_idx);
    sync_zero(&g_tl_nodes[cur], sizeof(g_tl_nodes[cur]));
    cur = nxt;
  }
  so->tl_head = 0;
}

static void tl_gc_locked(struct nv_syncobj_entry *so) {
  /* Advance contiguous signaled head from front of sorted list. */
  while (so->tl_head > 0) {
    struct nv_tl_node *n = &g_tl_nodes[so->tl_head];
    int sig = (n->point <= so->max_signaled_pt) ||
              (n->fence_idx == 0) ||
              fence_signaled_locked(n->fence_idx);
    if (!sig)
      break;
    if (n->point > so->max_signaled_pt)
      so->max_signaled_pt = n->point;
    int32_t old = so->tl_head;
    so->tl_head = n->next_idx;
    if (n->fence_idx > 0)
      fence_put_locked(n->fence_idx);
    sync_zero(&g_tl_nodes[old], sizeof(g_tl_nodes[old]));
    g_tl_hint = old;
  }
}

/* Retire already-signaled HW fences across all active syncobjs and sync_files
 * so pool slots and sem_slots are reclaimed even without explicit RESET/QUERY. */
static void sync_gc_all_locked(void) {
  for (uint32_t i = 1; i < NV_SYNCOBJ_POOL_MAX; i++) {
    if (!g_syncobjs[i].in_use) continue;
    struct nv_syncobj_entry *so = &g_syncobjs[i];
    if (!so->sw_signaled && so->fence_idx > 0 &&
        fence_signaled_locked(so->fence_idx)) {
      fence_put_locked(so->fence_idx);
      so->fence_idx = 0;
      so->sw_signaled = 1;
    }
    if (so->tl_head > 0) {
      tl_gc_locked(so);
      int32_t cur = so->tl_head;
      while (cur > 0) {
        if (g_tl_nodes[cur].fence_idx > 0 &&
            fence_signaled_locked(g_tl_nodes[cur].fence_idx)) {
          fence_put_locked(g_tl_nodes[cur].fence_idx);
          g_tl_nodes[cur].fence_idx = 0;
        }
        cur = g_tl_nodes[cur].next_idx;
      }
    }
  }
  for (int i = 0; i < NV_SYNC_FD_MAX; i++) {
    struct nv_sync_fd_priv *priv = &g_sync_fds[i];
    if (priv->in_use && priv->kind == NV_SYNC_FD_KIND_SYNCFILE &&
        !priv->sw_signaled && priv->fence_idx > 0 &&
        fence_signaled_locked(priv->fence_idx)) {
      fence_put_locked(priv->fence_idx);
      priv->fence_idx = 0;
      priv->sw_signaled = 1;
    }
  }
}

static int tl_insert_locked(struct nv_syncobj_entry *so, uint64_t point,
                            int32_t fidx) {
  if (point == 0) {
    /* Point 0 replaces binary state. */
    if (so->fence_idx > 0) fence_put_locked(so->fence_idx);
    so->fence_idx = fidx;
    if (fidx > 0) fence_get_locked(fidx);
    so->sw_signaled = (fidx == 0) ? 1 : 0;
    return 0;
  }
  so->is_timeline = 1;
  int32_t node = tl_node_alloc_locked(point, fidx);
  if (node < 0) return -ENOMEM;

  int32_t prev = 0, cur = so->tl_head;
  while (cur > 0 && g_tl_nodes[cur].point < point) {
    prev = cur;
    cur = g_tl_nodes[cur].next_idx;
  }
  if (cur > 0 && g_tl_nodes[cur].point == point) {
    /* Replace existing point's fence. */
    if (g_tl_nodes[cur].fence_idx > 0)
      fence_put_locked(g_tl_nodes[cur].fence_idx);
    g_tl_nodes[cur].fence_idx = fidx;
    if (fidx > 0) fence_get_locked(fidx);
    if (node > 0) {
      if (g_tl_nodes[node].fence_idx > 0) fence_put_locked(g_tl_nodes[node].fence_idx);
      sync_zero(&g_tl_nodes[node], sizeof(g_tl_nodes[node]));
    }
    return 0;
  }
  g_tl_nodes[node].next_idx = cur;
  if (prev > 0)
    g_tl_nodes[prev].next_idx = node;
  else
    so->tl_head = node;
  return 0;
}

/*
 * Record a SW-signaled timeline point while preserving Linux dma_fence_chain
 * ordering: if earlier unsignaled HW fences exist in `so->tl_head`, insert a
 * signaled stub node (fence_idx == 0) behind them instead of prematurely
 * advancing `max_signaled_pt` and discarding in-flight GPU work.
 */
static int tl_signal_sw_locked(struct nv_syncobj_entry *so, uint64_t pt) {
  so->is_timeline = 1;
  tl_gc_locked(so);
  if (pt <= so->max_signaled_pt)
    return 0;
  if (so->tl_head == 0) {
    so->max_signaled_pt = pt;
    return 0;
  }
  int rc = tl_insert_locked(so, pt, 0);
  if (rc == 0)
    tl_gc_locked(so);
  return rc;
}

/*
 * Check whether timeline point `pt` is satisfied under Linux dma_fence_chain
 * rules: a materialized point >= pt is signaled ONLY when every earlier node
 * in `so->tl_head` up to and including that point is also signaled.
 */
static void tl_check_point_locked(struct nv_syncobj_entry *so, uint64_t pt,
                                  int wait_avail, int *sat_out,
                                  int32_t *pending_fidx_out,
                                  uint8_t *wake_attach_out) {
  *sat_out = 0;
  *pending_fidx_out = 0;
  *wake_attach_out = 1U;

  tl_gc_locked(so);
  if (pt <= so->max_signaled_pt) {
    *sat_out = 1;
    return;
  }

  int32_t first_unsig = 0;
  int32_t cur = so->tl_head;
  while (cur > 0) {
    struct nv_tl_node *n = &g_tl_nodes[cur];
    if (first_unsig == 0 && n->fence_idx > 0) {
      int32_t u = fence_first_unsig_locked(n->fence_idx);
      if (u > 0)
        first_unsig = u;
    }
    if (n->point >= pt) {
      if (wait_avail || first_unsig == 0) {
        *sat_out = 1;
      } else {
        *pending_fidx_out = first_unsig;
        /* Exact point already materialized with a pending prefix fence: new
         * attaches to higher points on this timeline cannot satisfy `pt`. */
        if (n->point == pt)
          *wake_attach_out = 0U;
      }
      return;
    }
    cur = n->next_idx;
  }
}

static constexpr uint32_t NV_SYNC_SNAPSHOT_MAX = 32U;

/*
 * Snapshot all unsignaled leaf fences in `so` up to and including the first
 * materialized timeline point >= `point`, coalescing duplicates on the same HW
 * semaphore slot to the highest target. Caller owns one ref on `*fidx_out`
 * whenever `*fidx_out > 0`.
 */
static int tl_snapshot_fence_locked(struct nv_syncobj_entry *so, uint64_t point,
                                    int *found_out, int *sig_out,
                                    int32_t *fidx_out) {
  *found_out = 0;
  *sig_out = 0;
  *fidx_out = 0;

  tl_gc_locked(so);
  if (point <= so->max_signaled_pt) {
    *found_out = 1;
    *sig_out = 1;
    return 0;
  }

  int32_t leaves[NV_SYNC_SNAPSHOT_MAX];
  uint32_t nleaves = 0;
  int found = 0;

  int32_t cur = so->tl_head;
  while (cur > 0) {
    struct nv_tl_node *n = &g_tl_nodes[cur];
    int32_t fcur = n->fence_idx;
    int32_t guard = 0;
    while (fcur > 0 && fcur < NV_FENCE_POOL_MAX && g_fences[fcur].in_use &&
           guard++ < NV_FENCE_POOL_MAX) {
      struct nv_hw_fence *f = &g_fences[fcur];
      if (!f->signaled) {
        if (f->is_hw && nv_sync_read_sem(f->sem_slot) >= f->sem_target) {
          f->signaled = 1;
        } else {
          int merged = 0;
          if (f->is_hw) {
            for (uint32_t i = 0; i < nleaves; i++) {
              struct nv_hw_fence *prev = &g_fences[leaves[i]];
              if (prev->is_hw && prev->sem_slot == f->sem_slot) {
                if (f->sem_target > prev->sem_target)
                  leaves[i] = fcur;
                merged = 1;
                break;
              }
            }
          } else {
            for (uint32_t i = 0; i < nleaves; i++) {
              if (leaves[i] == fcur) {
                merged = 1;
                break;
              }
            }
          }
          if (!merged) {
            if (nleaves >= NV_SYNC_SNAPSHOT_MAX)
              return -ENOSPC;
            leaves[nleaves++] = fcur;
          }
        }
      }
      fcur = f->dep_fidx;
    }
    if (n->point >= point) {
      found = 1;
      break;
    }
    cur = n->next_idx;
  }

  if (!found)
    return 0;

  *found_out = 1;
  if (nleaves == 0U) {
    *sig_out = 1;
    return 0;
  }

  /* Pin every collected leaf before allocating any wrapper so eager GC inside
   * fence_alloc_locked() cannot reclaim a leaf or its semaphore slot mid-build. */
  for (uint32_t i = 0; i < nleaves; i++)
    fence_get_locked(leaves[i]);

  if (nleaves == 1U) {
    /* Reuse the single leaf directly when it has no extra dep chain to strip. */
    if (g_fences[leaves[0]].dep_fidx == 0) {
      *fidx_out = leaves[0];
      return 0;
    }
  }

  int32_t chain = 0;
  uint32_t start = nleaves;
  if (g_fences[leaves[nleaves - 1U]].dep_fidx == 0) {
    chain = leaves[nleaves - 1U];
    start = nleaves - 1U;
  }

  for (uint32_t j = start; j > 0U; j--) {
    int32_t lidx = leaves[j - 1U];
    uint8_t is_hw = g_fences[lidx].is_hw;
    uint32_t slot = g_fences[lidx].sem_slot;
    uint64_t tgt = g_fences[lidx].sem_target;
    int owns = (is_hw && slot > 0U && slot < NV_SYNC_SEM_SLOTS) ? 1 : 0;
    int32_t w = fence_alloc_locked(is_hw, slot, tgt, 0, owns);
    if (w < 0) {
      if (chain > 0)
        fence_put_locked(chain);
      for (uint32_t k = 0; k < j; k++)
        fence_put_locked(leaves[k]);
      return -ENOMEM;
    }
    if (owns)
      sem_slot_ref(slot);
    g_fences[w].dep_fidx = chain;
    chain = w;
    fence_put_locked(lidx);
  }

  *fidx_out = chain;
  return 0;
}

static struct nv_syncobj_entry *syncobj_lookup_locked(struct nv_syncobj_table *t,
                                                      uint32_t handle) {
  if (!t || handle == 0 || handle > NV_SYNCOBJ_MAX)
    return 0;
  uint32_t idx = t->handles[handle - 1];
  if (idx == 0 || idx >= NV_SYNCOBJ_POOL_MAX || !g_syncobjs[idx].in_use)
    return 0;
  return &g_syncobjs[idx];
}

static void syncobj_put_locked(uint32_t idx) {
  if (idx == 0 || idx >= NV_SYNCOBJ_POOL_MAX || !g_syncobjs[idx].in_use)
    return;
  if (--g_syncobjs[idx].refs == 0) {
    struct nv_syncobj_entry *so = &g_syncobjs[idx];
    if (so->fence_idx > 0)
      fence_put_locked(so->fence_idx);
    tl_chain_clear_locked(so);
    sync_zero(so, sizeof(*so));
  }
}

/* ---- Table Lifecycle & Exec Attachment ----------------------------------- */

struct nv_syncobj_table *nv_syncobj_table_create(void) {
#ifdef NV_HOST_TEST
  return (struct nv_syncobj_table *)calloc(1, sizeof(struct nv_syncobj_table));
#else
  uint64_t pa = frame_alloc_zeroed();
  if (!pa) return 0;
  return (struct nv_syncobj_table *)phys_to_virt(pa);
#endif
}

void nv_syncobj_table_destroy(struct nv_syncobj_table *t) {
  if (!t) return;
  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  for (uint32_t i = 0; i < NV_SYNCOBJ_MAX; i++) {
    if (t->handles[i]) {
      syncobj_put_locked(t->handles[i]);
      t->handles[i] = 0;
    }
  }
  spinlock_release_irqrestore(&g_obj_lock, fl);
#ifdef NV_HOST_TEST
  free(t);
#else
  frame_free(virt_to_phys((void *)t));
#endif
}

static constexpr uint32_t NV_SYNC_BATCH_WAKE_MAX = 64U;

int nv_sync_attach_fences_batch(struct nv_syncobj_table *t,
                                const uint32_t *handles,
                                const uint64_t *points, uint32_t count,
                                uint32_t sem_slot, uint64_t sem_target,
                                int transfer_ref) {
  int owns_slot = (sem_slot > 0 && sem_slot < NV_SYNC_SEM_SLOTS) ? 1 : 0;
  if (!t || (count > 0 && !handles)) {
    if (transfer_ref && owns_slot)
      nv_sync_free_sem_slot(sem_slot);
    return -EINVAL;
  }
  if (count == 0) {
    if (transfer_ref && owns_slot)
      nv_sync_free_sem_slot(sem_slot);
    return 0;
  }

  uint32_t wake_sidxs[NV_SYNC_BATCH_WAKE_MAX];
  uint32_t wake_cnt = 0;
  int wake_overflow = 0;

  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  for (uint32_t i = 0; i < count; i++) {
    if (!syncobj_lookup_locked(t, handles[i])) {
      spinlock_release_irqrestore(&g_obj_lock, fl);
      if (transfer_ref && owns_slot)
        nv_sync_free_sem_slot(sem_slot);
      return -ENOENT;
    }
  }

  /* Allocate one shared HW fence for all output syncobjs in this batch. */
  int32_t fidx = fence_alloc_locked(1, sem_slot, sem_target, 0, owns_slot);
  if (fidx < 0) {
    spinlock_release_irqrestore(&g_obj_lock, fl);
    if (transfer_ref && owns_slot)
      nv_sync_free_sem_slot(sem_slot);
    return -ENOMEM;
  }
  /* When transfer_ref != 0, fidx adopts the caller's initial sem_slot ref. */
  if (owns_slot && !transfer_ref)
    sem_slot_ref(sem_slot);

  int rc = 0;
  for (uint32_t i = 0; i < count; i++) {
    uint32_t h = handles[i];
    uint64_t pt = points ? points[i] : 0ULL;
    struct nv_syncobj_entry *so = syncobj_lookup_locked(t, h);
    uint32_t sidx = t->handles[h - 1];
    if (pt > 0)
      tl_gc_locked(so);
    rc = tl_insert_locked(so, pt, fidx);
    if (rc != 0)
      break;
    int dup = 0;
    for (uint32_t j = 0; j < wake_cnt; j++) {
      if (wake_sidxs[j] == sidx) {
        dup = 1;
        break;
      }
    }
    if (!dup) {
      if (wake_cnt < NV_SYNC_BATCH_WAKE_MAX)
        wake_sidxs[wake_cnt++] = sidx;
      else
        wake_overflow = 1;
    }
  }
  /* Drop local creation ref; attached syncobjs/nodes keep fidx (and sem_slot) alive,
   * or free sem_slot automatically if nothing attached before an error. */
  fence_put_locked(fidx);
  spinlock_release_irqrestore(&g_obj_lock, fl);

  if (wake_overflow) {
    waiters_wake_all();
  } else {
    for (uint32_t i = 0; i < wake_cnt; i++)
      waiters_wake_syncobj(wake_sidxs[i], 1);
  }
  return rc;
}

int nv_sync_attach_fence(struct nv_syncobj_table *t, uint32_t handle,
                         uint64_t point, uint32_t sem_slot, uint64_t sem_target) {
  return nv_sync_attach_fences_batch(t, &handle, &point, 1U,
                                     sem_slot, sem_target, 0);
}

static int sync_append_hw_sem(uint64_t *out_vas, uint64_t *out_vals,
                              uint32_t max_out, uint32_t *hw_cnt,
                              uint64_t sva, uint64_t sval) {
  for (uint32_t i = 0; i < *hw_cnt; i++) {
    if (out_vas[i] == sva) {
      if (sval > out_vals[i])
        out_vals[i] = sval;
      return 0;
    }
  }
  if (*hw_cnt >= max_out)
    return -ENOSPC;
  out_vas[*hw_cnt] = sva;
  out_vals[*hw_cnt] = sval;
  (*hw_cnt)++;
  return 0;
}

static int fence_collect_hw_sems_locked(int32_t fidx, uint64_t *out_vas,
                                        uint64_t *out_vals, uint32_t max_out,
                                        uint32_t *hw_cnt) {
  int32_t cur = fidx;
  int32_t guard = 0;
  while (cur > 0 && cur < NV_FENCE_POOL_MAX && g_fences[cur].in_use &&
         guard++ < NV_FENCE_POOL_MAX) {
    struct nv_hw_fence *f = &g_fences[cur];
    if (!f->signaled) {
      if (f->is_hw && nv_sync_read_sem(f->sem_slot) >= f->sem_target) {
        f->signaled = 1;
      } else if (f->is_hw) {
        int rc = sync_append_hw_sem(out_vas, out_vals, max_out, hw_cnt,
                                    sem_slot_gpu_va(f->sem_slot),
                                    f->sem_target);
        if (rc != 0)
          return rc;
      } else {
        return -EINVAL;
      }
    }
    cur = f->dep_fidx;
  }
  return 0;
}

/*
 * Collect every unsignaled GPU HW semaphore dependency required to satisfy
 * `(handle, point)` under Linux dma_fence_chain rules. Returns 0 when every
 * dependency is already signaled or emitted into `out_vas/out_vals`, or < 0
 * (-ENOENT, -EINVAL, -EAGAIN for unsubmitted timeline point, -ENOSPC if more
 * than `max_out` distinct HW waits are needed) to force SW wait fallback.
 */
static int sync_collect_wait_sems_locked(struct nv_syncobj_table *t,
                                         uint32_t handle, uint64_t point,
                                         uint64_t *out_vas, uint64_t *out_vals,
                                         uint32_t max_out, uint32_t *hw_cnt) {
  struct nv_syncobj_entry *so = syncobj_lookup_locked(t, handle);
  if (!so)
    return -ENOENT;
  if (point == 0) {
    if (so->sw_signaled)
      return 0;
    if (so->fence_idx > 0)
      return fence_collect_hw_sems_locked(so->fence_idx, out_vas, out_vals,
                                          max_out, hw_cnt);
    return -EINVAL;
  }

  tl_gc_locked(so);
  if (point <= so->max_signaled_pt)
    return 0;

  int32_t cur = so->tl_head;
  while (cur > 0) {
    struct nv_tl_node *n = &g_tl_nodes[cur];
    if (n->fence_idx > 0) {
      int rc = fence_collect_hw_sems_locked(n->fence_idx, out_vas, out_vals,
                                            max_out, hw_cnt);
      if (rc != 0)
        return rc;
    }
    if (n->point >= point)
      return 0;
    cur = n->next_idx;
  }
  return -EAGAIN;
}

int nv_sync_get_wait_sem(struct nv_syncobj_table *t, uint32_t handle,
                         uint64_t point, uint64_t *sem_va_out,
                         uint64_t *sem_val_out, int *already_signaled) {
  if (!t || !already_signaled) return -EINVAL;
  *already_signaled = 0;
  if (sem_va_out) *sem_va_out = 0;
  if (sem_val_out) *sem_val_out = 0;

  uint64_t sva = 0, sval = 0;
  uint32_t cnt = 0;
  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  int rc = sync_collect_wait_sems_locked(t, handle, point, &sva, &sval, 1U, &cnt);
  spinlock_release_irqrestore(&g_obj_lock, fl);
  if (rc == 0) {
    if (cnt == 0U) {
      *already_signaled = 1;
    } else {
      if (sem_va_out) *sem_va_out = sva;
      if (sem_val_out) *sem_val_out = sval;
    }
    return 0;
  }
  if (rc == -EAGAIN || rc == -ENOSPC)
    return 0; /* Multi-queue or unsubmitted point: caller falls back to SW wait. */
  return rc;
}

int nv_sync_get_wait_sems_batch(struct nv_syncobj_table *t,
                                const uint32_t *handles,
                                const uint64_t *points, uint32_t count,
                                uint64_t *out_vas, uint64_t *out_vals,
                                uint32_t max_out, uint32_t *out_cnt,
                                int *all_hw_out) {
  if (!t || !out_cnt || !all_hw_out ||
      (count > 0 && (!handles || (max_out > 0 && (!out_vas || !out_vals)))))
    return -EINVAL;
  *out_cnt = 0;
  *all_hw_out = 1;
  if (count == 0)
    return 0;

  uint32_t hw_cnt = 0;
  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  for (uint32_t i = 0; i < count; i++) {
    uint64_t pt = points ? points[i] : 0ULL;
    if (sync_collect_wait_sems_locked(t, handles[i], pt, out_vas, out_vals,
                                      max_out, &hw_cnt) != 0) {
      *all_hw_out = 0;
      hw_cnt = 0;
      break;
    }
  }
  spinlock_release_irqrestore(&g_obj_lock, fl);
  *out_cnt = hw_cnt;
  return 0;
}

/* ---- DRM Syncobj IOCTLs -------------------------------------------------- */

int nv_sync_ioctl_create(struct nv_syncobj_table *t, uint32_t flags,
                         uint32_t *handle_out) {
  if (!t || !handle_out) return -EINVAL;
  if (flags & ~NV_DRM_SYNCOBJ_CREATE_SIGNALED) return -EINVAL;

  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  int free_h = -1;
  for (uint32_t i = 0; i < NV_SYNCOBJ_MAX; i++) {
    if (t->handles[i] == 0) { free_h = (int)i; break; }
  }
  if (free_h < 0) {
    spinlock_release_irqrestore(&g_obj_lock, fl);
#ifndef NV_HOST_TEST
    {
      static uint32_t so_h_oom = 0;
      if (so_h_oom++ < SYNC_OOM_LOG_LIMIT)
        uart_puts("[NV SYNC] per-client syncobj table full (-ENOSPC)\n");
    }
#endif
    return -ENOSPC;
  }
  uint32_t idx = 0;
  uint32_t span = NV_SYNCOBJ_POOL_MAX - 1U;
  uint32_t start = (g_syncobj_hint >= 1U && g_syncobj_hint < NV_SYNCOBJ_POOL_MAX)
                       ? (g_syncobj_hint - 1U) : 0U;
  for (uint32_t n = 0; n < span; n++) {
    uint32_t k = 1U + ((start + n) % span);
    if (!g_syncobjs[k].in_use) {
      idx = k;
      g_syncobj_hint = 1U + (k % span);
      break;
    }
  }
  if (!idx) {
    spinlock_release_irqrestore(&g_obj_lock, fl);
#ifndef NV_HOST_TEST
    {
      static uint32_t so_g_oom = 0;
      if (so_g_oom++ < SYNC_OOM_LOG_LIMIT)
        uart_puts("[NV SYNC] global syncobj pool full (-ENOMEM)\n");
    }
#endif
    return -ENOMEM;
  }
  sync_zero(&g_syncobjs[idx], sizeof(g_syncobjs[idx]));
  g_syncobjs[idx].in_use = 1;
  g_syncobjs[idx].refs = 1;
  if (flags & NV_DRM_SYNCOBJ_CREATE_SIGNALED)
    g_syncobjs[idx].sw_signaled = 1;
  t->handles[free_h] = idx;
  *handle_out = (uint32_t)(free_h + 1);
  spinlock_release_irqrestore(&g_obj_lock, fl);
  return 0;
}

int nv_sync_ioctl_destroy(struct nv_syncobj_table *t, uint32_t handle) {
  if (!t || handle == 0 || handle > NV_SYNCOBJ_MAX) return -EINVAL;
  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  uint32_t idx = t->handles[handle - 1];
  if (!idx) {
    spinlock_release_irqrestore(&g_obj_lock, fl);
    return -EINVAL;
  }
  t->handles[handle - 1] = 0;
  syncobj_put_locked(idx);
  spinlock_release_irqrestore(&g_obj_lock, fl);
  return 0;
}

int nv_sync_ioctl_reset(struct nv_syncobj_table *t, const uint32_t *handles,
                        uint32_t count) {
  if (!t || (!handles && count)) return -EINVAL;
  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  for (uint32_t i = 0; i < count; i++) {
    struct nv_syncobj_entry *so = syncobj_lookup_locked(t, handles[i]);
    if (!so) {
      spinlock_release_irqrestore(&g_obj_lock, fl);
      return -ENOENT;
    }
  }
  for (uint32_t i = 0; i < count; i++) {
    struct nv_syncobj_entry *so = syncobj_lookup_locked(t, handles[i]);
    if (so->fence_idx > 0) {
      fence_put_locked(so->fence_idx);
      so->fence_idx = 0;
    }
    tl_chain_clear_locked(so);
    so->sw_signaled = 0;
    so->is_timeline = 0;
    so->max_signaled_pt = 0;
  }
  spinlock_release_irqrestore(&g_obj_lock, fl);
  return 0;
}

int nv_sync_ioctl_signal(struct nv_syncobj_table *t, const uint32_t *handles,
                         const uint64_t *points, uint32_t count) {
  if (!t || (!handles && count)) return -EINVAL;
  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  for (uint32_t i = 0; i < count; i++) {
    if (!syncobj_lookup_locked(t, handles[i])) {
      spinlock_release_irqrestore(&g_obj_lock, fl);
      return -ENOENT;
    }
  }
  int rc = 0;
  for (uint32_t i = 0; i < count; i++) {
    struct nv_syncobj_entry *so = syncobj_lookup_locked(t, handles[i]);
    uint64_t pt = points ? points[i] : 0;
    if (pt == 0) {
      if (so->fence_idx > 0) {
        fence_put_locked(so->fence_idx);
        so->fence_idx = 0;
      }
      so->sw_signaled = 1;
    } else {
      rc = tl_signal_sw_locked(so, pt);
      if (rc != 0)
        break;
    }
  }
  uint32_t single_sidx = (count == 1U) ? t->handles[handles[0] - 1] : 0U;
  spinlock_release_irqrestore(&g_obj_lock, fl);
  if (single_sidx != 0U)
    waiters_wake_syncobj(single_sidx, 0);
  else if (count > 0U)
    waiters_wake_all();
  return rc;
}

int nv_sync_ioctl_query(struct nv_syncobj_table *t, const uint32_t *handles,
                        uint64_t *points, uint32_t count, uint32_t flags) {
  if (!t || (!handles && count) || (!points && count)) return -EINVAL;
  int last_submitted = (flags & NV_DRM_SYNCOBJ_QUERY_LAST_SUBMITTED) != 0;

  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  for (uint32_t i = 0; i < count; i++) {
    struct nv_syncobj_entry *so = syncobj_lookup_locked(t, handles[i]);
    if (!so) {
      spinlock_release_irqrestore(&g_obj_lock, fl);
      return -ENOENT;
    }
    tl_gc_locked(so);
    if (last_submitted) {
      uint64_t max_p = so->max_signaled_pt;
      int32_t cur = so->tl_head;
      while (cur > 0) {
        if (g_tl_nodes[cur].point > max_p)
          max_p = g_tl_nodes[cur].point;
        cur = g_tl_nodes[cur].next_idx;
      }
      if (max_p == 0 && (so->sw_signaled || so->fence_idx > 0))
        max_p = 1;
      points[i] = max_p;
    } else {
      if (!so->is_timeline && so->max_signaled_pt == 0) {
        if (!so->sw_signaled && so->fence_idx > 0 &&
            fence_signaled_locked(so->fence_idx)) {
          fence_put_locked(so->fence_idx);
          so->fence_idx = 0;
          so->sw_signaled = 1;
        }
        points[i] = so->sw_signaled ? 1 : 0;
      } else {
        points[i] = so->max_signaled_pt;
      }
    }
  }
  spinlock_release_irqrestore(&g_obj_lock, fl);
  return 0;
}

int nv_sync_ioctl_transfer(struct nv_syncobj_table *t, uint32_t src_h,
                           uint64_t src_p, uint32_t dst_h, uint64_t dst_p,
                           uint32_t flags) {
  (void)flags;
  if (!t) return -EINVAL;
  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  struct nv_syncobj_entry *src = syncobj_lookup_locked(t, src_h);
  struct nv_syncobj_entry *dst = syncobj_lookup_locked(t, dst_h);
  if (!src || !dst) {
    spinlock_release_irqrestore(&g_obj_lock, fl);
    return -ENOENT;
  }

  int src_sig = 0;
  int32_t fidx = 0;
  int rc = 0;
  if (src_p == 0) {
    if (src->sw_signaled) {
      src_sig = 1;
    } else if (src->fence_idx > 0) {
      if (fence_signaled_locked(src->fence_idx)) {
        src_sig = 1;
      } else {
        fidx = src->fence_idx;
        fence_get_locked(fidx);
      }
    } else {
      spinlock_release_irqrestore(&g_obj_lock, fl);
      return -EINVAL;
    }
  } else {
    int found = 0;
    rc = tl_snapshot_fence_locked(src, src_p, &found, &src_sig, &fidx);
    if (rc != 0) {
      spinlock_release_irqrestore(&g_obj_lock, fl);
      return rc;
    }
  }

  if (dst_p == 0) {
    if (dst->fence_idx > 0) fence_put_locked(dst->fence_idx);
    dst->fence_idx = 0;
    dst->sw_signaled = (uint8_t)(src_sig ? 1 : 0);
    if (!src_sig && fidx > 0) {
      dst->fence_idx = fidx; /* transfers our snapshot ref */
      fidx = 0;
    }
  } else {
    dst->is_timeline = 1;
    if (src_sig)
      rc = tl_signal_sw_locked(dst, dst_p);
    else if (fidx > 0)
      rc = tl_insert_locked(dst, dst_p, fidx);
  }
  if (fidx > 0)
    fence_put_locked(fidx);
  uint32_t dst_sidx = t->handles[dst_h - 1];
  spinlock_release_irqrestore(&g_obj_lock, fl);
  if (rc == 0) waiters_wake_syncobj(dst_sidx, 0);
  return rc;
}

/*
 * Evaluate DRM syncobj wait satisfaction under g_obj_lock.
 * Returns 1 if satisfied, 0 if still pending, or < 0 on error (-ENOENT/-EINVAL).
 *
 * Semantics (matching Linux drm_syncobj_array_wait_timeout):
 *   - WAIT_ALL: every entry must be satisfied (default without WAIT_ALL is
 *     wait-any, returning immediately with *first_sig_out set on the first match).
 *   - WAIT_FOR_SUBMIT: allows waiting on an empty binary syncobj (point == 0,
 *     no attached fence and not sw_signaled) instead of failing with -EINVAL;
 *     timeline waits always tolerate unsubmitted future points.
 *   - WAIT_AVAILABLE: satisfied as soon as a fence is materialized at or above
 *     the requested point, even before the GPU signals that fence.
 *   - Binary HW fences discovered as signaled are eagerly retired to sw_signaled
 *     so their fence/semaphore slots return to the pools immediately.
 */
static int check_wait_locked(struct nv_syncobj_table *t, const uint32_t *handles,
                             const uint64_t *points, uint32_t count,
                             uint32_t flags, int is_timeline,
                             uint32_t *first_sig_out,
                             struct sync_wait_hint *hint_out) {
  int wait_all = (flags & NV_DRM_SYNCOBJ_WAIT_ALL) != 0;
  int wait_avail = (flags & NV_DRM_SYNCOBJ_WAIT_AVAILABLE) != 0;
  int for_submit = (flags & NV_DRM_SYNCOBJ_WAIT_FOR_SUBMIT) != 0;

  if (hint_out) {
    hint_out->syncobj_idx = 0U;
    hint_out->sem_slot = 0U;
    hint_out->sem_target = 0ULL;
    hint_out->wake_on_attach = 1U;
  }

  uint32_t num_sig = 0;
  uint32_t first_idx = 0;
  int found_first = 0;

  for (uint32_t i = 0; i < count; i++) {
    struct nv_syncobj_entry *so = syncobj_lookup_locked(t, handles[i]);
    if (!so) return -ENOENT;
    uint64_t pt = (is_timeline && points) ? points[i] : 0;
    int sat = 0;
    int32_t pending_fidx = 0;
    uint8_t pending_wake_attach = 1U;

    if (pt == 0) {
      if (so->sw_signaled) {
        sat = 1;
      } else if (so->fence_idx > 0) {
        int32_t unsig = fence_first_unsig_locked(so->fence_idx);
        if (unsig == 0) {
          fence_put_locked(so->fence_idx);
          so->fence_idx = 0;
          so->sw_signaled = 1;
          sat = 1;
        } else if (wait_avail) {
          sat = 1;
        } else {
          pending_fidx = unsig;
        }
      } else {
        if (!for_submit && !is_timeline)
          return -EINVAL;
        sat = 0;
      }
    } else {
      tl_check_point_locked(so, pt, wait_avail, &sat, &pending_fidx,
                            &pending_wake_attach);
    }

    if (!sat && hint_out) {
      if (count == 1U) {
        hint_out->syncobj_idx = t->handles[handles[0] - 1];
        hint_out->wake_on_attach = pending_wake_attach;
        if (pending_fidx > 0 && g_fences[pending_fidx].is_hw) {
          hint_out->sem_slot = g_fences[pending_fidx].sem_slot;
          hint_out->sem_target = g_fences[pending_fidx].sem_target;
        }
      } else if (wait_all && pending_fidx > 0 && g_fences[pending_fidx].is_hw) {
        /*
         * Multi-handle WAIT_ALL cannot complete until every unsatisfied handle
         * finishes. Tracking an unsatisfied HW semaphore unlocks both the
         * lock-free kick-poll and targeted MSI wakeups while keeping
         * syncobj_idx == 0 and wake_on_attach == 1 so SW signals/attaches on
         * any handle still wake the waiter immediately.
         */
        uint32_t s = g_fences[pending_fidx].sem_slot;
        uint64_t tgt = g_fences[pending_fidx].sem_target;
        if (hint_out->sem_slot == 0U ||
            (hint_out->sem_slot == s && tgt > hint_out->sem_target)) {
          hint_out->sem_slot = s;
          hint_out->sem_target = tgt;
        }
      }
    }

    if (sat) {
      if (!found_first) {
        first_idx = i;
        found_first = 1;
      }
      num_sig++;
      if (!wait_all) {
        if (first_sig_out) *first_sig_out = first_idx;
        return 1;
      }
    } else if (wait_all && !for_submit && pt == 0 &&
               !so->sw_signaled && so->fence_idx == 0 && !is_timeline) {
      return -EINVAL;
    }
  }

  if (count == 0 || (wait_all && num_sig == count)) {
    if (first_sig_out) *first_sig_out = found_first ? first_idx : 0;
    return 1;
  }
  return 0;
}

#ifndef NV_HOST_TEST
static void sync_log_pending_locked(struct nv_syncobj_table *t,
                                    const uint32_t *handles,
                                    const uint64_t *points, uint32_t count,
                                    int is_timeline) {
  for (uint32_t i = 0; i < count && i < SYNC_LOG_MAX_HANDLES; i++) {
    struct nv_syncobj_entry *so = syncobj_lookup_locked(t, handles[i]);
    if (!so) continue;
    uint64_t pt = (is_timeline && points) ? points[i] : 0ULL;
    int32_t fidx = (so->fence_idx > 0) ? fence_first_unsig_locked(so->fence_idx) : 0;
    if (so->is_timeline && pt > 0) {
      int sat = 0;
      uint8_t wake_att = 0;
      tl_check_point_locked(so, pt, 0, &sat, &fidx, &wake_att);
    }
    uart_puts("  sync["); print_int((int)i);
    uart_puts("] h="); print_int((int)handles[i]);
    uart_puts(" pt=0x"); uart_print_hex(pt);
    if (fidx > 0 && fidx < NV_FENCE_POOL_MAX && g_fences[fidx].in_use &&
        g_fences[fidx].is_hw) {
      uint32_t slot = g_fences[fidx].sem_slot;
      uart_puts(" slot="); print_int((int)slot);
      uart_puts(" sem=0x"); uart_print_hex(nv_sync_read_sem(slot));
      uart_puts(" target=0x"); uart_print_hex(g_fences[fidx].sem_target);
    } else {
      uart_puts(" sw="); print_int((int)so->sw_signaled);
      uart_puts(" fidx="); print_int((int)fidx);
    }
    uart_puts("\n");
  }
}
#endif

int nv_sync_ioctl_wait(struct process *p, struct nv_syncobj_table *t,
                       const uint32_t *handles, const uint64_t *points,
                       uint32_t count, int64_t timeout_nsec, uint32_t flags,
                       int is_timeline, uint32_t *first_sig_out) {
  if (!t || (!handles && count)) return -EINVAL;
  if (count == 0) {
    if (first_sig_out) *first_sig_out = 0;
    return 0;
  }

#ifndef NV_HOST_TEST
  int pid = p ? p->pid : 0;
#endif
  struct sync_wait_hint hint;
  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  int chk = check_wait_locked(t, handles, points, count, flags, is_timeline,
                              first_sig_out, &hint);
  spinlock_release_irqrestore(&g_obj_lock, fl);
  if (chk != 0) {
#ifndef NV_HOST_TEST
    wait_state_clear(pid);
#endif
    return chk > 0 ? 0 : chk;
  }

#ifdef NV_HOST_TEST
  (void)p;
  (void)hint;
  uint64_t now_ns = host_now_ns();
  if (timeout_nsec <= 0 || (uint64_t)timeout_nsec <= now_ns)
    return -ETIME;
  while (host_now_ns() < (uint64_t)timeout_nsec) {
    fl = spinlock_acquire_irqsave(&g_obj_lock);
    chk = check_wait_locked(t, handles, points, count, flags, is_timeline,
                            first_sig_out, 0);
    spinlock_release_irqrestore(&g_obj_lock, fl);
    if (chk != 0)
      return chk > 0 ? 0 : chk;
  }
  return -ETIME;
#else
  /* Kernel: CLOCK_MONOTONIC is timer_get_us() * NV_SYNC_NS_PER_US. */
  uint64_t now_us = timer_get_us();
  uint64_t now_ns = now_us * NV_SYNC_NS_PER_US;
  if (timeout_nsec <= 0 || (uint64_t)timeout_nsec <= now_ns) {
    wait_state_clear(pid);
    return -ETIME;
  }

  int is_restart = 0;
  uint64_t elapsed_us = 0;
  wait_state_enter(pid, timeout_nsec, now_us, &is_restart, &elapsed_us);

  uint64_t dl_us =
      ((uint64_t)timeout_nsec + (NV_SYNC_NS_PER_US - 1ULL)) / NV_SYNC_NS_PER_US;
  if (!is_restart && hint.sem_slot != 0U) {
    /*
     * Short lock-free kick-poll (up to 150 us) ONLY when waiting on an active
     * GPU HW semaphore, reading g_sem_virt directly without touching g_obj_lock.
     * Unsubmitted CPU-side waits (sem_slot == 0) park immediately so submitter
     * threads are never starved of CPU or g_obj_lock.
     */
    uint64_t spin_until = now_us + SYNC_WAIT_KICK_POLL_US;
    if (dl_us < spin_until) spin_until = dl_us;
    while (timer_get_us() < spin_until) {
      if (nv_sync_read_sem(hint.sem_slot) >= hint.sem_target) {
        fl = spinlock_acquire_irqsave(&g_obj_lock);
        chk = check_wait_locked(t, handles, points, count, flags, is_timeline,
                                first_sig_out, &hint);
        spinlock_release_irqrestore(&g_obj_lock, fl);
        if (chk != 0) {
          wait_state_clear(pid);
          return chk > 0 ? 0 : chk;
        }
        break;
      }
      for (int k = 0; k < SYNC_POLL_PAUSE_ITERS; k++) __asm__ volatile("pause");
      {
        extern void vm_arch_tlb_poll(void);
        vm_arch_tlb_poll();
      }
    }
    now_us = timer_get_us();
  }

  if (elapsed_us >= SYNC_WAIT_STALL_LOG_US &&
      wait_state_should_log_stall(pid, now_us)) {
    uart_puts("[NV SYNC] wait STALL >5s pid="); print_int(pid);
    uart_puts(" msi_cnt="); print_int((int)nv_sync_irq_count());
    uart_puts("\n");
    fl = spinlock_acquire_irqsave(&g_obj_lock);
    sync_log_pending_locked(t, handles, points, count, is_timeline);
    spinlock_release_irqrestore(&g_obj_lock, fl);
    nv_chan_dump_active_debug();
  }

  now_ns = now_us * NV_SYNC_NS_PER_US;
  if ((uint64_t)timeout_nsec <= now_ns) {
    if (elapsed_us >= SYNC_WAIT_TIMEOUT_LOG_MIN_US) {
      static uint32_t to_log_cnt = 0;
      if (to_log_cnt++ < SYNC_TIMEOUT_LOG_LIMIT) {
        uart_puts("[NV SYNC] wait TIMEOUT pid="); print_int(pid);
        uart_puts(" elapsed_us="); print_int((int)elapsed_us);
        uart_puts(" msi_cnt="); print_int((int)nv_sync_irq_count());
        uart_puts("\n");
        fl = spinlock_acquire_irqsave(&g_obj_lock);
        sync_log_pending_locked(t, handles, points, count, is_timeline);
        spinlock_release_irqrestore(&g_obj_lock, fl);
      }
    }
    wait_state_clear(pid);
    return -ETIME;
  }

  /*
   * Park via HobbyOS's NV_DRM_PARKED restart convention:
   *   1. Register targeted waiter metadata BEFORE re-checking check_wait_locked()
   *      so a concurrent MSI IRQ, fence attach, or SW signal cannot slip into
   *      the window and lose a wakeup.
   *   2. If a concurrent attach materialized a new HW semaphore between the two
   *      checks, refresh the waiter entry with the new (sem_slot, sem_target)
   *      and verify it has not already signaled before parking.
   *   3. Arm a bounded 2 ms fallback timer (SYNC_WAIT_PARK_WAKE_US) clamped to
   *      the caller's deadline as a belt-and-suspenders safety net.
   */
  waiter_add(pid, &hint);
  struct sync_wait_hint hint2;
  fl = spinlock_acquire_irqsave(&g_obj_lock);
  chk = check_wait_locked(t, handles, points, count, flags, is_timeline,
                          first_sig_out, &hint2);
  spinlock_release_irqrestore(&g_obj_lock, fl);
  if (chk != 0) {
    waiter_del(pid);
    wait_state_clear(pid);
    return chk > 0 ? 0 : chk;
  }
  if (hint2.syncobj_idx != hint.syncobj_idx || hint2.sem_slot != hint.sem_slot ||
      hint2.sem_target != hint.sem_target ||
      hint2.wake_on_attach != hint.wake_on_attach) {
    waiter_add(pid, &hint2);
    if (hint2.sem_slot != 0U &&
        nv_sync_read_sem(hint2.sem_slot) >= hint2.sem_target) {
      fl = spinlock_acquire_irqsave(&g_obj_lock);
      chk = check_wait_locked(t, handles, points, count, flags, is_timeline,
                              first_sig_out, 0);
      spinlock_release_irqrestore(&g_obj_lock, fl);
      if (chk != 0) {
        waiter_del(pid);
        wait_state_clear(pid);
        return chk > 0 ? 0 : chk;
      }
    }
  }

  if (p) {
    uint64_t wake_us = timer_get_us() + SYNC_WAIT_PARK_WAKE_US;
    if (dl_us < wake_us) wake_us = dl_us;
    uint64_t pfl = spinlock_acquire_irqsave(&proc_lock);
    if (process_park_ok_locked(p)) {
      proc_set_deadline_us(p, wake_us);
      p->state = PROC_STATE_BLOCKED;
    }
    spinlock_release_irqrestore(&proc_lock, pfl);
  }
  return NV_DRM_PARKED;
#endif
}

/* ---- Sync File / Shared Syncobj FD Export, Import & Poll ----------------- */
/*
 * Supports both Linux DRM handle<->fd modes:
 *   - Shared syncobj fd (NV_SYNC_FD_KIND_SYNCOBJ / NV_DRM_FD_SYNCOBJ):
 *     increments g_syncobjs[sidx].refs so importing creates a new handle
 *     sharing live state across clients or processes.
 *   - Immutable sync_file fd (NV_SYNC_FD_KIND_SYNCFILE / NV_DRM_FD_SYNCFILE):
 *     snapshots the fence (via fence_get_locked) or sw_signaled state at a
 *     specific binary/timeline point; importing installs that snapshot into
 *     the caller's existing destination handle/point.
 *
 * Readiness integrates with poll/epoll via nv_sync_fd_poll() (readable once
 * signaled) and nv_sync_poll_key(), notified on every waiters_wake_all() from
 * MSI IRQs, SW signals, fence attaches, and transfers.
 */

static struct nv_sync_fd_priv *sync_fd_alloc_locked(int kind) {
  for (int i = 0; i < NV_SYNC_FD_MAX; i++) {
    if (!g_sync_fds[i].in_use) {
      sync_zero(&g_sync_fds[i], sizeof(g_sync_fds[i]));
      g_sync_fds[i].in_use = 1;
      g_sync_fds[i].kind = kind;
      __atomic_add_fetch(&g_sync_fd_live, 1U, __ATOMIC_RELAXED);
      return &g_sync_fds[i];
    }
  }
  return 0;
}

static void sync_fd_abort_locked(struct nv_sync_fd_priv *priv) {
  priv->in_use = 0;
  if (g_sync_fd_live > 0U)
    __atomic_sub_fetch(&g_sync_fd_live, 1U, __ATOMIC_RELAXED);
}

int nv_sync_ioctl_handle_to_fd(struct process *p, struct nv_syncobj_table *t,
                               uint32_t handle, uint32_t flags, uint64_t point,
                               int *fd_out) {
  (void)p;
  if (!t || !fd_out) return -EINVAL;
  int export_sf = (flags & NV_DRM_SYNCOBJ_HANDLE_TO_FD_EXPORT_SYNC_FILE) != 0;

  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  struct nv_syncobj_entry *so = syncobj_lookup_locked(t, handle);
  if (!so) {
    spinlock_release_irqrestore(&g_obj_lock, fl);
    return -ENOENT;
  }

  struct nv_sync_fd_priv *priv = sync_fd_alloc_locked(
      export_sf ? NV_SYNC_FD_KIND_SYNCFILE : NV_SYNC_FD_KIND_SYNCOBJ);
  if (!priv) {
    spinlock_release_irqrestore(&g_obj_lock, fl);
    return -ENOSPC;
  }

  if (export_sf) {
    if (point == 0) {
      if (so->sw_signaled) {
        priv->sw_signaled = 1;
      } else if (so->fence_idx > 0) {
        priv->fence_idx = so->fence_idx;
        fence_get_locked(priv->fence_idx);
      } else {
        sync_fd_abort_locked(priv);
        spinlock_release_irqrestore(&g_obj_lock, fl);
        return -EINVAL;
      }
    } else {
      int found = 0, sig = 0;
      int32_t fidx = 0;
      int rc = tl_snapshot_fence_locked(so, point, &found, &sig, &fidx);
      if (rc != 0 || !found) {
        sync_fd_abort_locked(priv);
        spinlock_release_irqrestore(&g_obj_lock, fl);
        return rc != 0 ? rc : -EINVAL;
      }
      if (sig)
        priv->sw_signaled = 1;
      else
        priv->fence_idx = fidx; /* adopts snapshot ref */
    }
  } else {
    uint32_t sidx = t->handles[handle - 1];
    g_syncobjs[sidx].refs++;
    priv->syncobj_idx = sidx;
  }
  spinlock_release_irqrestore(&g_obj_lock, fl);

#ifdef NV_HOST_TEST
  *fd_out = HOST_SYNC_FD_BASE + (int)(priv - g_sync_fds);
  return 0;
#else
  int drm_kind = export_sf ? NV_DRM_FD_SYNCFILE : NV_DRM_FD_SYNCOBJ;
  int fd = file_drm_install(p, drm_kind, priv);
  if (fd < 0) {
    nv_sync_fd_release(0, priv);
    return fd;
  }
  *fd_out = fd;
  return 0;
#endif
}

int nv_sync_ioctl_fd_to_handle(struct process *p, struct nv_syncobj_table *t,
                               int fd, uint32_t flags, uint64_t point,
                               uint32_t *handle_out) {
  if (!t || !handle_out) return -EINVAL;
  int import_sf = (flags & NV_DRM_SYNCOBJ_FD_TO_HANDLE_IMPORT_SYNC_FILE) != 0;
  struct nv_sync_fd_priv *priv = 0;

#ifdef NV_HOST_TEST
  (void)p;
  if (fd < HOST_SYNC_FD_BASE || fd >= HOST_SYNC_FD_BASE + NV_SYNC_FD_MAX)
    return -EBADF;
  priv = &g_sync_fds[fd - HOST_SYNC_FD_BASE];
  if (!priv->in_use) return -EBADF;
#else
  int fkind = 0;
  priv = (struct nv_sync_fd_priv *)file_drm_priv(p, fd, &fkind);
  if (!priv || (fkind != NV_DRM_FD_SYNCFILE && fkind != NV_DRM_FD_SYNCOBJ) ||
      !priv->in_use)
    return -EINVAL;
#endif

  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  if (import_sf) {
    struct nv_syncobj_entry *dst = syncobj_lookup_locked(t, *handle_out);
    if (!dst) {
      spinlock_release_irqrestore(&g_obj_lock, fl);
      return -ENOENT;
    }
    int rc = 0;
    if (point == 0) {
      if (dst->fence_idx > 0) fence_put_locked(dst->fence_idx);
      dst->fence_idx = 0;
      dst->sw_signaled = priv->sw_signaled;
      if (!priv->sw_signaled && priv->fence_idx > 0) {
        dst->fence_idx = priv->fence_idx;
        fence_get_locked(priv->fence_idx);
      }
    } else {
      dst->is_timeline = 1;
      if (priv->sw_signaled || (priv->fence_idx > 0 && fence_signaled_locked(priv->fence_idx)))
        rc = tl_signal_sw_locked(dst, point);
      else if (priv->fence_idx > 0)
        rc = tl_insert_locked(dst, point, priv->fence_idx);
    }
    uint32_t dst_sidx = t->handles[*handle_out - 1];
    spinlock_release_irqrestore(&g_obj_lock, fl);
    waiters_wake_syncobj(dst_sidx, 0);
    return rc;
  }

  /* Import syncobj fd as a new client handle sharing the underlying syncobj. */
  if (priv->kind != NV_SYNC_FD_KIND_SYNCOBJ || !priv->syncobj_idx) {
    spinlock_release_irqrestore(&g_obj_lock, fl);
    return -EINVAL;
  }
  int free_h = -1;
  for (uint32_t i = 0; i < NV_SYNCOBJ_MAX; i++) {
    if (t->handles[i] == 0) { free_h = (int)i; break; }
  }
  if (free_h < 0) {
    spinlock_release_irqrestore(&g_obj_lock, fl);
    return -ENOSPC;
  }
  g_syncobjs[priv->syncobj_idx].refs++;
  t->handles[free_h] = priv->syncobj_idx;
  *handle_out = (uint32_t)(free_h + 1);
  spinlock_release_irqrestore(&g_obj_lock, fl);
  return 0;
}

int nv_sync_create_signaled_syncfile_fd(struct process *p, int *fd_out) {
  if (!fd_out) return -EINVAL;
  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  struct nv_sync_fd_priv *priv = sync_fd_alloc_locked(NV_SYNC_FD_KIND_SYNCFILE);
  if (!priv) {
    spinlock_release_irqrestore(&g_obj_lock, fl);
    return -ENOSPC;
  }
  priv->sw_signaled = 1;
  spinlock_release_irqrestore(&g_obj_lock, fl);

#ifdef NV_HOST_TEST
  (void)p;
  *fd_out = HOST_SYNC_FD_BASE + (int)(priv - g_sync_fds);
  return 0;
#else
  int fd = file_drm_install(p, NV_DRM_FD_SYNCFILE, priv);
  if (fd < 0) {
    nv_sync_fd_release(0, priv);
    return fd;
  }
  *fd_out = fd;
  return 0;
#endif
}

int nv_sync_is_valid_syncfile_fd(struct process *p, int fd) {
#ifdef NV_HOST_TEST
  (void)p;
  if (fd < HOST_SYNC_FD_BASE || fd >= HOST_SYNC_FD_BASE + NV_SYNC_FD_MAX)
    return 0;
  struct nv_sync_fd_priv *priv = &g_sync_fds[fd - HOST_SYNC_FD_BASE];
  return (priv->in_use && priv->kind == NV_SYNC_FD_KIND_SYNCFILE) ? 1 : 0;
#else
  int fkind = 0;
  struct nv_sync_fd_priv *priv =
      (struct nv_sync_fd_priv *)file_drm_priv(p, fd, &fkind);
  return (priv && fkind == NV_DRM_FD_SYNCFILE && priv->in_use) ? 1 : 0;
#endif
}

void nv_sync_fd_release(int kind, void *p_priv) {
  (void)kind;
  struct nv_sync_fd_priv *priv = (struct nv_sync_fd_priv *)p_priv;
  if (!priv || !priv->in_use) return;
  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  if (priv->kind == NV_SYNC_FD_KIND_SYNCOBJ && priv->syncobj_idx)
    syncobj_put_locked(priv->syncobj_idx);
  else if (priv->kind == NV_SYNC_FD_KIND_SYNCFILE && priv->fence_idx > 0)
    fence_put_locked(priv->fence_idx);
  sync_zero(priv, sizeof(*priv));
  if (g_sync_fd_live > 0U)
    __atomic_sub_fetch(&g_sync_fd_live, 1U, __ATOMIC_RELAXED);
  spinlock_release_irqrestore(&g_obj_lock, fl);
}

void nv_sync_fd_poll(int kind, void *p_priv, int *r, int *w, int *e) {
  (void)kind;
  if (r) *r = 0;
  if (w) *w = 0;
  if (e) *e = 0;
  struct nv_sync_fd_priv *priv = (struct nv_sync_fd_priv *)p_priv;
  if (!priv || !priv->in_use) return;

  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  int ready = 0;
  if (priv->kind == NV_SYNC_FD_KIND_SYNCFILE) {
    ready = priv->sw_signaled ||
            (priv->fence_idx > 0 && fence_signaled_locked(priv->fence_idx));
  } else if (priv->kind == NV_SYNC_FD_KIND_SYNCOBJ && priv->syncobj_idx) {
    struct nv_syncobj_entry *so = &g_syncobjs[priv->syncobj_idx];
    ready = so->sw_signaled ||
            (so->fence_idx > 0 && fence_signaled_locked(so->fence_idx));
  }
  spinlock_release_irqrestore(&g_obj_lock, fl);
  if (ready && r) *r = 1;
}

/* ---- Per-BO DMA-BUF Fence Slot Operations -------------------------------- */

uint32_t nv_sync_bo_fence_live_count(void) {
  return __atomic_load_n(&g_bo_fence_live, __ATOMIC_ACQUIRE);
}

static int bo_slot_is_signaled_locked(int16_t *slot) {
  if (!slot)
    return 1;
  int32_t fidx = (int32_t)*slot;
  if (fidx <= 0)
    return 1;
  if (fidx >= NV_FENCE_POOL_MAX || !g_fences[fidx].in_use ||
      fence_signaled_locked(fidx)) {
    if (fidx < NV_FENCE_POOL_MAX && g_fences[fidx].in_use)
      fence_put_locked(fidx);
    __atomic_store_n(slot, (int16_t)0, __ATOMIC_RELEASE);
    if (g_bo_fence_live > 0U)
      __atomic_sub_fetch(&g_bo_fence_live, 1U, __ATOMIC_RELAXED);
    return 1;
  }
  return 0;
}

static int bo_slot_check_hint_locked(int16_t *write_slot, int16_t *read_slot,
                                     int wait_read,
                                     struct sync_wait_hint *hint) {
  if (hint)
    sync_zero(hint, sizeof(*hint));
  int32_t fidx = 0;
  if (!bo_slot_is_signaled_locked(write_slot))
    fidx = (int32_t)*write_slot;
  else if (wait_read && !bo_slot_is_signaled_locked(read_slot))
    fidx = (int32_t)*read_slot;
  if (fidx <= 0)
    return 1;
  int32_t unsig = fence_first_unsig_locked(fidx);
  if (hint && unsig > 0 && unsig < NV_FENCE_POOL_MAX && g_fences[unsig].in_use &&
      g_fences[unsig].is_hw) {
    hint->syncobj_idx = 0U;
    hint->sem_slot = g_fences[unsig].sem_slot;
    hint->sem_target = g_fences[unsig].sem_target;
    hint->wake_on_attach = 0U;
  }
  return 0;
}

int nv_sync_fence_slot_import(struct process *p, int syncfile_fd,
                              int16_t *fence_slot) {
  if (!fence_slot)
    return -EINVAL;
  struct nv_sync_fd_priv *priv = 0;
#ifdef NV_HOST_TEST
  (void)p;
  if (syncfile_fd < HOST_SYNC_FD_BASE ||
      syncfile_fd >= HOST_SYNC_FD_BASE + NV_SYNC_FD_MAX)
    return -EINVAL;
  priv = &g_sync_fds[syncfile_fd - HOST_SYNC_FD_BASE];
#else
  int fkind = 0;
  priv = (struct nv_sync_fd_priv *)file_drm_priv(p, syncfile_fd, &fkind);
  if (!priv || fkind != NV_DRM_FD_SYNCFILE)
    return -EINVAL;
#endif

  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  if (!priv->in_use || priv->kind != NV_SYNC_FD_KIND_SYNCFILE) {
    spinlock_release_irqrestore(&g_obj_lock, fl);
    return -EINVAL;
  }
  int32_t new_fidx = 0;
  if (!priv->sw_signaled && priv->fence_idx > 0 &&
      priv->fence_idx < NV_FENCE_POOL_MAX &&
      !fence_signaled_locked(priv->fence_idx)) {
    new_fidx = priv->fence_idx;
    fence_get_locked(new_fidx);
  }
  int32_t old_fidx = (int32_t)*fence_slot;
  __atomic_store_n(fence_slot, (int16_t)new_fidx, __ATOMIC_RELEASE);
  if (old_fidx > 0) {
    fence_put_locked(old_fidx);
    if (new_fidx == 0 && g_bo_fence_live > 0U)
      __atomic_sub_fetch(&g_bo_fence_live, 1U, __ATOMIC_RELAXED);
  } else if (new_fidx > 0) {
    __atomic_add_fetch(&g_bo_fence_live, 1U, __ATOMIC_RELAXED);
  }
  spinlock_release_irqrestore(&g_obj_lock, fl);

  if (old_fidx > 0 && new_fidx == 0)
    waiters_wake_all();
  return 0;
}

int nv_sync_fence_slot_export(struct process *p, int16_t *write_slot,
                              int16_t *read_slot, int include_read,
                              int *fd_out) {
  if (!fd_out)
    return -EINVAL;
  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  int w_sig = bo_slot_is_signaled_locked(write_slot);
  int r_sig = include_read ? bo_slot_is_signaled_locked(read_slot) : 1;
  int32_t chosen = (!w_sig && write_slot) ? (int32_t)*write_slot
                                          : ((!r_sig && read_slot) ? (int32_t)*read_slot : 0);
  struct nv_sync_fd_priv *priv = sync_fd_alloc_locked(NV_SYNC_FD_KIND_SYNCFILE);
  if (!priv) {
    spinlock_release_irqrestore(&g_obj_lock, fl);
    return -ENOSPC;
  }
  if (chosen > 0) {
    priv->fence_idx = chosen;
    fence_get_locked(chosen);
  } else {
    priv->sw_signaled = 1;
  }
  spinlock_release_irqrestore(&g_obj_lock, fl);

#ifdef NV_HOST_TEST
  (void)p;
  *fd_out = HOST_SYNC_FD_BASE + (int)(priv - g_sync_fds);
  return 0;
#else
  int fd = file_drm_install(p, NV_DRM_FD_SYNCFILE, priv);
  if (fd < 0) {
    nv_sync_fd_release(0, priv);
    return fd;
  }
  *fd_out = fd;
  return 0;
#endif
}

int nv_sync_fence_slot_is_signaled(int16_t *write_slot, int16_t *read_slot,
                                   int check_read) {
  int w_zero = (!write_slot || __atomic_load_n(write_slot, __ATOMIC_ACQUIRE) <= 0);
  int r_zero = (!check_read || !read_slot ||
                __atomic_load_n(read_slot, __ATOMIC_ACQUIRE) <= 0);
  if (w_zero && r_zero)
    return 1;

  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  int ready = bo_slot_is_signaled_locked(write_slot);
  if (ready && check_read)
    ready = bo_slot_is_signaled_locked(read_slot);
  spinlock_release_irqrestore(&g_obj_lock, fl);
  return ready;
}

int nv_sync_fence_slot_wait(struct process *p, int16_t *write_slot,
                            int16_t *read_slot, int wait_read,
                            uint64_t timeout_us) {
  if (nv_sync_fence_slot_is_signaled(write_slot, read_slot, wait_read)) {
#ifndef NV_HOST_TEST
    if (p)
      wait_state_clear(p->pid);
#endif
    return 0;
  }

  struct sync_wait_hint hint;
  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  int done = bo_slot_check_hint_locked(write_slot, read_slot, wait_read, &hint);
  spinlock_release_irqrestore(&g_obj_lock, fl);
  if (done) {
#ifndef NV_HOST_TEST
    if (p)
      wait_state_clear(p->pid);
#endif
    return 0;
  }

#ifdef NV_HOST_TEST
  (void)p;
  (void)hint;
  if (timeout_us == 0ULL)
    return -ETIME;
  uint64_t start_ns = host_now_ns();
  uint64_t limit_ns = timeout_us * NV_SYNC_NS_PER_US;
  while (host_now_ns() - start_ns < limit_ns) {
    if (nv_sync_fence_slot_is_signaled(write_slot, read_slot, wait_read))
      return 0;
  }
  return -ETIME;
#else
  int pid = p ? p->pid : 0;
  uint64_t now_us = timer_get_us();
  if (timeout_us == 0ULL) {
    wait_state_clear(pid);
    return -ETIME;
  }

  int is_restart = 0;
  uint64_t elapsed_us = 0;
  /* Negative key separates DMA-BUF waits from positive SYNCOBJ_WAIT deadlines. */
  int64_t wait_key = -(int64_t)timeout_us - 1LL;
  wait_state_enter(pid, wait_key, now_us, &is_restart, &elapsed_us);
  if (elapsed_us >= timeout_us) {
    wait_state_clear(pid);
    return -ETIME;
  }
  uint64_t dl_us = now_us + (timeout_us - elapsed_us);

  if (!is_restart && hint.sem_slot != 0U) {
    uint64_t spin_until = now_us + SYNC_WAIT_KICK_POLL_US;
    if (dl_us < spin_until)
      spin_until = dl_us;
    while (timer_get_us() < spin_until) {
      if (nv_sync_read_sem(hint.sem_slot) >= hint.sem_target) {
        if (nv_sync_fence_slot_is_signaled(write_slot, read_slot, wait_read)) {
          wait_state_clear(pid);
          return 0;
        }
        break;
      }
      for (int k = 0; k < SYNC_POLL_PAUSE_ITERS; k++)
        __asm__ volatile("pause");
      {
        extern void vm_arch_tlb_poll(void);
        vm_arch_tlb_poll();
      }
    }
    now_us = timer_get_us();
    if (now_us >= dl_us) {
      wait_state_clear(pid);
      return -ETIME;
    }
  }

  waiter_add(pid, &hint);
  struct sync_wait_hint hint2;
  fl = spinlock_acquire_irqsave(&g_obj_lock);
  done = bo_slot_check_hint_locked(write_slot, read_slot, wait_read, &hint2);
  spinlock_release_irqrestore(&g_obj_lock, fl);
  if (done) {
    waiter_del(pid);
    wait_state_clear(pid);
    return 0;
  }
  if (hint2.sem_slot != hint.sem_slot || hint2.sem_target != hint.sem_target) {
    waiter_add(pid, &hint2);
    if (hint2.sem_slot != 0U &&
        nv_sync_read_sem(hint2.sem_slot) >= hint2.sem_target) {
      if (nv_sync_fence_slot_is_signaled(write_slot, read_slot, wait_read)) {
        waiter_del(pid);
        wait_state_clear(pid);
        return 0;
      }
    }
  }

  if (p) {
    uint64_t wake_us = timer_get_us() + SYNC_WAIT_PARK_WAKE_US;
    if (dl_us < wake_us)
      wake_us = dl_us;
    uint64_t pfl = spinlock_acquire_irqsave(&proc_lock);
    if (process_park_ok_locked(p)) {
      proc_set_deadline_us(p, wake_us);
      p->state = PROC_STATE_BLOCKED;
    }
    spinlock_release_irqrestore(&proc_lock, pfl);
  }
  return NV_DRM_PARKED;
#endif
}

void nv_sync_fence_slot_clear(int16_t *fence_slot) {
  if (!fence_slot || __atomic_load_n(fence_slot, __ATOMIC_ACQUIRE) <= 0)
    return;
  uint64_t fl = spinlock_acquire_irqsave(&g_obj_lock);
  int32_t old = (int32_t)*fence_slot;
  if (old > 0) {
    __atomic_store_n(fence_slot, (int16_t)0, __ATOMIC_RELEASE);
    fence_put_locked(old);
    if (g_bo_fence_live > 0U)
      __atomic_sub_fetch(&g_bo_fence_live, 1U, __ATOMIC_RELAXED);
  }
  spinlock_release_irqrestore(&g_obj_lock, fl);
}

/* ---- Parkable Multi-Semaphore Channel Drain (Synchronous VM_BIND UNMAP) -- */

static uint32_t drain_first_pending(const uint32_t *slots,
                                    const uint64_t *targets,
                                    uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    uint32_t s = slots[i];
    uint64_t t = targets[i];
    if (s != 0U && s < NV_SYNC_SEM_SLOTS && t != 0ULL &&
        nv_sync_read_sem(s) < t)
      return i;
  }
  return count;
}

#ifndef NV_HOST_TEST
static constexpr int MAX_SYNC_DRAINERS = 16;

struct sync_drain_state {
  int      pid;
  uint64_t start_us;
  uint64_t last_seen_us;
  uint32_t count;
  uint32_t slots[NV_SYNC_DRAIN_MAX];
  uint64_t targets[NV_SYNC_DRAIN_MAX];
};

static struct sync_drain_state g_drain_states[MAX_SYNC_DRAINERS];
static uint32_t g_drain_state_active = 0;

static void drain_state_clear(int pid) {
  if (pid <= 0 || __atomic_load_n(&g_drain_state_active, __ATOMIC_RELAXED) == 0U)
    return;
  uint64_t fl = spinlock_acquire_irqsave(&g_waiter_lock);
  for (int i = 0; i < MAX_SYNC_DRAINERS; i++) {
    if (g_drain_states[i].pid == pid) {
      sync_zero(&g_drain_states[i], sizeof(g_drain_states[i]));
      if (g_drain_state_active > 0U)
        __atomic_sub_fetch(&g_drain_state_active, 1U, __ATOMIC_RELAXED);
    }
  }
  /* Always purge any parked waiter entry for `pid` on drain completion or
   * timeout (e.g. timer-driven wakeup on sig_count == 0 or 2 s -ETIME). */
  if (__atomic_load_n(&g_waiter_count, __ATOMIC_ACQUIRE) > 0U) {
    for (int i = 0; i < MAX_SYNC_WAITERS; i++) {
      if (g_waiters[i].pid == pid) {
        sync_zero(&g_waiters[i], sizeof(g_waiters[i]));
        if (g_waiter_count > 0U)
          __atomic_sub_fetch(&g_waiter_count, 1U, __ATOMIC_RELEASE);
      }
    }
  }
  spinlock_release_irqrestore(&g_waiter_lock, fl);
}

/*
 * Latch the caller's initial (slot, target) snapshot across NV_DRM_PARKED
 * restarts so continuous multi-threaded submission on the client's channels
 * cannot starve a synchronous VM_BIND(OP_UNMAP) drain.
 */
static void drain_state_enter(int pid, uint64_t now_us,
                              const uint32_t *in_slots,
                              const uint64_t *in_targets, uint32_t in_cnt,
                              int *is_restart_out, uint64_t *elapsed_us_out,
                              uint32_t *out_slots, uint64_t *out_targets,
                              uint32_t *out_cnt) {
  *is_restart_out = 0;
  *elapsed_us_out = 0;
  *out_cnt = in_cnt;
  for (uint32_t i = 0; i < in_cnt; i++) {
    out_slots[i] = in_slots[i];
    out_targets[i] = in_targets[i];
  }
  if (pid <= 0)
    return;

  uint64_t fl = spinlock_acquire_irqsave(&g_waiter_lock);
  int match = -1, free_i = -1, oldest = 0;
  for (int i = 0; i < MAX_SYNC_DRAINERS; i++) {
    if (g_drain_states[i].pid == pid) {
      match = i;
      break;
    }
    if (g_drain_states[i].pid == 0 && free_i < 0)
      free_i = i;
    if (g_drain_states[i].last_seen_us < g_drain_states[oldest].last_seen_us)
      oldest = i;
  }

  if (match >= 0) {
    struct sync_drain_state *st = &g_drain_states[match];
    if (now_us >= st->last_seen_us &&
        (now_us - st->last_seen_us) < SYNC_WAIT_RESTART_WINDOW_US) {
      st->last_seen_us = now_us;
      *is_restart_out = 1;
      *elapsed_us_out = now_us - st->start_us;
      *out_cnt = st->count;
      for (uint32_t i = 0; i < st->count; i++) {
        out_slots[i] = st->slots[i];
        out_targets[i] = st->targets[i];
      }
      spinlock_release_irqrestore(&g_waiter_lock, fl);
      return;
    }
    free_i = match;
  }

  if (free_i < 0)
    free_i = oldest;
  if (g_drain_states[free_i].pid == 0)
    __atomic_add_fetch(&g_drain_state_active, 1U, __ATOMIC_RELAXED);
  struct sync_drain_state *dst = &g_drain_states[free_i];
  dst->pid = pid;
  dst->start_us = now_us;
  dst->last_seen_us = now_us;
  dst->count = in_cnt;
  for (uint32_t i = 0; i < in_cnt; i++) {
    dst->slots[i] = in_slots[i];
    dst->targets[i] = in_targets[i];
  }
  spinlock_release_irqrestore(&g_waiter_lock, fl);
}
#endif

/*
 * Wait until every (slots[i], targets[i]) hardware semaphore reaches its
 * target using HobbyOS's NV_DRM_PARKED restartable-syscall mechanism. Passing
 * count == 0 clears any leftover drain state for `p` and returns 0.
 */
int nv_sync_wait_sems_parked(struct process *p, const uint32_t *slots,
                             const uint64_t *targets, uint32_t count,
                             uint64_t timeout_us) {
  if (count > NV_SYNC_DRAIN_MAX)
    return -EINVAL;
  if (count > 0U && (!slots || !targets))
    return -EINVAL;

#ifdef NV_HOST_TEST
  (void)p;
  if (count == 0U || drain_first_pending(slots, targets, count) == count)
    return 0;
  if (timeout_us == 0ULL)
    return -ETIME;
  uint64_t start_ns = host_now_ns();
  uint64_t limit_ns = timeout_us * NV_SYNC_NS_PER_US;
  while (host_now_ns() - start_ns < limit_ns) {
    if (drain_first_pending(slots, targets, count) == count)
      return 0;
  }
  return -ETIME;
#else
  int pid = p ? p->pid : 0;
  if (count == 0U) {
    drain_state_clear(pid);
    return 0;
  }
  if ((pid <= 0 || __atomic_load_n(&g_drain_state_active, __ATOMIC_RELAXED) == 0U) &&
      drain_first_pending(slots, targets, count) == count)
    return 0;

  uint64_t now_us = timer_get_us();
  if (timeout_us == 0ULL) {
    drain_state_clear(pid);
    return (drain_first_pending(slots, targets, count) == count) ? 0 : -ETIME;
  }

  uint32_t snap_slots[NV_SYNC_DRAIN_MAX];
  uint64_t snap_targets[NV_SYNC_DRAIN_MAX];
  uint32_t snap_cnt = 0;
  int is_restart = 0;
  uint64_t elapsed_us = 0;
  drain_state_enter(pid, now_us, slots, targets, count, &is_restart,
                    &elapsed_us, snap_slots, snap_targets, &snap_cnt);

  uint32_t first = drain_first_pending(snap_slots, snap_targets, snap_cnt);
  if (first == snap_cnt) {
    drain_state_clear(pid);
    return 0;
  }
  if (elapsed_us >= timeout_us) {
    drain_state_clear(pid);
    return -ETIME;
  }
  uint64_t dl_us = now_us + (timeout_us - elapsed_us);

  if (!is_restart) {
    uint64_t spin_until = now_us + SYNC_WAIT_KICK_POLL_US;
    if (dl_us < spin_until)
      spin_until = dl_us;
    while (timer_get_us() < spin_until) {
      if (nv_sync_read_sem(snap_slots[first]) >= snap_targets[first]) {
        first = drain_first_pending(snap_slots, snap_targets, snap_cnt);
        if (first == snap_cnt) {
          drain_state_clear(pid);
          return 0;
        }
      }
      for (int k = 0; k < SYNC_POLL_PAUSE_ITERS; k++)
        __asm__ volatile("pause");
      {
        extern void vm_arch_tlb_poll(void);
        vm_arch_tlb_poll();
      }
    }
    now_us = timer_get_us();
    if (now_us >= dl_us) {
      drain_state_clear(pid);
      return -ETIME;
    }
  }

  /* Sentinel syncobj_idx == NV_SYNCOBJ_POOL_MAX suppresses unrelated syncobj
   * wakeups while letting MSI wakeups match on (sem_slot, sem_target). */
  struct sync_wait_hint hint = {
    .syncobj_idx = NV_SYNCOBJ_POOL_MAX,
    .sem_slot = snap_slots[first],
    .sem_target = snap_targets[first],
    .wake_on_attach = 0U,
  };
  waiter_add(pid, &hint);

  uint32_t first2 = drain_first_pending(snap_slots, snap_targets, snap_cnt);
  if (first2 == snap_cnt) {
    drain_state_clear(pid);
    return 0;
  }
  if (first2 != first) {
    hint.sem_slot = snap_slots[first2];
    hint.sem_target = snap_targets[first2];
    waiter_add(pid, &hint);
    if (drain_first_pending(snap_slots, snap_targets, snap_cnt) == snap_cnt) {
      drain_state_clear(pid);
      return 0;
    }
  }

  if (p) {
    uint64_t wake_us = timer_get_us() + SYNC_WAIT_PARK_WAKE_US;
    if (dl_us < wake_us)
      wake_us = dl_us;
    uint64_t pfl = spinlock_acquire_irqsave(&proc_lock);
    if (process_park_ok_locked(p)) {
      proc_set_deadline_us(p, wake_us);
      p->state = PROC_STATE_BLOCKED;
    }
    spinlock_release_irqrestore(&proc_lock, pfl);
  }
  return NV_DRM_PARKED;
#endif
}

uint32_t nv_sync_waiter_live_count(void) {
#ifdef NV_HOST_TEST
  return 0U;
#else
  return __atomic_load_n(&g_waiter_count, __ATOMIC_ACQUIRE);
#endif
}

#ifdef NV_HOST_TEST
void nv_sync_host_close_fd(int fd) {
  if (fd < HOST_SYNC_FD_BASE || fd >= HOST_SYNC_FD_BASE + NV_SYNC_FD_MAX)
    return;
  nv_sync_fd_release(0, &g_sync_fds[fd - HOST_SYNC_FD_BASE]);
}

void nv_sync_host_poll_fd(int fd, int *r, int *w, int *e) {
  if (r) *r = 0;
  if (w) *w = 0;
  if (e) *e = 0;
  if (fd < HOST_SYNC_FD_BASE || fd >= HOST_SYNC_FD_BASE + NV_SYNC_FD_MAX)
    return;
  nv_sync_fd_poll(0, &g_sync_fds[fd - HOST_SYNC_FD_BASE], r, w, e);
}
#endif

#endif /* __x86_64__ || NV_HOST_TEST */
