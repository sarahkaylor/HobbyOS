/*
 * P2 (docs/browser/p2-vm-design.md section 1): address-space objects and
 * the region list.  This file is the arch-independent half; the page
 * tables themselves live in arch/{arm,x64}/mmu.c behind the vm_arch_*
 * primitives declared in vm.h.
 *
 * Lock order (sections 2.2/5.5): proc_lock -> vm_lock -> frame_lock.
 * Region/AS metadata mutators are single-writer by protocol: the loader
 * (pre-scheduler), the teardown paths (under proc_lock) and the fault
 * path (proc_lock) are the only callers; vm.c itself never takes
 * proc_lock so a caller may hold it.
 */
#include "vm.h"
#include "arch/cpu.h" /* cpu_relax(): pause on x64, yield on arm */

#include <stdint.h>

#include "blk_cache.h"
#include "console.h" /* CONS_D_PUB gate for periodic [PUBS] summary rows */
#include "errno.h"
#include "fat16.h" /* L9 (pagein): positional lazy-IMAGE page fill */
#include "file_obj.h"
#include "nv_drm.h" /* so-vm lane A: VM_OBJ_FILE page cache */
#include "fb_mmap.h"  /* GB-025 / M3: /dev/fb0 mmap translation */
#include "frame.h"
#include "fs.h" /* P2.4 (S4): memfd object lookup for fd-backed mmap */
#include "kline.h" /* GB-216: one-write [ASCLONE]/[AS-TD] records */
#include "lock.h"
#include "mmu.h" /* Portable swap PTE helpers & vm_arch_* extensions */
#include "nfs.h" /* L54: VM_OBJ_NFS page source */
#include "ext2_obj.h" /* cp/ext2b: VM_OBJ_EXT2 page source */
#include "page_cache.h" /* Unified VFS + VM Page Cache */
#include "process.h"
#include "swap.h" /* Portable page-file / swap backing */
#include "virtio_gpu.h" /* GB-025 / M3: the scanout framebuffer address */
#include "vdisplay.h"   /* L84: a hosted process maps its private surface */
#include "vm_pfstat.h" /* H7-fault: [PF*] fault-cost rows */

extern void uart_puts(const char *s);
extern void print_int(int v);
extern void uart_print_hex(uint64_t v);

/* w5 (iv): how many consecutive present-but-faulting retries on the SAME
   VA before vm_handle_fault treats the fault as real and kills.  The
   prefetch race describes a microsecond window; 4 is generous headroom. */
#define FAULT_RETRY_MAX 4

/* L9 (prefetch): the background loader's kernel-task plumbing (the same
   externs the other kernel-task callers use, e.g. trap.c / virtio_blk.c). */
extern uint32_t get_cpuid(void);
extern uint64_t timer_get_ms(void);
extern volatile uint64_t cpu_heartbeat_ms[];
extern void kernel_exit(void);
extern int process_create_kernel_nowait(void (*entry)(void *), void *arg);

#define VM_REGION_INIT_CAP 16
/* L55: 1024 was not enough for RimWorld's def loader.  It maps ~1,209
 * Data/**\/*.xml files, each `MemoryMappedFile.CreateViewAccessor` its own
 * private region, on top of the heap, stacks, ~60 DSO segments and Mono's JIT
 * chunks.  The 1025th insert made region_grow() refuse, vm_region_insert()
 * return non-zero, and vm_mmap answer -ENOMEM: measured `[LCOMPAT] mmap fail
 * ... -> -12` for 8 XMLs and 18-20 `IOException: Could not map file` per run.
 *
 * L81: 2048 was not enough for WORLD GENERATION.  The game reaches 2003
 * regions by the time its front-end is done (mostly Mono code-manager guard
 * pages: a 3-page MAP_FIXED PROT_NONE per JIT chunk), and the first seconds
 * of planet generation push it past 2048.  Measured: `[THRS] ... regs=2003`,
 * then `[MR] FAIL pid=110 len=0x3000 base=0x114CA35000 blk=none` and the
 * abort in Boehm's GC ("mmap(PROT_NONE) failed", SIGABRT).  16384 keeps the
 * 3-page-per-chunk shape for ~14k more chunks; the array is allocated ONCE
 * at the first growth (below), when the AS has 16 regions and memory is
 * free, so the late-run contiguity that this array needs is not asked for
 * after the heap has fragmented.  16384 * 40 B = 640 KiB (160 frames). */
#define VM_REGION_MAX_CAP 16384
#define VM_REGION_GROW_STEP 64

static spinlock_t vm_lock;

/* H7-fault (docs/cp-fault.md §2): every vm_lock pair in this file goes through
 * these two, so [PFL] can name the line that waited or held longest (vml=) and
 * charge a fault its own wait and hold (lw=/lh=).  Two rdtsc per pair on
 * x86_64; plain lock calls elsewhere.  always_inline keeps the spinlock's own
 * call-site bookkeeping (lock audit, held-lock table) pointing at the caller. */
/* H7-fault: console rows are never printed under vm_lock.  A row costs a
 * trapped port write per byte and waits for the console wire, so a [PUB] /
 * [PUBS] row printed by a fault held the lock every other faulting CPU spins
 * on for 4-15 ms.  vm_row() parks the row in this CPU's record while the
 * lock is held; vm_lock_rel() prints it after the release.  (vm_lock is not
 * recursive, so "held on this CPU" is one flag; IRQs are off while it is.) */
struct vm_lkcpu {
  int held;
  int npend;
  struct kline pend[2];
} __attribute__((aligned(64)));
static struct vm_lkcpu vm_lk_pc[MAX_CPUS];
static void vm_row(struct kline *kl) {
  uint32_t c = get_cpuid();
  if (c < MAX_CPUS && vm_lk_pc[c].held) {
    if (vm_lk_pc[c].npend < 2)
      vm_lk_pc[c].pend[vm_lk_pc[c].npend++] = *kl;
    return; /* a third row in one hold is dropped (diagnostics only) */
  }
  kl_emit(kl);
}

static inline __attribute__((always_inline)) uint64_t vm_lock_acq(int site) {
#if defined(__x86_64__)
  uint64_t t = pf_tsc();
  uint64_t fl = spinlock_acquire_irqsave(&vm_lock);
  pfstat_lock_acquired(t, site);
#else
  (void)site;
  uint64_t fl = spinlock_acquire_irqsave(&vm_lock);
#endif
  uint32_t c = get_cpuid();
  if (c < MAX_CPUS)
    vm_lk_pc[c].held = 1;
  return fl;
}
/* The rare release that has rows to print (kept out of line: the copies
   would otherwise sit in the stack frame of every vm_lock user). */
static __attribute__((noinline)) void vm_lock_rel_rows(uint64_t fl,
                                                       struct vm_lkcpu *lc) {
  struct kline pend[2];
  int np = lc->npend;
  for (int i = 0; i < np; i++)
    pend[i] = lc->pend[i];
  lc->npend = 0;
  pfstat_lock_releasing();
  spinlock_release_irqrestore(&vm_lock, fl);
  for (int i = 0; i < np; i++)
    kl_emit(&pend[i]);
}
static inline __attribute__((always_inline)) void vm_lock_rel(uint64_t fl) {
  uint32_t c = get_cpuid();
  if (c < MAX_CPUS) {
    struct vm_lkcpu *lc = &vm_lk_pc[c];
    lc->held = 0;
    if (lc->npend) {
      vm_lock_rel_rows(fl, lc);
      return;
    }
  }
  pfstat_lock_releasing();
  spinlock_release_irqrestore(&vm_lock, fl);
}

int vm_lock_is_held_by_cpu(void) {
  uint32_t c = get_cpuid();
  if (c >= MAX_CPUS)
    return 0;
  return __atomic_load_n(&vm_lk_pc[c].held, __ATOMIC_RELAXED) != 0;
}

/* Forward declarations for swap/reclaim helpers defined later in vm.c. */
static int vm_reclaim_pages_skip(uint64_t target_frames, int allow_io,
                                 int allow_oom, struct addr_space *skip_as,
                                 uint64_t skip_va);
static int vm_swapin_page(struct process *grp, struct addr_space *as,
                          uint64_t a, uint32_t slot, int allow_oom);
static void vm_swap_collect_free_cb(void *ctx, uint64_t swap_pte);
static uint64_t vm_pagein_unpark_n(uint64_t max_frames);

/* H7-fault (docs/cp-fault.md §4): ZEROED FRAMES ARE MADE BEFORE vm_lock.
 *
 * The fault paths took a frame and zeroed it while holding vm_lock -- the one
 * irqsave lock every fault of every address space takes.  A zero is ~0.2 us
 * on guest RAM the host has already backed, but the frame allocator walks
 * the pool forwards, so a streaming game keeps touching guest RAM the host
 * has never backed: that first store faults on the HOST (a THP allocation
 * and zero of 2 MiB, or a compaction stall, docs/cp-fork.md §2), measured
 * at 80 us to milliseconds, and every other faulting CPU spins behind it
 * with interrupts off.  Each CPU now keeps VM_ZSTASH zeroed frames, topped
 * up at the start of a fault or a touch with no lock held; the locked paths
 * take one from the stash and fall back to frame_alloc_zeroed() only when it
 * is empty (a thread that migrated, a burst deeper than the stash).  x86_64
 * only (the Linux ABI); ARM keeps the inline zero. */
#if defined(__x86_64__)
#define VM_ZSTASH 4
struct vm_zstash {
  uint64_t fr[VM_ZSTASH];
  int n;
} __attribute__((aligned(64)));
static struct vm_zstash vm_zs[MAX_CPUS];
static inline uint64_t vm_zs_irqoff(void) {
  uint64_t f;
  __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(f) : : "memory");
  return f;
}
static inline void vm_zs_irqrestore(uint64_t f) {
  __asm__ volatile("push %0\n\tpopfq" : : "r"(f) : "memory", "cc");
}
/* H7-fault round 2 (H7-07, H7-01's rest): THE FIRST TOUCH HAPPENS OFF THE
 * FAULTING THREAD.
 *
 * The stash moved the zero out of vm_lock, but a fault still zeroed its
 * frame itself, and in a P9 guest that store is a host page fault: 7 us on
 * average, 2-200 ms when the host is short of memory (linux_probe_pfpar).
 * A #PF runs with interrupts off, so for that long the CPU also cannot take
 * a TLB-shootdown IPI: linux_probe_shootwait's late targets were inside a
 * fault (slow_infault=69 of 56 slow acks), and every other CPU's munmap /
 * mprotect / COW waited for them.  A kernel task, vmzero, keeps a pool of
 * VM_ZP_N zeroed frames (64 MiB) topped up -- recently freed frames first
 * (the warm LIFO), so mostly cheap zeroes -- and the stash takes from the
 * pool before zeroing inline.  The task is not part of any address space,
 * so no shootdown ever waits for it; it gives the CPU back after every
 * batch (and, when the pool is full, after every interrupt) and exits like
 * the ext2 flusher once nothing else is alive.  Pool frames
 * count as free (frame_parked). */
#define VM_ZP_N 16384
#define VM_ZP_BATCH 32    /* frames per turn: a few host faults, then yield */
#define VM_ZP_TURN_US 200 /* ... or this long, whichever comes first */
#define VM_ZP_NAP_MS 5    /* idle: off the run queue this long */
static uint64_t vm_zp[VM_ZP_N];
static volatile int vm_zp_n;
static volatile int vm_zp_lk;      /* a byte lock taken with interrupts off */
static volatile int vm_zp_task;    /* 1 while the task runs (or starts) */
volatile uint32_t vm_zp_hits, vm_zp_misses, vm_zp_made;
static uint64_t vm_zp_pop(void) {
  uint64_t f = vm_zs_irqoff(), fr = 0;
  while (__atomic_exchange_n(&vm_zp_lk, 1, __ATOMIC_ACQUIRE)) __asm__ volatile("pause");
  if (vm_zp_n > 0)
    fr = vm_zp[--vm_zp_n];
  __atomic_store_n(&vm_zp_lk, 0, __ATOMIC_RELEASE);
  vm_zs_irqrestore(f);
  if (fr) {
    frame_parked_add(-1);
    vm_zp_hits++;
  } else {
    vm_zp_misses++;
  }
  return fr;
}
static int vm_zp_push(uint64_t fr) {
  uint64_t f = vm_zs_irqoff();
  int ok = 0;
  while (__atomic_exchange_n(&vm_zp_lk, 1, __ATOMIC_ACQUIRE)) __asm__ volatile("pause");
  if (vm_zp_n < VM_ZP_N) {
    vm_zp[vm_zp_n++] = fr;
    ok = 1;
  }
  __atomic_store_n(&vm_zp_lk, 0, __ATOMIC_RELEASE);
  vm_zs_irqrestore(f);
  if (ok)
    frame_parked_add(1);
  return ok;
}
extern uint64_t timer_get_us(void);
/* Is any other thread waiting for a CPU?  Then vmzero must not halt: a CPU
   kicked for a new or woken thread can pick vmzero first, and a halt there
   holds that thread until the next interrupt (linux_probe_ntsync W8: a
   waiter thread started 2.5-4.5 ms late, its 100 ms timeout measured
   95.5-97.5 ms; 3/3 PASS with vmzero off). */
static int vm_zp_others_ready(int self) {
  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct process *q = i != self ? process_get_pcb(i) : 0;
    if (q && q->state == PROC_STATE_READY)
      return 1;
  }
  return 0;
}
/* Is a Linux-ABI process (the pool's only users) still alive?  vmzero exits
   when the last one has, so a harness that kills its Wine processes finds
   nothing of theirs left (run-thrstorm S3, the P2/P4/P5 leftover censuses:
   "[K5] leftover pid=5 name=vmzero"); the next compat mmap starts it again,
   and the pool's frames stay parked for it. */
static int vm_zp_users_alive(int self) {
  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct process *q = i != self ? process_get_pcb(i) : 0;
    if (!q || !(q->abi_flags & PROC_FLAG_LINUX_ABI))
      continue;
    int st = __atomic_load_n(&q->state, __ATOMIC_RELAXED);
    if (st != PROC_STATE_FREE && st != PROC_STATE_EXITED && st != PROC_STATE_THREAD_DONE)
      return 1;
  }
  return 0;
}
static void vm_zeroer_task(void *arg) {
  (void)arg;
  struct process *me = current_process();
  int self = me ? me->pid : -1, seen_other = 0;
  extern void census_attach(int pid), census_service(void), census_detach(void);
  extern int census_pending(void);
  census_attach(self); /* H7-08: vmzero prints the 5 s census (process.c) */
  for (;;) {
    census_service();
    int idle = 0;
    int tot = frame_total_count();
    int zp_cap = tot / 16;
    if (zp_cap > VM_ZP_N)
      zp_cap = VM_ZP_N;
    /* Leave generous unparked bitmap headroom well above kswapd high watermark
       (8 MiB) so contiguous allocations (net/hbrdpd) and kswapd stay healthy. */
    int min_free = 8192; /* 32 MiB */
    if (tot / 4 < min_free)
      min_free = tot / 4;
    if (min_free < 3072)
      min_free = 3072;
    uint64_t t0 = timer_get_us();
    for (int k = 0; k < VM_ZP_BATCH && vm_zp_n < zp_cap; k++) {
      /* Do not hoard frames when a soft memory cap or low bitmap headroom is active. */
      if (frame_get_soft_limit() != 0 || frame_bitmap_free_count() <= min_free) {
        idle = 1;
        break;
      }
      /* Bounded in time too: each zero can be a host page fault, 2-7 ms
         under host memory pressure, and nothing preempts this task. */
      if (k && timer_get_us() - t0 >= VM_ZP_TURN_US)
        break;
      uint64_t fr = frame_alloc_zeroed();
      if (!fr) {
        idle = 1; /* no free frame: wait, do not spin */
        break;
      }
      if (!vm_zp_push(fr)) {
        frame_free(fr);
        break;
      }
      vm_zp_made++;
    }
    int others = vm_zp_users_alive(self);
    if (others)
      seen_other = 1;
    if (seen_other && !others) {
      census_detach();
      __atomic_store_n(&vm_zp_task, 0, __ATOMIC_SEQ_CST);
      kernel_exit();
      return;
    }
    /* Never keep the CPU.  A kernel task is not preempted (trap.c: the
       timer paths preempt user mode only), and a thread whose timer expires
       on this CPU is this CPU's next pick: a halt loop here held every such
       thread until another CPU's 10 ms tick took it (linux_probe_hrtimer
       L1-L3 under 8 burners: 1 ms sleeps took 10 ms).  Full (or no free
       frame): halt until the next interrupt, then give the CPU back; else
       back after each batch. */
    if ((idle || vm_zp_n >= zp_cap) && !census_pending()) {
      /* H7-fault round 3: nothing to do -- sleep off the run queue for
         VM_ZP_NAP_MS (process_check_sleeping wakes it), instead of staying
         READY.  A READY vmzero was the first thing an idle CPU's scan found
         on every wake: thrstorm T2 797-961 rounds vs 1000-1088 without it. */
      extern void process_nap_ms(uint32_t ms);
      process_nap_ms(VM_ZP_NAP_MS);
      continue;
    }
    arch_yield();
  }
}
/* Syscall context (vm_mmap): start vmzero once per run. */
static void vm_zeroer_start(void) {
  if (__atomic_load_n(&vm_zp_task, __ATOMIC_ACQUIRE))
    return;
  int z = 0;
  if (!__atomic_compare_exchange_n(&vm_zp_task, &z, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
    return;
  int pid = process_create_kernel_nowait(vm_zeroer_task, 0);
  if (pid <= 0) {
    __atomic_store_n(&vm_zp_task, 0, __ATOMIC_SEQ_CST);
    return;
  }
  struct process *zp = process_get_pcb(pid);
  if (zp) {
    const char *nm = "vmzero";
    int i = 0;
    for (; nm[i] && i < 31; i++) zp->name[i] = nm[i];
    zp->name[i] = 0;
  }
}

/* No lock held: fill this CPU's stash (bounded: VM_ZSTASH frames). */
static void vm_zstash_fill(void) {
  if (frame_get_soft_limit() != 0 || frame_bitmap_free_count() < 64)
    return;
  for (int k = 0; k < VM_ZSTASH; k++) {
    uint64_t f = vm_zs_irqoff();
    uint32_t c = get_cpuid();
    int full = c >= MAX_CPUS || vm_zs[c].n >= VM_ZSTASH;
    vm_zs_irqrestore(f);
    if (full)
      return;
    uint64_t fr = vm_zp_pop(); /* zeroed by vmzero, or zero it here */
    if (!fr)
      fr = frame_alloc_zeroed();
    if (!fr)
      return;
    f = vm_zs_irqoff();
    c = get_cpuid();
    if (c < MAX_CPUS && vm_zs[c].n < VM_ZSTASH) {
      vm_zs[c].fr[vm_zs[c].n++] = fr;
      frame_parked_add(1);
      fr = 0;
    }
    vm_zs_irqrestore(f);
    if (fr) {
      frame_free(fr); /* migrated onto a full stash */
      return;
    }
  }
}
/* Interrupts off (under vm_lock): a zeroed frame, from the stash if it can. */
static uint64_t vm_zframe(void) {
  uint64_t f = vm_zs_irqoff();
  uint32_t c = get_cpuid();
  uint64_t fr = 0;
  if (c < MAX_CPUS && vm_zs[c].n > 0)
    fr = vm_zs[c].fr[--vm_zs[c].n];
  vm_zs_irqrestore(f);
  if (fr)
    frame_parked_add(-1);
  return fr ? fr : frame_alloc_zeroed();
}
/* H7-fault round 2 (H7-10): a page-table frame, taken under vm_lock by the
   x86 walk (x64_next_table): from vmzero's pool when it has one, so the
   table's first touch -- a host page fault in a P9 guest, milliseconds under
   host memory pressure -- is not paid while every other fault waits. */
uint64_t vm_table_frame(void) {
  uint64_t fr = vm_zp_pop();
  return fr ? fr : frame_alloc_zeroed();
}
uint32_t vm_zstash_frames(void) { /* unit tests: frames parked in stashes */
  uint32_t n = 0;
  for (int c = 0; c < MAX_CPUS; c++)
    n += (uint32_t)vm_zs[c].n;
  return n;
}
#else
static inline void vm_zeroer_start(void) {}
static inline void vm_zstash_fill(void) {}
static inline uint64_t vm_zframe(void) { return frame_alloc_zeroed(); }
uint32_t vm_zstash_frames(void) { return 0; }
#endif
static struct addr_space vm_as_pool[MAX_PROCESSES];
static int vm_lock_ready;

/* GB-217: counted AS-pool events, reported once at [HALT-CD]. */
static int gb217_collisions;
static int gb217_reclaims;

int vm_as_collision_count(void) { return gb217_collisions; }
int vm_as_reclaim_count(void) { return gb217_reclaims; }

/* Same one-time-init hazard as file_obj_init_once(): two CPUs racing here
 * would both spinlock_init() the VM lock and the second reset would let both
 * into every critical section it protects.  Practically unreachable today
 * (the boot core initialises it before APs start) but not by construction. */
static void vm_lock_init_once(void) {
  if (__atomic_load_n(&vm_lock_ready, __ATOMIC_ACQUIRE))
    return;
  static volatile int init_state; /* 0 free, 1 busy, 2 done */
  int expect = 0;
  if (__atomic_compare_exchange_n(&init_state, &expect, 1, 0,
                                  __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    spinlock_init(&vm_lock);
/* IRQ class: page-fault / exception paths take it, so irqsave is required. */
    lock_register(&vm_lock, "vm_lock", LOCK_RANK_VM, LOCK_CLASS_IRQ);
    frame_register_unpark_hook(vm_pagein_unpark_n);
    __atomic_store_n(&vm_lock_ready, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&init_state, 2, __ATOMIC_RELEASE);
    return;
  }
  while (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) != 2)
    ;
}

static uint64_t v2_memcpy_frames(uint64_t dst, uint64_t src, uint64_t n) {
  /* byte-wise copy (kernel C is -mgeneral-regs-only) */
  volatile unsigned char *d = (volatile unsigned char *)phys_to_virt(dst);
  const unsigned char *s = (const unsigned char *)phys_to_virt(src);
  for (uint64_t i = 0; i < n; i++)
    d[i] = s[i];
  return dst;
}

static int region_frames_for(int cap) {
  return (int)(((uint64_t)cap * sizeof(struct vm_region)) / FRAME_SIZE) + 1;
}

static int region_grow(struct addr_space *as) {
  /* L81: allocate the FULL table on the first growth.  The array must be
   * physically contiguous (it is dereferenced as a linear virtual range),
   * and the old "grow by 64, reallocate at the new size" shape asks for its
   * largest run exactly when the process is old and the frame allocator is
   * fragmented — the same failure class L55 measured with doubling.  The
   * first growth happens when the AS has 16 regions (process start), so the
   * one large request is made while memory is still free.  If it is refused,
   * fall back to the old small step: the mapping still fails as before, but
   * nothing is worse than L55's behaviour. */
  if (as->cap >= VM_REGION_MAX_CAP)
    return -1;
  int newcap = VM_REGION_MAX_CAP;
  int need = region_frames_for(newcap);
  uint64_t arr = frame_alloc_contig(need);
  if (!arr) {
    newcap = as->cap + VM_REGION_GROW_STEP;
    if (newcap > VM_REGION_MAX_CAP)
      newcap = VM_REGION_MAX_CAP;
    if (newcap <= as->cap)
      return -1;
    need = region_frames_for(newcap);
    arr = frame_alloc_contig(need);
    if (!arr)
      return -1;
  }
  v2_memcpy_frames(arr, virt_to_phys(as->regions),
                   (uint64_t)as->nr * sizeof(struct vm_region));
  int old = region_frames_for(as->cap);
  uint64_t oldarr = virt_to_phys(as->regions);
  as->regions = (struct vm_region *)phys_to_virt(arr);
  as->cap = newcap;
  for (int i = 0; i < old; i++)
    frame_free(oldarr + (uint64_t)i * FRAME_SIZE);
  return 0;
}

struct addr_space *vm_as_create(uint64_t tgid) {
  vm_lock_init_once();
  if (tgid == 0 || tgid >= MAX_PROCESSES)
    return 0;
  /* GB-217: a slot that went FREE without tearing its AS down (the deferred
     release paths in process.c) leaves vm_as_pool[tgid].ver == AS_V2 with no
     PCB pointing at it -- every later spawn of that pid then collides and
     reports "no address space".  Reclaim such an orphan before the collision
     check: teardown leaves the slot ver == 0, so the create proceeds.  A
     genuinely owned entry (a live PCB or a borrowing thread still points at
     it, or a CPU still claims the pid) is left alone and still collides. */
  if (vm_as_pool[tgid].ver == AS_V2 && proc_as_pool_reclaimable(tgid)) {
    uint64_t o_tgid = vm_as_pool[tgid].tgid;
    uint64_t o_epoch = vm_as_pool[tgid].img_epoch;
    vm_as_teardown(&vm_as_pool[tgid]);
    gb217_reclaims++;
    { static int rc; if (rc < 6) { rc++;
      struct kline k; kl_init(&k);
      kl_s(&k, "[GB124-AS] reclaimed orphan pid="); kl_i(&k, (long)tgid);
      kl_s(&k, " orig_tgid="); kl_i(&k, (long)o_tgid);
      kl_s(&k, " epoch="); kl_i(&k, (long)o_epoch);
      kl_s(&k, "\n"); kl_emit(&k); } }
  }
  /* Pre-allocate the initial region-array frame outside vm_lock so reclaim can
     run safely if the pool is tight. */
  uint64_t arr = frame_alloc_zeroed_reclaimable();
  if (!arr) {
    { static int c_oom; if (c_oom<3){c_oom++; uart_puts("[GB124-AS] fail: frame OOM\n");} }
    return 0;
  }
  for (int attempt = 0; attempt < 2; attempt++) {
    uint64_t flags = vm_lock_acq(__LINE__);
    struct addr_space *as = &vm_as_pool[tgid];
    if (as->ver == AS_V2) {
      uint64_t owner_epoch = as->img_epoch;
      vm_lock_rel(flags);
      frame_free(arr);
      /* GB-124: distinguish a pid-reuse AS collision from frame OOM — the idle
         reaper / slot reuse can hand us a pid whose AS pool entry is still
         AS_V2 (its teardown raced or never ran), which is a different defect
         from running out of frames.  GB-217: counted, and the record names the
         pid's slot state and the entry's epoch. */
      gb217_collisions++;
      proc_as_collision_note(tgid, owner_epoch);
      return 0;
    }
    as->ver = AS_V2;
    as->root_phys = 0;
    as->asid = (uint16_t)tgid;
    as->regions = (struct vm_region *)phys_to_virt(arr);
    as->nr = 0;
    as->cap = VM_REGION_INIT_CAP;
    as->resident_frames = 0;
    as->table_frames = 0;
    as->peak_frames = 0;
    as->swapped_frames = 0;
    as->tgid = tgid;
    as->img_active = 0;
    as->retry_va = 0; /* w5 (iv): a reused slot must not inherit retry state */
    as->retry_count = 0;
    /* M6/L38: a reused slot must not inherit a JIT arena either -- its region
       list starts empty, so a stale jit_base would skip the claim forever. */
    as->jit_base = 0;
    as->jit_end = 0;
    as->jit_bump = 0;
    as->jit_anchor0 = 0;
    as->jit_nfree = 0;
    as->layout = VM_LAYOUT_NATIVE; /* P1: compat is opted into by the loader */
    as->mlock_all = 0;
    as->va_lo = USER_VA_BASE;
    as->va_hi = USER_VA_TOP;
    as->img_epoch++; /* a reused slot must never look like its old life */
    uint64_t root = vm_arch_root_alloc(as); /* sets as->root_phys accounting */
    if (!root) {
      as->ver = 0;
      as->regions = 0;
      as->cap = 0;
      vm_lock_rel(flags);
      if (attempt == 0 && !lock_audit_in_irq() && lock_audit_held_depth() == 0 &&
          vm_reclaim_pages(16, 1, 1) > 0)
        continue;
      frame_free(arr);
      { static int c_root; if (c_root<3){c_root++; uart_puts("[GB124-AS] fail: root alloc\n");} }
      return 0;
    }
    as->root_phys = root;
    vm_lock_rel(flags);
    return as;
  }
  frame_free(arr);
  return 0;
}

/* P1 (S6): opt a fresh AS into the compat layout (docs/cp-address-space.md
 * section 3.5).  The loader calls it once it knows the image is a Linux-ABI
 * one; fork copies it (vm_as_clone_into).  Native -> compat only: the native
 * windows stay inside the compat range, so regions already inserted (the
 * stack reserve) remain legal.  Compat -> native is refused. */
int vm_as_set_layout(struct addr_space *as, int layout) {
  if (!as || as->ver != AS_V2)
    return -1;
  if (layout == as->layout)
    return 0;
  if (layout != VM_LAYOUT_COMPAT)
    return -1;
  uint64_t fl = vm_lock_acq(__LINE__);
  int rc = vm_arch_set_compat(as);
  if (rc == 0) {
    as->layout = VM_LAYOUT_COMPAT;
    as->va_lo = CP_COMPAT_FLOOR;
    as->va_hi = CP_VA_HI;
  }
  vm_lock_rel(fl);
  return rc;
}

void vm_as_teardown(struct addr_space *as) {
  if (!as || as->ver != AS_V2)
    return;
  /* GB-216: a group AS can only die while its leader is still RUNNING if some
     other path tore it down; the record names the space and its region count,
     and its position in the serial says which step did it.  One write (kline):
     a multi-put record shreds against a peer CPU (GB-068/GB-082). */
  { static int td; if (td < 6) { td++;
    struct kline k; kl_init(&k);
    kl_s(&k, "[AS-TD] tgid="); kl_i(&k, (long)as->tgid);
    kl_s(&k, " nr="); kl_i(&k, as->nr);
    kl_s(&k, " res="); kl_i(&k, (long)as->resident_frames);
    kl_s(&k, "\n"); kl_emit(&k); } }
  vm_lock_init_once();
  uint64_t flags = vm_lock_acq(__LINE__);
  if (as->ver != AS_V2) {
    vm_lock_rel(flags);
    return;
  }
  uint64_t root = as->root_phys;
  uint16_t asid = as->asid;
  uint64_t arr = as->regions ? virt_to_phys(as->regions) : 0;
  int cap = as->cap;
  int nr = as->nr;
  as->ver = 0;
  as->root_phys = 0;
  as->regions = 0;
  as->nr = 0;
  as->cap = 0;
  as->resident_frames = 0;
  as->peak_frames = 0;
  as->table_frames = 0;
  as->swapped_frames = 0;
  as->mlock_all = 0;
  as->img_active = 0;
  uint64_t sums = as->img_sums;
  uint32_t sums_pages = as->img_sums_pages;
  as->img_sums = 0;
  as->img_sums_pages = 0;
  as->retry_va = 0; /* w5 (iv): stale retry state must not survive teardown */
  as->retry_count = 0;
  as->img_epoch++; /* L9 (prefetch): abort any stale background task */
  vm_lock_rel(flags);

  /* M6/L63: the image's sum table is a contiguous frame run. */
  if (sums) {
    uint32_t run = (sums_pages * 4 + FRAME_SIZE - 1) / FRAME_SIZE;
    for (uint32_t i = 0; i < run; i++)
      frame_free(sums + (uint64_t)i * FRAME_SIZE);
  }

  /* S4: every region record held one object reference; drop it while the
     array is still readable (before its frames are released). */
  if (arr && nr > 0) {
    struct vm_region *ra = (struct vm_region *)phys_to_virt(arr);
    for (int i = 0; i < nr; i++) {
      if (ra[i].obj)
        vm_object_unref(ra[i].obj);
    }
  }

  /* Region-array frames first, then the page tables (which free every
     leaf frame they own, then the tables, then the root). */
  int arr_frames = region_frames_for(cap);
  for (int i = 0; i < arr_frames; i++)
    frame_free(arr + (uint64_t)i * FRAME_SIZE);
  vm_arch_teardown_site(__builtin_return_address(0)); /* H8-root: [ROOTPARK] site= */
  vm_arch_teardown(root, asid);
}

/* ---------------------------------------------------------------------
 * P2.4 (S4, design sections 4.1/4.3): shared objects.
 *
 * A vm_object is a sparse frame array plus a byte size and F_SEAL_* bits.
 * It backs a memfd (fd-backed MAP_SHARED mapping) or a
 * MAP_SHARED|MAP_ANONYMOUS region (no fd).  refs counts the owners: one
 * per fd instance (fs.c) and one per region record (insert/remove below);
 * the last unref frees every materialized page, the frame array and the
 * slot.  All object state is vm_lock-protected; the unsuffixed wrappers
 * take the lock, the *_locked forms are for callers already holding it.
 * ------------------------------------------------------------------- */

static struct vm_object vm_objects[VM_OBJ_MAX];

static void vm_obj_zero(uint64_t phys, uint64_t n) {
  volatile unsigned char *d = (volatile unsigned char *)phys_to_virt(phys);
  for (uint64_t i = 0; i < n; i++)
    d[i] = 0;
}

static int obj_frames_for(int nf) {
  return (int)(((uint64_t)nf * sizeof(uint64_t)) / FRAME_SIZE) + 1;
}

static int obj_meta_frames_for(int nf) {
  return (int)(((uint64_t)nf * sizeof(uint32_t)) / FRAME_SIZE) + 1;
}

struct vm_object *vm_object_create(int kind, uint64_t size) {
  vm_lock_init_once();
  if (size > VM_OBJ_MAX_BYTES)
    return 0;
  int nf = (int)((size + FRAME_SIZE - 1) / FRAME_SIZE);
  /* cp/pfx: the array is allocated and zeroed BEFORE vm_lock (it is 513
     frames = 2 MiB at the 1 GiB cap; zeroing it with IRQs off was a
     millisecond-scale window).  A full slot table frees it again. */
  uint64_t *arr = 0;
  int af = 0;
  if (nf > 0) {
    af = obj_frames_for(nf);
    uint64_t a = frame_alloc_contig(af);
    if (!a && !lock_audit_in_irq() && lock_audit_held_depth() == 0 &&
        vm_reclaim_pages((uint64_t)af + 16, 1, 1) > 0)
      a = frame_alloc_contig(af);
    if (!a)
      return 0;
    vm_obj_zero(a, (uint64_t)af * FRAME_SIZE); /* 0 == not materialized */
    arr = (uint64_t *)phys_to_virt(a);
  }
  uint64_t flags = vm_lock_acq(__LINE__);
  struct vm_object *o = 0;
  for (int i = 0; i < VM_OBJ_MAX; i++) {
    if (!vm_objects[i].used) {
      o = &vm_objects[i];
      break;
    }
  }
  if (!o) {
    vm_lock_rel(flags);
    for (int i = 0; arr && i < af; i++)
      frame_free(virt_to_phys(arr) + (uint64_t)i * FRAME_SIZE);
    return 0;
  }
  o->used = 1;
  o->refs = 1; /* the creation reference: whoever called create owns it */
  o->kind = kind;
  o->size = size;
  o->seals = 0;
  o->nr_frames = nf;
  o->arr_frames = af;
  o->frames = arr;
  o->file_start_cluster = 0;
  o->nfs_mount_idx = 0;
  o->nfs_fh_len = 0;
  o->ext2_ino = 0;
  o->wgen = 0;
  o->pc_mount_id = 0;
  o->pc_file_key = 0;
  o->pc_mnt = 0;
  o->pc_meta = 0;
  o->pc_meta_frames = 0;
  o->pc_slot = -1;
  o->pc_dirty_pages = 0;
  vm_lock_rel(flags);
  return o;
}

/* Free every materialized page and the frame array; caller holds vm_lock
 * and the object's refs are already 0. */
static void vm_object_free_locked(struct vm_object *o) {
  /* cp/wine2: the whole array, not only [0, nr_frames): a shrink parks the
     frames it cut off past nr_frames until remote TLBs are flushed
     (vm_object_truncate), and they are the object's until then. */
  uint64_t cap = o->frames ? (uint64_t)o->arr_frames * (FRAME_SIZE / sizeof(uint64_t)) : 0;
  for (uint64_t i = 0; i < cap; i++) {
    if (o->frames[i])
      frame_free(o->frames[i]);
  }
  if (o->frames) {
    for (int i = 0; i < o->arr_frames; i++)
      frame_free(virt_to_phys(o->frames) + (uint64_t)i * FRAME_SIZE);
  }
  if (o->pc_meta) {
    for (int i = 0; i < o->pc_meta_frames; i++)
      frame_free(virt_to_phys(o->pc_meta) + (uint64_t)i * FRAME_SIZE);
  }
  o->used = 0;
  o->refs = 0;
  o->kind = 0;
  o->size = 0;
  o->seals = 0;
  o->nr_frames = 0;
  o->arr_frames = 0;
  o->frames = 0;
  o->pc_mount_id = 0;
  o->pc_file_key = 0;
  o->pc_mnt = 0;
  o->pc_meta = 0;
  o->pc_meta_frames = 0;
  o->pc_slot = -1;
  o->pc_dirty_pages = 0;
}

static void vm_object_ref_locked(struct vm_object *o) {
  if (o && o->used)
    o->refs++;
}

static void vm_object_unref_locked(struct vm_object *o) {
  if (!o || !o->used)
    return;
  if (o->refs > 0)
    o->refs--;
  if (o->refs == 0)
    vm_object_free_locked(o); /* last owner: free pages + the slot */
}

void vm_object_ref(struct vm_object *o) {
  if (!o)
    return;
  vm_lock_init_once();
  uint64_t flags = vm_lock_acq(__LINE__);
  vm_object_ref_locked(o);
  vm_lock_rel(flags);
}

void vm_object_unref(struct vm_object *o) {
  if (!o)
    return;
  vm_lock_init_once();
  uint64_t flags = vm_lock_acq(__LINE__);
  if (!o->used || o->refs > 1) {
    vm_object_unref_locked(o);
    vm_lock_rel(flags);
    return;
  }
  /* cp/pfx: the last reference.  Detach the frame array under vm_lock (the
     slot is free and reusable at once) and free its frames AFTER the lock:
     freeing a 200 MiB object's 51,200 frames inside vm_lock held IRQs off
     for 181 ms in the unit tier (test_vm_big_object_cost,
     [LOCKHEALTH-IRQOFF] worst_lock=vm_lock); a 1 GiB one would be ~5x. */
  uint64_t *arr = o->frames;
  int af = o->arr_frames;
  uint32_t *marr = o->pc_meta;
  int maf = o->pc_meta_frames;
  o->frames = 0;
  o->arr_frames = 0;
  o->pc_meta = 0;
  o->pc_meta_frames = 0;
  vm_object_free_locked(o); /* no array left: only resets the slot */
  vm_lock_rel(flags);
  if (arr) {
    uint64_t cap = (uint64_t)af * (FRAME_SIZE / sizeof(uint64_t));
    for (uint64_t i = 0; i < cap; i++)
      if (arr[i])
        frame_free(arr[i]);
    for (int i = 0; i < af; i++)
      frame_free(virt_to_phys(arr) + (uint64_t)i * FRAME_SIZE);
  }
  if (marr)
    pcache_free_meta_arr(marr, maf);
}

uint64_t vm_object_page_locked(struct vm_object *o, uint64_t off) {
  if (!o || !o->used)
    return 0;
  /* so-vm lane A: a file-backed page is read from disk by file_obj_page()
     outside vm_lock; zero-filling one here would silently corrupt mapped
     text, so refuse instead. */
  if (o->kind == VM_OBJ_FILE || o->kind == VM_OBJ_EXT2) /* cp/ext2b */
    return 0;
  uint64_t idx = off / FRAME_SIZE;
  if (idx >= (uint64_t)o->nr_frames)
    return 0; /* past the capacity */
  if (!o->frames[idx]) {
    uint64_t fr = vm_zframe(); /* H7-fault: zeroed before vm_lock */
    if (!fr)
      return 0;
    o->frames[idx] = fr;
  }
  return o->frames[idx];
}

uint64_t vm_object_peek_locked(struct vm_object *o, uint64_t off) {
  if (!o || !o->used)
    return 0;
  uint64_t idx = off / FRAME_SIZE;
  if (idx >= (uint64_t)o->nr_frames)
    return 0;
  return o->frames[idx];
}

uint64_t vm_object_peek(struct vm_object *o, uint64_t off) {
  if (!o)
    return 0;
  vm_lock_init_once();
  uint64_t flags = vm_lock_acq(__LINE__);
  uint64_t fr = vm_object_peek_locked(o, off);
  vm_lock_rel(flags);
  return fr;
}

uint64_t vm_object_install_page(struct vm_object *o, uint64_t off, uint64_t fr) {
  if (!o || !fr)
    return 0;
  vm_lock_init_once();
  uint64_t flags = vm_lock_acq(__LINE__);
  uint64_t idx = off / FRAME_SIZE;
  if (!o->used || idx >= (uint64_t)o->nr_frames) {
    vm_lock_rel(flags);
    frame_free(fr);
    return 0;
  }
  if (o->frames[idx]) {
    uint64_t peer = o->frames[idx]; /* a peer filled it first */
    vm_lock_rel(flags);
    frame_free(fr);
    return peer;
  }
  o->frames[idx] = fr;
  vm_lock_rel(flags);
  return fr;
}

/* cp/pfx: FAT16 write coherence (file_obj_note_write, docs/cp-pfx.md). */
uint32_t vm_object_wgen(struct vm_object *o) {
  return o ? __atomic_load_n(&o->wgen, __ATOMIC_ACQUIRE) : 0;
}

uint64_t vm_object_install_page_gen(struct vm_object *o, uint64_t off, uint64_t fr,
                                    uint32_t gen, int *stale) {
  if (stale)
    *stale = 0;
  if (!o || !fr)
    return 0;
  vm_lock_init_once();
  uint64_t flags = vm_lock_acq(__LINE__);
  uint64_t idx = off / FRAME_SIZE;
  if (!o->used || idx >= (uint64_t)o->nr_frames) {
    vm_lock_rel(flags);
    frame_free(fr);
    return 0;
  }
  if (o->frames[idx]) { /* a peer filled it first; a refresh keeps it current */
    uint64_t peer = o->frames[idx];
    vm_lock_rel(flags);
    frame_free(fr);
    return peer;
  }
  if (o->wgen != gen) { /* a write landed after this fill read the disk */
    vm_lock_rel(flags);
    frame_free(fr);
    if (stale)
      *stale = 1;
    return 0;
  }
  o->frames[idx] = fr;
  vm_lock_rel(flags);
  return fr;
}

int vm_object_file_writers(uint16_t cluster, struct vm_object **out, int max) {
  if (cluster == 0 || !out || max <= 0)
    return 0;
  vm_lock_init_once();
  int n = 0;
  uint64_t flags = vm_lock_acq(__LINE__);
  for (int i = 0; i < VM_OBJ_MAX && n < max; i++) {
    struct vm_object *o = &vm_objects[i];
    if (!o->used || o->kind != VM_OBJ_FILE || o->file_start_cluster != cluster)
      continue;
    o->wgen++;
    o->refs++;
    out[n++] = o;
  }
  vm_lock_rel(flags);
  return n;
}

/* cp/wine2: the reverse map vm_object_truncate needs.  Drop every leaf, in
 * every v2 address space, that maps one of `o`'s frames at object page index
 * [lo, hi): the object's own frames (SHARED-marked, so vm_arch_unmap never
 * frees them) and, in MAP_PRIVATE regions, the COW copies of those pages
 * (freed with their leaf, as Linux's truncate discards them).
 * Sets the bit of each address space it touched.  Caller holds vm_lock.
 * Returns the number of leaves dropped. */
static int vm_obj_unmap_cut_locked(struct vm_object *o, uint64_t lo, uint64_t hi,
                                   uint64_t *touched) {
  int n = 0;
  for (int t = 0; t < MAX_PROCESSES; t++) {
    struct addr_space *as = &vm_as_pool[t];
    if (as->ver != AS_V2 || !as->regions)
      continue;
    for (int k = 0; k < as->nr; k++) {
      struct vm_region *r = &as->regions[k];
      if (r->obj != o)
        continue;
      uint64_t rlo = r->obj_off / FRAME_SIZE;
      uint64_t rhi = (r->obj_off + r->len) / FRAME_SIZE;
      uint64_t a0 = rlo > lo ? rlo : lo;
      uint64_t a1 = rhi < hi ? rhi : hi;
      int priv = (r->flags & VM_MAP_PRIVATE) != 0;
      for (uint64_t idx = a0; idx < a1; idx++) {
        uint64_t fr = o->frames[idx];
        if (!fr && !priv)
          continue;
        uint64_t va = r->base + idx * FRAME_SIZE - r->obj_off;
        uint64_t nx = vm_arch_skip_absent(as, va);
        if (nx != va) { /* absent table: skip the whole span */
          uint64_t skip = (nx - va) / FRAME_SIZE;
          idx += skip ? skip - 1 : 0;
          continue;
        }
        uint64_t leaf = 0;
        if (vm_arch_walk(as, va, &leaf) != 0)
          continue;
        /* the object's frame (SHARED-marked: dropped, not freed), or in a
           private region a COW copy past the cut, which Linux discards too
           (truncate_pagecache unmaps even COWed pages): freed with the leaf */
        if (!(fr && vm_arch_leaf_phys(leaf) == fr) && !priv)
          continue;
        vm_arch_unmap(as, va);
        as->resident_frames--;
        touched[t / 64] |= 1ULL << (t % 64);
        n++;
      }
    }
  }
  return n;
}

int vm_object_truncate(struct vm_object *o, uint64_t size) {
  if (!o)
    return -EINVAL;
  vm_lock_init_once();
  int nnf = (int)((size + FRAME_SIZE - 1) / FRAME_SIZE);
  uint64_t flags;
  int old_nf;
  for (;;) {
    pcache_lock_acquire();
    flags = vm_lock_acq(__LINE__);
    if (!o->used || size > VM_OBJ_MAX_BYTES) {
      vm_lock_rel(flags);
      pcache_lock_release();
      return -EINVAL;
    }
    if (size < o->size && (o->seals & VM_SEAL_SHRINK)) {
      vm_lock_rel(flags);
      pcache_lock_release();
      return -EPERM;
    }
    if (size > o->size && (o->seals & VM_SEAL_GROW)) {
      vm_lock_rel(flags);
      pcache_lock_release();
      return -EPERM;
    }
    old_nf = o->nr_frames;
    /* If shrinking a page-cache object, wait if a concurrent pcache reader or
       flusher marked a cut-off page BUSY or pinned after pcache_truncate()
       released pcache_lock. */
    if (nnf < old_nf && o->pc_meta) {
      int busy = 0;
      for (int i = nnf; i < old_nf; i++) {
        uint32_t m = o->pc_meta[i];
        if ((m & PC_PAGE_BUSY) || (m & PC_PIN_MASK) != 0) {
          busy = 1;
          break;
        }
      }
      if (busy) {
        vm_lock_rel(flags);
        pcache_lock_release();
        cpu_relax();
        continue;
      }
    }
    break;
  }
  uint64_t *free_arr = 0;
  int free_af = 0;
  uint32_t *free_m = 0;
  int free_mf = 0;
  /* cp/sys: reallocate the frame ARRAY only when the new page count no
     longer fits the frames it already owns (each array frame holds 512
     entries = 2 MiB of object), and then at least double it.  Growing a
     file by appends used to copy the whole array on every new page --
     quadratic in the file size once files may exceed 64 MiB.  Entries past
     nr_frames are always zero (shrink clears them), so the slack is clean. */
  uint64_t cap_entries = (uint64_t)o->arr_frames * (FRAME_SIZE / sizeof(uint64_t));
  if ((uint64_t)nnf > cap_entries) {
    int naf = obj_frames_for(nnf);
    if (naf < 2 * o->arr_frames) {
      int dbl = 2 * o->arr_frames;
      int maxaf = obj_frames_for((int)VM_OBJ_MAX_FRAMES);
      naf = dbl < maxaf ? dbl : maxaf;
      if (naf < obj_frames_for(nnf)) naf = obj_frames_for(nnf);
    }
    uint64_t na = frame_alloc_contig(naf);
    if (!na) {
      vm_lock_rel(flags);
      pcache_lock_release();
      return -ENOMEM;
    }
    vm_obj_zero(na, (uint64_t)naf * FRAME_SIZE);
    uint64_t *narr = (uint64_t *)phys_to_virt(na);
    /* every old entry, parked ones included (see the shrink below) */
    for (uint64_t i = 0; o->frames && i < cap_entries; i++)
      narr[i] = o->frames[i];
    free_arr = o->frames;
    free_af = o->arr_frames;
    __atomic_store_n(&o->frames, narr, __ATOMIC_RELEASE);
    o->arr_frames = naf;
  }
  if (o->pc_meta) {
    uint64_t mcap = (uint64_t)o->pc_meta_frames * (FRAME_SIZE / sizeof(uint32_t));
    if ((uint64_t)nnf > mcap) {
      int nmf = obj_meta_frames_for(nnf);
      if (nmf < 2 * o->pc_meta_frames) {
        int dbl = 2 * o->pc_meta_frames;
        int maxmf = obj_meta_frames_for((int)VM_OBJ_MAX_FRAMES);
        nmf = dbl < maxmf ? dbl : maxmf;
        if (nmf < obj_meta_frames_for(nnf)) nmf = obj_meta_frames_for(nnf);
      }
      uint64_t nma = frame_alloc_contig(nmf);
      if (!nma) {
        vm_lock_rel(flags);
        pcache_lock_release();
        for (int i = 0; free_arr && i < free_af; i++)
          frame_free(virt_to_phys(free_arr) + (uint64_t)i * FRAME_SIZE);
        return -ENOMEM;
      }
      vm_obj_zero(nma, (uint64_t)nmf * FRAME_SIZE);
      uint32_t *nm = (uint32_t *)phys_to_virt(nma);
      for (uint64_t i = 0; i < mcap; i++)
        nm[i] = o->pc_meta[i];
      free_m = o->pc_meta;
      free_mf = o->pc_meta_frames;
      __atomic_store_n(&o->pc_meta, nm, __ATOMIC_RELEASE);
      o->pc_meta_frames = nmf;
    }
  }
  if (nnf >= old_nf) {
    /* Grow.  A frame still parked by a shrink whose second phase has not
       run yet becomes the object's page again: it must read as zeros
       (Linux: the regrown range is a hole). */
    for (int i = old_nf; i < nnf; i++)
      if (o->frames[i])
        vm_obj_zero(o->frames[i], FRAME_SIZE);
    __atomic_store_n(&o->nr_frames, nnf, __ATOMIC_RELEASE);
    o->size = size;
    vm_lock_rel(flags);
    pcache_lock_release();
    for (int i = 0; free_arr && i < free_af; i++)
      frame_free(virt_to_phys(free_arr) + (uint64_t)i * FRAME_SIZE);
    if (free_m)
      pcache_free_meta_arr(free_m, free_mf);
    return 0;
  }
  if (o->pc_meta) {
    for (int i = nnf; i < old_nf; i++) {
      if (o->pc_meta[i] & PC_PAGE_DIRTY) {
        if (o->pc_dirty_pages > 0)
          o->pc_dirty_pages--;
      }
      o->pc_meta[i] = 0;
    }
  }
  /* cp/wine2: SHRINK.  The pages past the new end used to be freed while
     other mappings (MAP_SHARED, or a MAP_PRIVATE page still reading through)
     kept leaves on them -- a use-after-free once the frame was reused.
     Linux unmaps them (truncate_pagecache) and a later touch is SIGBUS.
     Phase 1, under pcache_lock + vm_lock: drop every leaf, in every address
     space, that maps one of the cut-off object frames, and shrink the object,
     so a new fault past the end refuses (the fill paths check nr_frames).  The
     frames stay PARKED in the array past nr_frames.  Phase 2: flush the touched
     address spaces on the other CPUs, then free what is still parked.  The
     object reference held across the gap keeps the slot from being freed
     and reused in between.  Private COW copies of the cut pages are dropped
     too (Linux truncate_pagecache, even_cows); copies below the cut stay. */
  uint64_t touched[(MAX_PROCESSES + 63) / 64];
  for (unsigned k = 0; k < sizeof touched / sizeof touched[0]; k++)
    touched[k] = 0;
  int zapped = vm_obj_unmap_cut_locked(o, (uint64_t)nnf, (uint64_t)old_nf, touched);
  __atomic_store_n(&o->nr_frames, nnf, __ATOMIC_RELEASE);
  o->size = size;
  vm_object_ref_locked(o);
  vm_lock_rel(flags);
  pcache_lock_release();
  for (int i = 0; free_arr && i < free_af; i++)
    frame_free(virt_to_phys(free_arr) + (uint64_t)i * FRAME_SIZE);
  if (free_m)
    pcache_free_meta_arr(free_m, free_mf);
  if (zapped) {
    for (int t = 0; t < MAX_PROCESSES; t++)
      if (touched[t / 64] & (1ULL << (t % 64)))
        pfstat_shoot_site(PFS_TRUNC), vm_arch_shootdown(&vm_as_pool[t]);
  }
  pcache_lock_acquire();
  flags = vm_lock_acq(__LINE__);
  for (int i = nnf; i < old_nf; i++) {
    if (i >= o->nr_frames && o->frames[i]) { /* not regrown meanwhile */
      frame_free(o->frames[i]);
      o->frames[i] = 0;
    }
  }
  vm_object_unref_locked(o);
  vm_lock_rel(flags);
  pcache_lock_release();
  return 0;
}

uint64_t vm_object_size(struct vm_object *o) {
  if (!o)
    return 0;
  vm_lock_init_once();
  uint64_t flags = vm_lock_acq(__LINE__);
  uint64_t s = o->used ? o->size : 0;
  vm_lock_rel(flags);
  return s;
}

int vm_object_grow_cap(struct vm_object *o, int min_nr_frames, int need_meta) {
  if (!o || min_nr_frames < 0 || (uint64_t)min_nr_frames > VM_OBJ_MAX_FRAMES)
    return -EINVAL;
  vm_lock_init_once();

  for (;;) {
    /* Lock hierarchy: pcache_lock (rank 58) -> vm_lock (rank 60).
       Both locks protect o->frames, o->pc_meta, and o->nr_frames so array
       reallocation never snapshots stale PC_PAGE_BUSY bits or frees an array
       under a concurrent pcache_lock holder. */
    pcache_lock_acquire();
    uint64_t flags = vm_lock_acq(__LINE__);
    if (!o->used) {
      vm_lock_rel(flags);
      pcache_lock_release();
      return -EINVAL;
    }
    uint64_t fcap = o->frames ? (uint64_t)o->arr_frames * (FRAME_SIZE / sizeof(uint64_t)) : 0;
    uint64_t mcap = o->pc_meta ? (uint64_t)o->pc_meta_frames * (FRAME_SIZE / sizeof(uint32_t)) : 0;
    int need_f = (uint64_t)min_nr_frames > fcap;
    int need_m = need_meta && (!o->pc_meta || (uint64_t)min_nr_frames > mcap);
    if (!need_f && !need_m) {
      if (min_nr_frames > o->nr_frames)
        __atomic_store_n(&o->nr_frames, min_nr_frames, __ATOMIC_RELEASE);
      vm_lock_rel(flags);
      pcache_lock_release();
      return 0;
    }
    int cur_af = o->arr_frames;
    int cur_mf = o->pc_meta_frames;
    vm_lock_rel(flags);
    pcache_lock_release();

    uint64_t *new_arr = 0;
    int naf = 0;
    if (need_f) {
      int tgt = min_nr_frames > 0 ? min_nr_frames : 1;
      naf = obj_frames_for(tgt);
      if (cur_af > 0 && naf < 2 * cur_af) {
        int maxaf = obj_frames_for((int)VM_OBJ_MAX_FRAMES);
        int dbl = 2 * cur_af;
        naf = dbl < maxaf ? dbl : maxaf;
        if (naf < obj_frames_for(tgt)) naf = obj_frames_for(tgt);
      }
      uint64_t na = frame_alloc_contig(naf);
      if (!na)
        return -ENOMEM;
      vm_obj_zero(na, (uint64_t)naf * FRAME_SIZE);
      new_arr = (uint64_t *)phys_to_virt(na);
    }

    uint32_t *new_m = 0;
    int nmf = 0;
    if (need_m) {
      int tgt = min_nr_frames > 0 ? min_nr_frames : 1;
      nmf = obj_meta_frames_for(tgt);
      if (cur_mf > 0 && nmf < 2 * cur_mf) {
        int maxmf = obj_meta_frames_for((int)VM_OBJ_MAX_FRAMES);
        int dbl = 2 * cur_mf;
        nmf = dbl < maxmf ? dbl : maxmf;
        if (nmf < obj_meta_frames_for(tgt)) nmf = obj_meta_frames_for(tgt);
      }
      uint64_t nma = frame_alloc_contig(nmf);
      if (!nma) {
        for (int i = 0; new_arr && i < naf; i++)
          frame_free(virt_to_phys(new_arr) + (uint64_t)i * FRAME_SIZE);
        return -ENOMEM;
      }
      vm_obj_zero(nma, (uint64_t)nmf * FRAME_SIZE);
      new_m = (uint32_t *)phys_to_virt(nma);
    }

    uint64_t *free_arr = 0;
    int free_af = 0;
    uint32_t *free_m = 0;
    int free_mf = 0;
    pcache_lock_acquire();
    flags = vm_lock_acq(__LINE__);
    if (!o->used) {
      vm_lock_rel(flags);
      pcache_lock_release();
      for (int i = 0; new_arr && i < naf; i++)
        frame_free(virt_to_phys(new_arr) + (uint64_t)i * FRAME_SIZE);
      if (new_m)
        pcache_free_meta_arr(new_m, nmf);
      return -EINVAL;
    }
    fcap = o->frames ? (uint64_t)o->arr_frames * (FRAME_SIZE / sizeof(uint64_t)) : 0;
    mcap = o->pc_meta ? (uint64_t)o->pc_meta_frames * (FRAME_SIZE / sizeof(uint32_t)) : 0;
    if (new_arr) {
      if ((uint64_t)min_nr_frames <= fcap) {
        free_arr = new_arr;
        free_af = naf;
      } else {
        for (uint64_t i = 0; o->frames && i < fcap; i++)
          new_arr[i] = o->frames[i];
        free_arr = o->frames;
        free_af = o->arr_frames;
        __atomic_store_n(&o->frames, new_arr, __ATOMIC_RELEASE);
        o->arr_frames = naf;
      }
    }
    if (new_m) {
      if (o->pc_meta && (uint64_t)min_nr_frames <= mcap) {
        free_m = new_m;
        free_mf = nmf;
      } else {
        for (uint64_t i = 0; o->pc_meta && i < mcap; i++)
          new_m[i] = o->pc_meta[i];
        free_m = o->pc_meta;
        free_mf = o->pc_meta_frames;
        __atomic_store_n(&o->pc_meta, new_m, __ATOMIC_RELEASE);
        o->pc_meta_frames = nmf;
      }
    }
    fcap = o->frames ? (uint64_t)o->arr_frames * (FRAME_SIZE / sizeof(uint64_t)) : 0;
    mcap = o->pc_meta ? (uint64_t)o->pc_meta_frames * (FRAME_SIZE / sizeof(uint32_t)) : 0;
    int still_need = ((uint64_t)min_nr_frames > fcap) ||
                     (need_meta && (!o->pc_meta || (uint64_t)min_nr_frames > mcap));
    if (!still_need && min_nr_frames > o->nr_frames)
      __atomic_store_n(&o->nr_frames, min_nr_frames, __ATOMIC_RELEASE);
    vm_lock_rel(flags);
    pcache_lock_release();

    for (int i = 0; free_arr && i < free_af; i++)
      frame_free(virt_to_phys(free_arr) + (uint64_t)i * FRAME_SIZE);
    if (free_m)
      pcache_free_meta_arr(free_m, free_mf);
    if (!still_need)
      return 0;
  }
}

void vm_object_set_size(struct vm_object *o, uint64_t size) {
  if (!o)
    return;
  vm_lock_init_once();
  pcache_lock_acquire();
  uint64_t flags = vm_lock_acq(__LINE__);
  if (o->used) {
    int nf = (int)((size + FRAME_SIZE - 1) / FRAME_SIZE);
    if (nf > o->nr_frames) {
      uint64_t fcap = o->frames ? (uint64_t)o->arr_frames * (FRAME_SIZE / sizeof(uint64_t)) : 0;
      uint64_t mcap = o->pc_meta ? (uint64_t)o->pc_meta_frames * (FRAME_SIZE / sizeof(uint32_t)) : 0;
      if ((uint64_t)nf <= fcap && (!o->pc_meta || (uint64_t)nf <= mcap))
        __atomic_store_n(&o->nr_frames, nf, __ATOMIC_RELEASE);
    }
    o->size = size;
  }
  vm_lock_rel(flags);
  pcache_lock_release();
}

int vm_object_page_is_mapped(struct vm_object *o, uint64_t off, uint64_t expected_fr) {
  if (!o || !expected_fr)
    return 0;
  vm_lock_init_once();
  uint64_t flags = vm_lock_acq(__LINE__);
  int mapped = 0;
  if (o->used) {
    for (int t = 0; t < MAX_PROCESSES && !mapped; t++) {
      struct addr_space *as = &vm_as_pool[t];
      if (as->ver != AS_V2 || !as->regions)
        continue;
      for (int k = 0; k < as->nr; k++) {
        struct vm_region *r = &as->regions[k];
        if (r->obj != o)
          continue;
        if (off < r->obj_off || off >= r->obj_off + r->len)
          continue;
        uint64_t va = r->base + (off - r->obj_off);
        uint64_t leaf = 0;
        if (vm_arch_walk(as, va, &leaf) == 0 &&
            vm_arch_leaf_phys(leaf) == expected_fr) {
          mapped = 1;
          break;
        }
      }
    }
  }
  vm_lock_rel(flags);
  return mapped;
}

void vm_object_wrprotect_page(struct vm_object *o, uint64_t off, uint64_t expected_fr) {
  if (!o || !expected_fr)
    return;
  vm_lock_init_once();
  uint64_t touched[(MAX_PROCESSES + 63) / 64];
  for (unsigned k = 0; k < sizeof touched / sizeof touched[0]; k++)
    touched[k] = 0;
  int any = 0;
  uint64_t flags = vm_lock_acq(__LINE__);
  if (o->used) {
    for (int t = 0; t < MAX_PROCESSES; t++) {
      struct addr_space *as = &vm_as_pool[t];
      if (as->ver != AS_V2 || !as->regions)
        continue;
      for (int k = 0; k < as->nr; k++) {
        struct vm_region *r = &as->regions[k];
        if (r->obj != o || (r->flags & VM_MAP_PRIVATE))
          continue;
        if (off < r->obj_off || off >= r->obj_off + r->len)
          continue;
        uint64_t va = r->base + (off - r->obj_off);
        uint64_t leaf = 0;
        if (vm_arch_walk(as, va, &leaf) == 0 &&
            vm_arch_leaf_phys(leaf) == expected_fr &&
            vm_arch_leaf_writable(leaf)) {
          vm_arch_prot(as, va, (uint16_t)(r->prot & ~VM_PROT_WRITE));
          touched[t / 64] |= 1ULL << (t % 64);
          any = 1;
        }
      }
    }
  }
  vm_lock_rel(flags);
  if (any) {
    for (int t = 0; t < MAX_PROCESSES; t++) {
      if (touched[t / 64] & (1ULL << (t % 64)))
        vm_arch_shootdown(&vm_as_pool[t]);
    }
  }
}

int vm_object_add_seals(struct vm_object *o, uint64_t seals) {
  if (!o)
    return -EINVAL;
  vm_lock_init_once();
  uint64_t flags = vm_lock_acq(__LINE__);
  if (!o->used) {
    vm_lock_rel(flags);
    return -EINVAL;
  }
  if (o->seals & VM_SEAL_SEAL) {
    vm_lock_rel(flags);
    return -EPERM; /* F_SEAL_SEAL latches: no further seals (Linux) */
  }
  o->seals |= seals & (VM_SEAL_SEAL | VM_SEAL_SHRINK | VM_SEAL_GROW |
                       VM_SEAL_WRITE);
  vm_lock_rel(flags);
  return 0;
}

uint64_t vm_object_get_seals(struct vm_object *o) {
  if (!o)
    return 0;
  vm_lock_init_once();
  uint64_t flags = vm_lock_acq(__LINE__);
  uint64_t s = o->used ? o->seals : 0;
  vm_lock_rel(flags);
  return s;
}

/* ---------------------------------------------------------------------
 * Region list
 * ------------------------------------------------------------------- */

static int region_overlaps(struct addr_space *as, uint64_t base,
                           uint64_t len) {
  for (int i = 0; i < as->nr; i++) {
    struct vm_region *r = &as->regions[i];
    if (base < r->base + r->len && r->base < base + len)
      return 1;
  }
  return 0;
}

static int region_insert_at(struct addr_space *as, int idx,
                            const struct vm_region *r) {
  if (as->nr == as->cap) {
    if (region_grow(as) != 0)
      return -1;
  }
  for (int j = as->nr; j > idx; j--)
    as->regions[j] = as->regions[j - 1];
  as->regions[idx] = *r;
  as->nr++;
  return 0;
}

/* Locked-inner region ops: callers that already hold vm_lock use these
 * (the mprotect / munmap zap-and-rewrite paths); the public wrappers
 * below bracket them with the lock.  vm_region_find and vm_hole_find are
 * lock-free by the same convention. */
static int vm_region_insert_locked(struct addr_space *as, uint64_t base,
                                   uint64_t len, uint16_t prot, uint16_t kind,
                                   uint32_t flags, struct vm_object *obj,
                                   uint64_t obj_off) {
  if (!as || as->ver != AS_V2 || len == 0)
    return -1;
  if ((base & 0xFFF) || (len & 0xFFF))
    return -1;
  if (!vm_range_is_user(as, base, len))
    return -1; /* P1: per-AS bounds; the compat kernel hole is never a region */
  if (region_overlaps(as, base, len)) {
    return -1;
  }
  /* find the sorted insert index */
  int i = 0;
  while (i < as->nr && as->regions[i].base < base)
    i++;
  /* merge with the previous region when exactly adjacent and identical */
  if (i > 0) {
    struct vm_region *p = &as->regions[i - 1];
    int off_ok = (!obj) || (p->obj_off + p->len == obj_off);
    if (p->kind == kind && p->prot == prot && p->flags == flags &&
        p->obj == obj && p->base + p->len == base && off_ok) {
      p->len += len;
      /* still merge with the next region? */
      if (i < as->nr && as->regions[i].base == p->base + p->len &&
          as->regions[i].kind == kind && as->regions[i].prot == prot &&
          as->regions[i].flags == flags && as->regions[i].obj == obj &&
          ((!obj) || (p->obj_off + p->len == as->regions[i].obj_off))) {
        p->len += as->regions[i].len;
        for (int j = i; j + 1 < as->nr; j++)
          as->regions[j] = as->regions[j + 1];
        as->nr--;
        if (p->obj)
          vm_object_unref_locked(p->obj); /* two records -> one (S4) */
      }
      return 0;
    }
  }
  struct vm_region r;
  r.base = base;
  r.len = len;
  r.prot = prot;
  r.kind = kind;
  r.flags = flags;
  r.obj = obj;
  r.obj_off = obj_off;
  int rc = region_insert_at(as, i, &r);
  if (rc == 0 && r.obj)
    vm_object_ref_locked(r.obj); /* the new record's reference (S4) */
  if (rc == 0 && i + 1 < as->nr) {
    /* merge with the following region when exactly adjacent + identical */
    struct vm_region *p = &as->regions[i];
    struct vm_region *n = &as->regions[i + 1];
    if (p->kind == n->kind && p->prot == n->prot && p->flags == n->flags &&
        p->obj == n->obj && p->base + p->len == n->base &&
        ((!p->obj) || (p->obj_off + p->len == n->obj_off))) {
      p->len += n->len;
      for (int j = i + 1; j + 1 < as->nr; j++)
        as->regions[j] = as->regions[j + 1];
      as->nr--;
      if (p->obj)
        vm_object_unref_locked(p->obj); /* two records -> one (S4) */
    }
  }
  return rc;
}

/* Forward: the locked removal is defined after vm_region_find, and the L56
 * find-and-reserve helpers below need it. */
static int vm_region_remove_locked(struct addr_space *as, uint64_t base,
                                   uint64_t len);

int vm_region_insert(struct addr_space *as, uint64_t base, uint64_t len,
                     uint16_t prot, uint16_t kind, uint32_t flags,
                     struct vm_object *obj, uint64_t obj_off) {
  uint64_t fl = vm_lock_acq(__LINE__);
  int rc = vm_region_insert_locked(as, base, len, prot, kind, flags, obj,
                                   obj_off);
  vm_lock_rel(fl);
  return rc;
}

/* L56: choose a free base in [start, limit) and RESERVE it in the SAME
 * vm_lock critical section.  This is the structural fix for the mmap
 * base-select race.
 *
 * vm_hole_find() is a lock-free reader and vm_region_insert() is the writer;
 * any code that calls them as two steps has a window in which a second thread
 * of the same group sees the same hole still free, picks the same base, and
 * the loser's insert is refused -- vm_mmap then answers -ENOMEM for a request
 * that has gigabytes of free space.  Measured on RimWorld's def loader:
 * four DirectXmlLoader threads mmap 1,209 XMLs, 8 of them died as
 * `IOException: Could not map file` and the failing set was disjoint run to
 * run.  A chosen base is in the region list before the lock is dropped here,
 * so no second caller can choose it.  Returns 0 / -ENOMEM. */
static uint64_t vm_hole_find_topdown(struct addr_space *as, uint64_t lo,
                                     uint64_t hi, uint64_t len);

int vm_region_alloc_hole(struct addr_space *as, uint64_t start, uint64_t limit,
                         uint64_t len, uint16_t prot, uint16_t kind,
                         uint32_t flags, struct vm_object *obj,
                         uint64_t obj_off, uint64_t *out_base) {
  if (!as || !out_base || len == 0)
    return -EINVAL;
  uint64_t fl = vm_lock_acq(__LINE__);
  uint64_t base = vm_hole_find(as, start, limit, len);
  int rc = 0;
  if (!base)
    rc = -ENOMEM;
  else if (vm_region_insert_locked(as, base, len, prot, kind, flags, obj,
                                   obj_off) != 0)
    rc = -ENOMEM;
  else
    *out_base = base;
  vm_lock_rel(fl);
  return rc;
}

int vm_region_alloc_user_hole(struct addr_space *as, int ia32,
                              uint64_t compat_lo, uint64_t compat_hi,
                              uint64_t len, uint16_t prot, uint16_t kind,
                              uint32_t flags, struct vm_object *obj,
                              uint64_t obj_off, uint64_t *out_base) {
  if (!as || as->ver != AS_V2 || !out_base || len == 0 || (len & 0xFFFULL))
    return -EINVAL;
  if ((compat_lo != 0 || compat_hi != 0) && compat_lo >= compat_hi)
    return -EINVAL;

#ifdef __x86_64__
  const uint64_t khole_lo = KIMG_BASE;
  const uint64_t khole_hi = CP_KHOLE_HI;
#else
  (void)ia32;
  const uint64_t khole_lo = ARM_COMPAT_KHOLE_LO;
  const uint64_t khole_hi = ARM_COMPAT_KHOLE_HI;
#endif

  uint64_t fl = vm_lock_acq(__LINE__);
  uint64_t base = 0;

  if (as->layout != VM_LAYOUT_COMPAT) {
    if (USER_MMAP_LIMIT_V2 > USER_MMAP_BASE_V2 &&
        USER_MMAP_LIMIT_V2 - USER_MMAP_BASE_V2 >= len)
      base = vm_hole_find(as, USER_MMAP_BASE_V2, USER_MMAP_LIMIT_V2, len);
  }
#ifdef __x86_64__
  else if (ia32 || (as->va_hi && as->va_hi <= 0x100000000ULL)) {
    uint64_t hi = (as->va_hi && as->va_hi <= 0xFFFF0000ULL) ? as->va_hi
                                                            : 0xFFFF0000ULL;
    uint64_t lo =
        (as->va_lo && as->va_lo >= CP_VA_LO) ? as->va_lo : CP_VA_LO;
    uint64_t pref_hi = hi < 0xF7000000ULL ? hi : 0xF7000000ULL;
    uint64_t b1_lo = lo > khole_hi ? lo : khole_hi;
    uint64_t b2_lo = lo > 0xF7000000ULL ? lo : 0xF7000000ULL;
    if (pref_hi > b1_lo && pref_hi - b1_lo >= len)
      base = vm_hole_find(as, b1_lo, pref_hi, len);
    if (!base && hi > b2_lo && hi - b2_lo >= len)
      base = vm_hole_find(as, b2_lo, hi, len);
    if (!base && lo < khole_lo) {
      uint64_t lo_hi = hi < khole_lo ? hi : khole_lo;
      if (lo_hi > lo && lo_hi - lo >= len)
        base = vm_hole_find(as, lo, lo_hi, len);
    }
  }
#endif
  else if (compat_lo < compat_hi) {
    uint64_t c_lo =
        (as->va_lo && compat_lo < as->va_lo) ? as->va_lo : compat_lo;
    uint64_t c_hi =
        (as->va_hi && compat_hi > as->va_hi) ? as->va_hi : compat_hi;
    if (c_lo < khole_hi && c_hi > khole_lo) {
      if (c_hi > khole_hi && c_hi - khole_hi >= len)
        base = vm_hole_find(as, khole_hi, c_hi, len);
      if (!base && khole_lo > c_lo && khole_lo - c_lo >= len)
        base = vm_hole_find(as, c_lo, khole_lo, len);
    } else if (c_hi > c_lo && c_hi - c_lo >= len) {
      base = vm_hole_find(as, c_lo, c_hi, len);
    }
  } else {
    uint64_t lo =
        (as->va_lo && as->va_lo >= CP_VA_LO) ? as->va_lo : CP_VA_LO;
    uint64_t u_lo = lo > USER_MMAP_BASE_V2 ? lo : USER_MMAP_BASE_V2;
    uint64_t u_hi = (as->va_hi && as->va_hi < USER_MMAP_LIMIT_V2)
                        ? as->va_hi
                        : USER_MMAP_LIMIT_V2;
    if (u_hi > u_lo && u_hi - u_lo >= len)
      base = vm_hole_find(as, u_lo, u_hi, len);
    if (!base) {
      uint64_t top =
          (as->va_hi && as->va_hi < CP_MMAP_TOP) ? as->va_hi : CP_MMAP_TOP;
      uint64_t hi_lo = lo > khole_hi ? lo : khole_hi;
      if (top > hi_lo && top - hi_lo >= len)
        base = vm_hole_find_topdown(as, hi_lo, top, len);
      if (!base && lo < khole_lo) {
        uint64_t lo_top = top < khole_lo ? top : khole_lo;
        if (lo_top > lo && lo_top - lo >= len)
          base = vm_hole_find_topdown(as, lo, lo_top, len);
      }
    }
  }

  int rc = 0;
  if (!base)
    rc = -ENOMEM;
  else if (vm_region_insert_locked(as, base, len, prot, kind, flags, obj,
                                   obj_off) != 0)
    rc = -ENOMEM;
  else
    *out_base = base;
  vm_lock_rel(fl);
  return rc;
}

/* ---- C1-k4: cross-CPU TLB shootdown for munmap / mprotect / mremap ------
 *
 * A leaf cleared here used to be flushed from THIS CPU's TLB only, and its
 * frame went straight back to the allocator.  Another thread of the group,
 * running on another CPU with the translation cached, kept reading -- and
 * writing -- that frame after munmap returned, by then possibly someone
 * else's page.  Now every frame a zap releases is parked in a batch, the
 * leaves are cleared under vm_lock, and after the lock is dropped
 * vm_arch_shootdown() IPIs every CPU translating through the AS and waits for
 * each to flush; only then are the frames (and the object references taken
 * for the span, whose last unref frees object pages) released.  The
 * shootdown runs with no spinlock held: a CPU spinning on vm_lock with
 * interrupts off could never acknowledge it. */
#define VTB_INLINE 64
#define VTB_OBJS 32
#define VTB_PER_PAGE ((int)(FRAME_SIZE / 8) - 1)
struct vm_tlb_batch {
  uint64_t fr[VTB_INLINE];
  int n;
  uint64_t chain;      /* overflow pages: word 0 = next page, words 1.. = frames */
  int chain_n;         /* entries used in the head overflow page */
  struct vm_object *obj[VTB_OBJS];
  int nobj;
  int flush;           /* a leaf changed: a shootdown is owed */
  uint64_t ptchain;    /* H7-10: unhooked page tables, pages like `chain` */
  int ptchain_n;
};

static void vtb_init(struct vm_tlb_batch *b);
static void vtb_hold_objects_locked(struct vm_tlb_batch *b, struct addr_space *as,
                                    uint64_t base, uint64_t len);
static void vtb_finish_site(struct vm_tlb_batch *b, struct addr_space *as, int site);
#define vtb_finish(b, as) vtb_finish_site((b), (as), PFS_OTHER)
static void vm_zap_range_defer(struct addr_space *as, uint64_t base, uint64_t len,
                               struct vm_tlb_batch *b);

/* L56: MAP_FIXED / MREMAP_FIXED replacement as ONE critical section.  The
 * remove-then-insert pair used to be two lock acquisitions, so a peer's
 * mapping could land inside the range between them and make the insert fail
 * (again a spurious -ENOMEM, and the old mapping already destroyed). */
int vm_region_install_fixed(struct addr_space *as, uint64_t base,
                            uint64_t len, uint16_t prot, uint16_t kind,
                            uint32_t flags, struct vm_object *obj,
                            uint64_t obj_off) {
  if (!as || len == 0)
    return -EINVAL;
  /* C1-pe: the old leaves go in the SAME critical section as the records
     (a peer's fault between a separate zap and this call refilled the page
     from the old region, and that leaf then survived under the new record),
     and their frames are released only after every CPU has flushed. */
  struct vm_tlb_batch tb;
  vtb_init(&tb);
  uint64_t fl = vm_lock_acq(__LINE__);
  int rc = 0;
  if (as->ver == AS_V2) {
    vtb_hold_objects_locked(&tb, as, base, len);
    vm_zap_range_defer(as, base, len, &tb);
  }
  if (vm_region_remove_locked(as, base, len) != 0)
    rc = -EINVAL;
  else if (vm_region_insert_locked(as, base, len, prot, kind, flags, obj,
                                   obj_off) != 0)
    rc = -ENOMEM;
  vm_lock_rel(fl);
  vtb_finish_site(&tb, as, PFS_FIXED);
  return rc;
}

/* ---- M6/L59: read-only region census of one address space ----------------
 * §45.8's 600 s run climbed in live threads and then died at ~410 s with no
 * kernel fault row.  The census is what separates a thread leak (one 8 MiB
 * stack mmap per live thread that never goes away) from a thread pool that is
 * legitimately wide: `regions` includes every thread's stack + guard split,
 * `anon` counts the VMK_ANON ones (user mmaps: thread stacks, malloc arenas),
 * `stack` the VMK_STACK ones (main stack + kernel-made stacks).  Called from
 * the PIT tick, so it must be short and must not allocate: it takes vm_lock
 * and copies seven scalars out.
 */
int vm_as_census(struct addr_space *as, int *nr, int *anon, int *stack,
                 uint64_t *anon_bytes, uint64_t *biggest_anon,
                 uint64_t *resident, uint64_t *peak) {
  if (!as || as->ver != AS_V2)
    return -1;
  uint64_t fl = vm_lock_acq(__LINE__);
  int n = as->nr;
  int a = 0, s = 0;
  uint64_t ab = 0, bg = 0;
  for (int i = 0; i < n; i++) {
    const struct vm_region *r = &as->regions[i];
    if (r->kind == VMK_ANON) {
      a++;
      ab += r->len;
      if (r->len > bg)
        bg = r->len;
    } else if (r->kind == VMK_STACK) {
      s++;
    }
  }
  uint64_t res = (uint64_t)as->resident_frames;
  uint64_t pk = (uint64_t)as->peak_frames;
  vm_lock_rel(fl);
  if (nr) *nr = n;
  if (anon) *anon = a;
  if (stack) *stack = s;
  if (anon_bytes) *anon_bytes = ab;
  if (biggest_anon) *biggest_anon = bg;
  if (resident) *resident = res;
  if (peak) *peak = pk;
  return 0;
}

int vm_as_mem_stats(struct addr_space *as, uint64_t *rss_bytes_out,
                    uint64_t *vsize_bytes_out) {
  if (!as || as->ver != AS_V2) {
    if (rss_bytes_out) *rss_bytes_out = 0;
    if (vsize_bytes_out) *vsize_bytes_out = 0;
    return -1;
  }
  uint64_t fl = vm_lock_acq(__LINE__);
  uint64_t vsize = 0;
  int64_t fb_frames = 0;
  int n = as->nr;
  for (int i = 0; i < n; i++) {
    const struct vm_region *r = &as->regions[i];
    vsize += r->len;
    if (r->kind == VMK_FB) {
      fb_frames += (int64_t)(r->len / FRAME_SIZE);
    }
  }
  int64_t res = as->resident_frames > 0 ? as->resident_frames : 0;
  int64_t tbl = as->table_frames > 0 ? as->table_frames : 0;
  vm_lock_rel(fl);
  int64_t ram_frames = res - fb_frames;
  if (ram_frames < 0) ram_frames = 0;
  if (rss_bytes_out) *rss_bytes_out = (uint64_t)(ram_frames + tbl) * FRAME_SIZE;
  if (vsize_bytes_out) *vsize_bytes_out = vsize;
  return 0;
}

static struct vm_region *vm_region_above_locked(struct addr_space *as,
                                                uint64_t va,
                                                uint64_t limit) {
  if (!as || as->ver != AS_V2 || !as->regions || as->nr <= 0)
    return 0;
  int lo = 0, hi = as->nr;
  while (lo < hi) {
    int mid = (lo + hi) / 2;
    if (as->regions[mid].base < va)
      lo = mid + 1;
    else
      hi = mid;
  }
  if (lo < as->nr && as->regions[lo].base - va <= limit)
    return &as->regions[lo];
  return 0;
}

/* M6/L59: the region that begins at or above `va`, when it is within `limit`
 * bytes.  A fault in the hole immediately below a mapped region is either a
 * guard page or a stack that walked past its bottom, and the two numbers that
 * decide which are this base and the distance.  Read-only; the returned
 * pointer is used for a print and never dereferenced through the lock.
 */
struct vm_region *vm_region_above(struct addr_space *as, uint64_t va,
                                  uint64_t limit) {
  if (!as || as->ver != AS_V2)
    return 0;
  uint64_t fl = vm_lock_acq(__LINE__);
  struct vm_region *out = vm_region_above_locked(as, va, limit);
  vm_lock_rel(fl);
  return out;
}

struct vm_region *vm_region_find(struct addr_space *as, uint64_t va) {
  if (!as || as->ver != AS_V2 || !as->regions)
    return 0;
  int lo = 0;
  int hi = as->nr - 1;
  while (lo <= hi) {
    int mid = (lo + hi) / 2;
    struct vm_region *r = &as->regions[mid];
    if (va < r->base)
      hi = mid - 1;
    else if (va >= r->base + r->len)
      lo = mid + 1;
    else
      return r;
  }
  return 0;
}

int vm_region_snapshot(struct addr_space *as, uint64_t va,
                       struct vm_region *out, int ref_obj) {
  if (!as || !out)
    return 0;
  uint64_t fl = vm_lock_acq(__LINE__);
  struct vm_region *r = vm_region_find(as, va);
  int found = 0;
  if (r) {
    *out = *r;
    if (ref_obj && out->obj)
      vm_object_ref_locked(out->obj);
    found = 1;
  }
  vm_lock_rel(fl);
  return found;
}

int vm_region_snapshot_at(struct addr_space *as, int idx,
                          struct vm_region *out) {
  if (!as || !out || idx < 0)
    return 0;
  uint64_t fl = vm_lock_acq(__LINE__);
  int found = 0;
  if (as->ver == AS_V2 && as->regions && idx < as->nr) {
    *out = as->regions[idx];
    found = 1;
  }
  vm_lock_rel(fl);
  return found;
}

int vm_region_next_snapshot(struct addr_space *as, uint64_t va, uint64_t end,
                            struct vm_region *out, int ref_obj) {
  if (!as || !out || va >= end)
    return 0;
  uint64_t fl = vm_lock_acq(__LINE__);
  int found = 0;
  if (as->ver == AS_V2 && as->regions && as->nr > 0) {
    int lo = 0, hi = as->nr;
    while (lo < hi) {
      int mid = (lo + hi) / 2;
      struct vm_region *r = &as->regions[mid];
      if (r->base + r->len <= va)
        lo = mid + 1;
      else
        hi = mid;
    }
    if (lo < as->nr && as->regions[lo].base < end) {
      *out = as->regions[lo];
      if (ref_obj && out->obj)
        vm_object_ref_locked(out->obj);
      found = 1;
    }
  }
  vm_lock_rel(fl);
  return found;
}

int vm_range_is_mapped(struct addr_space *as, uint64_t addr, uint64_t len) {
  if (!as || len == 0 || addr + len < addr)
    return 0;
  uint64_t end = addr + len;
  uint64_t fl = vm_lock_acq(__LINE__);
  int ok = (as->ver == AS_V2);
  uint64_t cur = addr;
  while (ok && cur < end) {
    struct vm_region *r = vm_region_find(as, cur);
    if (!r || r->base + r->len <= cur) {
      ok = 0;
      break;
    }
    cur = r->base + r->len;
  }
  vm_lock_rel(fl);
  return ok;
}

int vm_mincore_batch(struct addr_space *as, uint64_t addr, uint64_t npages,
                     unsigned char *bits) {
  if (!as || !bits)
    return -ENOMEM;
  uint64_t fl = vm_lock_acq(__LINE__);
  if (as->ver != AS_V2) {
    vm_lock_rel(fl);
    return -ENOMEM;
  }
  for (uint64_t k = 0; k < npages; k++) {
    uint64_t leaf = 0;
    bits[k] = (vm_arch_walk(as, addr + k * FRAME_SIZE, &leaf) == 0) ? 1 : 0;
  }
  vm_lock_rel(fl);
  return 0;
}

static int vm_region_remove_locked(struct addr_space *as, uint64_t base,
                                   uint64_t len) {
  if (!as || as->ver != AS_V2 || len == 0)
    return -1;
  uint64_t end = base + len;
  for (int i = 0; i < as->nr;) {
    struct vm_region *r = &as->regions[i];
    uint64_t rend = r->base + r->len;
    if (rend <= base || r->base >= end) {
      i++;
      continue;
    }
    if (r->base >= base && rend <= end) {
      if (r->obj)
        vm_object_unref_locked(r->obj); /* record dies -> ref drops (S4) */
      for (int j = i; j + 1 < as->nr; j++)
        as->regions[j] = as->regions[j + 1];
      as->nr--;
      continue;
    }
    if (r->base < base && rend > end) {
      /* split: keep the left part in place, insert the right part */
      struct vm_region right = *r;
      right.base = end;
      right.len = rend - end;
      if (right.obj)
        right.obj_off = r->obj_off + (end - r->base);
      r->len = base - r->base;
      if (region_insert_at(as, i + 1, &right) != 0) {
        /* out of memory: give the tail back rather than losing it */
        r->len = rend - r->base;
        return -1;
      }
      if (right.obj)
        vm_object_ref_locked(right.obj); /* one record -> two (S4) */
      i += 2;
      continue;
    }
    if (r->base < base) {
      r->len = base - r->base; /* tail trim */
      i++;
      continue;
    }
    /* head trim */
    if (r->obj)
      r->obj_off += (end - r->base);
    r->len = rend - end;
    r->base = end;
    i++;
  }
  return 0;
}

int vm_region_remove(struct addr_space *as, uint64_t base, uint64_t len) {
  uint64_t fl = vm_lock_acq(__LINE__);
  int rc = vm_region_remove_locked(as, base, len);
  vm_lock_rel(fl);
  return rc;
}

uint64_t vm_hole_find(struct addr_space *as, uint64_t start, uint64_t limit,
                      uint64_t len) {
  if (!as || as->ver != AS_V2 || len == 0)
    return 0;
  uint64_t cur = (start + 0xFFF) & ~0xFFFULL;
  for (int i = 0; i < as->nr; i++) {
    struct vm_region *r = &as->regions[i];
    if (r->base + r->len <= cur)
      continue;
    if (r->base >= limit)
      break;
    if (r->base > cur) {
      /* keep a raw gap between temporally distinct regions */
      if (r->base >= cur + len + VM_HOLE_GAP)
        return cur;
    }
    cur = (r->base + r->len + 0xFFF) & ~0xFFFULL;
    if (cur >= limit)
      return 0;
  }
  if (cur + len <= limit)
    return cur;
  return 0;
}

/* ---------------------------------------------------------------------
 * Resident pages
 * ------------------------------------------------------------------- */

int vm_map_page(struct addr_space *as, uint64_t va, uint64_t phys,
                uint16_t prot, uint16_t kind) {
  if (!as || as->ver != AS_V2)
    return -1;
  if ((va & 0xFFF) || !vm_va_is_user(as, va))
    return -1;
  uint64_t fl = vm_lock_acq(__LINE__);
  int rc = vm_arch_map(as, va, phys, prot, kind);
  if (rc == 0) {
    as->resident_frames++;
    if (as->resident_frames > as->peak_frames)
      as->peak_frames = as->resident_frames;
  }
  vm_lock_rel(fl);
  return rc;
}

int vm_unmap_page(struct addr_space *as, uint64_t va) {
  if (!as || as->ver != AS_V2)
    return -1;
  uint64_t fl = vm_lock_acq(__LINE__);
  if (vm_arch_walk(as, va, 0) == 0) {
    as->resident_frames--;
  }
  vm_arch_unmap(as, va);
  vm_lock_rel(fl);
  return 0;
}

int vm_prot_page(struct addr_space *as, uint64_t va, uint16_t prot) {
  if (!as || as->ver != AS_V2)
    return -1;
  uint64_t fl = vm_lock_acq(__LINE__);
  vm_arch_prot(as, va, prot);
  vm_lock_rel(fl);
  return 0;
}

/* L9 (pagein): lazy IMAGE page fill, defined with the demand-fault
 * helpers below.  Both the fault path and vm_touch feed it; never call
 * with vm_lock held. */
static int v2_image_materialize(struct addr_space *as, uint64_t a);

/* Defined with the fork clone below; needed by the lane A file-cache fill. */
static void vm_frame_copy(uint64_t dst, uint64_t src, uint64_t n);
static int vm_page_eq(uint64_t x, uint64_t y);
static int vm_page_zero(uint64_t x);

/* ---------------------------------------------------------------------
 * so-vm lane A (docs/shared-libs.md section 4): VM_OBJ_FILE fill + COW.
 *
 * Two primitives, both arch-independent and shared by vm_touch and
 * vm_handle_fault:
 *
 *   vm_page_is_obj_frame_locked  — is the resident leaf at `a` still the
 *       object's own frame (shared) rather than a private copy?
 *   vm_cow_page_locked          — break one page's sharing: copy the
 *       object frame into a private frame and remap it.  The object's
 *       frame is never written and never freed.
 *
 * The invariant that makes this sound: an object frame mapped into a
 * MAP_PRIVATE region is ALWAYS installed read-only (see the fill path and
 * vm_mprotect below), so the first write to it faults and is copied.  A
 * MAP_SHARED mapping installs the same frame writable and writes go
 * straight through — that is the write-visibility half of the contract.
 * ------------------------------------------------------------------- */

static int vm_page_is_obj_frame_locked(struct addr_space *as,
                                       struct vm_region *r, uint64_t a,
                                       uint64_t *leaf_out) {
  if (!r->obj)
    return 0;
  uint64_t leaf = 0;
  if (vm_arch_walk(as, a, &leaf) != 0)
    return 0;
  if (leaf_out)
    *leaf_out = leaf;
  uint64_t objfr =
      vm_object_peek_locked(r->obj, (a - r->base) + r->obj_off);
  return objfr != 0 && vm_arch_leaf_phys(leaf) == objfr;
}

/* Caller holds vm_lock; the leaf at `a` is present and is the object frame.
 * Returns 0 or -ENOMEM. */
static int vm_cow_page_locked(struct addr_space *as, struct vm_region *r,
                              uint64_t a) {
  uint64_t leaf = 0;
  if (vm_arch_walk(as, a, &leaf) != 0)
    return 0; /* absent: the fill path makes the private copy */
  uint64_t fr = vm_zframe(); /* H7-fault: a frame touched before vm_lock */
  if (!fr)
    return -ENOMEM;
  vm_frame_copy(fr, vm_arch_leaf_phys(leaf), FRAME_SIZE);
  /* Drop the old leaf WITHOUT freeing the frame: it is the object's (the
     arch marks shared leaves, so vm_arch_unmap leaves it alone). */
  vm_arch_unmap(as, a);
  as->resident_frames--;
  /* The private copy is a normal private page: r->kind, freeable at
     munmap/teardown, and writable per the region's protection. */
  if (vm_arch_map(as, a, fr, r->prot, r->kind) != 0) {
    frame_free(fr);
    return -ENOMEM; /* page is now absent; a refault refills it privately */
  }
  as->resident_frames++;
  if (as->resident_frames > as->peak_frames)
    as->peak_frames = as->resident_frames;
  /* M6/L63: a byte copy of a page that was already published; `copy` is
     never a content publisher (no alarm possible). */
  vm_pub_note(as, a, (a - r->base) + r->obj_off, r->prot,
              (r->flags & VM_MAP_PRIVATE) != 0, VM_PUB_COPY, fr, 1, VM_PW_COW);
  return 0;
}

/* C1-fork: is the leaf at `a` a fork copy-on-write share? */
static int vm_touch_leaf_cow_locked(struct addr_space *as, uint64_t a) {
#ifdef __x86_64__
  uint64_t leaf = 0;
  return vm_arch_walk(as, a, &leaf) == 0 && vm_arch_leaf_cow(leaf);
#else
  (void)as; (void)a;
  return 0;
#endif
}

/* cp/wine2: is a leaf present at `a` and read-only?  (vm_touch's COW test.) */
static int vm_touch_leaf_ro_locked(struct addr_space *as, uint64_t a) {
  uint64_t leaf = 0;
  return vm_arch_walk(as, a, &leaf) == 0 && !vm_arch_leaf_writable(leaf);
}

/* cp/wine2: demand fill of an ABSENT page in a MAP_PRIVATE region over an
 * anonymous-page object (VM_OBJ_MEMFD: a memfd or a tmpfs file's data).  The
 * Linux contract (Wine relies on it: dlls/ntdll/unix/virtual.c
 * map_file_into_view maps every read-only section view MAP_PRIVATE because
 * "changes to the file ... are [visible] on Linux"):
 *   read / exec  the object's own frame, mapped WITHOUT write (VMK_SHARED, so
 *                unmap/teardown never free it).  Later write()s and MAP_SHARED
 *                stores by any process stay visible until this page is written.
 *   write        a private copy of the object's page (zeros when the object
 *                has not materialized it), mapped with the region's kind: the
 *                AS owns it and frees it at munmap.  The object never sees it.
 * A write to a page filled read-only takes vm_handle_fault's COW branch
 * (vm_cow_page_locked).  Caller holds vm_lock and has checked the region's
 * protection.  Returns 0, -ENOMEM (frame OOM) or -EFAULT (the page is past
 * the object's capacity: Linux SIGBUS). */
static int vm_obj_private_fill_locked(struct addr_space *as,
                                      struct vm_region *r, uint64_t a,
                                      int write, int who) {
  struct vm_object *o = r->obj;
  uint64_t off = (a - r->base) + r->obj_off;
  if (!o || !o->used || off / FRAME_SIZE >= (uint64_t)o->nr_frames)
    return -EFAULT;
  uint64_t fr;
  uint16_t lp = r->prot;
  uint16_t lk = r->kind;
  int src = VM_PUB_ZERO;
  if (write) {
    uint64_t objfr = vm_object_peek_locked(o, off);
    fr = vm_zframe(); /* H7-fault */
    if (!fr)
      return -ENOMEM;
    if (objfr) {
      vm_frame_copy(fr, objfr, FRAME_SIZE);
      src = VM_PUB_COPY;
    }
  } else {
    fr = vm_object_page_locked(o, off);
    if (!fr)
      return -ENOMEM;
    lp = (uint16_t)(lp & ~VM_PROT_WRITE);
    lk = VMK_SHARED;
  }
  if (vm_arch_map(as, a, fr, lp, lk) != 0) {
    if (write)
      frame_free(fr); /* ours; a read leaves the object's frame alone */
    return -ENOMEM;
  }
  as->resident_frames++;
  if (as->resident_frames > as->peak_frames)
    as->peak_frames = as->resident_frames;
  vm_pub_note(as, a, off, lp, 1, src, fr, src == VM_PUB_COPY, who);
  return 0;
}

/* =====================================================================
 * M6/L63: PUBLISH-TIME PROVENANCE — "who put this page here?"
 *
 * §48.3 could not decide whether the zero text page at 0x9AD000 was
 * published by vm_file_obj_materialize's gate (which would have refused
 * it) or by some other site, because the ladder had no row at the moment
 * a page is installed in a mapping.  It named the only path that can
 * publish an exec page without the gate — vm_touch's object-file branch,
 * whose `cow` had no exec clause — and asked for evidence instead of a
 * guess.  This is that evidence: one row per publish, carrying
 *
 *     va, offset, prot (R/RX/RW), private|shared, source
 *     (file|zero|cache|copy), zero_bytes, verified(y/n), who
 *
 * Every site in the kernel that installs a page's BYTES into a mapping
 * calls vm_pub_note() (the elf loader's staged-image path included;
 * fork/COW byte copies are `copy` and are not content publishers).
 *
 * Emission policy: a page that is about to become CODE and was not read
 * from the backing file (all-zero, or unverified) is ALWAYS printed — that
 * is the tripwire, and it names its caller.  Everything else is sampled
 * (first rows per site, then every 1024th) so 340k publishes of a 1.3 GiB
 * load do not drown the serial log, and a periodic [PUBS] total keeps the
 * counts quotable.
 *
 * `zero_bytes` is counted, not inferred: 4096 means the page the CPU is
 * about to execute is literally all zeros.
 * ===================================================================== */
static const char *const vm_pw_name[VM_PW_NR] = {
    "touch_obj", "touch_anon", "fault_obj", "fault_anon",
    "img", "img_pf", "elf", "cow", "vmfix"};

static uint32_t vm_pw_n[VM_PW_NR], vm_pw_exec[VM_PW_NR];
static uint32_t vm_pw_xzero[VM_PW_NR], vm_pw_xunv[VM_PW_NR];
static uint32_t vm_pub_total, vm_pub_exec, vm_pub_xzero, vm_pub_xunv;
static uint32_t vm_pub_file_xzero, vm_pub_anon_xzero, vm_pub_rows_printed;

/* Zero BYTES in a 4 KiB frame (kernel VA == phys on both arches). */
static int vm_zero_bytes(uint64_t phys) {
  const volatile uint64_t *w = (const volatile uint64_t *)phys_to_virt(phys);
  int z = 0;
  for (int i = 0; i < (int)(FRAME_SIZE / 8); i++) {
    uint64_t v = w[i];
    if (!v) {
      z += 8;
      continue;
    }
    for (int b = 0; b < 8; b++)
      if (((v >> (8 * b)) & 0xFF) == 0)
        z++;
  }
  return z;
}

/* M6/L77: the publish-path identity assertion.
 *
 * The L76 lane ended with a page that was PUBLISHED as verified and held 4096
 * zeros while the probe's own read of the same offset held 3547 non-zero bytes
 * (`[PUB] … zero=4096 ver=1` then #UD).  The gap was between "verified" and
 * "published", so this lane makes the gap itself assertable: the probe hands
 * back the identity of what it verified (buffer pointer, file offset, byte
 * count, byte sum), and every publisher that copies those bytes somewhere else
 * re-measures the destination and refuses unless all four agree -- pointer,
 * offset, source unchanged, destination equal.
 *
 * `[PBI]` is printed for the first rows and periodically; `[PBF]` is an alarm
 * and is printed on every failure, plus the counters ride the `[PUBS]` row. */
static uint32_t vm_id_checks, vm_id_fail, vm_id_rows;

#ifdef KERNEL_MODE_UNIT_TEST
/* M6/L77 test seam: corrupt the page between the probe's verdict and the
 * publisher's identity check.  A test that only ever sees agreement proves
 * nothing about the assertion; this makes the divergence happen on purpose and
 * lets the test assert that the bytes were refused (and the alarm counted). */
static int vm_test_corrupt_publish;
void vm_test_corrupt_next_publish(int on) { vm_test_corrupt_publish = on; }
uint32_t vm_test_id_fail(void) { return vm_id_fail; }
uint32_t vm_test_id_checks(void) { return vm_id_checks; }
#endif

static uint32_t vm_page_nz_sum(uint64_t phys, uint32_t *sum) {
  const volatile uint8_t *p = (const volatile uint8_t *)phys_to_virt(phys);
  uint32_t nz = 0, s = 0;
  for (uint32_t i = 0; i < (uint32_t)FRAME_SIZE; i++) {
    uint8_t v = p[i];
    if (v)
      nz++;
    s += v;
  }
  if (sum)
    *sum = s;
  return nz;
}

/* Returns 1 when the bytes about to be published are the bytes verified. */
static int vm_pub_identity(const char *tag, uint64_t src, uint64_t dst,
                           uint64_t off, const struct fat16_page_id *pid) {
  uint32_t snz = 0, ssum = 0, dnz = 0, dsum = 0;
  if (src)
    snz = vm_page_nz_sum(src, &ssum);
  if (dst)
    dnz = vm_page_nz_sum(dst, &dsum);
  int same_buf = pid && src && pid->buf == src;
  int same_off = pid && (uint64_t)pid->off == off;
  int same_ver = pid && pid->nz == snz && pid->sum == ssum;
  int same_pub = pid && src && dst && pid->nz == dnz && pid->sum == dsum &&
                 vm_page_eq(src, dst);
  int ok = same_buf && same_off && same_ver && same_pub;

  vm_id_checks++;
  if (!ok)
    vm_id_fail++;
  if (!ok || vm_id_rows < 12 || (vm_id_checks % 2048) == 0) {
    vm_id_rows++;
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, ok ? "[PBI] " : "[PBF] ");
    kl_s(&kl, tag);
    kl_s(&kl, " off=0x");
    kl_hex(&kl, (unsigned long)off);
    kl_s(&kl, " probe_buf=0x");
    kl_hex(&kl, (unsigned long)(pid ? pid->buf : 0));
    kl_s(&kl, " src=0x");
    kl_hex(&kl, (unsigned long)src);
    kl_s(&kl, " dst=0x");
    kl_hex(&kl, (unsigned long)dst);
    kl_s(&kl, " frame=");
    kl_i(&kl, (long)(src >> 12));
    kl_c(&kl, '/');
    kl_i(&kl, (long)(dst >> 12));
    kl_s(&kl, " ver_nz=");
    kl_i(&kl, (long)(pid ? pid->nz : 0));
    kl_s(&kl, " ver_sum=0x");
    kl_hex(&kl, (unsigned long)(pid ? pid->sum : 0));
    kl_s(&kl, " src_nz=");
    kl_i(&kl, (long)snz);
    kl_s(&kl, " dst_nz=");
    kl_i(&kl, (long)dnz);
    kl_s(&kl, " dst_sum=0x");
    kl_hex(&kl, (unsigned long)dsum);
    kl_s(&kl, " same=");
    kl_i(&kl, ok ? 1 : 0);
    kl_s(&kl, " buf=");
    kl_i(&kl, same_buf ? 1 : 0);
    kl_s(&kl, " off=");
    kl_i(&kl, same_off ? 1 : 0);
    kl_s(&kl, " ver=");
    kl_i(&kl, same_ver ? 1 : 0);
    kl_s(&kl, " pub=");
    kl_i(&kl, same_pub ? 1 : 0);
    kl_c(&kl, '\n');
    kl_emit(&kl);
  }
  return ok;
}

void vm_pub_note(struct addr_space *as, uint64_t va, uint64_t off, uint16_t prot,
                 int priv, int src, uint64_t phys, int verified, int who) {
  (void)as;
  if (who < 0 || who >= VM_PW_NR)
    who = VM_PW_TOUCH_ANON;
  int is_exec = (prot & VM_PROT_EXEC) != 0;
  int zero = phys ? vm_zero_bytes(phys) : 0;
  /* A zero-fill (`src=zero`) is the DEFINED content of anonymous memory --
     `.bss`, a heap page, a JIT arena page whose bytes the writer will supply.
     Anything else claiming to be an executable page must have been read from
     the file and verified; that is the only alarm condition. */
  int from_file = (src != VM_PUB_ZERO);
  int alarm = is_exec && from_file && !verified;
  /* Every executable page said to come from a file is printed (that is the
     row set the ladder needs); zero-fill exec pages are legal and sampled. */
  int emit = alarm || (is_exec && from_file) || (vm_pw_n[who] <= 6) ||
             ((vm_pub_total % 1024) == 0);

  vm_pub_total++;
  vm_pw_n[who]++;
  if (is_exec) {
    vm_pub_exec++;
    vm_pw_exec[who]++;
    if (zero == (int)FRAME_SIZE) {
      vm_pw_xzero[who]++;
      if (from_file) {
        vm_pub_xzero++;
        vm_pub_file_xzero++;
      } else {
        vm_pub_anon_xzero++;
      }
    }
    if (from_file && !verified) {
      vm_pub_xunv++;
      vm_pw_xunv[who]++;
    }
  }

  /* The tripwire rows are never sampled — every occurrence is printed. */
  if (emit) {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, alarm ? "[PUB!] who=" : "[PUB] who=");
    kl_s(&kl, vm_pw_name[who]);
    kl_s(&kl, " va=");
    kl_hex(&kl, (unsigned long)va);
    kl_s(&kl, " off=");
    kl_hex(&kl, (unsigned long)off);
    kl_s(&kl, " prot=");
    if (prot & VM_PROT_READ)
      kl_c(&kl, 'R');
    if (prot & VM_PROT_WRITE)
      kl_c(&kl, 'W');
    if (prot & VM_PROT_EXEC)
      kl_c(&kl, 'X');
    if (!(prot & (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC)))
      kl_c(&kl, '-');
    kl_s(&kl, priv ? " priv=1" : " priv=0");
    kl_s(&kl, " src=");
    kl_s(&kl, src == VM_PUB_FILE ? "file"
              : src == VM_PUB_ZERO ? "zero"
              : src == VM_PUB_CACHE ? "cache" : "copy");
    kl_s(&kl, " zero=");
    kl_i(&kl, zero);
    kl_s(&kl, verified ? " ver=1" : " ver=0");
    kl_c(&kl, '\n');
    vm_row(&kl); /* H7-fault: after vm_lock if held */
    vm_pub_rows_printed++;
  }

#ifdef KERNEL_MODE_TEST
  if ((vm_pub_total % 4096) == 0) {
#else
  if ((vm_pub_total % 4096) == 0 && (cons_diag_mask & CONS_D_PUB)) {
#endif
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[PUBS] n=");
    kl_i(&kl, (long)vm_pub_total);
    kl_s(&kl, " exec=");
    kl_i(&kl, (long)vm_pub_exec);
    kl_s(&kl, " xzero=");
    kl_i(&kl, (long)vm_pub_xzero);
    kl_s(&kl, " file_xzero=");
    kl_i(&kl, (long)vm_pub_file_xzero);
    kl_s(&kl, " anon_xzero=");
    kl_i(&kl, (long)vm_pub_anon_xzero);
    kl_s(&kl, " xunv=");
    kl_i(&kl, (long)vm_pub_xunv);
    kl_s(&kl, " idc=");
    kl_i(&kl, (long)vm_id_checks);
    kl_s(&kl, " idf=");
    kl_i(&kl, (long)vm_id_fail);
    for (int i = 0; i < VM_PW_NR; i++) {
      if (!vm_pw_xzero[i] && !vm_pw_xunv[i])
        continue;
      kl_s(&kl, " | ");
      kl_s(&kl, vm_pw_name[i]);
      kl_s(&kl, " xzero=");
      kl_i(&kl, (long)vm_pw_xzero[i]);
      kl_s(&kl, " xunv=");
      kl_i(&kl, (long)vm_pw_xunv[i]);
    }
    kl_c(&kl, '\n');
    vm_row(&kl); /* H7-fault: after vm_lock if held */
  }
}

/* M6/L69: read one page with the block cache BYPASSED, and accept it only if
 * TWO independent device reads agree — the L60 rule applied where a cache can
 * no longer defeat it.  A single read is not evidence right after a controller
 * reset: QEMU aborts the request it had in flight, the aborted AIO completes
 * with SUCCESS and no DMA, and the guest gets the previous sector's bytes, so
 * one 4 KiB read can be a torn page that matches no page of the file (measured:
 * `[TXT] IMG SUM … raw n=4096 sum=0x7243B846` for a page whose witness is
 * 0xDC910CE7, matching no page of the file).  Two raw reads of the same page
 * cannot tear identically twice, so agreement here is real evidence.
 * Returns FRAME_SIZE on success (dst holds the page), else the last count/-1. */
static int vm_read_page_from_device(uint16_t cluster, uint32_t fsize,
                                    uint64_t dst, uint64_t off,
                                    int reject_zero) {
  extern uint64_t timer_get_ms(void);
  uint64_t chk = frame_alloc();
  int n = -1;
  if (!chk)
    return -1; /* no second frame, no verification: do not claim the page */
  /* M6/L72: A RESET NEEDS TENS OF MILLISECONDS, NOT TWO.
   *
   * L67 measured a controller repair at 50-58 ms.  The gate's retry backoff
   * was 2 ms and a single pass is 3 tries, so the whole retry budget (6 ms)
   * finished *inside* the repair window: the device answered zeros for a page
   * it holds (disk.img's LBA 0x7CAC8 has 3547 non-zero bytes; the guest read
   * zeros twice and refused a DSO page the file holds), and the process took
   * SIGBUS for a transient device state.  Back off on the repairable timescale
   * instead (2/20/50 ms) so the last attempt is after `recover_us=58000`.
   * Verification is unchanged: two raw reads must still agree. */
  static const uint64_t backoff_ms[4] = {2, 10, 30, 60};
  for (int k = 0; k < 4; k++) {
    n = fat16_read_direct_pos_raw(cluster, fsize, dst, FRAME_SIZE,
                                  (uint32_t)off);
    if (n == (int)FRAME_SIZE) {
      int n2 = fat16_read_direct_pos_raw(cluster, fsize, chk, FRAME_SIZE,
                                         (uint32_t)off);
      if (n2 == (int)FRAME_SIZE) {
        int eq = vm_page_eq(dst, chk);
        /* M6/L72: read 1 non-zero + read 2 all-zero is the device's replay,
           not a disagreement (measured on the 0x757000 page: 3754 bytes then
           4096 zeros).  Different NON-ZERO content is still a torn page. */
        if (!eq && !vm_page_zero(dst) && vm_page_zero(chk))
          eq = 1;
        if (eq && !(reject_zero && vm_page_zero(dst))) {
          frame_free(chk);
          return n;
        }
      }
    }
    uint64_t t0 = timer_get_ms();
    while (timer_get_ms() - t0 < backoff_ms[k])
      cpu_relax();
  }
  frame_free(chk);
  return n;
}

/* M6/L63: read one executable page from the object's BACKING FILE into
 * `dst` and verify it, returning 0 only for bytes that two independent
 * reads agree on (and, for a FAT16 DSO, that are not all zeros: measured
 * 0 of 6 296 all-zero pages in UnityPlayer.so's text, so zeros there are
 * the device failing to deliver, not the file).  `*zero_out` reports the
 * all-zero case for the caller's row.
 *
 * This is L60's gate, lifted out of the COW branch so that EVERY exec
 * publish can use it — the shared branch, the fault path and vm_touch's
 * read-touch alike.  The caller passes a frame it owns; on success that
 * frame holds the page.  No lock held (it reads the disk / the network). */
static int vm_exec_page_verify(struct vm_object *o, uint64_t off, uint64_t dst,
                               int *zero_out) {
  if (zero_out)
    *zero_out = 0;
  if (!o || !dst)
    return -EIO;

  uint64_t f[3] = {0, 0, 0};
  int n[3] = {-1, -1, -1};
  int got = 0, have = 0, saw_zero = 0;
  /* M6/L77: identity of the page copied into `dst` -- see vm_pub_identity. */
  struct fat16_page_id vid;
  int vid_set = 0;
  vid.buf = 0;
  vid.off = (uint32_t)off;
  vid.nz = 0;
  vid.sum = 0;

  for (int i = 0; i < 3 && !have; i++) {
    f[i] = frame_alloc();
    if (!f[i])
      break;
    if (o->kind == VM_OBJ_NFS) {
      const struct nfs_mount *m = nfs_mount_at((int)o->nfs_mount_idx);
      struct nfs_fh fh;
      fh.len = o->nfs_fh_len;
      if (!m || fh.len == 0 || fh.len > NFS_FH_MAX)
        break;
      for (uint32_t k = 0; k < fh.len; k++)
        fh.data[k] = o->nfs_fh[k];
      n[i] = nfs_read_file(m, &fh, (uint32_t)off, phys_to_virt(f[i]), FRAME_SIZE);
    } else if (o->kind == VM_OBJ_EXT2) {
      n[i] = ext2_obj_read(o, off, f[i]); /* cp/ext2b */
    } else {
      if (!o->file_start_cluster)
        break;
      n[i] = fat16_read_direct_pos(o->file_start_cluster, (uint32_t)o->size,
                                   f[i], FRAME_SIZE, (uint32_t)off);
    }
    got = i + 1;
    if (n[i] != (int)FRAME_SIZE)
      continue;
    for (int j = 0; j < i; j++) {
      if (n[j] != (int)FRAME_SIZE || !vm_page_eq(f[j], f[i]))
        continue;
      if (vm_page_zero(f[i])) {
        /* Agreement on zeros is the device failing to deliver, not a page:
           no executable page of a real DSO is all zeros.  (A native IMAGE
           is different -- 107 zero pages in DESKTOP.BIN -- which is why its
           path tests agreement only.) */
        saw_zero = 1;
        continue;
      }
      vm_frame_copy(dst, f[i], FRAME_SIZE);
      vid.buf = f[i];
      vid.nz = vm_page_nz_sum(f[i], &vid.sum);
      vid_set = 1;
      have = 1;
      break;
    }
  }

  /* cp-pagein (H9-12): not even the first read's frame could be allocated.
     Nothing was read, so nothing is known about the page: that is a frame
     shortage (-ENOMEM, the caller may reclaim and retry), never the gate's
     -EIO (which marks executable text VM_MAP_IOERR for good).  A later frame
     that is missing only shortens the agreement ladder; the device re-read
     below still decides with f[0]. */
  if (!f[0])
    return -ENOMEM;

  /* All-zero answers: prefer ANY non-zero page over an all-zero one, with
     a short back-off so a transient post-reset state can clear.
     M6/L69: A RETRY MUST NOT ASK THE CACHE THE SAME QUESTION.  The gate's
     reads all go through the block cache, so three agreeing all-zero answers
     prove only that the cache is consistent with itself: a frame published
     from a transfer that completed with status 0 and no DMA (the aborted-AIO
     shape) is served to every later reader, forever.  Before each retry, drop
     that page's cache entries so the bytes come from the device, and record
     one row with the verdict (`[TXT] PROBE`) plus whether the refill changed
     the answer.  A page the DEVICE really holds as zeros stays refused. */
  /* A page the device cannot deliver is either all zeros, a short read, or a
     torn page; ALL of them must ask the device once with the cache bypassed
     before the gate refuses.  (Measured: right after a reset the first read
     can come back 0 bytes — `[TXT] UNVERIFIED off=0x9AD000 reads=3 n0=0` —
     because the distrusted fill made the cache read fail, which is not
     evidence about the file either.) */
  if (!have && f[0]) {
    if (o->kind == VM_OBJ_FILE && o->file_start_cluster) {
      /* M6/L72: ask the probe first -- its cache-bypassed read is the one that
         succeeds when the device's later answers come back as zeros, and it
         verifies its own answer with a second agreeing read before handing it
         over. */
      uint64_t pb = frame_alloc();
      if (pb) {
        struct fat16_page_id pid;
        if (fat16_page_probe(o->file_start_cluster, (uint32_t)o->size,
                             (uint32_t)off, (uint8_t *)phys_to_virt(pb), &pid) == 1) {
          vm_frame_copy(dst, pb, FRAME_SIZE);
#ifdef KERNEL_MODE_UNIT_TEST
          if (vm_test_corrupt_publish) {
            vm_test_corrupt_publish = 0;
            volatile uint8_t *cz = (volatile uint8_t *)phys_to_virt(dst);
            for (int z = 0; z < 256; z++)
              cz[z] = 0;
          }
#endif
          /* M6/L77: verify(buf) == publish(buf).
             The probe verified `pb` (pointer, offset, nz, sum).  This is the
             copy that turned those bytes into the published page, so the two
             must be the same page: same pointer, same offset, `pb` unchanged
             since the verdict, `dst` byte-identical to `pb`.  If they are not,
             the bytes are NOT published -- the caller falls through to the
             device re-read below, which is an independent path to the same
             page.  A divergence is therefore a refused publish plus a [PBF]
             alarm, never a #UD at the faulting instruction. */
          if (vm_pub_identity("probeget", pb, dst, off, &pid)) {
            have = 1;
            fat16_page_drop_cache(o->file_start_cluster, (uint32_t)o->size,
                                  (uint32_t)off, FRAME_SIZE);
            {
              static int pr_rows;
              if (pr_rows < 12) {
                pr_rows++;
                struct kline kr;
                kl_init(&kr);
                kl_s(&kr, "[TXT] PROBEGET off=");
                kl_hex(&kr, (unsigned long)off);
                kl_s(&kr, " -> the probe's own cache-bypassed read (second"
                          " read agreed or was the zero replay); cache frame"
                          " was POISONED, published the device's bytes"
                          " (identity asserted)\n");
                kl_emit(&kr);
              }
            }
          }
        }
        frame_free(pb);
      }
    }
    /* THE DEVICE IS THE TRUTH.  The cache can hold a zero frame that was
       published from an aborted transfer, and then every cached read agrees
       with it for the rest of the run (measured L69: `device off` on this very
       LBA, `[BLKC] distrust ... frame dropped`, then `c_nz=0 valid=0xFF` for a
       page the device returns 3754 non-zero bytes for).  So when the cache
       says zeros, read the page once with the cache BYPASSED and believe that.
       A page the device really holds as zeros stays refused. */
    if (!have && o->kind == VM_OBJ_FILE && o->file_start_cluster && o->size) {
      uint64_t rv = frame_alloc();
      if (rv) {
        int rn = vm_read_page_from_device(o->file_start_cluster,
                                          (uint32_t)o->size, rv,
                                          (uint32_t)off, 1);
        if (rn == (int)FRAME_SIZE && !vm_page_zero(rv)) {
          vm_frame_copy(dst, rv, FRAME_SIZE);
          have = 1;
          /* The cache frame is a lie: drop it so no other reader (data or
             exec) is served it, and name the recovery. */
          fat16_page_drop_cache(o->file_start_cluster, (uint32_t)o->size,
                                (uint32_t)off, FRAME_SIZE);
          {
            static int raw_rows;
            if (raw_rows < 12) {
              raw_rows++;
              struct kline kr;
              kl_init(&kr);
              kl_s(&kr, saw_zero ? "[TXT] ZERO off=" : "[TXT] UNVERIFIED off=");
              kl_hex(&kr, (unsigned long)off);
              kl_s(&kr, " -> the DEVICE holds this page: cache frame was"
                        " POISONED (aborted transfer), dropped and published"
                        " the device's bytes\n");
              kl_emit(&kr);
            }
          }
        }
        frame_free(rv);
      }
    }
    extern uint64_t timer_get_ms(void);
    for (int k = 0; k < 3 && !have; k++) {
      uint64_t t0 = timer_get_ms();
      while (timer_get_ms() - t0 < 10)
        cpu_relax();
      if (o->kind == VM_OBJ_FILE && o->file_start_cluster)
        fat16_page_drop_cache(o->file_start_cluster, (uint32_t)o->size,
                              (uint32_t)off, FRAME_SIZE);
      if (o->kind == VM_OBJ_NFS) {
        const struct nfs_mount *m = nfs_mount_at((int)o->nfs_mount_idx);
        struct nfs_fh fh;
        fh.len = o->nfs_fh_len;
        if (!m || fh.len == 0 || fh.len > NFS_FH_MAX)
          break;
        for (uint32_t q = 0; q < fh.len; q++)
          fh.data[q] = o->nfs_fh[q];
        n[0] = nfs_read_file(m, &fh, (uint32_t)off, phys_to_virt(f[0]), FRAME_SIZE);
      } else if (o->kind == VM_OBJ_EXT2) {
        n[0] = ext2_obj_read(o, off, f[0]); /* cp/ext2b */
      } else {
        n[0] = fat16_read_direct_pos(o->file_start_cluster, (uint32_t)o->size,
                                     f[0], FRAME_SIZE, (uint32_t)off);
      }
      if (n[0] == (int)FRAME_SIZE && !vm_page_zero(f[0])) {
        vm_frame_copy(dst, f[0], FRAME_SIZE);
        vid.buf = f[0];
        vid.nz = vm_page_nz_sum(f[0], &vid.sum);
        vid_set = 1;
        have = 1;
        {
          static int refill_rows;
          if (refill_rows < 12) {
            refill_rows++;
            struct kline kr;
            kl_init(&kr);
            kl_s(&kr, "[TXT] ZERO off=");
            kl_hex(&kr, (unsigned long)off);
            kl_s(&kr, " -> REFILLED from the device after dropping the cache"
                      " (the zero frame was CACHED)\n");
            kl_emit(&kr);
          }
        }
      }
    }
  }

  static int txt_n, txt_bad;
  txt_n++;
  if (!have) {
    txt_bad++;
    if (txt_bad <= 8) {
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, saw_zero ? "[TXT] ZERO off=" : "[TXT] UNVERIFIED off=");
      kl_hex(&kl, (unsigned long)off);
      kl_s(&kl, " reads=");
      kl_i(&kl, got);
      kl_s(&kl, " n0=");
      kl_i(&kl, n[0]);
      kl_s(&kl, " -> not published\n");
      kl_emit(&kl);
    }
    if (zero_out)
      *zero_out = saw_zero;
  } else if ((txt_n % 512) == 0) {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[TXT] n=");
    kl_i(&kl, txt_n);
    kl_s(&kl, " bad=");
    kl_i(&kl, txt_bad);
    kl_c(&kl, '\n');
    kl_emit(&kl);
  }
  /* M6/L77: the last gate before the caller publishes `dst`.  The bytes that
     reach `dst` must be the bytes that were verified -- pointer, offset,
     source unchanged, destination equal.  A failure is a refusal (-EIO), not
     an executable zero page.  Checked BEFORE the source frames are freed: the
     identity is about `f[i]` as it was when it was copied. */
  if (have && vid_set && !vm_pub_identity("verify", vid.buf, dst, off, &vid)) {
    have = 0;
    if (zero_out)
      *zero_out = 0;
  }
  for (int i = 0; i < 3; i++)
    if (f[i])
      frame_free(f[i]);
  return have ? 0 : -EIO;
}

/* Fill-and-map one page of a VM_OBJ_FILE-backed region.  MUST be called
 * with NO lock held (it reads the disk, and fat_lock sits above vm_lock).
 * `cow` != 0 is a MAP_PRIVATE write: the object page is copied into a new
 * private frame and that frame is mapped, so the object's frame is never
 * written.  Mirrors v2_image_materialize's re-validate-then-map protocol —
 * a peer that wins the race costs one frame, never corruption.
 * Returns 0 (mapped, or a peer already mapped it), -ENOMEM, -EIO,
 * -EFAULT (region gone / no longer file-backed), -ESRCH (AS torn down). */
/* M6/L72: A DATA PAGE CAN BE POISONED TOO, AND NOBODY ASKS IT.
 *
 * L69's gate proves every EXECUTABLE page against the device.  A file-backed
 * DATA page has no gate: `vm_file_obj_materialize` publishes the page-cache
 * frame as-is, and an aborted transfer publishes 4 KiB of zeros there just as
 * readily as in text.  Zeros in a data page are indistinguishable from `.bss`,
 * so nothing alarms -- but a static pointer or a MonoClass* that reads back as
 * 0 turns into a NULL dereference in libmono, a garbage byte where the JIT
 * expects a call opcode, or a loop whose termination flag is always false.
 *
 * That is exactly the three shapes this lane sees at the same point of the
 * load: libmono+0x1EB680 chasing `**[rdi]` to 0x10, `x86-codegen.h:403`
 * patching a byte that is not a call, and the Loading.AsyncRead ping-pong that
 * allocates 4 KiB per iteration forever.  One poisoned data page can produce
 * all three.
 *
 * The rule: when the cache hands back an ALL-ZERO page for a file object, ask
 * the device ONCE (raw, cache bypassed).  If the device's page has content,
 * that zero page was a lie: publish the device's bytes and drop the unit.  A
 * page the file really holds as zeros answers zeros and the caller keeps the
 * cached page -- so `.bss`-like pages cost one read, not a behaviour change.
 * Returns a frame holding the device's bytes, or 0 (keep the cached page). */
static uint64_t vm_data_page_rescue(struct vm_object *o, uint64_t off) {
  if (!o || !o->size || off >= o->size)
    return 0;
  uint64_t fr = frame_alloc();
  if (!fr)
    return 0;
  int n = -1;
  if (o->kind == VM_OBJ_FILE && o->file_start_cluster) {
    n = fat16_read_direct_pos_raw(o->file_start_cluster, (uint32_t)o->size,
                                  fr, FRAME_SIZE, (uint32_t)off);
  } else if (o->kind == VM_OBJ_NFS) {
    const struct nfs_mount *m = nfs_mount_at((int)o->nfs_mount_idx);
    struct nfs_fh fh;
    fh.len = o->nfs_fh_len;
    if (m && fh.len && fh.len <= NFS_FH_MAX) {
      for (uint32_t k = 0; k < fh.len; k++)
        fh.data[k] = o->nfs_fh[k];
      n = nfs_read_file(m, &fh, (uint32_t)off, phys_to_virt(fr), FRAME_SIZE);
    }
  }
  if (n != (int)FRAME_SIZE || vm_page_zero(fr)) {
    frame_free(fr);
    return 0;
  }
  {
    static int rows;
    if (rows < 16) {
      rows++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[PDZ] off=");
      kl_hex(&kl, (unsigned long)off);
      kl_s(&kl, " size=");
      kl_i(&kl, (long)o->size);
      kl_s(&kl, o->kind == VM_OBJ_NFS ? " nfs" : " fat");
      kl_s(&kl, " cache=zero device=nz -> publishing the device's page\n");
      kl_emit(&kl);
    }
  }
  return fr;
}

static int vm_file_obj_materialize_once(struct addr_space *as, uint64_t a,
                                        int cow, int for_write, int who) {
  struct vm_object *o = 0;
  uint64_t off = 0;
  uint64_t fl = vm_lock_acq(__LINE__);
  struct vm_region *r = vm_region_find(as, a);
  if (as->ver != AS_V2 || !r || !r->obj ||
      (r->obj->kind != VM_OBJ_FILE && r->obj->kind != VM_OBJ_NFS &&
       r->obj->kind != VM_OBJ_EXT2) ||
      a < r->base || a + FRAME_SIZE > r->base + r->len) {
    vm_lock_rel(fl);
    return -EFAULT;
  }
  o = r->obj;
  off = (a - r->base) + r->obj_off;
  uint64_t r_base = r->base;
  uint64_t r_end = r->base + r->len;
  uint64_t r_obj_off = r->obj_off;
  uint16_t r_prot = r->prot;
  int is_exec = (r->prot & VM_PROT_EXEC) != 0;
  int pub_priv = (r->flags & VM_MAP_PRIVATE) != 0; /* for the row */
  int within = (off / FRAME_SIZE) < (uint64_t)o->nr_frames;
  vm_object_ref_locked(o); /* hold it across the unlocked disk read */
  vm_lock_rel(fl);

  uint64_t t_io = pf_tsc(); /* H7-fault: the page's source, cache or device */
  int src_err = 0; /* cp-pagein: why a 0 source is 0 (-ENOMEM or -EIO) */
  uint64_t src = 0;
  int used_pcache = 0;
  if (within) {
    if (o->pc_slot >= 0) {
      src_err = pcache_fault_page(o, off / FRAME_SIZE,
                                  (!pub_priv && for_write), &src);
      if (src_err == 0 && src)
        used_pcache = 1;
      else
        src = 0;
    } else {
      src = (o->kind == VM_OBJ_NFS)    ? nfs_obj_page(o, off, &src_err)
            : (o->kind == VM_OBJ_EXT2) ? ext2_obj_page(o, off, &src_err) /* cp/ext2b */
                                       : file_obj_page(o, off, &src_err);
    }
  }
  pfstat_io(pf_tsc() - t_io);
  uint64_t priv = 0;
  int beyond_eof = 0;
  if (!src) {
    /* GB-201: a page past the file's last page is the mapped DSO's BSS tail
       (ld.so maps p_memsz in one call).  It reads as zero.  A page *inside*
       the file that failed to read is still -EIO: zero-filling mapped text
       would corrupt the image. */
    uint64_t flz = vm_lock_acq(__LINE__);
    int beyond = (off / FRAME_SIZE) >= (uint64_t)o->nr_frames;
    vm_lock_rel(flz);
    if (!beyond) {
      vm_object_unref(o);
      /* cp-pagein (H9-12): a source that found no frame read nothing.  It is
         -ENOMEM (reclaim, retry, then an out-of-memory answer), never -EIO:
         -EIO marks executable text VM_MAP_IOERR for good and turns every
         later fault in it into SIGBUS (h4-l01: Wine's text, the game's own
         int3 handler, dead).  A read that failed is still -EIO. */
      return src_err == -ENOMEM ? -ENOMEM : -EIO;
    }
    /* C1-k4: a Linux-ABI address space gets Linux's answer for a page wholly
       past EOF -- SIGBUS/BUS_ADRERR (glibc's ld.so replaces such pages with
       anonymous MAP_FIXED before it touches them; Wine's image mapper the
       same).  GB-201's zero page stays for the native loaders. */
    if (as->layout == VM_LAYOUT_COMPAT) {
      vm_object_unref(o);
      return -ENXIO;
    }
    priv = frame_alloc_zeroed();
    if (!priv) {
      vm_object_unref(o);
      return -ENOMEM;
    }
    beyond_eof = 1; /* the zero frame IS the page: never copy or verify it */
  }

  /* M6/L63: AN EXECUTABLE PAGE MUST BE READ, NOT ASSUMED -- AND IT MUST BE
   * VERIFIED ON EVERY PUBLISH PATH, NOT ONLY THE COW ONE.
   *
   * L60 put the two-read gate inside `if (cow)`.  L62 §48.3 then found the
   * hole: vm_touch() computed `cow = write && PRIVATE`, so a READ-touch of a
   * private executable text page took the shared branch and published the
   * page-cache frame with no gate at all.  That is the only publisher that
   * can install an unverified exec page, and the soak's zero page at
   * 0x9AD000 is what it looks like from the outside.
   *
   * The rule now applies to every exec page this function publishes:
   *   - private (the DSO text case): a private frame is required anyway
   *     (the page must not be recycled under executing code), and the gate
   *     fills it from the file;
   *   - shared: the gate verifies the object's frame; if it agrees with the
   *     file the shared frame is kept (no sharing lost), if it does not, the
   *     verified private copy is published instead of executing zeros.
   * A gate failure is -EIO: an I/O error at the faulting instruction, never
   * a zero page.
   *
   * The verification itself: two independent reads that agree AND are not
   * all-zero are the page (all-zero is never a DSO text page: measured 0 of
   * 6 296 in UnityPlayer.so); a disagreement buys a third read; a short read
   * is never zero-extended into code.  Cost: one extra 4 KiB read per
   * executable page (UnityPlayer's text is 24.7 MiB of a 1.3 GiB load). */
  /* Page-cached VM_OBJ_EXT2 reads are already verified by the VirtIO-blk ext2
   * backend into the shared page cache; real large ELFs (e.g. Chrome's 225 MiB
   * PF_R|PF_X segment) contain legitimate 4 KiB all-zero alignment pages and
   * must share one physical page-cache copy across all child processes without
   * paying 3x raw re-reads per fault.  Keep the FAT16/NFS/uncached-ext2 gate
   * untouched for M6/L63 and test_vm_exec_page_{eio,nomem}. */
  int exec_backed = is_exec &&
                    ((o->kind == VM_OBJ_FILE && o->file_start_cluster) ||
                     o->kind == VM_OBJ_NFS ||
                     (o->kind == VM_OBJ_EXT2 && !used_pcache));
  /* M6/L72: an all-zero DATA page is the one shape the exec gate never sees.
     A single raw read is NOT enough evidence for a data page: a torn or
     wrong read published into .data corrupts a static pointer silently, and
     three runs aborted at startup with `object.c:1939 klass` while this was
     trusted.  The rescue is therefore diagnostic only: it RECORDS that the
     cache holds zeros where the device has content, and never publishes. */
  uint64_t rescue = 0;
  if (src && !is_exec && vm_page_zero(src)) {
    uint64_t t_rs = pf_tsc();
    rescue = vm_data_page_rescue(o, off);
    pfstat_io(pf_tsc() - t_rs);
  }
  if (rescue) { frame_free(rescue); rescue = 0; }
  int verified = (is_exec && o->kind == VM_OBJ_EXT2 && used_pcache) ? 1 : 0;
  int verify_zero = 0;
  if (!beyond_eof && (cow || exec_backed)) {
    priv = frame_alloc_zeroed();
    if (!priv) {
      if (rescue) frame_free(rescue);
      vm_object_unref(o);
      return -ENOMEM;
    }
    vm_frame_copy(priv, rescue ? rescue : src, FRAME_SIZE);
    if (exec_backed) {
      uint64_t t_vf = pf_tsc();
      int vrc = vm_exec_page_verify(o, off, priv, &verify_zero);
      pfstat_io(pf_tsc() - t_vf);
      if (vrc != 0) {
        frame_free(priv);
        vm_object_unref(o);
        return vrc == -ENOMEM ? -ENOMEM : -EIO; /* cp-pagein: see the gate */
      }
      verified = 1;
      /* tripwire on the page the ladder always dies in (see frame.c) */
      if (off == 0x757000ULL && !frame_watch_count())
        frame_watch(priv);
      if (!cow && vm_page_eq(priv, src)) {
        /* The cache page IS the file's page: keep the shared frame. */
        frame_free(priv);
        priv = 0;
      }
      /* else: the cache page disagreed with the file.  For a private
         mapping `priv` is the private copy we want; for a shared one the
         verified bytes are still the only safe thing to execute. */
    }
  }
  uint64_t phys = priv ? priv : (rescue ? rescue : src);
  int rc = 0;
  int pub_ok = 0;
  uint16_t pub_prot = 0;
  int rescue_published = 0;

  /* 64 KiB resident-only page-cache fault-around for read-only / MAP_PRIVATE
   * faults: pin up to 15 already-present adjacent pages under one pcache_lock
   * (zero extra disk I/O) and map them under the same vm_lock hold, slashing
   * ext2/DSO fault count ~8-14x across multi-process launches (Chrome). */
#define VM_FA_PAGES 16u
  uint64_t fa_phys[VM_FA_PAGES];
  uint64_t fa_start_va = 0, fa_start_pidx = 0;
  uint32_t fa_cnt = 0;
  int fa_pinned = 0;
  if (used_pcache && !cow && !for_write && !beyond_eof && !priv &&
      !exec_backed && who == VM_PW_FAULT_OBJ &&
      (pub_priv || !(r_prot & VM_PROT_WRITE))) {
    uint64_t win_lo = a & ~((uint64_t)VM_FA_PAGES * FRAME_SIZE - 1ULL);
    if (win_lo < r_base) win_lo = r_base;
    uint64_t win_hi = win_lo + (uint64_t)VM_FA_PAGES * FRAME_SIZE;
    if (win_hi > r_end) win_hi = r_end;
    if (win_hi > win_lo + FRAME_SIZE) {
      fa_start_va = win_lo;
      fa_start_pidx = ((win_lo - r_base) + r_obj_off) / FRAME_SIZE;
      fa_cnt = (uint32_t)((win_hi - win_lo) / FRAME_SIZE);
      if (fa_cnt > VM_FA_PAGES) fa_cnt = VM_FA_PAGES;
      uint32_t center = (uint32_t)((a - win_lo) / FRAME_SIZE);
      fa_pinned =
          pcache_pin_resident_batch(o, fa_start_pidx, fa_cnt, center, fa_phys);
    }
  }

  fl = vm_lock_acq(__LINE__);
  struct vm_region *r2 = vm_region_find(as, a);
  if (as->ver != AS_V2) {
    rc = -ESRCH;
  } else if (!r2 || a < r2->base || a + FRAME_SIZE > r2->base + r2->len) {
    rc = -EFAULT; /* region unmapped while we read */
  } else if (r2->obj != o || (a - r2->base) + r2->obj_off != off ||
             ((r2->flags & VM_MAP_PRIVATE) != 0) != pub_priv) {
    /* C1-pe: replaced while we read -- by another object, or by the SAME
       file at another offset (Wine maps one image's header and sections as
       separate MAP_FIXED views of one fd).  `off` is the old region's page:
       mapping it here would put the wrong file page under this VA.  Map
       nothing; the access refaults against the new region. */
    rc = 0;
  } else if (vm_arch_walk(as, a, 0) == 0) {
    rc = 0; /* a peer CPU mapped the page while we read: drop ours */
  } else {
    uint16_t lp = r2->prot;
    uint16_t lk = VMK_SHARED;
    if (priv || (rescue && phys == rescue)) {
      lk = r2->kind; /* private copy / rescued page: freeable, region kind */
    } else if (r2->flags & VM_MAP_PRIVATE) {
      /* An object frame in a private region is never handed out writable:
         the first write faults here and becomes a private copy. */
      lp = (uint16_t)(lp & ~VM_PROT_WRITE);
    } else if (used_pcache && (lp & VM_PROT_WRITE) && !for_write) {
      /* Clean MAP_SHARED page-cache frame: map read-only first so first store
         faults and marks PC_PAGE_DIRTY before upgrading to writable. */
      lp = (uint16_t)(lp & ~VM_PROT_WRITE);
    }
    if (vm_arch_map(as, a, phys, lp, lk) != 0) {
      rc = -ENOMEM;
    } else {
      as->resident_frames++;
      if (as->resident_frames > as->peak_frames)
        as->peak_frames = as->resident_frames;
      pub_ok = 1;
      pub_prot = lp;
      if (priv)
        priv = 0; /* the AS owns it now */
      if (rescue && !priv && phys == rescue)
        rescue_published = 1;
      /* Map already-resident fault-around neighbors inside the validated region. */
      if (fa_pinned > 0 && lk == VMK_SHARED &&
          fa_start_va >= r2->base &&
          fa_start_va + (uint64_t)fa_cnt * FRAME_SIZE <= r2->base + r2->len &&
          ((fa_start_va - r2->base) + r2->obj_off) ==
              fa_start_pidx * FRAME_SIZE) {
        for (uint32_t k = 0; k < fa_cnt; k++) {
          if (!fa_phys[k]) continue;
          uint64_t adj_va = fa_start_va + (uint64_t)k * FRAME_SIZE;
          if (vm_arch_walk(as, adj_va, 0) == 0) continue;
          if (vm_arch_map(as, adj_va, fa_phys[k], lp, VMK_SHARED) == 0) {
            as->resident_frames++;
            if (as->resident_frames > as->peak_frames)
              as->peak_frames = as->resident_frames;
          }
        }
      }
      rc = 0;
    }
  }
  vm_lock_rel(fl);
  if (fa_pinned > 0)
    pcache_unpin_batch(o, fa_start_pidx, fa_cnt, fa_phys,
                       used_pcache ? (off / FRAME_SIZE) : ~0ULL);
  else if (used_pcache)
    pcache_unpin_page(o, off / FRAME_SIZE);
#undef VM_FA_PAGES

  if (pub_ok)
    vm_pub_note(as, a, off, pub_prot, pub_priv,
                verified ? VM_PUB_FILE : VM_PUB_CACHE, phys, verified, who);
  if (rescue_published) {
    /* The zero page in the cache is a lie; make sure nobody else is served
       it (the L69 invariant, applied to data). */
    if (o->kind == VM_OBJ_FILE && o->file_start_cluster)
      fat16_page_drop_cache(o->file_start_cluster, (uint32_t)o->size,
                            (uint32_t)off, FRAME_SIZE);
  } else if (rescue && phys != rescue) {
    frame_free(rescue); /* copied into priv (or unused): not the AS's */
  }
  if (priv)
    frame_free(priv); /* only the failed-COW copy can reach here */
  vm_object_unref(o);
  return rc;
}


/* =====================================================================
 * cp-pagein (H9-12): A PAGE-IN THAT FOUND NO FRAME IS NOT AN I/O ERROR.
 *
 * h4-l01/l02 (lavapipe, 12 GiB): the game was ~11 GiB resident, the pool
 * was empty, and Wine's SIGTRAP handler needed a not-yet-read page of
 * Wine's text on the NFS /CP stage.  nfs_obj_page() returned 0 because
 * frame_alloc() did -- the same 0 as a failed read -- the materialize path
 * made it -EIO, vm_page_io_error() marked the executable region
 * VM_MAP_IOERR for good, and the handler (and the game) died by SIGBUS.  A
 * temporary shortage was reported, and made permanent, as an I/O error.
 *
 * Now the page sources and the exec gate say -ENOMEM when they could not
 * get a frame, and this wrapper answers a shortage the way Linux's fault
 * path does before VM_FAULT_OOM: reclaim, retry, bounded.
 *   round 1: the zeroed frames parked for faults (this CPU's stash and
 *            vmzero's pool, up to VM_ZP_N = 64 MiB).  They count as free
 *            (frame_parked) but frame_alloc() cannot hand them out, so a
 *            page source starves while they sit there;
 *   round 2: the clean page cache nobody maps (FAT16 / NFS cache entries
 *            whose object only the cache holds: file_obj_reclaim_unmapped).
 * The blk cache needs no round of its own: frame_alloc() already evicts it
 * to empty before it returns 0.  No lock is held here (the materialize
 * contract), nothing sleeps, and there are at most VM_PAGEIN_ROUNDS
 * retries.  What is still -ENOMEM after them goes back to the caller as
 * -ENOMEM: vm_touch answers ENOMEM to the syscall, the fault path answers
 * 3 (an out-of-memory kill, VM_FAULT_OOM's shape), and neither marks the
 * mapping.  A real read error never reaches this loop and keeps M6/L69's
 * EIO + VM_MAP_IOERR + SIGBUS exactly as before. */
#define VM_PAGEIN_ROUNDS 3
volatile uint32_t vm_pagein_nomem_n;         /* page-ins that found no frame */
volatile uint32_t vm_pagein_nomem_recovered; /* ... and mapped after reclaim */
volatile uint32_t vm_pagein_nomem_failed;    /* ... and stayed -ENOMEM */

static volatile uint64_t vm_zp_unpark_reclaims;

/* Give up to `max_frames` parked zeroed frames back to the frame allocator
 * bitmap.  Lock-safe outside frame_lock and non-IRQ: drains vm_zp[] first
 * (shared 64 MiB pool), then this CPU's vm_zs[] stash. */
static uint64_t vm_pagein_unpark_n(uint64_t max_frames) {
  uint64_t n = 0;
#if defined(__x86_64__)
  for (int k = 0; k < VM_ZP_N && n < max_frames; k++) {
    uint64_t f = vm_zs_irqoff(), fr = 0;
    while (__atomic_exchange_n(&vm_zp_lk, 1, __ATOMIC_ACQUIRE))
      __asm__ volatile("pause");
    if (vm_zp_n > 0)
      fr = vm_zp[--vm_zp_n];
    __atomic_store_n(&vm_zp_lk, 0, __ATOMIC_RELEASE);
    vm_zs_irqrestore(f);
    if (!fr)
      break;
    frame_parked_add(-1);
    frame_free(fr);
    n++;
  }
  for (int k = 0; k < VM_ZSTASH && n < max_frames; k++) {
    uint64_t f = vm_zs_irqoff(), fr = 0;
    uint32_t c = get_cpuid();
    if (c < MAX_CPUS && vm_zs[c].n > 0)
      fr = vm_zs[c].fr[--vm_zs[c].n];
    vm_zs_irqrestore(f);
    if (!fr)
      break;
    frame_parked_add(-1);
    frame_free(fr);
    n++;
  }
  if (n > 0)
    __atomic_fetch_add(&vm_zp_unpark_reclaims, 1, __ATOMIC_RELAXED);
#else
  (void)max_frames;
#endif
  return n;
}

static uint64_t vm_pagein_unpark(void) {
  return vm_pagein_unpark_n((uint64_t)-1);
}

static int vm_file_obj_materialize(struct addr_space *as, uint64_t a,
                                   int cow, int for_write, int who) {
  uint64_t unp0 = __atomic_load_n(&vm_zp_unpark_reclaims, __ATOMIC_RELAXED);
  int rc = vm_file_obj_materialize_once(as, a, cow, for_write, who);
  if (rc != -ENOMEM) {
    if (rc == 0 &&
        __atomic_load_n(&vm_zp_unpark_reclaims, __ATOMIC_RELAXED) != unp0)
      __atomic_add_fetch(&vm_pagein_nomem_recovered, 1, __ATOMIC_RELAXED);
    return rc;
  }
  uint32_t ev = __atomic_add_fetch(&vm_pagein_nomem_n, 1, __ATOMIC_RELAXED);
  uint64_t unparked = 0;
  int dropped = 0, rounds = 0;
  for (int round = 1; round <= VM_PAGEIN_ROUNDS && rc == -ENOMEM; round++) {
    if (round == 1)
      unparked += vm_pagein_unpark();
    else if (round == 2)
      dropped += file_obj_reclaim_unmapped() + (int)pcache_evict_pages(64);
    else
      dropped += vm_reclaim_pages_skip(16, 1, 1, as, a);
    rounds = round;
    rc = vm_file_obj_materialize_once(as, a, cow, for_write, who);
  }
  if (rc == -ENOMEM)
    __atomic_add_fetch(&vm_pagein_nomem_failed, 1, __ATOMIC_RELAXED);
  else if (rc == 0)
    __atomic_add_fetch(&vm_pagein_nomem_recovered, 1, __ATOMIC_RELAXED);
  /* One row per event for the first 16, then every 256th: a shortage is
     rare, but a guest at its wall can take many in a row. */
  if (ev <= 16 || (ev % 256) == 0) {
    int okind = -1, prot = 0;
    uint64_t base = 0, len = 0;
    uint64_t fl = vm_lock_acq(__LINE__);
    struct vm_region *r = vm_region_find(as, a);
    if (r && a >= r->base && a < r->base + r->len) {
      okind = r->obj ? (int)r->obj->kind : -1;
      prot = (int)r->prot;
      base = r->base;
      len = r->len;
    }
    vm_lock_rel(fl);
    struct process *cp = current_process();
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[PAGEIN-NOMEM] n=");
    kl_i(&kl, (long)ev);
    kl_s(&kl, " pid=");
    kl_i(&kl, cp ? cp->pid : -1);
    kl_s(&kl, " va=");
    kl_hex(&kl, (unsigned long)a);
    kl_s(&kl, " region=");
    kl_hex(&kl, (unsigned long)base);
    kl_s(&kl, "+");
    kl_hex(&kl, (unsigned long)len);
    kl_s(&kl, " prot=");
    kl_i(&kl, prot);
    kl_s(&kl, okind == VM_OBJ_NFS ? " src=nfs" : okind == VM_OBJ_EXT2 ? " src=ext2"
              : okind == VM_OBJ_FILE ? " src=fat" : " src=?");
    kl_s(&kl, who == VM_PW_FAULT_OBJ ? " via=fault" : " via=touch");
    kl_s(&kl, " unparked=");
    kl_i(&kl, (long)unparked);
    kl_s(&kl, " cache_dropped=");
    kl_i(&kl, dropped);
    kl_s(&kl, " rounds=");
    kl_i(&kl, rounds);
    kl_s(&kl, " free=");
    kl_i(&kl, frame_free_count());
    kl_s(&kl, rc == 0 ? " -> recovered (page mapped after reclaim)\n"
              : rc == -ENOMEM ? " -> ENOMEM (no frame: out of memory, NOT an I/O error; mapping not marked)\n"
                              : " -> retry ended in another error\n");
    kl_emit(&kl);
  }
  return rc;
}

/* ---------------------------------------------------------------------
 * C1-fork: copy-on-write sharing of private frames across fork (x86_64).
 *
 * fork used to copy every resident private page (D10's resident-copy fork).
 * Besides the copy itself, that hands the child frames the guest has never
 * touched, and on strix each first touch of fresh guest RAM can stall the
 * vCPU in the host's THP compaction for tens to hundreds of ms
 * (docs/cp-fork.md §2).  Now a private leaf is SHARED between parent and
 * child: both leaves become read-only with the COW bit, and this table
 * counts the address spaces that map the frame.  An entry exists only while
 * the count is >= 2; no entry means the one remaining mapper owns the frame.
 *   - a write fault (or a kernel write through vm_touch/vm_kwrite) on a COW
 *     leaf copies the frame when it is still shared, or just takes the leaf
 *     back writable when this AS is the last mapper (vm_cow_share_break_locked);
 *   - every path that drops a leaf releases through x64_leaf_release /
 *     vm_arch_unmap_keep, which free the frame only for the last mapper;
 *   - mprotect keeps a COW leaf read-only (vm_arch_prot).
 * The table is open-addressed (linear probing, backward-shift deletion), a
 * static 2^20 entries (8 MiB .bss on x86_64); when it is 3/4 full (786k
 * shared frames = 3 GiB) a fork falls back to copying.  Lock order: vm_lock -> cowt_lock (teardown takes
 * cowt_lock alone). */
#define COWT_BITS 20
#define COWT_N (1u << COWT_BITS)
struct cowt_ent {
  uint32_t pfn1; /* pfn + 1; 0 = empty */
  uint32_t n;    /* mappers, >= 2 */
};
#ifdef __x86_64__
static struct cowt_ent cowt_tab[COWT_N]; /* 8 MiB of .bss, x86_64 only */
static struct cowt_ent *const cowt = cowt_tab;
#else
static struct cowt_ent *const cowt = 0; /* ARM never shares (vm_clone_cow_share) */
#endif
static uint32_t cowt_used;
static spinlock_t cowt_lock;
static volatile int cowt_state; /* 0 not yet, 1 initializing, 2 ready */

/* The table is static (so no fork ever allocates for it, and frame counts
   around a fork stay exact); only the lock needs a one-time init. */
static int cowt_ready(void) {
#ifndef __x86_64__
  return 0;
#else
  int st = __atomic_load_n(&cowt_state, __ATOMIC_ACQUIRE);
  if (st == 2)
    return 1;
  int expect = 0;
  if (__atomic_compare_exchange_n(&cowt_state, &expect, 1, 0, __ATOMIC_ACQ_REL,
                                  __ATOMIC_ACQUIRE)) {
    spinlock_init(&cowt_lock);
    __atomic_store_n(&cowt_state, 2, __ATOMIC_RELEASE);
    return 1;
  }
  while (__atomic_load_n(&cowt_state, __ATOMIC_ACQUIRE) != 2)
    ;
  return 1;
#endif
}

static uint32_t cowt_home(uint32_t pfn1) {
  return (pfn1 * 2654435761u) >> (32 - COWT_BITS);
}

/* slot of pfn1, or the empty slot where it would go (cowt_lock held) */
static uint32_t cowt_slot(uint32_t pfn1, int *found) {
  uint32_t i = cowt_home(pfn1);
  for (;;) {
    if (cowt[i].pfn1 == pfn1) {
      *found = 1;
      return i;
    }
    if (cowt[i].pfn1 == 0) {
      *found = 0;
      return i;
    }
    i = (i + 1) & (COWT_N - 1);
  }
}

static void cowt_delete(uint32_t i) { /* backward-shift deletion */
  uint32_t j = i;
  for (;;) {
    j = (j + 1) & (COWT_N - 1);
    if (cowt[j].pfn1 == 0)
      break;
    uint32_t h = cowt_home(cowt[j].pfn1);
    /* move j into the hole at i unless its home lies cyclically in (i, j] */
    int in_range = (i <= j) ? (h > i && h <= j) : (h > i || h <= j);
    if (!in_range) {
      cowt[i] = cowt[j];
      i = j;
    }
  }
  cowt[i].pfn1 = 0;
  cowt[i].n = 0;
  cowt_used--;
}

int vm_cow_frame_get(uint64_t phys) {
  if (!cowt_ready())
    return -1;
  uint32_t pfn1 = (uint32_t)(phys / FRAME_SIZE) + 1;
  uint64_t fl = spinlock_acquire_irqsave(&cowt_lock);
  int found = 0;
  uint32_t i = cowt_slot(pfn1, &found);
  int rc = 0;
  if (found) {
    cowt[i].n++;
  } else if (cowt_used < COWT_N / 4 * 3) {
    cowt[i].pfn1 = pfn1;
    cowt[i].n = 2; /* the AS that had it and the new one */
    cowt_used++;
  } else {
    rc = -1; /* full: the caller copies instead */
  }
  spinlock_release_irqrestore(&cowt_lock, fl);
  return rc;
}

static int cowt_put_locked(uint64_t phys) {
  uint32_t pfn1 = (uint32_t)(phys / FRAME_SIZE) + 1;
  int found = 0;
  uint32_t i = cowt_slot(pfn1, &found);
  if (found) {
    if (--cowt[i].n <= 1)
      cowt_delete(i); /* one mapper left: it owns the frame now */
  }
  return found ? 0 : 1;
}

int vm_cow_frame_put(uint64_t phys) {
  if (__atomic_load_n(&cowt_state, __ATOMIC_ACQUIRE) != 2)
    return 1; /* no table: nothing was ever shared */
  uint64_t fl = spinlock_acquire_irqsave(&cowt_lock);
  int r = cowt_put_locked(phys);
  spinlock_release_irqrestore(&cowt_lock, fl);
  return r;
}

/* C1-fork: release a batch of COW frames under one cowt_lock hold (the
   teardown of an exec'd fork child drops every shared frame at once).
   phys[i] is set to 0 for frames another AS still maps; the caller frees
   the rest. */
void vm_cow_frame_put_batch(uint64_t *phys, int n) {
  if (__atomic_load_n(&cowt_state, __ATOMIC_ACQUIRE) != 2)
    return;
  uint64_t fl = spinlock_acquire_irqsave(&cowt_lock);
  for (int i = 0; i < n; i++)
    if (!cowt_put_locked(phys[i]))
      phys[i] = 0;
  spinlock_release_irqrestore(&cowt_lock, fl);
}

int vm_cow_frame_shared(uint64_t phys) {
  if (__atomic_load_n(&cowt_state, __ATOMIC_ACQUIRE) != 2)
    return 0;
  uint32_t pfn1 = (uint32_t)(phys / FRAME_SIZE) + 1;
  uint64_t fl = spinlock_acquire_irqsave(&cowt_lock);
  int found = 0;
  (void)cowt_slot(pfn1, &found);
  spinlock_release_irqrestore(&cowt_lock, fl);
  return found;
}

/* Break the copy-on-write share of the present COW leaf at `a` for a write
 * (caller holds vm_lock; the region allows the write).  Returns 0 when the
 * leaf was taken back in place (this AS was the last mapper), 1 when the page
 * now has a private copy (the caller owes vm_arch_shootdown(as) after
 * dropping the lock: other threads may still translate to the shared frame),
 * or -ENOMEM. */
static int vm_cow_share_break_locked(struct addr_space *as, struct vm_region *r,
                                     uint64_t a, uint64_t leaf) {
#ifdef __x86_64__
  uint64_t ph = vm_arch_leaf_phys(leaf);
  if (!vm_cow_frame_shared(ph)) {
    vm_arch_cow_clear(as, a, r->prot);
    return 0;
  }
  uint64_t fr = vm_zframe(); /* H7-fault: a frame touched before vm_lock */
  if (!fr)
    return -ENOMEM;
  vm_frame_copy(fr, ph, FRAME_SIZE);
  vm_arch_unmap(as, a); /* drops this AS's share (the frame stays the peer's) */
  if (vm_arch_map(as, a, fr, r->prot, r->kind) != 0) {
    frame_free(fr);
    as->resident_frames--; /* the page is absent now; a refault zero-fills */
    return -ENOMEM;
  }
  vm_pub_note(as, a, (a - r->base) + r->obj_off, r->prot,
              (r->flags & VM_MAP_PRIVATE) != 0, VM_PUB_COPY, fr, 1, VM_PW_COW);
  return 1;
#else
  (void)as; (void)r; (void)a; (void)leaf;
  return 0;
#endif
}

/* C1-pe: the shootdown a copy-on-write owes the other CPUs.  The page's old
 * leaf named the object's frame read-only; any CPU running a thread of this
 * AS may hold that translation and would keep reading the pre-write bytes
 * after the writer's store (Linux: ptep_clear_flush in wp_page_copy).  Call
 * with NO spinlock held.  [PECOW] counts the COWs that really had such
 * peers (x86_64: the shootdown's target count) -- on a kernel without this
 * shootdown each of them could serve a stale page. */
static uint32_t pe_cow_n, pe_cow_peer_n;
static void vm_cow_shootdown(struct addr_space *as, int pid, uint64_t va, int okind,
                             uint64_t off, int kernel_write) {
  pfstat_shoot_site(PFS_COW);
  vm_arch_shootdown(as);
  uint32_t n = __atomic_add_fetch(&pe_cow_n, 1u, __ATOMIC_RELAXED);
#ifdef __x86_64__
  extern int vm_arch_last_shootdown_targets(void);
  int peers = vm_arch_last_shootdown_targets();
  if (!peers)
    return;
  uint32_t k = __atomic_add_fetch(&pe_cow_peer_n, 1u, __ATOMIC_RELAXED);
  if (k <= 24 || (k & 1023u) == 0) {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[PECOW] cow_with_peers=");
    kl_i(&kl, (long)k);
    kl_s(&kl, " cows=");
    kl_i(&kl, (long)n);
    kl_s(&kl, " pid=");
    kl_i(&kl, (long)pid);
    kl_s(&kl, " va=");
    kl_hex(&kl, (unsigned long)va);
    kl_s(&kl, " peers=");
    kl_i(&kl, (long)peers);
    kl_s(&kl, okind == VM_OBJ_NFS ? " obj=nfs" : okind == VM_OBJ_EXT2 ? " obj=ext2"
                 : okind == VM_OBJ_FILE ? " obj=fat" : " obj=anon");
    kl_s(&kl, " off=");
    kl_hex(&kl, (unsigned long)off);
    kl_s(&kl, kernel_write ? " by=kernel\n" : " by=user\n");
    kl_emit(&kl);
  }
#else
  (void)n; (void)pid; (void)va; (void)okind; (void)off; (void)kernel_write;
#endif
}

int vm_touch(struct process *p, uint64_t va, uint64_t len, int write) {
  if (!p || !p->as)
    return -1;
  struct addr_space *as = p->as;
  if (len == 0)
    len = 1;
  if (!vm_range_is_user(as, va, len))
    return -1;
  uint64_t end = va + len - 1;
  int retouch = 0;
  int oom_retry = 0;
  uint32_t pages = 0;
  for (uint64_t a = va & ~0xFFFULL; a <= end; a += FRAME_SIZE) {
    if (pages && (pages & 31u) == 0)
      vm_arch_tlb_poll();
    pages++;
    vm_zstash_fill(); /* H7-fault: no lock held */
    uint64_t fl = vm_lock_acq(__LINE__);
    struct vm_region *r = vm_region_find(as, a);
    if (!r || a + FRAME_SIZE > r->base + r->len) {
      vm_lock_rel(fl);
      return -1; /* -EFAULT: hole / region crossed mid-page */
    }
    if (write && !(r->prot & VM_PROT_WRITE)) {
      vm_lock_rel(fl);
      return -1; /* -EFAULT */
    }
    if (!write && !(r->prot & VM_PROT_READ)) {
      vm_lock_rel(fl);
      return -1;
    }
    /* M6/L69: a mapping whose page-in already failed with EIO answers the
       same error without another device read (see VM_MAP_IOERR). */
    if (r->flags & VM_MAP_IOERR) {
      vm_lock_rel(fl);
      return -1;
    }
    /* Swap-in: if a non-present swap PTE backs this page, swap it back in
       outside vm_lock and re-validate the page. */
    {
      uint64_t raw_pte = 0;
      if (vm_arch_walk_raw(as, a, &raw_pte) == 0 && mmu_pte_is_swap(raw_pte)) {
        uint32_t slot = (uint32_t)mmu_swap_pte_slot(raw_pte);
        int drc = swap_slot_dup(slot);
        vm_lock_rel(fl);
        if (drc != 0)
          return -1;
        int src = vm_swapin_page(process_group(p), as, a, slot, 1);
        if (src != 0)
          return (src == -ENOMEM) ? -2 : -1;
        if (++retouch < 8)
          a -= FRAME_SIZE;
        continue;
      }
    }
    /* S3/S4 (design sections 3/4.1): demand-materialize an absent page.
       HEAP/ANON/STACK are anonymous zero-fill; an object-backed region
       (memfd / MAP_SHARED anon) materializes from the object and maps the
       object's frame shared (never freed by unmap/teardown). */
    if (vm_arch_walk(as, a, 0) != 0) {
      /* L9 (pagein): a lazy IMAGE page must be filled from the image
         file — the anonymous zero-fill below would corrupt the image.  The
         disk read runs WITHOUT vm_lock (v2_image_materialize takes it
         itself for the final map). */
      if (r->kind == VMK_IMG && as->img_active) {
        vm_lock_rel(fl);
        int mrc = v2_image_materialize(as, a);
        if (mrc != 0)
          return (mrc == -ENOMEM) ? -2 : -1;
        continue;
      }
      /* so-vm lane A: a VM_OBJ_FILE page is read from the file, one page at
         a time, outside vm_lock (disk I/O).  A write into a MAP_PRIVATE
         mapping materializes the page privately, straight into a copy. */
      if (r->obj && (r->obj->kind == VM_OBJ_FILE ||
                     r->obj->kind == VM_OBJ_NFS ||
                     r->obj->kind == VM_OBJ_EXT2)) { /* cp/ext2b */
        /* M6/L63: the exec clause is the L62 fix.  A READ-touch of an
           executable page is a publish for execution just as much as a
           write is: without `is_exec` here the page took the shared branch
           and skipped L60's verification entirely (the 0x9AD000 publish). */
        int is_exec = (r->prot & VM_PROT_EXEC) != 0;
        int cow = (write || is_exec) && (r->flags & VM_MAP_PRIVATE);
        vm_lock_rel(fl);
        int mrc = vm_file_obj_materialize(as, a, cow, write, VM_PW_TOUCH_OBJ);
        if (mrc != 0)
          return (mrc == -ENOMEM) ? -2 : -1;
        /* C1-pe: look at this page again -- the fill maps nothing when the
           region was replaced during the read (bounded). */
        if (++retouch < 8)
          a -= FRAME_SIZE;
        continue;
      }
      /* cp/wine2: MAP_PRIVATE over a memfd / tmpfs object (no disk I/O). */
      if (r->obj && (r->flags & VM_MAP_PRIVATE)) {
        int prc = vm_obj_private_fill_locked(as, r, a, write, VM_PW_TOUCH_OBJ);
        vm_lock_rel(fl);
        if (prc == -ENOMEM && oom_retry < 6 &&
            vm_reclaim_pages_skip(16, 1, 1, as, a) > 0 &&
            !process_group(p)->oom_killed) {
          oom_retry++;
          a -= FRAME_SIZE;
          continue;
        }
        if (prc != 0)
          return (prc == -ENOMEM) ? -2 : -1;
        oom_retry = 0;
        continue;
      }
      uint64_t fr;
      int shared = (r->obj != 0);
      if (shared) {
        fr = vm_object_page_locked(r->obj, (a - r->base) + r->obj_off);
        if (!fr) {
          vm_lock_rel(fl);
          if (oom_retry < 6 && vm_reclaim_pages_skip(16, 1, 1, as, a) > 0 &&
              !process_group(p)->oom_killed) {
            oom_retry++;
            a -= FRAME_SIZE;
            continue;
          }
          return -2; /* -ENOMEM */
        }
      } else {
        fr = vm_zframe(); /* H7-fault: zeroed before vm_lock */
        if (!fr) {
          vm_lock_rel(fl);
          if (oom_retry < 6 && vm_reclaim_pages_skip(16, 1, 1, as, a) > 0 &&
              !process_group(p)->oom_killed) {
            oom_retry++;
            a -= FRAME_SIZE;
            continue;
          }
          return -2; /* -ENOMEM */
        }
      }
      int rc = vm_arch_map(as, a, fr, r->prot, shared ? VMK_SHARED : r->kind);
      if (rc != 0) {
        if (!shared)
          frame_free(fr); /* the object still owns a shared frame */
        vm_lock_rel(fl);
        if (oom_retry < 6 && vm_reclaim_pages_skip(16, 1, 1, as, a) > 0 &&
            !process_group(p)->oom_killed) {
          oom_retry++;
          a -= FRAME_SIZE;
          continue;
        }
        return -2;
      }
      as->resident_frames++;
      if (as->resident_frames > as->peak_frames)
        as->peak_frames = as->resident_frames;
      /* M6/L63: provenance.  This branch only ever publishes an ANONYMOUS
         page (zero-fill) or an anonymous object's page: both are `src=zero`
         by definition, so an executable page here is a JIT/anon page whose
         bytes the writer supplies -- legal, counted, never alarmed. */
      /* H7-fault: noted after vm_lock (see vm_handle_fault's anon path) */
      uint64_t pub_off = (a - r->base) + r->obj_off;
      uint16_t pub_prot = r->prot;
      vm_lock_rel(fl);
      vm_pub_note(as, a, pub_off, pub_prot, !shared, VM_PUB_ZERO, fr, 0,
                  VM_PW_TOUCH_ANON);
      retouch = 0;
      oom_retry = 0;
      continue;
    } else if (write && vm_touch_leaf_cow_locked(as, a)) {
      /* C1-fork: a kernel write into a page shared copy-on-write since a
         fork must land in this AS's own copy (vm_kwrite stores through the
         leaf's frame). */
      uint64_t leaf = 0;
      (void)vm_arch_walk(as, a, &leaf);
      int brc = vm_cow_share_break_locked(as, r, a, leaf);
      vm_lock_rel(fl);
      if (brc < 0) {
        if (oom_retry < 6 && vm_reclaim_pages_skip(16, 1, 1, as, a) > 0 &&
            !process_group(p)->oom_killed) {
          oom_retry++;
          a -= FRAME_SIZE;
          continue;
        }
        return -2;
      }
      if (brc > 0) {
        pfstat_shoot_site(PFS_COWSHARE);
        vm_arch_shootdown(as);
      }
      retouch = 0;
      oom_retry = 0;
      continue;
    } else if (write && !r->obj) {
      /* Swap-out write-protect race: restore writable leaf for a private anon
         page temporarily demoted to RO by the swapper (swap-out detects the
         restored writable bit and aborts without data loss). */
      uint64_t leaf = 0;
      if (vm_arch_walk(as, a, &leaf) == 0 &&
          !vm_arch_leaf_is_writable(leaf) &&
          !vm_arch_leaf_is_shared(leaf) &&
          !vm_cow_frame_shared(vm_arch_leaf_phys(leaf))) {
        vm_arch_prot(as, a, r->prot);
        vm_lock_rel(fl);
        vm_arch_flush_va(as, a);
        retouch = 0;
        oom_retry = 0;
        continue;
      }
      vm_lock_rel(fl);
      retouch = 0;
      oom_retry = 0;
      continue;
    } else if (write && r->obj && (r->flags & VM_MAP_PRIVATE) &&
               vm_touch_leaf_ro_locked(as, a)) {
      /* so-vm lane A: a kernel-side write into a MAP_PRIVATE file page must
         break the copy exactly like a user write fault, or it would dirty
         the page cache every other mapping shares.  cp/wine2: the test is
         the user fault's (a read-only leaf in a region that allows the
         write), not "the leaf IS the object's current frame": vm_kwrite
         writes through whatever leaf is present, so a read-only leaf whose
         frame the object no longer names (truncate + regrow, a replaced
         file object) must be copied too, never written in place. */
      int okind = r->obj->kind;
      uint64_t ooff = (a - r->base) + r->obj_off;
      if (vm_cow_page_locked(as, r, a) != 0) {
        vm_lock_rel(fl);
        if (oom_retry < 6 && vm_reclaim_pages_skip(16, 1, 1, as, a) > 0 &&
            !process_group(p)->oom_killed) {
          oom_retry++;
          a -= FRAME_SIZE;
          continue;
        }
        return -2; /* -ENOMEM */
      }
      /* C1-pe: the kernel's write lands in the copy; every other CPU must
         stop translating this VA to the object's frame first (V3). */
      vm_lock_rel(fl);
      vm_cow_shootdown(as, p->pid, a, okind, ooff, 1);
      retouch = 0;
      oom_retry = 0;
      continue;
    } else if (write && r->obj && !(r->flags & VM_MAP_PRIVATE) &&
               r->obj->pc_slot >= 0 && vm_touch_leaf_ro_locked(as, a)) {
      struct vm_object *o = r->obj;
      uint64_t pidx = ((a - r->base) + r->obj_off) / FRAME_SIZE;
      uint16_t want_prot = r->prot;
      uint64_t leaf = 0;
      (void)vm_arch_walk(as, a, &leaf);
      vm_object_ref_locked(o);
      vm_lock_rel(fl);

      pcache_mark_dirty(o, pidx);

      fl = vm_lock_acq(__LINE__);
      struct vm_region *r2 = vm_region_find(as, a);
      uint64_t leaf2 = 0;
      if (as->ver == AS_V2 && r2 && r2->obj == o &&
          !(r2->flags & VM_MAP_PRIVATE) && (r2->prot & VM_PROT_WRITE) &&
          vm_arch_walk(as, a, &leaf2) == 0 &&
          vm_arch_leaf_phys(leaf2) == vm_arch_leaf_phys(leaf)) {
        vm_arch_prot(as, a, want_prot);
      }
      vm_lock_rel(fl);
      vm_arch_flush_va(as, a);
      vm_object_unref(o);
      retouch = 0;
      continue;
    }
    vm_lock_rel(fl);
    retouch = 0;
  }
  return 0;
}

/* C1-k7 (docs/cp-k7.md §3): is every page of [va, va+len) already mapped
 * with the access, in the address space this CPU runs?  Lock-free; a "no"
 * only means vm_touch must look (and materialize, break COW, or refuse). */
static int vm_range_fast_ok(struct process *p, uint64_t va, uint64_t len, int write) {
#ifdef __x86_64__
  if (!p || !p->as || p->as->ver != AS_V2 || len == 0 || len > (64ULL << 20) ||
      !vm_range_is_user(p->as, va, len))
    return 0;
  uint64_t end = va + len - 1;
  for (uint64_t a = va & ~0xFFFULL; a <= end; a += FRAME_SIZE) {
    uint64_t pa;
    if (vm_arch_fast_leaf(p->as, a, write, &pa) != 0)
      return 0;
  }
  return 1;
#else
  (void)p; (void)va; (void)len; (void)write;
  return 0;
#endif
}

int vm_range_ok(struct process *p, uint64_t va, uint64_t len, int write) {
  if (vm_range_fast_ok(p, va, len == 0 ? 1 : len, write))
    return 0;
  return vm_touch(p, va, len, write) == 0 ? 0 : -1;
}

/* SEC-2 (security-plan.md #2): atomic validate+read of user memory.
 * The old syscall pattern was "validate the range once, then dereference
 * byte-by-byte in kernel mode" — a peer thread that unmapped (or mprotected)
 * mid-copy turned the kernel-mode read into a fault on a freed frame.
 * This primitive closes that window: each page is demand-materialized with
 * vm_touch (outside the lock, per the L9 contract), then re-validated AND
 * copied out under vm_lock — the same lock every map/unmap/protect path
 * takes — so no peer can pull the mapping or free the frame between the
 * walk and the copy.  The bytes are read through the kernel direct map
 * (kernel VA == phys, both arches), mirroring vm_kwrite's write side; this
 * makes the copy safe in any context, not only with the target's tables
 * active.  v1 processes (no address space) keep the legacy window rule:
 * that RAM is statically direct-mapped and always resident, so a bounded
 * read there cannot fault.  With no process context at all there is
 * nothing to validate against — reject rather than guess. */
/* C1-k7 (docs/cp-k7.md §3): the copy fast path.  The locked path below
 * costs three vm_lock round trips and three region lookups per page (the
 * caller's validation touch, this function's touch, the copy), and vm_lock
 * is one lock for every address space: under the game every syscall that
 * passes a struct serialised on it.  For the address space this CPU runs
 * (the normal case: a thread's own syscall), a present leaf that already
 * grants the access is copied straight through the direct map with no lock:
 * interrupts stay off from the lookup to the end of the page's copy, and a
 * peer's munmap/mprotect drops or downgrades a leaf only through a shootdown
 * that waits for this CPU (C1-k4), so the frame cannot be released or the
 * protection taken away before the copy is done -- the same guarantee a
 * user-mode access on this CPU has.  A page that is absent, read-only for a
 * write, copy-on-write or outside the direct map is not copied here: the
 * caller falls back to the locked path, which materializes, breaks COW or
 * refuses exactly as before.  0 = copied; -1 = take the locked path (a
 * partial write already done is redone in full by it). */
int vm_copy_fast(struct process *p, uint64_t va, void *buf, int len, int write) {
#ifdef __x86_64__
  extern void *memcpy(void *dst, const void *src, unsigned long n);
  if (!p || !p->as || len <= 0 || p->as->ver != AS_V2 ||
      !vm_range_is_user(p->as, va, (uint64_t)len))
    return -1;
  struct addr_space *as = p->as;
  unsigned char *b = (unsigned char *)buf;
  for (int i = 0; i < len;) {
    uint64_t a = va + (uint64_t)i;
    int in_page = (int)(FRAME_SIZE - (a & (FRAME_SIZE - 1)));
    if (in_page > len - i)
      in_page = len - i;
    uint64_t fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl) : : "memory");
    uint64_t pa = 0;
    int ok = vm_arch_fast_leaf(as, a, write, &pa) == 0;
    if (ok) {
      if (write)
        memcpy(phys_to_virt(pa), b + i, (unsigned long)in_page);
      else
        memcpy(b + i, phys_to_virt(pa), (unsigned long)in_page);
    }
    if (fl & 0x200)
      __asm__ volatile("sti" ::: "memory");
    if (!ok)
      return -1;
    i += in_page;
  }
  return 0;
#else
  (void)p; (void)va; (void)buf; (void)len; (void)write;
  return -1;
#endif
}

int vm_user_read(struct process *p, uint64_t va, void *dst, int len) {
  if (!dst || len <= 0)
    return 0;
  if (!p)
    return -1; /* SEC-2: no context -> user memory is unvalidatable */
  if (vm_copy_fast(p, va, dst, len, 0) == 0)
    return 0;
  unsigned char *d = (unsigned char *)dst;

  if (!p->as) {
    /* v1 legacy window — same arithmetic as the arch sys_user_range
       fallback.  Statically mapped: validate+read cannot race. */
    if (va < USER_VIRT_BASE || (uint64_t)len > USER_REGION_SIZE)
      return -1;
    if (va - USER_VIRT_BASE > USER_REGION_SIZE - (uint64_t)len)
      return -1;
    for (int i = 0; i < len; i++)
      d[i] = *(volatile unsigned char *)(va + (uint64_t)i);
    return 0;
  }

  struct addr_space *as = p->as;
  if (!vm_range_is_user(as, va, (uint64_t)len))
    return -1;

  for (int i = 0; i < len;) {
    uint64_t a = va + (uint64_t)i;
    uint64_t page = a & ~(uint64_t)(FRAME_SIZE - 1);
    int in_page = (int)(FRAME_SIZE - (a & (FRAME_SIZE - 1)));
    if (in_page > len - i)
      in_page = len - i;

    /* Materialize a demand-paged page first (vm_touch validates region +
       prot and maps; it must run without vm_lock — see L9 above). */
    if (vm_touch(p, page, 1, 0) != 0)
      return -1;

    uint64_t fl = vm_lock_acq(__LINE__);
    struct vm_region *r = vm_region_find(as, a);
    uint64_t leaf = 0;
    if (!r || !(r->prot & VM_PROT_READ) || (page + FRAME_SIZE > r->base + r->len) ||
        vm_arch_walk(as, page, &leaf) != 0) {
      vm_lock_rel(fl);
      return -1; /* peer unmapped/protected between touch and lock */
    }
    uint64_t pa = vm_arch_leaf_phys(leaf) + (a & (FRAME_SIZE - 1));
#ifdef __x86_64__
    /* P6 (docs/gpu-abi.md §10.6): a mapped GPU blob lives in the device's
       host-visible window, which the direct map does not cover.  Refuse the
       copy (EFAULT) instead of faulting the kernel. */
    if (pa >= DMAP_RAM_MAX) {
      vm_lock_rel(fl);
      return -1;
    }
#endif
    const volatile unsigned char *src = (const volatile unsigned char *)phys_to_virt(pa);
    for (int k = 0; k < in_page; k++)
      d[i + k] = src[k]; /* under vm_lock: frame cannot be freed/unmapped */
    vm_lock_rel(fl);
    i += in_page;
  }
  return 0;
}

/* P5 (D5.7): cross-context write helper.  The caller has already run
 * vm_touch on the range (validated + demand-materialized); this resolves
 * each 4 KiB page through the target's own tables and stores the bytes
 * via the kernel direct map (kernel VA == phys, both arches).  v2 only --
 * a v1 group has no page tables and its callers use user_phys_base.
 *
 * SEC-8 (security-plan.md #8): the old form walked each page once under
 * vm_lock and then wrote OUTSIDE the lock for the rest of the page, so a
 * peer unmapping/tearing down the target could free the frame between the
 * caller's vm_touch and the stores — bytes would land in freed, possibly
 * reused memory.  It now mirrors vm_user_read's write side: per-page
 * materialize (vm_touch, outside the lock per the L9 contract), then
 * re-validate region + write protection + leaf PTE under vm_lock — the
 * same lock every map/unmap/protect path takes — and store through the
 * direct map while still holding it.  Callers' earlier vm_touch is now
 * only a fast-fail optimization; correctness no longer depends on the
 * range staying stable across the call. */
int vm_kwrite(struct process *p, uint64_t va, const void *src, int len) {
  if (!p || !src || len <= 0)
    return 0;
  if (!p->as)
    return -1; /* v1: the caller owns the translation */
  if (vm_copy_fast(p, va, (void *)src, len, 1) == 0)
    return 0;
  const unsigned char *s = (const unsigned char *)src;

  struct addr_space *as = p->as;
  if (!vm_range_is_user(as, va, (uint64_t)len))
    return -1;

  int kw_retry = 0;
  for (int i = 0; i < len;) {
    uint64_t a = va + (uint64_t)i;
    uint64_t page = a & ~(uint64_t)(FRAME_SIZE - 1);
    int in_page = (int)(FRAME_SIZE - (a & (FRAME_SIZE - 1)));
    if (in_page > len - i)
      in_page = len - i;

    /* Materialize a demand-paged page first (vm_touch validates region +
       write protection and maps; it must run without vm_lock — see L9). */
    if (vm_touch(p, page, 1, 1) != 0)
      return -1;

    uint64_t fl = vm_lock_acq(__LINE__);
    struct vm_region *r = vm_region_find(as, a);
    uint64_t leaf = 0;
    if (!r || !(r->prot & VM_PROT_WRITE) || (page + FRAME_SIZE > r->base + r->len) ||
        vm_arch_walk(as, page, &leaf) != 0) {
      vm_lock_rel(fl);
      return -1; /* peer unmapped/protected between touch and lock */
    }
#ifdef __x86_64__
    /* C1-fork: a fork re-shared the page between the touch and this lock
       (another thread forked): break the share again, then retry. */
    if (vm_arch_leaf_cow(leaf)) {
      vm_lock_rel(fl);
      if (++kw_retry > 8)
        return -1;
      continue;
    }
#endif
    kw_retry = 0;
    uint64_t pa = vm_arch_leaf_phys(leaf) + (a & (FRAME_SIZE - 1));
#ifdef __x86_64__
    /* P6 (docs/gpu-abi.md §10.6): a mapped GPU blob lives in the device's
       host-visible window, which the direct map does not cover.  Refuse the
       copy (EFAULT) instead of faulting the kernel. */
    if (pa >= DMAP_RAM_MAX) {
      vm_lock_rel(fl);
      return -1;
    }
#endif
    volatile unsigned char *dst = (volatile unsigned char *)phys_to_virt(pa);
    for (int k = 0; k < in_page; k++)
      dst[k] = s[i + k]; /* under vm_lock: frame cannot be freed/unmapped */
    vm_lock_rel(fl);
    i += in_page;
  }
  return 0;
}

/* P2.3 (S3, design sections 5.1-5.5): demand faults
 * ------------------------------------------------------------------- */

/* M6/L63: a 32-bit sum of one page, and the image's per-page ground truth.
 *
 * Why a checksum at all: §48.2 measured the block layer delivering a FULL
 * page of zeros and a second read agreeing with it.  Agreement between two
 * reads is therefore not proof for an image whose file legitimately holds
 * zero pages (DESKTOP.BIN has 107), which is exactly why that path used
 * agreement only.  The L63 soak then caught a boot program executing a zero
 * page that had been published with `zero=4096 ver=1` and #UD'd at
 * 0x1000010EA0 while RWLAUNCH.BIN holds `55 48 89 e5` there: the device lied
 * twice, consistently.  The image is ~250 KiB of a 1.3 GiB load, so it is
 * read ONCE at exec and each page's sum is kept (4 B/page); a later fill
 * must produce the same sum, which a zero-delivery cannot. */
static uint32_t vm_page_sum(uint64_t phys) {
  const volatile uint8_t *p = (const volatile uint8_t *)phys_to_virt(phys);
  uint32_t h = 2166136261u;
  for (int i = 0; i < (int)FRAME_SIZE; i++)
    h = (h ^ p[i]) * 16777619u;
  return h;
}

/* Build the per-page sums for the image this AS is about to run.  One
 * sequential read of the file (same positional helper the fill uses, but at
 * exec time, before the device has had a chance to wedge).  Returns 0 or a
 * negative errno; on failure the fill keeps the agreement gate and says so
 * in a row, so an absent instrument never reads as a pass. */
int vm_image_sums_build(struct addr_space *as) {
  if (!as || as->ver != AS_V2 || !as->img_active || as->img_file_size == 0)
    return -EINVAL;
  uint32_t pages = (as->img_file_size + FRAME_SIZE - 1) / FRAME_SIZE;
  if (pages == 0)
    return -EINVAL;
  int run = (int)((pages * 4 + FRAME_SIZE - 1) / FRAME_SIZE);
  uint64_t sums = frame_alloc_contig(run);
  if (!sums)
    return -ENOMEM;
  uint64_t scr = frame_alloc();
  if (!scr) {
    for (int i = 0; i < run; i++)
      frame_free(sums + (uint64_t)i * FRAME_SIZE);
    return -ENOMEM;
  }
  uint32_t *tab = (uint32_t *)phys_to_virt(sums);
  for (uint32_t i = 0; i < pages; i++) {
    uint32_t pos = i * (uint32_t)FRAME_SIZE;
    uint32_t want = as->img_file_size - pos;
    if (want > FRAME_SIZE)
      want = FRAME_SIZE;
    int n = fat16_read_direct_pos(as->img_start_cluster, as->img_file_size,
                                  scr, (int)FRAME_SIZE, pos);
    if (n != (int)want) {
      frame_free(scr);
      for (int k = 0; k < run; k++)
        frame_free(sums + (uint64_t)k * FRAME_SIZE);
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[TXT] IMG NOSUM pos=");
      kl_hex(&kl, (unsigned long)pos);
      kl_s(&kl, " n=");
      kl_i(&kl, n);
      kl_s(&kl, " want=");
      kl_i(&kl, want);
      kl_s(&kl, " -> agreement gate only\n");
      kl_emit(&kl);
      return -EIO;
    }
    /* The bytes past EOF in the last page are zeros by definition. */
    volatile uint8_t *sp = (volatile uint8_t *)phys_to_virt(scr);
    for (uint32_t b = want; b < FRAME_SIZE; b++)
      sp[b] = 0;
    tab[i] = vm_page_sum(scr);
  }
  frame_free(scr);
  as->img_sums = sums;
  as->img_sums_pages = pages;
  return 0;
}

/* L9 (pagein): materialize one lazy IMAGE page from the image file into
   `as` at page-aligned VA `a`.  Must be called WITHOUT vm_lock held (the
   fat16/virtio completion chain takes proc_lock, which sits ABOVE
   vm_lock in the lock order).  Fills the frame with the page's bytes,
   then re-validates under vm_lock and maps; a concurrent fill of the same
   page by a peer CPU drops the duplicate.  Returns 0 (mapped, or already
   mapped by a peer), or a negative errno. */
static int v2_image_materialize(struct addr_space *as, uint64_t a) {
  uint64_t fr = frame_alloc();
  if (!fr)
    return -ENOMEM;
  uint32_t pos = (uint32_t)(a - USER_IMG_BASE);
  /* M6/L60: the image path has the same rule as the DSO path (and had the
   * same hole, only wider: any short read was accepted and zero-filled).
   * The launcher's own .text is demand-paged through here, so a page the
   * device did not deliver becomes executable code: measured in the L60
   * ladder as `#UD RIP=0x1000010970 region=0x1000000000+0x3C000 prot=7
   * kind=1` -- RWX image text, zero bytes where the file holds a prologue.
   * Require the page's real byte count, retry twice, and never publish a
   * page that does not match a second read (all-zero is never a valid
   * executable page). */
  int want = (int)FRAME_SIZE;
  int past_eof = (uint32_t)as->img_file_size <= pos;
  if (past_eof) {
    /* A page entirely past the image: `.bss` and the reserved tail of the
       IMG span.  It is legitimately zeros (nothing was ever stored there),
       and the old code's "zero the tail of the last page" covered it.  Must
       not be treated as a short read — a boot program's .bss lives here. */
    want = 0;
  } else {
    uint64_t left = (uint64_t)as->img_file_size - pos;
    if (left < (uint64_t)want)
      want = (int)left;
  }
  int n = past_eof ? 0
                   : fat16_read_direct_pos(as->img_start_cluster,
                                           as->img_file_size, fr,
                                           (int)FRAME_SIZE, pos);
  for (int k = 0; k < 2 && !past_eof && (n < 0 || n < want); k++)
    n = fat16_read_direct_pos(as->img_start_cluster, as->img_file_size,
                              fr, (int)FRAME_SIZE, pos);
  if (!past_eof && (n < 0 || n < want)) {
    /* M6/L69: the same rule as the sums below — a short/failed fill is not
       evidence about the file.  A reset can make the cache read fail (the
       distrusted fill aborts the merged op), so ask the device once, with the
       cache bypassed, before refusing the page. */
    int raw_n = -1;
    if (as->img_start_cluster) {
      uint64_t rvf = frame_alloc();
      if (rvf) {
        raw_n = vm_read_page_from_device(as->img_start_cluster,
                                        as->img_file_size, rvf, pos, 1);
        if (raw_n == (int)FRAME_SIZE) {
          vm_frame_copy(fr, rvf, FRAME_SIZE);
          n = raw_n;
        }
        frame_free(rvf);
      }
    }
    if (n < 0 || n < want) {
      static int zrows;
      if (zrows < 8) {
        zrows++;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[ZPFILL] image short read pos=");
        kl_hex(&kl, (unsigned long)pos);
        kl_s(&kl, " n=");
        kl_i(&kl, n);
        kl_s(&kl, " want=");
        kl_i(&kl, want);
        kl_s(&kl, " raw=");
        kl_i(&kl, raw_n);
        kl_s(&kl, " -> not published\n");
        kl_emit(&kl);
      }
      frame_free(fr);
      return -EIO;
    }
  }
  /* Tail of a partial last page: zero it (the eager path delivered a
     zeroed frame, so the bytes past the image size were already zero). */
  volatile uint8_t *fp = (volatile uint8_t *)phys_to_virt(fr);
  for (int i = n; i < (int)FRAME_SIZE; i++)
    fp[i] = 0;
  __builtin___clear_cache((char *)phys_to_virt(fr), (char *)phys_to_virt(fr) + FRAME_SIZE);

  /* Executable image pages: two independent reads must agree before the
     page becomes code.  One bad read is then re-read instead of executed.
     (Agreement, not non-zero: a native image legitimately has zero pages.)
     With the load-time sum table (M6/L63) the sum IS the proof, and it also
     catches a device that answers the same zeros twice. */
  int img_exec = 0, img_verified = 0;
  {
    uint64_t fl0 = vm_lock_acq(__LINE__);
    struct vm_region *rr = vm_region_find(as, a);
    img_exec = rr && (rr->prot & VM_PROT_EXEC);
    vm_lock_rel(fl0);
  }
  /* M6/L63: a page entirely past the image has no file bytes to verify.  It
     is legal for data (`.bss`), never for code.  The IMAGE region is sized
     round_up(img_file_size), so this is a guard, not a live path. */
  if (past_eof && img_exec) {
    static int pe_rows;
    if (pe_rows < 4) {
      pe_rows++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[TXT] IMG PAST-EOF EXEC pos=");
      kl_hex(&kl, (unsigned long)pos);
      kl_s(&kl, " -> not published\n");
      kl_emit(&kl);
    }
    frame_free(fr);
    return -EIO;
  }
  if (img_exec && !past_eof) {
    uint32_t pi = pos / (uint32_t)FRAME_SIZE;
    if (as->img_sums && pi < as->img_sums_pages) {
      uint32_t want = vm_page_sum(fr);
      uint32_t have = ((const uint32_t *)phys_to_virt(as->img_sums))[pi];
      if (want != have) {
        /* M6/L69: THE SUM IS THE WITNESS; THE CACHE IS NOT.  A frame published
           from an aborted transfer is all zeros, and every cache read of that
           page then agrees with it — measured L69: the launcher's own text
           page at pos=0x10000, `got=0x76EFDDC5` (the sum of 4096 zeros) while
           the file holds a prologue.  Before refusing, read the page once with
           the cache BYPASSED and believe the device: if its bytes match the
           load-time sum, the frame was poisoned and the device has the page. */
        int repaired = 0;
        int raw_n = -1;
        uint32_t raw_sum = 0;
        if (as->img_start_cluster) {
          uint64_t rv = frame_alloc();
          if (rv) {
            raw_n = vm_read_page_from_device(as->img_start_cluster,
                                             as->img_file_size, rv, pos, 1);
            if (raw_n == (int)FRAME_SIZE) {
              raw_sum = vm_page_sum(rv);
              if (raw_sum == have) {
                vm_frame_copy(fr, rv, FRAME_SIZE);
                repaired = 1;
                fat16_page_drop_cache(as->img_start_cluster, as->img_file_size,
                                      pos, FRAME_SIZE);
                static int imgr_rows;
                if (imgr_rows < 8) {
                  imgr_rows++;
                  struct kline kr;
                  kl_init(&kr);
                  kl_s(&kr, "[TXT] IMG SUM pos=");
                  kl_hex(&kr, (unsigned long)pos);
                  kl_s(&kr, " -> the DEVICE matches the witness: cache frame"
                            " was POISONED, dropped and published the device's"
                            " bytes\n");
                  kl_emit(&kr);
                }
              }
            }
            frame_free(rv);
          }
        }
        if (!repaired) {
          static int srows;
          if (srows < 8) {
            srows++;
            struct kline kl;
            kl_init(&kl);
            kl_s(&kl, "[TXT] IMG SUM pos=");
            kl_hex(&kl, (unsigned long)pos);
            kl_s(&kl, " got=");
            kl_hex(&kl, (unsigned long)want);
            kl_s(&kl, " want=");
            kl_hex(&kl, (unsigned long)have);
            kl_s(&kl, " raw n=");
            kl_i(&kl, raw_n);
            kl_s(&kl, " sum=0x");
            kl_hex(&kl, (unsigned long)raw_sum);
            kl_s(&kl, " -> not published\n");
            kl_emit(&kl);
          }
          frame_free(fr);
          return -EIO;
        }
      }
      img_verified = 1;
    }
  }
  {
    int is_exec = img_exec && n == (int)FRAME_SIZE && !past_eof &&
                  !(as->img_sums && (uint32_t)(pos / FRAME_SIZE) <
                                         as->img_sums_pages);
    if (is_exec) {
      uint64_t chk[2] = {0, 0};
      int ok = 0;
      chk[0] = frame_alloc();
      chk[1] = frame_alloc();
      if (chk[0] && chk[1]) {
        int n0 = fat16_read_direct_pos(as->img_start_cluster, as->img_file_size,
                                       chk[0], (int)FRAME_SIZE, pos);
        int n1 = fat16_read_direct_pos(as->img_start_cluster, as->img_file_size,
                                       chk[1], (int)FRAME_SIZE, pos);
        /* Agreement between INDEPENDENT reads is the test — never the value.
           A native image legitimately contains all-zero pages (DESKTOP.BIN
           has 107 of them), so "zero is suspicious" would refuse real code
           and did: `[TXT] IMG UNVERIFIED pos=0x1F000` kept the desktop from
           booting in one gate run.  What is never legitimate is one read
           disagreeing with another for the same page. */
        if (n0 == (int)FRAME_SIZE && n1 == (int)FRAME_SIZE &&
            vm_page_eq(chk[0], chk[1]))
          ok = 1; /* two independent reads agree */
        else if (n0 == (int)FRAME_SIZE && vm_page_eq(chk[0], fr))
          ok = 1; /* first re-read agrees with the page we hold */
        else if (n1 == (int)FRAME_SIZE && vm_page_eq(chk[1], fr))
          ok = 1; /* second re-read agrees */
        else if (n0 == (int)FRAME_SIZE && n1 == (int)FRAME_SIZE &&
                 vm_page_eq(chk[0], chk[1])) {
          vm_frame_copy(fr, chk[0], FRAME_SIZE);
          ok = 1;
        }
      }
      if (chk[0])
        frame_free(chk[0]);
      if (chk[1])
        frame_free(chk[1]);
      if (!ok) {
        static int irows;
        if (irows < 8) {
          irows++;
          struct kline kl;
          kl_init(&kl);
          kl_s(&kl, "[TXT] IMG UNVERIFIED pos=");
          kl_hex(&kl, (unsigned long)pos);
          kl_s(&kl, " -> not published\n");
          kl_emit(&kl);
        }
        frame_free(fr);
        return -EIO;
      }
      img_verified = 1;
    }
  }

  uint64_t fl = vm_lock_acq(__LINE__);
  if (as->ver != AS_V2) {
    vm_lock_rel(fl);
    frame_free(fr);
    return -ESRCH; /* AS torn down while we were reading; drop the frame */
  }
  struct vm_region *r2 = vm_region_find(as, a);
  if (!r2 || r2->kind != VMK_IMG || !as->img_active ||
      a < r2->base || a + FRAME_SIZE > r2->base + r2->len) {
    vm_lock_rel(fl);
    frame_free(fr);
    return -EFAULT; /* region gone / no longer image-backed */
  }
  if (vm_arch_walk(as, a, 0) == 0) {
    /* A peer CPU faulted and mapped the same page while we read. */
    vm_lock_rel(fl);
    frame_free(fr);
    return 0;
  }
  int rc = vm_arch_map(as, a, fr, r2->prot, VMK_IMG);
  if (rc != 0) {
    vm_lock_rel(fl);
    frame_free(fr);
    return -ENOMEM;
  }
  as->resident_frames++;
  if (as->resident_frames > as->peak_frames)
    as->peak_frames = as->resident_frames;
  int64_t pub_priv = (r2->flags & VM_MAP_PRIVATE) != 0;
  uint16_t pub_prot = r2->prot;
  vm_lock_rel(fl);
  /* An exec image page that reached the map was either verified by the
     two-read gate (full page) or IS the file's tail (n == want, the rest
     defined-zero past EOF).  `verified` is about the bytes, not about the
     page being non-zero: DESKTOP.BIN has real all-zero pages. */
  if (img_exec && !past_eof)
    img_verified = 1;
  vm_pub_note(as, a, pos, pub_prot, pub_priv,
              past_eof ? VM_PUB_ZERO : VM_PUB_FILE, fr, img_verified,
              VM_PW_IMG);
  return 0;
}

/* M6/L30 COW evidence: one bounded row per copy-on-write fault, naming the
 * resident leaf and the page the region's object would serve for that
 * offset.  `src=pagecache` when the leaf IS that page (the normal first
 * relocation store), `src=private` when a previous COW or an earlier object
 * for the same file left a different frame resident — both are legitimate
 * sources, which is exactly what §19.6 got wrong. */
static int cow_diag_rows;
static void cow_diag(struct vm_region *r, uint64_t a, uint64_t leaf) {
  if (cow_diag_rows >= 24)
    return;
  cow_diag_rows++;
  uint64_t peek = vm_object_peek_locked(r->obj, (a - r->base) + r->obj_off);
  uart_puts("[COW] va=");
  uart_print_hex(a);
  uart_puts(" r.base=");
  uart_print_hex(r->base);
  uart_puts("+");
  uart_print_hex(r->len);
  uart_puts(" prot=");
  print_int((int)r->prot);
  uart_puts(" flags=");
  print_int((int)r->flags);
  uart_puts(" kind=");
  print_int((int)r->kind);
  uart_puts(" ooff=");
  uart_print_hex(r->obj_off);
  uart_puts(" leaf=");
  uart_print_hex(vm_arch_leaf_phys(leaf));
  uart_puts(" obj=");
  uart_print_hex(peek);
  uart_puts(vm_arch_leaf_phys(leaf) == peek ? " src=pagecache\n"
                                            : " src=private\n");
}

/* M6/L59: a fault that was RESOLVED ends the retry episode.
 *
 * The budget below is documented as "FAULT_RETRY_MAX *consecutive* retries on
 * the same VA", but twice it did not mean that:
 *   - only the retry branch ever touched the state, so no successful fault
 *     cleared it and four unrelated episodes over minutes armed an instant kill
 *     on the fifth;
 *   - the state lived in the ADDRESS SPACE, so every thread of the group shared
 *     one counter.  A page that several Boehm GC threads touch at once then
 *     accumulates one "retry" per THREAD: five workers each taking a single
 *     legitimate stale-translation fault on the same page killed the fifth,
 *     which is exactly the measured `[VMK] retry-budget` row (run 5: a pool
 *     worker killed in the 1 GiB brk heap, `prot=3 kind=2`).
 * The budget has to be per-thread ("THIS thread keeps refaulting with no
 * progress"), because a peer's independent fault is not evidence about this
 * one.  Keyed by pid: a reused pid starts clean because its VA never matches.
 */
#define RW_RTY_SLOTS (MAX_PROCESSES + 1)
static uint64_t rty_va[RW_RTY_SLOTS];
static uint8_t rty_n[RW_RTY_SLOTS];

static int rty_slot(void) {
  struct process *p = current_process();
  if (p && p->pid > 0 && p->pid < MAX_PROCESSES)
    return p->pid;
  /* No PCB (unit tests, kernel context): one shared slot, so the budget still
     bounds and still kills exactly as it did before this lane. */
  return MAX_PROCESSES;
}

static void vm_fault_resolved(struct addr_space *as) {
  (void)as;
  int i = rty_slot();
  if (i) {
    rty_va[i] = 0;
    rty_n[i] = 0;
  }
}

/* M6/L69: a refused page is an I/O ERROR ON A MAPPING, not a protection
 * violation.  Two things follow:
 *   - the region is marked VM_MAP_IOERR, so every later fault (and every
 *     syscall-side touch) returns the same EIO immediately instead of asking
 *     the device for a page it has already refused to deliver — a retry storm
 *     is what turns one bad page into a SIGSEGV loop that outlives the
 *     process's own error handling;
 *   - the trap layer is told 2 (not 1): Linux's answer for a file-backed page
 *     that cannot be read is SIGBUS/BUS_ADRERR, and a compat program can act
 *     on that (Mono aborts the load) instead of seeing the SIGSEGV it uses for
 *     null checks and retrying forever.
 * Caller holds nothing; the region may have gone, which is fine.  Only an
 * EXECUTABLE region is marked permanently: a text page that cannot be read
 * means the library/program is not loadable, while a data page's error may be
 * transient (a network read timeout) and must stay retryable. */
static int vm_page_io_error(struct addr_space *as, uint64_t a,
                            const char **why) {
  if (why)
    *why = "EIO";
  if (as) {
    uint64_t fl = vm_lock_acq(__LINE__);
    struct vm_region *r = vm_region_find(as, a);
    if (r && (r->prot & VM_PROT_EXEC))
      r->flags |= VM_MAP_IOERR;
    vm_lock_rel(fl);
  }
  return 2;
}

/* cp-pagein (H9-12): a file-backed page that could not get a frame, after
 * the bounded reclaim in vm_file_obj_materialize.  Linux's fault path
 * answers VM_FAULT_OOM here and the OOM killer ends a process with SIGKILL;
 * it never answers SIGBUS, and it never poisons the mapping.  This kernel has
 * no OOM killer that picks a victim, so the least invasive honest answer is
 * the faulting process: the trap layer is told 3, prints a [PAGEIN-NOMEM]
 * row and kills the group with SIGKILL (no handler can catch it, so a
 * runtime does not mistake it for an access violation, and a handler that
 * itself needs the page cannot loop on it).  The region is NOT marked: had
 * the process survived (vm_touch's ENOMEM), the same page loads as soon as
 * a frame is free. */
static int vm_page_nomem(const char **why) {
  if (why)
    *why = "NOMEM";
  return VM_FAULT_NOMEM;
}

#ifdef KERNEL_MODE_UNIT_TEST
/* cp-pagein unit hooks (vm_test.c test_vm_exec_page_nomem): empty this CPU's
   stash and vmzero's pool so a test's exhaustion is total; park a frame in
   the pool so round 1 of the reclaim has something to give back. */
uint64_t vm_test_pagein_unpark(void) { return vm_pagein_unpark(); }
int vm_test_pagein_park(uint64_t fr) {
#if defined(__x86_64__)
  return vm_zp_push(fr);
#else
  (void)fr;
  return 0;
#endif
}
#endif

/* M6/L72: the faulting instruction, stashed by the x64 #PF path just before it
   calls vm_handle_fault (see arch/x64/trap.c).  Diagnostic only: it names the
   loop that walks fresh anonymous pages (the [ANONF] row). */
uint64_t vm_dbg_fault_rip;

#define VM_FAULT_RETRY_RECLAIM (-4)

/* H7-fault: every fault is timed and classified for the [PF*] rows
   (vm_pfstat.c); the body marks the path that resolved it. */
static int vm_handle_fault_body(struct process *grp, uint64_t va, int write,
                                int exec, const char **why);
int vm_handle_fault(struct process *grp, uint64_t va, int write, int exec,
                    const char **why) {
  struct process *pcp = current_process();
  pfstat_begin(pcp && pcp->in_sys, va);
  int rc = 1;
  for (int oom_try = 0; oom_try < 6; oom_try++) {
    vm_zstash_fill(); /* H7-fault: no lock held yet */
    rc = vm_handle_fault_body(grp, va, write, exec, why);
    if (rc != VM_FAULT_RETRY_RECLAIM)
      break;
    if (grp && grp->oom_killed) {
      rc = vm_page_nomem(why);
      break;
    }
    uint64_t a = va & ~0xFFFULL;
    int progress = vm_reclaim_pages_skip(16, 1, 1, grp ? grp->as : 0, a);
    if (grp && grp->oom_killed) {
      rc = vm_page_nomem(why);
      break;
    }
    if (progress <= 0) {
      rc = vm_page_nomem(why);
      break;
    }
  }
  if (rc == VM_FAULT_RETRY_RECLAIM)
    rc = vm_page_nomem(why);
  if (rc != 0)
    pfstat_kind(PFK_ERR);
  pfstat_end();
  return rc;
}

static int vm_handle_fault_body(struct process *grp, uint64_t va, int write,
                                int exec, const char **why) {
  if (why)
    *why = "V1";
  if (!grp || !grp->as)
    return 1; /* v1 process: the caller keeps the legacy print+exit path */
  struct addr_space *as = grp->as;
  uint64_t a = va & ~0xFFFULL;
  if (write && exec && why)
    *why = "PROT";

  uint64_t fl = vm_lock_acq(__LINE__);
  struct vm_region *r = vm_region_find(as, a);
  if (!r || a < r->base || a + FRAME_SIZE > r->base + r->len) {
    vm_lock_rel(fl);
    if (why)
      *why = "HOLE";
    return 1; /* guard page / inter-region hole: clean kill */
  }
  if ((write && !(r->prot & VM_PROT_WRITE)) ||
      (exec && !(r->prot & VM_PROT_EXEC)) ||
      (!write && !exec && !(r->prot & VM_PROT_READ))) {
    vm_lock_rel(fl);
    if (why)
      *why = "PROT";
    return 1;
  }
  /* M6/L69: this mapping already failed its page-in with an I/O error.  The
     answer is the same EIO, immediately and without another device read: the
     page the file cannot deliver will not start being deliverable because the
     faulting instruction retried. */
  if (r->flags & VM_MAP_IOERR) {
    vm_lock_rel(fl);
    if (why)
      *why = "EIO";
    return 2;
  }
  /* Swap-in: non-present swap PTE -> pin slot ref, drop vm_lock, read page
     from swap backing, and install present PTE. */
  {
    uint64_t raw_pte = 0;
    if (vm_arch_walk_raw(as, a, &raw_pte) == 0 && mmu_pte_is_swap(raw_pte)) {
      uint32_t slot = (uint32_t)mmu_swap_pte_slot(raw_pte);
      int drc = swap_slot_dup(slot);
      vm_lock_rel(fl);
      if (drc != 0) {
        if (why)
          *why = "EIO";
        return 2;
      }
      int src = vm_swapin_page(grp, as, a, slot, 1);
      if (src == 0)
        return 0;
      if (src == -ENOMEM)
        return vm_page_nomem(why);
      if (why)
        *why = "EIO";
      return 2;
    }
  }
  /* so-vm lane A: a write fault into a MAP_PRIVATE object-backed region is
     a copy-on-write fault, and Linux does not require the kernel to prove
     WHY the leaf is read-only: the VMA permits the write (checked above)
     and the hardware refused it, so the answer is a private copy of the
     page.  Two things make this broader than the old "the leaf must BE the
     page-cache frame" test:
       - a leaf a previous COW already made private, and a leaf that belongs
         to an earlier object for the same file (file_obj_invalidate_all()
         drops the cache slot on every FAT16 write, so a re-mapped DSO gets a
         fresh object while the resident leaf is still the old one's), are
         both legitimate copy sources;
       - a loader that dlopen/dlcloses probe DSOs RE-USES a base: the same VA
         is mapped, relocated (one COW here), protected, unloaded, and mapped
         again — five times in the measured RimWorld audio probe.  Each of
         those is a fresh, correct COW, so a COW must NEVER be charged to the
         refault budget: accounting it there killed the fifth legitimate copy
         with in=PROT (docs/rimworld-launch-log.md §19.6/§20).  The budget
         below stays for the one case that makes no progress, a present
         writable leaf (stale TLB). */
#ifdef __x86_64__
  /* C1-fork: a write to a page shared copy-on-write by fork (any region:
     anonymous, or an object region's private copy).  Must come before the
     [VMFIX] prot-up below, which would hand the shared frame out writable. */
  if (write) {
    uint64_t leaf = 0;
    if (vm_arch_walk(as, a, &leaf) == 0 && vm_arch_leaf_cow(leaf)) {
      int brc = vm_cow_share_break_locked(as, r, a, leaf);
      if (brc < 0) {
        vm_lock_rel(fl);
        return VM_FAULT_RETRY_RECLAIM;
      }
      vm_fault_resolved(as);
      pfstat_kind(PFK_COW);
      vm_lock_rel(fl);
      vm_arch_flush_va(as, a);
      if (brc > 0) {
        pfstat_shoot_site(PFS_COWSHARE);
        vm_arch_shootdown(as); /* C1-pe: readers of the shared frame */
      }
      return 0;
    }
  }
#endif
  /* Race-free write-protect restore during anonymous swap-out: when swap-out
     temporarily demotes a writable private anonymous leaf to RO before copying
     it to its scratch frame, a concurrent user write faults here.  Restore
     r->prot immediately (no spurious SIGSEGV); swap-out's re-check sees the
     restored writable bit and aborts cleanly with zero data loss. */
  if (write && !r->obj) {
    uint64_t leaf = 0;
    if (vm_arch_walk(as, a, &leaf) == 0 &&
        !vm_arch_leaf_is_writable(leaf) &&
        !vm_arch_leaf_is_shared(leaf) &&
        !vm_cow_frame_shared(vm_arch_leaf_phys(leaf))) {
      vm_arch_prot(as, a, r->prot);
      vm_fault_resolved(as);
      vm_lock_rel(fl);
      vm_arch_flush_va(as, a);
      return 0;
    }
  }
  if (write && r->obj && (r->flags & VM_MAP_PRIVATE)) {
    uint64_t leaf = 0;
    if (vm_arch_walk(as, a, &leaf) == 0 && !vm_arch_leaf_writable(leaf)) {
      cow_diag(r, a, leaf);
      int okind = r->obj->kind;
      uint64_t ooff = (a - r->base) + r->obj_off;
      if (vm_cow_page_locked(as, r, a) != 0) {
        vm_lock_rel(fl);
        return VM_FAULT_RETRY_RECLAIM;
      }
      /* The mapping changed under this VA: the next fault here is a new
         event, not a repeat of this one. */
      vm_fault_resolved(as);
      pfstat_kind(PFK_COW);
      vm_lock_rel(fl);
      vm_arch_flush_va(as, a);
      /* C1-pe: another thread of this AS running on another CPU may still
         translate this VA to the object's frame (it read the page before
         this write).  Linux flushes every CPU here (ptep_clear_flush); until
         we did, that thread kept reading the pre-write bytes -- an
         unrelocated pointer in a freshly loaded DLL, a debug channel the
         writer had just initialized -- until its CPU next reloaded CR3
         (linux_probe_pemap V1/V2, S1). */
      vm_cow_shootdown(as, grp->pid, a, okind, ooff, 0);
      return 0; /* retry the instruction against the private copy */
    }
  }
  if (write && r->obj && !(r->flags & VM_MAP_PRIVATE) &&
      r->obj->pc_slot >= 0) {
    uint64_t leaf = 0;
    if (vm_arch_walk(as, a, &leaf) == 0 && !vm_arch_leaf_writable(leaf)) {
      struct vm_object *o = r->obj;
      uint64_t pidx = ((a - r->base) + r->obj_off) / FRAME_SIZE;
      uint16_t want_prot = r->prot;
      vm_object_ref_locked(o);
      vm_lock_rel(fl);

      pcache_mark_dirty(o, pidx);

      fl = vm_lock_acq(__LINE__);
      struct vm_region *r2 = vm_region_find(as, a);
      uint64_t leaf2 = 0;
      if (as->ver == AS_V2 && r2 && r2->obj == o &&
          !(r2->flags & VM_MAP_PRIVATE) && (r2->prot & VM_PROT_WRITE) &&
          vm_arch_walk(as, a, &leaf2) == 0 &&
          vm_arch_leaf_phys(leaf2) == vm_arch_leaf_phys(leaf)) {
        vm_arch_prot(as, a, want_prot);
      }
      vm_fault_resolved(as);
      vm_lock_rel(fl);
      vm_arch_flush_va(as, a);
      vm_object_unref(o);
      return 0;
    }
  }

  if (vm_arch_walk(as, a, 0) == 0) {
    /* w5 (iv): the leaf IS present and (checked above) permissive, yet
       the hardware aborted.  This is the L9 prefetch race (w4-clang
       t25b: lld killed in=PROT at PC=0x100064E000 on a page the
       background prefetch was filling): the page became mapped between
       the hardware's translation walk and this handler, so the answer
       is a TLB flush + re-execute, never a kill.  A page that
       GENUINELY refaults is bounded -- FAULT_RETRY_MAX consecutive
       retries on the same VA and the slot is a real fault -> kill. */
    /* M6/L59: the 600 s RimWorld run kills a Boehm pool worker here with
       `in=PROT region=..prot=3 kind=3` and a #PF error code of 0x6 (NOT
       PRESENT, write, user): the hardware says the page is absent while this
       walk says it is there.  That combination has exactly two causes (a stale
       translation the flush is not reaching, or a racing unmap that re-maps the
       page between the hardware walk and this one), and the previous evidence
       could not tell them apart because nothing recorded the branch, the leaf
       or the repeat count.  [VMRT] does, and it is bounded: a healthy run has
       none, this bug has a handful. */
    uint64_t leaf = 0;
    pfstat_kind(PFK_RETRY);
    int have_leaf = (vm_arch_walk(as, a, &leaf) == 0);
    int rslot = rty_slot();
    int rc_now = (rslot && rty_va[rslot] == a) ? rty_n[rslot] : -1;
    {
      static int vrt_rows;
      if (vrt_rows < 24) {
        vrt_rows++;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[VMRT] pid=");
        kl_i(&kl, grp ? grp->pid : -1);
        kl_s(&kl, " va=0x");
        kl_hex(&kl, (unsigned long)va);
        kl_s(&kl, " leaf=");
        kl_hex(&kl, (unsigned long)leaf);
        kl_s(&kl, " present=");
        kl_i(&kl, have_leaf ? 1 : 0);
        kl_s(&kl, " prev=");
        kl_i(&kl, rc_now);
        kl_s(&kl, " prot=");
        kl_i(&kl, (int)r->prot);
        kl_s(&kl, " kind=");
        kl_i(&kl, (int)r->kind);
        kl_s(&kl, " w=");
        kl_i(&kl, write ? 1 : 0);
        kl_c(&kl, '\n');
        kl_emit(&kl);
      }
    }
    if (rslot && rty_va[rslot] != a) {
      rty_va[rslot] = a;
      rty_n[rslot] = 1;
    } else if (rslot && rty_n[rslot] >= FAULT_RETRY_MAX) {
      {
        static int vk_rows;
        if (vk_rows < 16) {
          vk_rows++;
          struct kline kl;
          kl_init(&kl);
          kl_s(&kl, "[VMK] retry-budget pid=");
          kl_i(&kl, grp ? grp->pid : -1);
          kl_s(&kl, " va=0x");
          kl_hex(&kl, (unsigned long)va);
          kl_s(&kl, " n=");
          kl_i(&kl, rty_n[rslot]);
          kl_s(&kl, " leaf=");
          kl_hex(&kl, (unsigned long)leaf);
          kl_s(&kl, " base=0x");
          kl_hex(&kl, (unsigned long)r->base);
          kl_s(&kl, " prot=");
          kl_i(&kl, (int)r->prot);
          kl_s(&kl, " kind=");
          kl_i(&kl, (int)r->kind);
          kl_c(&kl, '\n');
          kl_emit(&kl);
        }
      }
      vm_lock_rel(fl);
      if (why)
        *why = "PROT";
      return 1;
    } else if (write && !r->obj && have_leaf && !vm_arch_leaf_writable(leaf)) {
      /* M6/L59: the VMA allows the write and the leaf is present but
       * READ-ONLY, with no object to copy from — the page is private
       * anonymous data (heap or thread stack).  Linux's answer is do_wp_page:
       * hand back a writable private page.  Retrying the same instruction can
       * never succeed (measured: `[VMRT] ... leaf=0x...007 prot=3 kind=3 w=1`
       * — RW clear in a writable anon VMA), and the old code just counted
       * retries until it killed the faulting thread, which is how a Boehm pool
       * worker died in the 1 GiB brk heap and froze the def pass at 48-63 MiB.
       * The frame is already this AS's private page, so upgrade it in place. */
      vm_arch_prot(as, a, r->prot);
      {
        static int fx_rows;
        if (fx_rows < 8) {
          fx_rows++;
          struct kline kl;
          kl_init(&kl);
          kl_s(&kl, "[VMFIX] prot-up pid=");
          kl_i(&kl, grp ? grp->pid : -1);
          kl_s(&kl, " va=0x");
          kl_hex(&kl, (unsigned long)va);
          kl_s(&kl, " leaf=");
          kl_hex(&kl, (unsigned long)leaf);
          kl_c(&kl, '\n');
          kl_emit(&kl);
        }
      }
      rty_va[rslot] = 0;
      rty_n[rslot] = 0;
      vm_lock_rel(fl);
      vm_arch_flush_va(as, a);
      return 0;
    } else if (rslot && write && rty_n[rslot] == 2 && !r->obj) {
      /* The leaf IS present and writable and the hardware still refuses it
       * after one retry + CR3 reload.  The translation cannot be trusted, and
       * killing the thread is not a fix: replace the page with a fresh private
       * copy of its contents (same bytes, new frame, new translation).  For
       * private anonymous data that is semantically invisible.  Done once per
       * episode; the counter keeps climbing so a page that STILL faults is
       * killed on the ordinary budget instead of looping forever. */
      uint64_t nf = frame_alloc_zeroed();
      if (nf) {
        const volatile uint64_t *oldp = (const volatile uint64_t *)a;
        volatile uint64_t *dst = (volatile uint64_t *)phys_to_virt(nf);
        for (int i = 0; i < FRAME_SIZE / 8; i++)
          dst[i] = oldp[i];
        /* C1-pe: the old frame is freed only after the other CPUs flushed */
        uint64_t oldfr = vm_arch_unmap_keep(as, a);
        if (vm_arch_map(as, a, nf, r->prot, r->kind) == 0) {
          static int rm_rows;
          if (rm_rows < 8) {
            rm_rows++;
            struct kline kl;
            kl_init(&kl);
            kl_s(&kl, "[VMFIX] remap pid=");
            kl_i(&kl, grp ? grp->pid : -1);
            kl_s(&kl, " va=0x");
            kl_hex(&kl, (unsigned long)va);
            kl_s(&kl, " old=");
            kl_hex(&kl, (unsigned long)leaf);
            kl_c(&kl, '\n');
            kl_emit(&kl);
          }
          rty_n[rslot] = 3; /* remapped once: go on to the budget if it repeats */
          vm_pub_note(as, a, (a - r->base) + r->obj_off, r->prot,
                      (r->flags & VM_MAP_PRIVATE) != 0, VM_PUB_COPY, nf, 1,
                      VM_PW_VMFIX);
          vm_lock_rel(fl);
          vm_arch_flush_va(as, a);
          pfstat_shoot_site(PFS_RETRY);
          vm_arch_shootdown(as);
          if (oldfr)
            frame_free(oldfr);
          return 0;
        }
        if (oldfr) /* the PTE slot exists, so this cannot fail: put it back */
          (void)vm_arch_map(as, a, oldfr, r->prot, r->kind);
        frame_free(nf);
      }
      rty_n[rslot]++;
    } else if (rslot) {
      rty_n[rslot]++;
    }
    vm_lock_rel(fl);
    /* A stale *paging-structure* entry (a parent table installed by another
       CPU) is not always covered by INVLPG on every microarchitecture; a CR3
       reload is the architecturally complete flush.  Only worth it once the
       first retry has already failed, so the common one-fault case keeps the
       cheap invlpg. */
    if (rc_now >= 1) {
      pfstat_shoot_site(PFS_RETRY);
      vm_arch_shootdown(as);
    }
    vm_arch_flush_va(as, a);
    if (rc_now >= 1)
      vm_arch_reload_cr3(as);
    return 0; /* mapping is live: the trap layer eret re-executes */
  }

  /* L9 (pagein): a lazy IMAGE region fault is the one I/O-bearing fault
     class: fill exactly this page from the image file (coalesced) and map
     it.  The disk read must NOT run under vm_lock (see the helper), so
     release first; the helper re-checks under the lock before mapping. */
  if (r->kind == VMK_IMG && as->img_active) {
    pfstat_kind(PFK_IMG);
    vm_lock_rel(fl);
    int mrc = v2_image_materialize(as, a);
    if (mrc != 0) {
      if (mrc == -EIO)
        return vm_page_io_error(as, a, why);
      if (why)
        *why = (mrc == -ENOMEM) ? "OOM" : "PROT";
      return 1;
    }
    vm_fault_resolved(as);
    return 0; /* the instruction retries (ELR/CR2 untouched) */
  }

  /* L34: an instruction-fetch fault on a file-backed page is the shape the
   * Mono/Unity JIT would produce if code were freed under a running thread.
   * Before believing that, record what the region table and the page walk say
   * at this instant: the same row distinguishes "never mapped" (HOLE, above),
   * "mapped but the leaf is gone" (present=0 here, a legitimate demand fill or
   * a missing shootdown) and "leaf present, hardware refused" (retry path). */
  if (exec) {
    static int pfe_rows;
    if (pfe_rows < 24) {
      pfe_rows++;
      uart_puts("[PFE] rip=");
      uart_print_hex(va);
      uart_puts(" page=");
      uart_print_hex(a);
      uart_puts(" base=");
      uart_print_hex(r->base);
      uart_puts("+");
      uart_print_hex(r->len);
      uart_puts(" prot=");
      print_int((int)r->prot);
      uart_puts(" kind=");
      print_int((int)r->kind);
      uart_puts(" flags=");
      print_int((int)r->flags);
      uart_puts(" ooff=");
      uart_print_hex(r->obj_off);
      uart_puts(" obj=");
      uart_print_hex((uint64_t)r->obj);
      uart_puts(" objsz=");
      uart_print_hex(r->obj ? r->obj->size : 0);
      uart_puts(" present=");
      print_int(vm_arch_walk(as, a, 0) == 0);
      uart_puts("\n");
    }
  }

  /* so-vm lane A: an absent VM_OBJ_FILE page is read from the FAT16 file
     (disk I/O, so vm_lock must be dropped); the helper re-validates and
     maps, mapping the object's frame shared — read-only when the region is
     MAP_PRIVATE — or a private copy for a MAP_PRIVATE write. */
  if (r->obj && (r->obj->kind == VM_OBJ_FILE || r->obj->kind == VM_OBJ_NFS ||
                 r->obj->kind == VM_OBJ_EXT2)) { /* cp/ext2b */
    /* M6/L59: DSO TEXT IS PRIVATE TO THE ADDRESS SPACE.
     *
     * A MAP_PRIVATE text page used to be mapped from the page-cache frame
     * read-only and shared with every other mapping of the same file.  That is
     * normal Linux behaviour only while the cache frame is immutable; here the
     * object can be invalidated by any FAT16 write, its frames are recycled on
     * the last unref, and a leaf that outlives its frame then executes whatever
     * now lives in that physical page (measured: RimWorld's main thread took
     * #UD at ~410 s inside UnityPlayer.so's text at an address whose page read
     * back as zeros while the file holds a real prologue).  Copying executable
     * pages into AS-owned frames removes the whole class: the AS frees them at
     * munmap, nothing else can write or reuse them, and a stale translation can
     * only ever point at a page this AS still owns.  Cost is one private copy
     * per text page (UnityPlayer ~25 MiB); correctness of executed code is not
     * negotiable. */
    int is_text = (exec || (r->prot & VM_PROT_EXEC)) != 0;
    /* Page-cached VM_OBJ_EXT2 frames are eviction-protected while mapped
     * (pcache_evict_pages -> vm_object_page_is_mapped) and verified into the
     * shared page cache; read/exec faults share one physical copy read-only
     * across processes (e.g. Chrome's 225 MiB binary) instead of copying a
     * private frame per fault.  Keep FAT16/NFS/uncached-ext2 private-on-exec
     * for M6/L59/L63 safety. */
    int shared_ext2_text = (r->obj->kind == VM_OBJ_EXT2 && r->obj->pc_slot >= 0);
    int cow = (write && (r->flags & VM_MAP_PRIVATE)) ||
              (is_text && (r->flags & VM_MAP_PRIVATE) && !shared_ext2_text);
    uint64_t off_dbg = (a - r->base) + r->obj_off;
    pfstat_kind(r->obj->kind == VM_OBJ_NFS    ? PFK_NFS
                : r->obj->kind == VM_OBJ_EXT2 ? PFK_EXT2
                                              : PFK_FAT);
    vm_lock_rel(fl);
    int mrc = vm_file_obj_materialize(as, a, cow, write, VM_PW_FAULT_OBJ);
    if (mrc != 0) {
      if (mrc == -EIO)
        return vm_page_io_error(as, a, why);
      if (mrc == -ENXIO) {
        if (why)
          *why = "BUS"; /* C1-k4: past EOF -> SIGBUS/BUS_ADRERR */
        return 1;
      }
      if (mrc == -ENOMEM)
        return vm_page_nomem(why); /* cp-pagein (H9-12): OOM, not EIO */
      if (why)
        *why = "PROT";
      return 1;
    }
    vm_fault_resolved(as);
    return 0; /* the instruction retries (ELR/CR2 untouched) */
  }

  /* cp/wine2: MAP_PRIVATE over a memfd / tmpfs object -- read-through to the
     object's frame (read-only) until written, a private copy on write. */
  if (r->obj && (r->flags & VM_MAP_PRIVATE)) {
    pfstat_kind(PFK_PRIV);
    int prc = vm_obj_private_fill_locked(as, r, a, write, VM_PW_FAULT_OBJ);
    if (prc != 0) {
      vm_lock_rel(fl);
      if (prc == -ENOMEM)
        return VM_FAULT_RETRY_RECLAIM;
      if (why)
        *why = "BUS";
      return 1;
    }
    vm_fault_resolved(as);
    vm_lock_rel(fl);
    return 0; /* the instruction retries (ELR/CR2 untouched) */
  }

  uint64_t fr;
  int shared = (r->obj != 0);
  pfstat_kind(shared ? PFK_SHOBJ : PFK_ANON);
  if (shared) {
    uint64_t soff = (a - r->base) + r->obj_off;
    fr = vm_object_page_locked(r->obj, soff);
    if (!fr) {
      /* C1-k4: past the object's last page is SIGBUS (Linux), not OOM. */
      int beyond = r->obj->used && soff / FRAME_SIZE >= (uint64_t)r->obj->nr_frames;
      vm_lock_rel(fl);
      if (!beyond)
        return VM_FAULT_RETRY_RECLAIM;
      if (why)
        *why = "BUS";
      return 1;
    }
  } else {
    fr = vm_zframe(); /* H7-fault: zeroed before vm_lock (vm_zstash_fill) */
    if (!fr) {
      vm_lock_rel(fl);
      return VM_FAULT_RETRY_RECLAIM;
    }
  }
  int rc = vm_arch_map(as, a, fr, r->prot, shared ? VMK_SHARED : r->kind);
  if (rc != 0) {
    if (!shared)
      frame_free(fr); /* the object still owns a shared frame */
    vm_lock_rel(fl);
    return VM_FAULT_RETRY_RECLAIM;
  }
  as->resident_frames++;
  if (as->resident_frames > as->peak_frames)
    as->peak_frames = as->resident_frames;
  /* M6/L63: anonymous publish (zero-fill or an anonymous object's page).
     H7-fault: noted after vm_lock is released (below) -- it scans the page
     and prints a [PUB]/[PUBS] row every 1024/4096 publishes, and a console
     row under the one fault lock held every other faulting CPU for 4-15 ms
     (ab-lane-fp1 [PFX] rows: kind=anon zero=7 lh=4043..15235). */
  uint64_t pub_off = (a - r->base) + r->obj_off;
  uint16_t pub_prot = r->prot;
  /* M6/L72: WHO IS TOUCHING FRESH ANONYMOUS PAGES?
   *
   * The post-load park grows resident memory at one page per 6.1 ms for 19
   * minutes and the publish counter matches it exactly, so every one of those
   * pages arrived HERE (or in vm_touch's anon branch).  A count cannot name
   * the walker: a fault on a stack VMA, a brk/heap growth, a shared arena and
   * a JIT buffer are four different owners with four different fixes.  One
   * sampled row per 4096 publishes carries the faulting thread, the faulting
   * instruction (`rip`, stashed by the #PF path in trap.c), the region's
   * identity and whether the page came from a shared object -- enough to name
   * the site and, with the 6.1 ms cadence, the loop. */
  struct kline kf;
  int anonf_emit = 0;
  {
    extern uint64_t vm_dbg_fault_rip;
    extern struct process *current_process(void);
    static unsigned l_anonf;
    unsigned k = __atomic_fetch_add(&l_anonf, 1u, __ATOMIC_RELAXED);
    anonf_emit = (k & 4095u) == 0;
    if (anonf_emit) {
      struct process *cp = current_process();
      kl_init(&kf);
      kl_s(&kf, "[ANONF] n=");
      kl_i(&kf, (long)k);
      kl_s(&kf, " tid=");
      kl_i(&kf, cp ? cp->pid : -1);
      kl_s(&kf, " va=");
      kl_hex(&kf, (unsigned long)a);
      kl_s(&kf, " rgn=");
      kl_hex(&kf, (unsigned long)r->base);
      kl_c(&kf, '+');
      kl_hex(&kf, (unsigned long)r->len);
      kl_s(&kf, " kind=");
      kl_i(&kf, (int)r->kind);
      kl_s(&kf, " prot=");
      kl_i(&kf, (int)r->prot);
      kl_s(&kf, " flags=");
      kl_i(&kf, (int)r->flags);
      kl_s(&kf, " obj=");
      kl_hex(&kf, (unsigned long)r->obj);
      kl_s(&kf, " shared=");
      kl_i(&kf, shared);
      kl_s(&kf, " rip=");
      kl_hex(&kf, (unsigned long)vm_dbg_fault_rip);
      kl_c(&kf, '\n');
    }
  }
  vm_fault_resolved(as);
  vm_lock_rel(fl);
  vm_pub_note(as, a, pub_off, pub_prot, !shared, VM_PUB_ZERO, fr, 0,
              VM_PW_FAULT_ANON);
  if (anonf_emit)
    kl_emit(&kf); /* H7-fault: built under vm_lock, printed after it */
  return 0; /* the instruction retries (ELR/CR2 untouched) */
}

/* ---------------------------------------------------------------------
 * L9 (prefetch): proactive background load of a lazy v2 IMAGE.
 *
 * The loader leaves the IMAGE region demand-paged and pulls only the
 * first executable page in (vm_image_load_first_page, called by
 * v2_map_image).  For images at or above V2_PREFETCH_MIN_BYTES,
 * vm_image_prefetch_autostart spawns one kernel task that walks the
 * remaining pages in file order and reads up to V2_PREFETCH_BATCH_PAGES
 * pages per coalesced fat16 call (one device request per chain-
 * contiguous run, up to the 1024-sector device cap) into a reusable
 * contiguous scratch run, installing each page with the same
 * map-if-absent protocol the demand path uses.  Races are benign by
 * construction: whichever of {demand fault, eager first page, prefetch,
 * peer CPU} maps a page first wins; everyone else sees the present leaf
 * under vm_lock and drops their frame.  A collision costs one duplicate
 * 4 KiB read, never corruption.  The task stops when the image is fully
 * processed or the AS dies / is rebuilt (the img_epoch check) and
 * refreshes the CPU liveness heartbeat as it goes, so a long prefetch
 * is never mistaken for a stale claim by the idle reaper.
 * ------------------------------------------------------------------- */

#define V2_PREFETCH_BATCH_PAGES 128 /* 512 KiB: one 1024-sector device cap */
#define V2_PREFETCH_BATCH_MIN 16    /* scratch-run floor before giving up */
#define V2_PREFETCH_MIN_BYTES (2u * 1024u * 1024u) /* autostart threshold */

struct v2_prefetch_args {
  struct addr_space *as;
  int pid;
  uint32_t epoch;
  uint32_t file_size;
  uint16_t start_cluster;
};

/* One slot per process id: a load for pid P owns slot P until its AS is
   torn down.  The task copies the slot at entry; a torn read from a
   rapid slot reuse (pid reuse / exec) can only ever yield a mismatched
   epoch -- which aborts. */
static struct v2_prefetch_args v2_prefetch_pool[MAX_PROCESSES];

static int v2_prefetch_alive_locked(struct addr_space *as, uint32_t epoch,
                                    uint16_t cluster, uint32_t fsize) {
  return as->ver == AS_V2 && as->img_active &&
         as->img_epoch == epoch && as->img_start_cluster == cluster &&
         as->img_file_size == fsize;
}

/* Word-wise frame copy for the prefetch path (both sides are 4 KiB frame
   runs; kernel C is -mgeneral-regs-only, so no SIMD). */
static void v2_prefetch_copy(uint64_t dst, uint64_t src) {
  volatile uint64_t *d = (volatile uint64_t *)phys_to_virt(dst);
  const uint64_t *s = (const uint64_t *)phys_to_virt(src);
  for (uint64_t i = 0; i < FRAME_SIZE / 8; i++)
    d[i] = s[i];
}

int vm_image_load_first_page(struct addr_space *as) {
  if (!as || as->ver != AS_V2 || !as->img_active)
    return -EINVAL;
  return v2_image_materialize(as, USER_IMG_BASE);
}

int vm_image_prefetch_run(struct addr_space *as, uint64_t start_page,
                          uint64_t npages, struct vm_prefetch_stats *st) {
  struct vm_prefetch_stats local;
  if (!st)
    st = &local;
  st->pages = npages;
  st->processed = 0;
  st->mapped = 0;
  st->skipped = 0;
  st->batches = 0;
  st->stopped = 0;

  if (!as || as->ver != AS_V2 || !as->img_active)
    return -1;

  uint32_t epoch, fsize;
  uint16_t cluster;
  {
    uint64_t fl = vm_lock_acq(__LINE__);
    if (as->ver != AS_V2 || !as->img_active) {
      vm_lock_rel(fl);
      return -1;
    }
    epoch = as->img_epoch;
    cluster = as->img_start_cluster;
    fsize = as->img_file_size;
    vm_lock_rel(fl);
  }

  uint64_t img_pages = ((uint64_t)fsize + FRAME_SIZE - 1) / FRAME_SIZE;
  if (start_page >= img_pages)
    npages = 0;
  else if (npages > img_pages - start_page)
    npages = img_pages - start_page;
  st->pages = npages;
  if (npages == 0)
    return 0;

  /* Scratch: one contiguous run, reused for every batch.  On allocation
     failure decay the batch size; below the floor the image is left to
     the (already working) demand path. */
  int batch = V2_PREFETCH_BATCH_PAGES;
  uint64_t buf = 0;
  while (batch >= V2_PREFETCH_BATCH_MIN) {
    buf = frame_alloc_contig(batch);
    if (buf)
      break;
    batch >>= 1;
  }
  if (!buf) {
    st->stopped = 2;
    return 0;
  }

  uint64_t page = start_page;
  uint64_t endp = start_page + npages;
  while (page < endp) {
    uint64_t fl = vm_lock_acq(__LINE__);
    int alive = v2_prefetch_alive_locked(as, epoch, cluster, fsize);
    vm_lock_rel(fl);
    if (!alive) {
      st->stopped = 1;
      break;
    }
    cpu_heartbeat_ms[get_cpuid()] = timer_get_ms();

    uint64_t n = (uint64_t)batch;
    if (n > endp - page)
      n = endp - page;

    /* One coalesced read covers the whole batch.  A short read is either
       the EOF tail (zero the remainder so the last page matches the
       demand path's fill) or an I/O anomaly (leave the rest to demand
       faults). */
    uint32_t pos = (uint32_t)(page * FRAME_SIZE);
    int want = (int)(n * FRAME_SIZE);
    st->batches++;
    int got = fat16_read_direct_pos(cluster, fsize, buf, want, pos);
    if (got < 0) {
      st->stopped = 2;
      break;
    }
    if (got < want) {
      if ((uint64_t)pos + (uint64_t)got < (uint64_t)fsize) {
        st->stopped = 2;
        break;
      }
      volatile uint8_t *bp = (volatile uint8_t *)phys_to_virt(buf);
      for (int i = got; i < want; i++)
        bp[i] = 0;
    }

    int stop = 0;
    for (uint64_t i = 0; i < n; i++) {
      uint64_t va = USER_IMG_BASE + (page + i) * FRAME_SIZE;

      /* Already resident (the eager first page, a demand fault ahead of
         us, or a peer)?  Skip without a frame. */
      fl = vm_lock_acq(__LINE__);
      /* w5 (iii): re-validate liveness in the SAME critical section as
         the walk.  The batch-top alive check is a separate window; a
         peer CPU can tear the AS down between it and this walk, and a
         walk on a dying AS is exactly the pid=5 housekeeping EL1 fault
         (vm_arch_walk+0x2c, FAR 0xFFFF...F000).  The map path below
         already re-checks alive2; the presence probe must too. */
      if (!v2_prefetch_alive_locked(as, epoch, cluster, fsize)) {
        vm_lock_rel(fl);
        st->stopped = 1;
        stop = 1;
        break;
      }
      int present = (vm_arch_walk(as, va, 0) == 0);
      struct vm_region *rp = vm_region_find(as, va);
      int page_exec = rp && (rp->prot & VM_PROT_EXEC);
      vm_lock_rel(fl);
      if (present) {
        st->skipped++;
        st->processed++;
        continue;
      }

      /* M6/L63: an executable image page is CODE.  The batch path published
         whatever one coalesced read delivered, with no verification -- the
         same hole the demand path closed in L60.  Require a second,
         independent read of that one page to agree with the batch's copy;
         a disagreement (or a structural tail page) is left to the demand
         path, which re-reads and verifies it.  Data pages keep the batch. */
      uint64_t ppos = (page + i) * FRAME_SIZE;
      if (page_exec) {
        int vok = 0;
        uint32_t pi = (uint32_t)(ppos / FRAME_SIZE);
        if (as->img_sums && pi < as->img_sums_pages) {
          /* M6/L63: the load-time sum is the witness -- no second read, and
             a device that answers the same zeros twice cannot pass it. */
          vok = (vm_page_sum(buf + i * FRAME_SIZE) ==
                 ((const uint32_t *)phys_to_virt(as->img_sums))[pi]);
        } else if (ppos + FRAME_SIZE <= (uint64_t)fsize) {
          uint64_t chk = frame_alloc();
          if (chk) {
            int cn = fat16_read_direct_pos(cluster, fsize, chk, FRAME_SIZE,
                                           (uint32_t)ppos);
            vok = (cn == (int)FRAME_SIZE) &&
                  vm_page_eq(chk, buf + i * FRAME_SIZE);
            frame_free(chk);
          }
        }
        if (!vok) {
          st->skipped++;
          st->processed++;
          continue; /* demand path re-reads and verifies this page */
        }
      }

      uint64_t fr = frame_alloc();
      if (!fr) {
        st->stopped = 2;
        stop = 1;
        break;
      }
      v2_prefetch_copy(fr, buf + i * FRAME_SIZE);
      __builtin___clear_cache((char *)phys_to_virt(fr), (char *)phys_to_virt(fr) + FRAME_SIZE);
      cpu_heartbeat_ms[get_cpuid()] = timer_get_ms();

      /* Re-validate under vm_lock and install if still absent: a peer
         (demand fault / eager fill) may have mapped the page while we
         read -- the loser drops its frame. */
      fl = vm_lock_acq(__LINE__);
      int mapped = 0;
      uint16_t pub_prot = 0;
      int pub_priv = 0;
      int alive2 = v2_prefetch_alive_locked(as, epoch, cluster, fsize);
      if (alive2) {
        struct vm_region *r2 = vm_region_find(as, va);
        if (r2 && r2->kind == VMK_IMG && va >= r2->base &&
            va + FRAME_SIZE <= r2->base + r2->len &&
            vm_arch_walk(as, va, 0) != 0) {
          if (vm_arch_map(as, va, fr, r2->prot, VMK_IMG) == 0) {
            as->resident_frames++;
            if (as->resident_frames > as->peak_frames)
              as->peak_frames = as->resident_frames;
            mapped = 1;
            pub_prot = r2->prot;
            pub_priv = (r2->flags & VM_MAP_PRIVATE) != 0;
          }
        }
      }
      vm_lock_rel(fl);

      if (mapped)
        vm_pub_note(as, va, ppos, pub_prot, pub_priv, VM_PUB_FILE, fr,
                    page_exec ? 1 : 0, VM_PW_IMG_PF);
      if (!mapped)
        frame_free(fr);
      if (!alive2) {
        st->stopped = 1;
        stop = 1;
        break;
      }
      if (mapped)
        st->mapped++;
      else
        st->skipped++; /* lost the race (or region changed): peer owns it */
      st->processed++;
    }
    if (stop)
      break;
    page += n;
  }

  for (int i = 0; i < batch; i++)
    frame_free(buf + (uint64_t)i * FRAME_SIZE);
  return (int)st->mapped;
}

/* The kernel task itself: one per large-image load, spawned by
   vm_image_prefetch_autostart; exits via kernel_exit() when the image is
   fully processed or the AS dies. */
static void v2_image_prefetch_task(void *arg) {
  struct v2_prefetch_args a = *(struct v2_prefetch_args *)arg;
  uint64_t t0 = timer_get_ms();
  uint64_t total = ((uint64_t)a.file_size + FRAME_SIZE - 1) / FRAME_SIZE;
  struct vm_prefetch_stats st;
  vm_image_prefetch_run(a.as, 0, total, &st);
  uart_puts("[IMGPRF] pid=");
  print_int(a.pid);
  uart_puts(" done: pages=");
  print_int((int)st.pages);
  uart_puts(" mapped=");
  print_int((int)st.mapped);
  uart_puts(" skipped=");
  print_int((int)st.skipped);
  uart_puts(" batches=");
  print_int((int)st.batches);
  uart_puts(" stop=");
  print_int(st.stopped);
  uart_puts(" ms=");
  print_int((int)(timer_get_ms() - t0));
  uart_puts("\n");
  kernel_exit();
}

void vm_image_prefetch_autostart(struct addr_space *as) {
  if (!as)
    return;
  int pid;
  uint32_t epoch, fsize;
  uint16_t cluster;
  uint64_t fl = vm_lock_acq(__LINE__);
  if (as->ver != AS_V2 || !as->img_active ||
      as->img_file_size < V2_PREFETCH_MIN_BYTES) {
    vm_lock_rel(fl);
    return;
  }
  pid = (int)as->tgid;
  epoch = as->img_epoch;
  cluster = as->img_start_cluster;
  fsize = as->img_file_size;
  vm_lock_rel(fl);

  if (pid <= 0 || pid >= MAX_PROCESSES)
    return;
  struct v2_prefetch_args *args = &v2_prefetch_pool[pid];
  args->as = as;
  args->pid = pid;
  args->epoch = epoch;
  args->file_size = fsize;
  args->start_cluster = cluster;

  int kpid = process_create_kernel_nowait_named(v2_image_prefetch_task, args,
                                                "[kprefetch]");
  if (kpid < 0) {
    uart_puts("[IMGPRF] pid=");
    print_int(pid);
    uart_puts(" spawn failed (kernel task slot/block pressure)\n");
    return;
  }
  uart_puts("[IMGPRF] pid=");
  print_int(pid);
  uart_puts(" start: pages=");
  print_int((int)(((uint64_t)fsize + FRAME_SIZE - 1) / FRAME_SIZE));
  uart_puts(" batch=");
  print_int(V2_PREFETCH_BATCH_PAGES);
  uart_puts("\n");
}

/* ---------------------------------------------------------------------
 * P2.3 (S3, design section 4.1): mmap family v2
 * ------------------------------------------------------------------- */

/* PROT bits are the VM_PROT_* values (design section 1.3); cap the
 * incoming set so a caller cannot invent bits. */
static uint16_t mmap_prot_sanitize(uint16_t prot) {
  return (uint16_t)(prot & (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC));
}

/* --- M6/L38: JIT code placement instrument -------------------------------
 *
 * Mono's amd64 codegen patches rel32 branches in JIT code and refuses any
 * target more than +-2 GiB away (x86-codegen.h:410).  So the spread of the
 * PROT_EXEC anonymous mappings IS a correctness property of the address
 * space, not a performance detail: one row per window, plus a running span
 * summary, is the measurement the placement policy is judged by.
 *
 * The hint is logged next to the result because "first-fit" and "the caller
 * asked for this address" are indistinguishable from the result alone. */
#define VM_JIT_LOG_MAX 256
static int vm_jit_log_n;
static uint64_t vm_jit_first, vm_jit_last;
static int vm_jit_n;

static void vm_jit_note(int pid, uint64_t hint, uint64_t base, uint64_t len,
                        int arena) {
  if (vm_jit_n == 0)
    vm_jit_first = base;
  vm_jit_last = base;
  vm_jit_n++;
  if (vm_jit_log_n < VM_JIT_LOG_MAX) {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[JITV] pid=");
    kl_i(&kl, pid);
    kl_s(&kl, " n=");
    kl_i(&kl, vm_jit_n - 1);
    kl_s(&kl, " hint=");
    kl_hex(&kl, (unsigned long)hint);
    kl_s(&kl, " base=");
    kl_hex(&kl, (unsigned long)base);
    kl_s(&kl, " len=");
    kl_hex(&kl, (unsigned long)len);
    kl_s(&kl, " d=");
    kl_hex(&kl, (unsigned long)(base - USER_VA_BASE));
    kl_s(&kl, " src=");
    kl_s(&kl, arena ? "arena" : "fit");
    kl_c(&kl, '\n');
    kl_emit(&kl);
    vm_jit_log_n++;
  }
  /* Running spread: emit on the first window and every 8th after it, so a
   * launch that maps hundreds of chunks still reports its envelope. */
  if (vm_jit_n == 1 || (vm_jit_n & 7) == 0) {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[JITS] n=");
    kl_i(&kl, vm_jit_n);
    kl_s(&kl, " first=");
    kl_hex(&kl, (unsigned long)vm_jit_first);
    kl_s(&kl, " last=");
    kl_hex(&kl, (unsigned long)vm_jit_last);
    kl_s(&kl, " span=");
    kl_hex(&kl, (unsigned long)(vm_jit_last - vm_jit_first));
    kl_s(&kl, " span_mb=");
    kl_i(&kl, (int)((vm_jit_last - vm_jit_first) >> 20));
    kl_c(&kl, '\n');
    kl_emit(&kl);
  }
}

/* --- M6/L38: the JIT code arena -------------------------------------------
 *
 * Mono's amd64 codegen patches `rel32` branches in JIT code and refuses a
 * target outside +-2 GiB (x86-codegen.h:410 `offset == (gint32)offset`).  On
 * Linux that always holds, not because anything asks for it but because
 * `mmap(NULL, ...)` for executable memory is served from ONE bottom-up arena,
 * so a code manager's 64 KiB chunks land next to each other.  Here the same
 * call is served by first-fit over an 18 GiB window that the game also fills
 * with heap, stacks and Unity's reservations: measured (L38, [JITV] rows) the
 * third chunk landed 0.18 GiB above the first and the twelfth 2.79 GiB above
 * it, so `mono_x86_patch` refused the branch and aborted the player.
 *
 * The property is reproduced rather than the accident: on the first
 * executable anonymous mapping, reserve the largest free span within
 * +-USER_JIT_REACH of where that mapping would have gone (capped at
 * USER_JIT_ARENA_MAX) and serve every later executable anonymous mapping from
 * a bump pointer inside it.  A zero-protection placeholder region covers the
 * span, so the ordinary first-fit can never hand out an address inside it and
 * everything else (stacks, DSOs, brk, Unity's own reserved windows) keeps the
 * placement it had.
 *
 * The arena is an optimisation, never a requirement: when no span is free,
 * when it is exhausted, or when the caller asked for MAP_FIXED, the old
 * first-fit path runs and only the clustering is lost.
 */

/* Is [base, base+len) free *for the arena*?  Inside the arena the placeholder
 * is a zero-protection, flagless anonymous region that the arena itself owns:
 * that is space, not an occupant.  Anything else overlapping the span (a live
 * chunk, or a MAP_FIXED mapping someone carved into the span) is not. */
static int vm_jit_span_free(struct addr_space *as, uint64_t base, uint64_t len) {
  uint64_t end = base + len;
  if (end < base)
    return 0;
  for (int i = 0; i < as->nr; i++) {
    struct vm_region *r = &as->regions[i];
    if (r->base >= end)
      break;
    if (r->base + r->len <= base)
      continue;
    if (r->prot != 0 || r->flags != 0 || r->obj || r->kind != VMK_ANON)
      return 0;
  }
  return 1;
}

/* Largest free gap inside [lo, hi).  Returns its base (0 when there is none)
 * and stores its length in *gap_out; ties go to the lower address. */
static uint64_t vm_gap_largest(struct addr_space *as, uint64_t lo, uint64_t hi,
                               uint64_t *gap_out) {
  uint64_t cur = (lo + 0xFFF) & ~0xFFFULL;
  uint64_t best = 0, best_len = 0;
  for (int i = 0; i < as->nr && cur < hi; i++) {
    struct vm_region *r = &as->regions[i];
    uint64_t rend = r->base + r->len;
    if (rend <= cur)
      continue;
    if (r->base >= hi)
      break;
    if (r->base > cur) {
      uint64_t end = (r->base < hi) ? r->base : hi;
      if (end - cur > best_len) {
        best = cur;
        best_len = end - cur;
      }
    }
    cur = (rend + 0xFFF) & ~0xFFFULL;
  }
  if (cur < hi && hi - cur > best_len) {
    best = cur;
    best_len = hi - cur;
  }
  *gap_out = best_len;
  return best;
}

static void vm_jit_log_claim(uint64_t base, uint64_t size, uint64_t gap,
                             uint64_t anchor) {
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[JITA] claim base=");
  kl_hex(&kl, (unsigned long)base);
  kl_s(&kl, " size=");
  kl_hex(&kl, (unsigned long)size);
  kl_s(&kl, " anchor=");
  kl_hex(&kl, (unsigned long)anchor);
  kl_s(&kl, " gap=");
  kl_hex(&kl, (unsigned long)gap);
  kl_c(&kl, '\n');
  kl_emit(&kl);
}

/* Claim the arena.  `anchor` is the address first-fit would have returned for
 * the triggering mapping: the arena grows where the process's code wanted to
 * be, so a busy window degrades to the old behaviour instead of moving the
 * module.  CALLER HOLDS vm_lock -- every region operation below is the
 * _locked form (the public wrappers would acquire the lock again).  The log
 * row is emitted by the caller, outside the lock. */
static int vm_jit_claim_locked(struct addr_space *as, uint64_t anchor,
                               uint64_t *out_base, uint64_t *out_size,
                               uint64_t *out_gap) {
  uint64_t lo = (anchor > USER_JIT_REACH) ? anchor - USER_JIT_REACH
                                          : USER_VA_BASE;
  if (lo < USER_MMAP_BASE_V2)
    lo = USER_MMAP_BASE_V2;
  uint64_t hi = anchor + USER_JIT_REACH;
  if (hi > USER_MMAP_LIMIT_V2 || hi < anchor)
    hi = USER_MMAP_LIMIT_V2;
  if (lo >= hi)
    return 0;
  uint64_t gap = 0;
  uint64_t base = vm_gap_largest(as, lo, hi, &gap);
  *out_gap = gap;
  if (!base || gap < USER_JIT_MIN)
    return 0;
  /* The span END is what must not move: aligning the base up eats into the
     free space, and an arena one byte past the gap's end overlaps the next
     region -- vm_region_insert then refuses the placeholder, the claim fails
     silently and the cluster is lost (measured: that was the first version's
     bug on every desktop run, while an empty address space passed). */
  uint64_t gap_end = base + gap;
  uint64_t size = (gap > USER_JIT_ARENA_MAX) ? USER_JIT_ARENA_MAX : gap;
  base = (base + USER_JIT_ALIGN - 1) & ~(USER_JIT_ALIGN - 1);
  if (base >= gap_end)
    return 0;
  if (size > gap_end - base)
    size = gap_end - base;
  if (size < USER_JIT_MIN)
    return 0;
  /* The placeholder is a real VMA (protection 0, no flags, no object): the
     normal first-fit now skips the whole span, and arena allocations carve
     their own records out of it. */
  if (vm_region_insert_locked(as, base, size, 0, VMK_ANON, 0, 0, 0) != 0)
    return 0;
  as->jit_base = base;
  as->jit_end = base + size;
  as->jit_bump = base;
  as->jit_nfree = 0;
  *out_base = base;
  *out_size = size;
  return 1;
}

/* Serve one executable anonymous mapping from the arena.  Returns 1 and sets
 * *out when the arena had room, 0 when the caller must use first-fit.
 *
 * The bump pointer, the free list and the placeholder carve all move under
 * vm_lock: two threads of one group can enter the compatible mmap path at the
 * same time, and an unlocked bump would hand both of them the same base (the
 * second insert then fails and its caller reads a spurious ENOMEM).
 *
 * L56: this is the _locked form and the CALLER holds vm_lock, because the
 * reservation it carves out of the placeholder must survive into the region
 * insert that installs the real mapping.  It used to take the lock itself,
 * drop it, and let vm_mmap insert much later -- the same window as the
 * first-fit race, one layer down: between the placeholder carve and the
 * insert the span is absent from the list, so a peer's first-fit can claim
 * it.  The claim/full rows are emitted by the caller, outside the lock. */
struct vm_jit_pick {
  uint64_t base;
  uint64_t bump, jend;
  int claimed, full;
  uint64_t cbase, csize, cgap, anchor;
};

static int vm_jit_alloc_locked(struct addr_space *as, uint64_t len,
                               struct vm_jit_pick *pk) {
  if (!as || as->va_hi <= 0x100000000ULL)
    return 0;
  uint64_t chosen = 0, cbase = 0, csize = 0, cgap = 0;
  int claimed = 0, full = 0;
  if (!as->jit_base) {
    uint64_t anchor = vm_hole_find(as, USER_MMAP_BASE_V2, USER_MMAP_LIMIT_V2,
                                   len);
    if (anchor) {
      /* Pin the window to the FIRST executable window this process wanted: a
         claim that becomes possible only after megabytes of unrelated
         allocation is not a cluster, it is a second scatter. */
      if (!as->jit_anchor0)
        as->jit_anchor0 = anchor;
      claimed = vm_jit_claim_locked(as, as->jit_anchor0, &cbase, &csize, &cgap);
    }
  }
  if (as->jit_base) {
    /* LIFO reuse first: a code manager that frees a chunk asks for the same
       size again, and getting the same address back is what a linker
       expects. */
    for (int i = (int)as->jit_nfree - 1; i >= 0; i--) {
      if (as->jit_free_len[i] < len)
        continue;
      uint64_t b = as->jit_base + as->jit_free_off[i];
      uint64_t rest = as->jit_free_len[i] - len;
      if (rest == 0) {
        as->jit_nfree--;
        as->jit_free_off[i] = as->jit_free_off[as->jit_nfree];
        as->jit_free_len[i] = as->jit_free_len[as->jit_nfree];
      } else {
        as->jit_free_off[i] += len;
        as->jit_free_len[i] = rest;
      }
      chosen = b;
      break;
    }
  }
  if (!chosen && as->jit_base) {
    /* Bump.  Skip anything a MAP_FIXED request carved into the span instead
       of failing: the arena must never make a legal mapping impossible. */
    uint64_t cur = (as->jit_bump + 0xF) & ~0xFULL;
    while (cur + len <= as->jit_end) {
      if (!vm_jit_span_free(as, cur, len)) {
        struct vm_region *r = vm_region_find(as, cur);
        uint64_t next =
            r ? (r->base + r->len + 0xFFF) & ~0xFFFULL : cur + 0x1000;
        if (next <= cur)
          break;
        cur = next;
        continue;
      }
      if (vm_region_remove_locked(as, cur, len) != 0)
        break; /* placeholder gone: stop trusting the span */
      as->jit_bump = cur + len;
      chosen = cur;
      break;
    }
    if (!chosen)
      full = 1;
  }
  pk->base = chosen;
  pk->bump = as->jit_bump;
  pk->jend = as->jit_end;
  pk->claimed = claimed;
  pk->full = full;
  pk->cbase = cbase;
  pk->csize = csize;
  pk->cgap = cgap;
  pk->anchor = as->jit_anchor0;
  return chosen != 0;
}

/* Emit the arena's claim/exhaustion rows.  Outside vm_lock: a console write
 * under a spinlock is a stall hazard, and the claim row must not lengthen the
 * critical section that now spans base selection and the insert. */
static void vm_jit_emit_pick(const struct vm_jit_pick *pk) {
  if (pk->claimed)
    vm_jit_log_claim(pk->cbase, pk->csize, pk->cgap, pk->anchor);
  if (pk->full) {
    static int full_rows;
    if (full_rows < 3) {
      full_rows++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[JITA] full: arena exhausted, exec mappings fall back to "
                "first-fit (bump=");
      kl_hex(&kl, (unsigned long)pk->bump);
      kl_s(&kl, " end=");
      kl_hex(&kl, (unsigned long)pk->jend);
      kl_s(&kl, ")\n");
      kl_emit(&kl);
    }
  }
}

/* Return a freed span to the arena.  Conservative: only a span entirely
 * inside the arena is remembered, and only its first VM_JIT_FREE_MAX frees
 * are (a code manager frees chunks, it does not churn megabytes).  Caller
 * holds vm_lock. */
static void vm_jit_release(struct addr_space *as, uint64_t addr, uint64_t len) {
  if (!as->jit_base || len == 0)
    return;
  if (addr < as->jit_base || addr + len > as->jit_end)
    return;
  if (addr == as->jit_base && len == as->jit_end - as->jit_base) {
    as->jit_base = 0; /* the caller unmapped the whole arena: claim afresh */
    as->jit_nfree = 0;
    return;
  }
  if (as->jit_nfree >= VM_JIT_FREE_MAX)
    return;
  as->jit_free_off[as->jit_nfree] = addr - as->jit_base;
  as->jit_free_len[as->jit_nfree] = len;
  as->jit_nfree++;
}

/* ---------------------------------------------------------------------
 * L56: the mmap base-select race probe.
 *
 * vm_hole_find() is a lock-free reader by convention and the insert happens
 * under vm_lock much later, so two threads of one group can pick the same
 * base; the loser's insert refuses the overlap and vm_mmap answers -ENOMEM
 * with gigabytes free.  One [MR] row per chosen base (sequence number, PCB
 * pid = the thread's own id, length, base, which selector) and, on a refused
 * insert, the blocking region plus the peer that chose the same base.  The
 * peer search is a 64-entry ring: enough that the two selections of one race
 * are never evicted from each other's window.
 * ------------------------------------------------------------------- */
#define MR_RING 64
struct mr_ent {
  uint32_t seq;
  int pid;
  uint64_t base;
  uint64_t len;
};
static struct mr_ent mr_ring[MR_RING];
static volatile uint32_t mr_seq;
static volatile int mr_rows;

static void mr_sel(uint64_t base, uint64_t len, char where) {
  if (__atomic_load_n(&mr_rows, __ATOMIC_RELAXED) >= 6000)
    return;
  __atomic_fetch_add(&mr_rows, 1, __ATOMIC_RELAXED);
  struct process *cur = current_process();
  int pid = cur ? cur->pid : -1;
  struct process *g = cur ? process_group(cur) : 0;
  int gpid = g ? g->pid : -1;
  uint32_t s = __atomic_fetch_add(&mr_seq, 1, __ATOMIC_RELAXED);
  if (where != 'F') { /* MAP_FIXED named its address: not a race candidate */
    struct mr_ent *e = &mr_ring[s % MR_RING];
    e->pid = pid;
    e->base = base;
    e->len = len;
    __atomic_store_n(&e->seq, s + 1, __ATOMIC_RELEASE);
  }
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[MR] s=");
  kl_i(&kl, (long)(s + 1));
  kl_s(&kl, " pid=");
  kl_i(&kl, (long)pid);
  kl_s(&kl, " g=");
  kl_i(&kl, (long)gpid);
  kl_s(&kl, " as=");
  kl_hex(&kl, (unsigned long)(g ? (uint64_t)(uintptr_t)g->as : 0));
  kl_s(&kl, " len=");
  kl_hex(&kl, (unsigned long)len);
  kl_s(&kl, " base=");
  kl_hex(&kl, (unsigned long)base);
  kl_s(&kl, " w=");
  kl_c(&kl, where);
  kl_c(&kl, '\n');
  kl_emit(&kl);
}

/* The first region overlapping [base,base+len), read under vm_lock (the list
 * can be reallocated and is mutated by other threads, so a lock-free scan
 * could fault).  Returns 0 when the span is free. */
static int mr_blocker(struct addr_space *as, uint64_t base, uint64_t len,
                      uint64_t *bb, uint64_t *bl, int *bk) {
  uint64_t end = base + len;
  uint64_t fl = vm_lock_acq(__LINE__);
  int found = 0;
  for (int i = 0; i < as->nr; i++) {
    struct vm_region *r = &as->regions[i];
    if (base < r->base + r->len && r->base < end) {
      *bb = r->base;
      *bl = r->len;
      *bk = (int)r->kind;
      found = 1;
      break;
    }
  }
  vm_lock_rel(fl);
  return found;
}

/* A refused insert: name the blocker and, from the ring, the peer whose
 * selection produced the same base.  This row IS the proof of the race —
 * without it the failure is indistinguishable from genuine exhaustion. */
static void mr_fail(struct addr_space *as, uint64_t base, uint64_t len) {
  struct process *cur = current_process();
  int pid = cur ? cur->pid : -1;
  uint64_t bb = 0, bl = 0;
  int bk = -1;
  int have = mr_blocker(as, base, len, &bb, &bl, &bk);
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[MR] FAIL pid=");
  kl_i(&kl, (long)pid);
  kl_s(&kl, " len=");
  kl_hex(&kl, (unsigned long)len);
  kl_s(&kl, " base=");
  kl_hex(&kl, (unsigned long)base);
  kl_s(&kl, " nregs=");
  kl_i(&kl, (long)as->nr);
  kl_s(&kl, " cap=");
  kl_i(&kl, (long)as->cap);
  kl_s(&kl, " blk=");
  if (have) {
    kl_hex(&kl, (unsigned long)bb);
    kl_s(&kl, "+");
    kl_hex(&kl, (unsigned long)bl);
    kl_s(&kl, " kind=");
    kl_i(&kl, (long)bk);
  } else {
    kl_s(&kl, "none");
  }
  kl_c(&kl, '\n');
  kl_emit(&kl);
  for (int i = 0; i < MR_RING; i++) {
    struct mr_ent *e = &mr_ring[i];
    uint32_t es = __atomic_load_n(&e->seq, __ATOMIC_ACQUIRE);
    if (!es || e->pid == pid)
      continue;
    if (!(e->base < base + len && base < e->base + e->len))
      continue;
    struct kline p;
    kl_init(&p);
    kl_s(&p, "[MRACE] same-base chosen-by pid=");
    kl_i(&p, (long)e->pid);
    kl_s(&p, " s=");
    kl_i(&p, (long)es);
    kl_s(&p, " base=");
    kl_hex(&p, (unsigned long)e->base);
    kl_s(&p, " len=");
    kl_hex(&p, (unsigned long)e->len);
    kl_s(&p, " || refused pid=");
    kl_i(&p, (long)pid);
    kl_s(&p, " base=");
    kl_hex(&p, (unsigned long)base);
    kl_s(&p, " len=");
    kl_hex(&p, (unsigned long)len);
    kl_c(&p, '\n');
    kl_emit(&p);
  }
}

/* P1 (F1): top-down hole search in [lo, hi) -- the compat no-hint policy for
 * what the native MMAP window cannot hold (Linux's mmap_base shape).  Same
 * VM_HOLE_GAP rule between distinct regions as vm_hole_find.  0 = none. */
static uint64_t vm_hole_find_topdown(struct addr_space *as, uint64_t lo,
                                     uint64_t hi, uint64_t len) {
  if (hi <= lo || hi - lo < len)
    return 0;
  uint64_t top = hi & ~0xFFFULL;
  for (int i = as->nr - 1; i >= -1; i--) {
    uint64_t rb = 0, re = 0;
    if (i >= 0) {
      rb = as->regions[i].base;
      re = rb + as->regions[i].len;
      if (rb >= top)
        continue; /* wholly above the search top */
    }
    uint64_t floor = (i >= 0) ? re + VM_HOLE_GAP : lo;
    if (floor < lo)
      floor = lo;
    if (i < 0 || re < top) {
      if (top >= floor && top - floor >= len)
        return (top - len) & ~0xFFFULL;
    }
    if (i < 0)
      break;
    top = (rb > VM_HOLE_GAP) ? rb - VM_HOLE_GAP : 0;
    if (top <= lo)
      return 0;
  }
  return 0;
}

int64_t vm_mmap(struct process *grp, uint64_t addr, uint64_t len, uint16_t prot,
                uint32_t flags, int fd, uint64_t offset) {
  if (!grp || !grp->as)
    return -1; /* v1 falls back in the caller */
  struct addr_space *as = grp->as;
  if (len == 0)
    return -EINVAL;
  if ((flags & VM_MAP_SHARED) && (flags & VM_MAP_PRIVATE))
    return -EINVAL;
  if (as->layout == VM_LAYOUT_COMPAT)
    vm_zeroer_start(); /* H7-fault round 2: the pre-zero pool (above) */
  len = (len + 0xFFF) & ~0xFFFULL;
  uint16_t p = mmap_prot_sanitize(prot);
  uint32_t fl2 = flags & (VM_MAP_SHARED | VM_MAP_PRIVATE | VM_MAP_FIXED |
                          VM_MAP_ANONYMOUS | VM_MAP_NORESERVE);

  /* S4 (design section 4.1): fd >= 0 is memfd-only and the S4 contract is
     the MAP_SHARED / write-visibility semantics (private-for-memfd is
     deferred); fd == -1 with MAP_SHARED is the anonymous-object form
     (visible to forked children, unreachable from other processes).
     so-vm lane A (docs/shared-libs.md section 2): a REGULAR FAT16 file fd
     maps the file through the shared VM_OBJ_FILE page cache, MAP_PRIVATE
     (copy-on-write) or MAP_SHARED (write-through).  Every fd type that is
     not a regular file keeps its previous answer (-ENOTSUP). */
  struct vm_object *obj = 0;
  uint64_t obj_off = 0;
  int anon_obj = 0;
  int file_backed = 0; /* obj carries one reference for this call */
  int nfs_backed = 0;  /* L54: VM_OBJ_NFS instead of VM_OBJ_FILE */
  int ext2_backed = 0; /* cp/ext2b: VM_OBJ_EXT2 */
  struct vfs_mount *e_mnt = 0;
  uint32_t e_ino = 0;
  uint64_t e_cap = 0;
  int e_wb = 0;
  uint16_t f_cluster = 0;
  uint32_t f_size = 0;
  int n_mount = -1;
  struct nfs_fh n_fh;
  uint32_t n_size = 0;
  n_fh.len = 0;
  uint16_t kind = VMK_ANON;
  if (fd >= 0) {
    if (fd >= MAX_OPEN_FDS)
      return -EBADF;
    if (file_is_devfb(grp, fd)) {
      /* GB-025 / M3: /dev/fb0 is the framebuffer, not a file.  Map the
       * scanout smem at the reserved USER_FB slot -- the exact mapping
       * SYS_MAP_FB installs for a native process, so the desktop and a
       * compat client share one physical framebuffer and the desktop's
       * frame loop presents what the client paints.  The Linux contract
       * (docs/linux-abi.md §9) only needs offset 0 and a page-aligned
       * window inside smem; the slot is one full frame plus slack, so a
       * whole-frame mmap (SDL fbcon, XOpenDisplay) is the only shape that
       * maps and a partial window is refused rather than silently
       * returning the whole slot.
       *
       * L84: an app hosted by HBHOST (icewm.md §9) must NOT get the real
       * scanout.  HBHOST attached a private surface to the process group
       * precisely so the hosted client paints there and HBHOST blits it
       * into its X window; the compat class reaches the framebuffer by
       * mmap'ing this node instead of calling SYS_MAP_FB, so without this
       * branch a hosted Unity client painted the X server's scanout (seen:
       * HBHOST's damage counters stayed 0 while the client counted 3870
       * presents, and the window kept its pre-pixel-mode text).  Same
       * mapping as sys_map_fb's attached branch, so native and compat
       * clients of one vdisplay land on the same object. */
      {
        int vd = vdisp_attached(grp);
        if (vd) {
          uint64_t fb_off = 0, mlen = 0;
          if (hb_fb_mmap_translate(offset, len, &fb_off, &mlen) != 0)
            return -EINVAL;
          if (fb_off != 0)
            return -ENOTSUP; /* sub-page window into scanout: not modelled */
          return vdisp_map_fb(grp, vd);
        }
      }
      uint64_t fb_off = 0, mlen = 0;
      if (hb_fb_mmap_translate(offset, len, &fb_off, &mlen) != 0)
        return -EINVAL;
      if (fb_off != 0)
        return -ENOTSUP; /* sub-page window into scanout: not modelled */
      if (!virtio_gpu_get_framebuffer())
        return -ENODEV;
      return vm_map_fb(grp, kimg_pa(virtio_gpu_get_framebuffer()));
    }
    if (file_is_drm(grp, fd))
      return nv_drm_mmap(grp, fd, addr, len, p, fl2, offset);
    obj = file_memfd_obj(grp, fd);
    if (obj) {
      /* The S4 memfd contract (MAP_SHARED), plus cp/wine2's MAP_PRIVATE:
         copy-on-write over the object (vm_obj_private_fill_locked).  A
         private region is VMK_LIB like a private file mapping -- never
         VMK_SHARED, because its COW copies are mapped with the region's kind
         and a SHARED-marked leaf is never freed (they would leak). */
      if (!(fl2 & (VM_MAP_SHARED | VM_MAP_PRIVATE)))
        return -EINVAL;
      if (offset & 0xFFF)
        return -EINVAL;
      uint64_t cap = (vm_object_size(obj) + 0xFFF) & ~0xFFFULL;
      /* C1-k4: Linux maps a range LONGER than the memfd/tmpfs file (the file
         rule above): only the first page must exist.  A page past the
         object's capacity is never backed; touching it is SIGBUS/BUS_ADRERR
         (vm_handle_fault), and a later ftruncate grow makes it fillable. */
      if (offset >= cap && !(offset == 0 && cap == 0))
        return -EINVAL;
      /* prot may not exceed the memfd's seals (4.1) -- for a SHARED mapping
         only: Linux's F_SEAL_WRITE refuses MAP_SHARED|PROT_WRITE, while a
         private writable mapping never writes the object. */
      if ((fl2 & VM_MAP_SHARED) && (vm_object_get_seals(obj) & VM_SEAL_WRITE) &&
          (p & VM_PROT_WRITE))
        return -EPERM;
      obj_off = offset;
      kind = (fl2 & VM_MAP_SHARED) ? VMK_SHARED : VMK_LIB;
    } else {
      int nmount = -1;
      struct nfs_fh nfh;
      uint32_t nsize = 0;
      uint64_t esize = 0;
      uint32_t eoflags = 0;
      if (file_fat16_ident(grp, fd, &f_cluster, &f_size) != 0) {
        if (file_ext2_ident_mnt(grp, fd, &e_mnt, &e_ino, &esize, &eoflags) == 0) {
          ext2_backed = 1; /* cp/ext2b */
        } else {
        /* L54: a regular NFS file maps through the NFS page cache.  Mono's
           MemoryMappedFile (RimWorld's XML loader) maps Data/*.xml; refusing
           them turned every def load into "Could not map file". */
        if (file_nfs_ident(grp, fd, &nmount, &nfh, &nsize) != 0)
          return -ENOTSUP; /* pipe/socket/dir/closed fd: unchanged */
        nfs_backed = 1;
        n_mount = nmount;
        n_fh = nfh;
        n_size = nsize;
        }
      }
      if (offset & 0xFFF)
        return -EINVAL;
      if (!(fl2 & (VM_MAP_SHARED | VM_MAP_PRIVATE)))
        return -EINVAL; /* a file mapping is private or shared, never neither */
      if (ext2_backed) {
        /* cp/ext2b (docs/cp-ext2b.md section 4).  Linux's access rules: the
           fd must be readable (EACCES), and a MAP_SHARED PROT_WRITE mapping
           needs an O_RDWR fd (EACCES).  A MAP_SHARED mapping through an
           O_RDWR fd is a write-back mapping (mprotect may add PROT_WRITE
           later).  Capacity = the larger of the file and the mapped range,
           so the pages of a file that grows under the mapping are backed;
           files over the VM_OBJ_MAX_BYTES object ceiling (4 GiB) are
           refused, never mapped partially (the FAT rule). */
        uint32_t acc = eoflags & 3u;
        if (acc == 1u)
          return -EACCES; /* O_WRONLY */
        if ((fl2 & VM_MAP_SHARED) && (p & VM_PROT_WRITE) && acc != 2u)
          return -EACCES;
        e_wb = (fl2 & VM_MAP_SHARED) && acc == 2u;
        if (esize > VM_OBJ_MAX_BYTES)
          return -ENOMEM;
        e_cap = offset + len;
        if (e_cap < offset || e_cap > VM_OBJ_MAX_BYTES)
          e_cap = VM_OBJ_MAX_BYTES; /* the tail past the cap reads as zeros */
        if (e_cap < esize)
          e_cap = esize;
        if (offset >= e_cap)
          return -EINVAL;
        obj_off = offset;
        kind = VMK_LIB;
      } else if (nfs_backed) {
        if (n_size == 0 || n_size > VM_OBJ_MAX_BYTES)
          return -ENOMEM;
        uint64_t ncap = ((uint64_t)n_size + 0xFFF) & ~0xFFFULL;
        if (offset >= ncap)
          return -EINVAL;
        obj_off = offset;
        kind = VMK_LIB;
      } else {
        /* VM_OBJ_MAX_BYTES is the per-object page-cache ceiling (S4 scope):
           refuse a larger file rather than map it partially. */
        if (f_size == 0 || f_size > VM_OBJ_MAX_BYTES)
          return -ENOMEM;
        uint64_t fcap = ((uint64_t)f_size + 0xFFF) & ~0xFFFULL;
        /* Linux allows a file mapping LONGER than the file: mmap only installs
         * the range, and a page past the object's page capacity is simply never
         * backed (Linux SIGBUSes when it is touched).  Real glibc depends on
         * this: for an ET_DYN it maps the whole segment span (maplength, which
         * includes .bss past EOF) in ONE file mmap, then carves the individual
         * segments with MAP_FIXED and replaces the bss tail anonymously
         * (elf/dl-map-segments.h).  Refusing len > fcap - offset turned that
         * into EINVAL and ld.so 2.31 reported "failed to map segment from
         * shared object" for libc.so.6 — measured on the M1 compat boot
         * (docs/rw-ldso-design.md §7).  The OFFSET must still be inside the
         * file's page range: an offset past EOF has no first page to read. */
        if (offset >= fcap)
          return -EINVAL;
        file_backed = 1;
        obj_off = offset;
        kind = VMK_LIB;
      }
    }
  } else if (fl2 & VM_MAP_SHARED) {
    if (!(fl2 & VM_MAP_ANONYMOUS))
      return -EINVAL;
    kind = VMK_SHARED;
    anon_obj = 1; /* created below, once the carve succeeded */
  } else if (offset != 0) {
    return -EINVAL;
  }

  /* MAP_FIXED argument checks before anything is allocated: a bad address is
     EINVAL and never needs the region list.  so-vm lane A: the DSO band
     (USER_LIB_BASE..LIMIT) is a legal MAP_FIXED target — that is where the
     interpreter places each library, one 16 MiB slot at a time
     (docs/shared-libs.md section 2).  Both bounds are written as
     "len <= limit - addr" so a wrapping addr+len cannot pass. */
  int is_fixed = (fl2 & VM_MAP_FIXED) != 0;
  /* P1: MAP_FIXED_NOREPLACE is a fixed placement that refuses to replace. */
  int noreplace = (flags & VM_MAP_NOREPLACE) != 0;
  if (noreplace) {
    is_fixed = 1;
    fl2 |= VM_MAP_FIXED;
  }
  int compat = (as->layout == VM_LAYOUT_COMPAT);
  if (is_fixed && compat) {
    /* F1: any page-aligned user range; the kernel hole is ENOMEM for
       MAP_FIXED and EEXIST for NOREPLACE (Wine virtual.c probes with
       NOREPLACE and treats EEXIST as "occupied, try elsewhere"). */
    if (addr & 0xFFF)
      return -EINVAL;
    if (!vm_range_is_user(as, addr, len))
      return (noreplace && vm_range_hits_hole(as, addr, len)) ? -EEXIST
                                                               : -ENOMEM;
  } else if (is_fixed) {
    const uint64_t mmap_lim = USER_VA_BASE + USER_MMAP_SIZE + USER_MMAP_OFF;
    int in_mmap = addr >= USER_VA_BASE && addr <= mmap_lim &&
                  len <= mmap_lim - addr;
    int in_lib = addr >= USER_LIB_BASE && addr <= USER_LIB_LIMIT &&
                 len <= USER_LIB_LIMIT - addr;
    if ((addr & 0xFFF) || (!in_mmap && !in_lib))
      return -EINVAL;
  }

  /* L56: build the backing object BEFORE the critical section.  Object
     creation allocates and takes vm_lock itself, and it does not depend on
     the base; doing it first is what lets base selection, reservation and the
     region insert run inside ONE vm_lock hold (vm_region_alloc_hole's
     invariant).  Before this, the object was created between the selection
     and the insert, so the window was hundreds of instructions wide. */
  if (anon_obj) {
    obj = vm_object_create(VM_OBJ_ANON, len);
    if (!obj)
      return -ENOMEM;
    /* create returned refs=1 (the creator's); the insert below takes the
       record's own reference and the trailing unref releases ours. */
  }
  if (file_backed) {
    obj = file_obj_get(f_cluster, f_size);
    if (!obj)
      return -ENOMEM; /* cache full / frame OOM: refuse, never evict */
    /* Same reference discipline as the anon object: this call owns one. */
  }
  if (nfs_backed) {
    obj = nfs_obj_get(n_mount, &n_fh, n_size);
    if (!obj) {
      static int nrows;
      if (nrows < 6) {
        nrows++;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[NMAP] fail fd=");
        kl_i(&kl, (long)fd);
        kl_s(&kl, " size=");
        kl_i(&kl, (long)n_size);
        kl_s(&kl, " fhlen=");
        kl_i(&kl, (long)n_fh.len);
        kl_s(&kl, " mount=");
        kl_i(&kl, (long)n_mount);
        kl_c(&kl, '\n');
        kl_emit(&kl);
      }
      return -ENOMEM;
    }
    {
      static int nrows_ok;
      if (nrows_ok < 4) {
        nrows_ok++;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[NMAP] ok fd=");
        kl_i(&kl, (long)fd);
        kl_s(&kl, " size=");
        kl_i(&kl, (long)n_size);
        kl_s(&kl, " fhlen=");
        kl_i(&kl, (long)n_fh.len);
        kl_c(&kl, '\n');
        kl_emit(&kl);
      }
    }
  }
  if (ext2_backed) {
    obj = ext2_obj_get_mnt(e_mnt, e_ino, e_cap, e_wb); /* cp/ext2b */
    if (!obj)
      return -ENOMEM;
  }
  int obj_owned = (anon_obj || file_backed || nfs_backed || ext2_backed);

  uint64_t base = 0;
  int from_arena = 0;
  char mr_w = '?'; /* L56 probe: which selector chose the base */
  struct vm_jit_pick jp;
  jp.claimed = 0;
  jp.full = 0;
  int rc = 0;
  /* C1-pe: MAP_FIXED's zap releases its frames (and the replaced objects'
     last references) only after every CPU translating the AS has flushed. */
  struct vm_tlb_batch tb;
  vtb_init(&tb);

  /* ---- ONE critical section: choose the base and RESERVE it ------------
   * The selection (vm_hole_find / the JIT arena carve) and the insert that
   * makes it real are inseparable: a base that is not in the region list when
   * the lock drops can be chosen again by a peer, and the second insert is
   * then refused as -ENOMEM.  Do not split this, and do not add an allocation
   * or a console write here. */
  uint64_t fl = vm_lock_acq(__LINE__);
  if (is_fixed) {
    /* MAP_FIXED replaces whatever was mapped in range, atomically. */
    base = addr;
    mr_w = 'F';
    /* M6/L60: REPLACE, do not inherit.  Removing the region records alone
     * leaves the old leaves resident, and every later path that checks for a
     * present leaf (the fill path's "a peer mapped it", vm_touch, mprotect)
     * then treats the previous occupant's page as the new mapping's page:
     * the new region silently serves the OLD frames, and when the old
     * object's record was the last reference its frames are freed while the
     * leaves still name them.  That is how an executable page comes to hold
     * bytes that are not its file's -- measured as a #UD at a UnityPlayer
     * function entry whose page read back as zeros (§46).  Zap exactly like
     * vm_munmap_range does (shared frames are dropped, not freed), then
     * rewrite the records. */
    int replaced = 0;
    if (noreplace && region_overlaps(as, base, len))
      rc = -EEXIST; /* P1: an existing mapping is never replaced */
    for (uint64_t za = base; rc == 0 && za < base + len; za += FRAME_SIZE) {
      uint64_t nx = vm_arch_skip_absent(as, za);
      if (nx != za) {
        za = nx - FRAME_SIZE;
        continue;
      }
      if (vm_arch_walk(as, za, 0) == 0)
        replaced++;
    }
    if (replaced) {
      static int mmf_rows;
      if (mmf_rows < 12) {
        mmf_rows++;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[MMF] replace base=0x");
        kl_hex(&kl, (unsigned long)base);
        kl_s(&kl, " len=0x");
        kl_hex(&kl, (unsigned long)len);
        kl_s(&kl, " resident=");
        kl_i(&kl, replaced);
        kl_s(&kl, " -> zapped\n");
        kl_emit(&kl);
      }
      vtb_hold_objects_locked(&tb, as, base, len);
      vm_zap_range_defer(as, base, len, &tb);
    }
    if (rc != 0)
      ; /* -EEXIST: nothing touched */
    else if (vm_region_remove_locked(as, base, len) != 0)
      rc = -EINVAL;
    else if (vm_region_insert_locked(as, base, len, p, kind, fl2, obj,
                                     obj_off) != 0)
      rc = -ENOMEM;
  } else {
    int picked = 0;
    /* M6/L38: executable anonymous mappings are clustered first, so mono's
       rel32 branch targets stay inside +-2 GiB (see the arena comment above).
       MAP_FIXED deliberately skips this: the caller named the address. */
    if (fd < 0 && (p & VM_PROT_EXEC)) {
      if (vm_jit_alloc_locked(as, len, &jp)) {
        base = jp.base;
        mr_w = 'A';
        from_arena = 1;
        picked = 1;
      }
    }
    /* First-fit bottom-up from USER_MMAP_BASE; the hint is honored when
       free and inside the arena (skipped for <4 GiB IA-32 address spaces). */
    if (!picked && as->va_hi > USER_MMAP_BASE_V2 && addr &&
        addr >= USER_MMAP_BASE_V2 && addr <= USER_MMAP_LIMIT_V2 &&
        len <= USER_MMAP_LIMIT_V2 - addr) {
      uint64_t hf = vm_hole_find(as, addr, USER_MMAP_LIMIT_V2, len);
      if (hf == addr) {
        base = hf;
        mr_w = 'H';
        picked = 1;
      }
    }
    /* so-vm lane A: a hint inside the DSO band is honored the same way. */
    if (!picked && as->va_hi > USER_LIB_BASE && addr &&
        addr >= USER_LIB_BASE && addr <= USER_LIB_LIMIT &&
        len <= USER_LIB_LIMIT - addr) {
      uint64_t lh = vm_hole_find(as, addr, USER_LIB_LIMIT, len);
      if (lh == addr) {
        base = lh;
        mr_w = 'L';
        picked = 1;
      }
    }
    /* P1 (F1): a compat hint is honoured anywhere in user VA when free. */
    if (!picked && compat && addr && !(addr & 0xFFF) &&
        vm_range_is_user(as, addr, len) && !region_overlaps(as, addr, len)) {
      base = addr;
      mr_w = 'C';
      picked = 1;
    }
    if (!picked && as->va_hi > USER_MMAP_BASE_V2) {
      uint64_t start = USER_MMAP_BASE_V2;
      base = vm_hole_find(as, start, USER_MMAP_LIMIT_V2, len);
      mr_w = '1';
    }
    /* P1 (F1): what the native window cannot hold (or IA-32 <4 GiB AS) goes
       top-down from min(as->va_hi, CP_MMAP_TOP), above the kernel hole first,
       then below. */
    if (!base && compat) {
#ifdef __x86_64__
      uint64_t top = (as->va_hi && as->va_hi < CP_MMAP_TOP) ? as->va_hi : CP_MMAP_TOP;
      if (top > CP_KHOLE_HI)
        base = vm_hole_find_topdown(as, CP_KHOLE_HI, top, len);
      if (!base && as->va_lo < KIMG_BASE) {
        uint64_t lo_top = (top < KIMG_BASE) ? top : KIMG_BASE;
        if (lo_top > as->va_lo)
          base = vm_hole_find_topdown(as, as->va_lo, lo_top, len);
      }
#else
      base = vm_hole_find_topdown(as, ARM_COMPAT_KHOLE_HI, CP_MMAP_TOP, len);
      if (!base && as->va_lo < ARM_COMPAT_KHOLE_LO)
        base = vm_hole_find_topdown(as, as->va_lo, ARM_COMPAT_KHOLE_LO, len);
#endif
      mr_w = 'T';
    }
    if (!base)
      rc = -ENOMEM;
    else if (vm_region_insert_locked(as, base, len, p, kind, fl2, obj,
                                     obj_off) != 0)
      rc = -ENOMEM;
  }
  vm_lock_rel(fl);
  /* ---- end of the critical section ------------------------------------ */
  vtb_finish_site(&tb, as, PFS_MMAP); /* C1-pe: shoot down, then release the old frames */

  if (rc == 0)
    mr_sel(base, len, mr_w); /* L56 probe: one row per chosen base */
  if (jp.claimed || jp.full)
    vm_jit_emit_pick(&jp);
  if (rc != 0) {
    if (rc == -ENOMEM && base)
      mr_fail(as, base, len); /* L56: name the blocker and the same-base peer */
    if (obj_owned)
      vm_object_unref(obj);
    return rc;
  }
  /* M6/L38: an executable anonymous mapping is JIT code (Mono's code
     manager, or the mprotect-commit of one of its reservations when the
     caller asks for exec up front).  Record it with its spread. */
  if (fd < 0 && (p & VM_PROT_EXEC) && !is_fixed)
    vm_jit_note(grp->pid, addr, base, len, from_arena);
  if (obj_owned)
    vm_object_unref(obj); /* the record holds its own reference */
  return (int64_t)base;
}

static void vtb_init(struct vm_tlb_batch *b) {
  b->n = 0;
  b->chain = 0;
  b->chain_n = 0;
  b->nobj = 0;
  b->flush = 0;
  b->ptchain = 0;
  b->ptchain_n = 0;
}

/* Park a frame for release after the shootdown.  Caller holds vm_lock. */
static void vtb_add(struct vm_tlb_batch *b, uint64_t fr) {
  b->flush = 1;
  if (!fr)
    return;
  if (b->n < VTB_INLINE) {
    b->fr[b->n++] = fr;
    return;
  }
  if (!b->chain || b->chain_n >= VTB_PER_PAGE) {
    uint64_t pg = frame_alloc();
    if (!pg) {
      /* No page for the list: the pre-C1-k4 behaviour for this one frame. */
      frame_free(fr);
      return;
    }
    uint64_t *w = (uint64_t *)phys_to_virt(pg);
    w[0] = b->chain;
    b->chain = pg;
    b->chain_n = 0;
  }
  ((uint64_t *)phys_to_virt(b->chain))[1 + b->chain_n++] = fr;
}

/* Hold every object mapped in [base, base+len) across the shootdown: the
 * region removal may drop its last reference.  Caller holds vm_lock. */
static void vtb_hold_objects_locked(struct vm_tlb_batch *b,
                                    struct addr_space *as, uint64_t base,
                                    uint64_t len) {
  for (int i = 0; i < as->nr && b->nobj < VTB_OBJS; i++) {
    struct vm_region *r = &as->regions[i];
    if (r->base + r->len <= base)
      continue;
    if (r->base >= base + len)
      break;
    if (!r->obj)
      continue;
    int dup = 0;
    for (int k = 0; k < b->nobj; k++)
      if (b->obj[k] == r->obj)
        dup = 1;
    if (dup)
      continue;
    vm_object_ref_locked(r->obj);
    b->obj[b->nobj++] = r->obj;
  }
}

/* Shoot down, then release.  Caller holds NO spinlock. */
#if defined(__x86_64__)
static void vtb_rel_cb(void *ctx, uint64_t fr);
/* H7-fault round 2 (H7-10): the page tables vm_arch_zap_range unhooked under
   vm_lock.  Nothing can walk to them now, so their leaves are released here,
   without the lock (each frame parked like any other, the table frame too),
   and the counters are settled under one short hold.  Called before the
   shootdown: until it, other CPUs may still translate through a table (and
   set its A/D bits), and nothing is freed before it. */
static void vtb_drain_tables(struct vm_tlb_batch *b, struct addr_space *as) {
  int64_t leaves = 0, tables = 0;
  int cnt = b->ptchain_n;
  while (b->ptchain) {
    uint64_t *w = (uint64_t *)phys_to_virt(b->ptchain);
    uint64_t next = w[0];
    for (int i = 0; i < cnt; i++) {
      leaves += vm_arch_pt_drain(w[1 + i], vtb_rel_cb, b);
      vtb_add(b, w[1 + i]);
      tables++;
      if ((tables & 15) == 0)
        vm_arch_tlb_poll();
    }
    frame_free(b->ptchain); /* the list page itself: ours, never mapped */
    b->ptchain = next;
    cnt = VTB_PER_PAGE; /* every older page is full */
  }
  b->ptchain_n = 0;
  b->flush = 1;
  uint64_t fl = vm_lock_acq(__LINE__);
  as->resident_frames -= leaves;
  as->table_frames -= tables;
  vm_lock_rel(fl);
}
#endif

static void vtb_finish_site(struct vm_tlb_batch *b, struct addr_space *as, int site) {
#if defined(__x86_64__)
  if (b->ptchain)
    vtb_drain_tables(b, as);
#endif
  if (b->flush || b->n || b->chain) {
    pfstat_shoot_site(site);
    vm_arch_shootdown(as);
  }
  for (int i = 0; i < b->n; i++) {
    frame_free(b->fr[i]);
    if ((i & 63) == 63)
      vm_arch_tlb_poll();
  }
  while (b->chain) {
    uint64_t *w = (uint64_t *)phys_to_virt(b->chain);
    uint64_t next = w[0];
    for (int i = 0; i < b->chain_n; i++) {
      frame_free(w[1 + i]);
      if ((i & 63) == 63)
        vm_arch_tlb_poll();
    }
    frame_free(b->chain);
    b->chain = next;
    b->chain_n = VTB_PER_PAGE; /* every older page is full */
  }
  for (int k = 0; k < b->nobj; k++)
    vm_object_unref(b->obj[k]);
  vtb_init(b);
}

/* vm_zap_range with the releases parked in `b`.  Caller holds vm_lock. */
#if defined(__x86_64__)
static void vtb_rel_cb(void *ctx, uint64_t fr) { vtb_add((struct vm_tlb_batch *)ctx, fr); }
/* Take an unhooked page table (vm_arch_zap_range): 1, or 0 when no list page
   could be had (then the table is zapped in place). */
static int vtb_pt_cb(void *ctx, uint64_t pt) {
  struct vm_tlb_batch *b = (struct vm_tlb_batch *)ctx;
  if (!b->ptchain || b->ptchain_n >= VTB_PER_PAGE) {
    uint64_t pg = frame_alloc();
    if (!pg)
      return 0;
    uint64_t *w = (uint64_t *)phys_to_virt(pg);
    w[0] = b->ptchain;
    b->ptchain = pg;
    b->ptchain_n = 0;
  }
  ((uint64_t *)phys_to_virt(b->ptchain))[1 + b->ptchain_n++] = pt;
  b->flush = 1;
  return 1;
}
#endif
static void vm_zap_range_defer(struct addr_space *as, uint64_t base,
                               uint64_t len, struct vm_tlb_batch *b) {
  /* First clear any non-present swap PTEs in [base, base+len) and release
     their swap slots while updating swapped_frames accurately on both arches. */
  if (as->swapped_frames > 0) {
    int nsw = vm_arch_swap_collect_and_clear(as, base, base + len,
                                             vm_swap_collect_free_cb, 0);
    if (nsw > 0) {
      as->swapped_frames -= nsw;
      if (as->swapped_frames < 0)
        as->swapped_frames = 0;
    }
  }
#if defined(__x86_64__)
  /* H7-fault round 2 (H7-10): one table walk per 2 MiB (mmu.c), and a whole
     2 MiB table is unhooked with one store and drained after vm_lock
     (vtb_drain_tables), so the hold no longer grows with the resident pages
     of the span. */
  as->resident_frames -= vm_arch_zap_range(as, base, base + len, vtb_rel_cb, b, vtb_pt_cb);
  return;
#endif
  for (uint64_t a = base; a < base + len; a += FRAME_SIZE) {
    uint64_t nx = vm_arch_skip_absent(as, a); /* P1: skip absent tables */
    if (nx != a) {
      a = nx - FRAME_SIZE;
      continue;
    }
    if (vm_arch_walk(as, a, 0) == 0) {
      vtb_add(b, vm_arch_unmap_keep(as, a)); /* 0 for a SHARED-marked leaf */
      as->resident_frames--;
    }
  }
}

/* C1-k4: drop every resident leaf of [base, base+len) on EVERY CPU, keeping
 * the region records (mremap's and MAP_FIXED's zap). */
void vm_zap_span(struct addr_space *as, uint64_t base, uint64_t len) {
  if (!as || as->ver != AS_V2 || len == 0)
    return;
  struct vm_tlb_batch b;
  vtb_init(&b);
  uint64_t fl = vm_lock_acq(__LINE__);
  vtb_hold_objects_locked(&b, as, base, len);
  vm_zap_range_defer(as, base, len, &b);
  vm_lock_rel(fl);
  vtb_finish_site(&b, as, PFS_ZAP);
}

/* C1-k4: munmap's core -- zap + forget the region span, then shoot down and
 * release.  `jit` also returns a freed code chunk (munmap only).
 * `require_addr`: 1 = native vm_munmap_range (returns -EINVAL if `base` is
 * unmapped); 0 = hole-tolerant (no-op returning 0 if nothing overlaps). */
static int vm_unmap_span_jit(struct addr_space *as, uint64_t base,
                             uint64_t len, int jit, int require_addr) {
  struct vm_tlb_batch b;
  vtb_init(&b);
  uint64_t fl = vm_lock_acq(__LINE__);
  if (require_addr) {
    if (!vm_region_find(as, base)) {
      vm_lock_rel(fl);
      return -EINVAL;
    }
  } else {
    struct vm_region *r = vm_region_find(as, base);
    if (!r) {
      struct vm_region *nr = vm_region_above_locked(as, base, len);
      if (!nr || nr->base >= base + len) {
        vm_lock_rel(fl);
        return 0;
      }
    }
  }
  vtb_hold_objects_locked(&b, as, base, len);
  vm_zap_range_defer(as, base, len, &b);
  int rc = vm_region_remove_locked(as, base, len);
  if (rc == 0 && jit)
    vm_jit_release(as, base, len); /* a freed code chunk is reusable */
  vm_lock_rel(fl);
  vtb_finish_site(&b, as, jit ? PFS_JIT : PFS_MUNMAP);
  return rc;
}

int vm_unmap_span(struct addr_space *as, uint64_t base, uint64_t len) {
  if (!as || as->ver != AS_V2 || len == 0)
    return -1;
  return vm_unmap_span_jit(as, base, len, 0, 0);
}

int vm_munmap_range(struct process *grp, uint64_t addr, uint64_t len) {
  if (!grp || !grp->as)
    return -1;
  struct addr_space *as = grp->as;
  if (len == 0 || (addr & 0xFFF) || len > ~0xFFFULL)
    return -EINVAL;
  len = (len + 0xFFF) & ~0xFFFULL;
  if (addr + len < addr || !vm_range_is_user(as, addr, len))
    return -EINVAL;
  /* C1-k4: check + zap + remove atomically under vm_lock, shoot down other
     CPUs' TLBs, and only then release the frames. */
  int rc = vm_unmap_span_jit(as, addr, len, 1, 1);
  if (rc == 0) nv_drm_on_munmap(grp, addr, len);
  return rc == 0 ? 0 : -EINVAL;
}

int vm_munmap_span_tolerant(struct process *grp, uint64_t addr, uint64_t len) {
  if (!grp || !grp->as)
    return -1;
  struct addr_space *as = grp->as;
  if (len == 0 || (addr & 0xFFF) || len > ~0xFFFULL)
    return -EINVAL;
  len = (len + 0xFFF) & ~0xFFFULL;
  if (addr + len < addr || !vm_range_is_user(as, addr, len))
    return -EINVAL;
  int rc = vm_unmap_span_jit(as, addr, len, 1, 0);
  if (rc == 0) nv_drm_on_munmap(grp, addr, len);
  return rc == 0 ? 0 : -EINVAL;
}

/* cp/wine2: mremap(MREMAP_MAYMOVE) of a MAP_PRIVATE object mapping.  The
 * destination region re-resolves the object, which is right for a page still
 * reading through but loses every private COW copy.  Copy each resident page
 * of [src, src+len) that is NOT the object's own frame (i.e. a private copy)
 * to the same offset at `dst`, mapped with the destination region's
 * protection and kind; pages that still read through stay absent at `dst`
 * and refault from the object.  The destination region must already exist
 * (same object, same offset) and its range must be empty of leaves.  Returns
 * the number of pages carried, or -ENOMEM. */
int vm_mremap_carry_private(struct process *grp, uint64_t src, uint64_t dst,
                            uint64_t len) {
  if (!grp || !grp->as)
    return 0;
  struct addr_space *as = grp->as;
  int n = 0;
  for (uint64_t off = 0; off < len; off += FRAME_SIZE) {
    uint64_t fl = vm_lock_acq(__LINE__);
    struct vm_region *rs = vm_region_find(as, src + off);
    struct vm_region *rd = vm_region_find(as, dst + off);
    uint64_t leaf = 0;
    if (!rs || !rd || !rs->obj || !(rs->flags & VM_MAP_PRIVATE) ||
        vm_arch_walk(as, src + off, &leaf) != 0 ||
        vm_arch_walk(as, dst + off, 0) == 0) {
      vm_lock_rel(fl);
      continue;
    }
    uint64_t ph = vm_arch_leaf_phys(leaf);
    uint64_t objfr =
        vm_object_peek_locked(rs->obj, (src + off - rs->base) + rs->obj_off);
    if (objfr && ph == objfr) {
      vm_lock_rel(fl);
      continue; /* still reading through: refaults from the object */
    }
    uint64_t fr = frame_alloc_zeroed();
    if (!fr) {
      vm_lock_rel(fl);
      return -ENOMEM;
    }
    vm_frame_copy(fr, ph, FRAME_SIZE);
    if (vm_arch_map(as, dst + off, fr, rd->prot, rd->kind) != 0) {
      frame_free(fr);
      vm_lock_rel(fl);
      return -ENOMEM;
    }
    as->resident_frames++;
    if (as->resident_frames > as->peak_frames)
      as->peak_frames = as->resident_frames;
    vm_pub_note(as, dst + off, (dst + off - rd->base) + rd->obj_off, rd->prot, 1,
                VM_PUB_COPY, fr, 1, VM_PW_COW);
    n++;
    vm_lock_rel(fl);
  }
  return n;
}

/* Set the protection of exactly [addr, addr+len) to `p`, splitting and
 * re-merging the region list as needed (kind/flags/obj preserved per
 * region).  Caller holds vm_lock.  Returns 0 / -1. */
static int vm_prot_set_span(struct addr_space *as, uint64_t addr, uint64_t len,
                            uint16_t p) {
  uint64_t cur = addr;
  uint64_t end = addr + len;
  while (cur < end) {
    struct vm_region *r = vm_region_find(as, cur);
    if (!r || cur + FRAME_SIZE > r->base + r->len)
      return -1;
    uint64_t lo = cur;
    uint64_t hi = (r->base + r->len < end) ? r->base + r->len : end;
    if (r->prot != p || r->base != lo || r->base + r->len != hi) {
      uint16_t kind = r->kind;
      uint32_t flags = r->flags;
      struct vm_object *obj = r->obj;
      uint64_t oo = obj ? r->obj_off + (lo - r->base) : 0;
      /* S4: bridge the object across the remove+insert pair -- the remove
         may drop the record's only reference while leaves still point at
         the object's frames. */
      if (obj)
        vm_object_ref_locked(obj);
      if (vm_region_remove_locked(as, lo, hi - lo) != 0) {
        if (obj)
          vm_object_unref_locked(obj);
        return -1;
      }
      if (vm_region_insert_locked(as, lo, hi - lo, p, kind, flags, obj, oo) != 0) {
        if (obj)
          vm_object_unref_locked(obj);
        return -1;
      }
      if (obj)
        vm_object_unref_locked(obj); /* insert took its own record ref */
    }
    cur = hi;
  }
  return 0;
}

static int mpr_diag_rows;
#define VM_MPROT_CHUNK 512 /* resident pages per vm_lock hold (H7-10) */
/* Drop vm_lock between two chunks of a long call and take it back.  The lock
   is test-and-set: re-taken at once, it is re-taken by this CPU before a
   spinning waiter sees it free (linux_probe_vmhold: a faulter waited 2-3 ms
   across a whole chunked mprotect).  When a CPU is spinning for it, wait
   (bounded) until someone else has taken it. */
static void vm_lock_gap(uint64_t *fl) {
  vm_lock_rel(*fl);
#if defined(__x86_64__)
  extern volatile uint64_t lock_wait_addr[MAX_CPUS];
  int waiting = 0;
  for (int c = 0; c < MAX_CPUS && !waiting; c++)
    waiting = lock_wait_addr[c] == (uint64_t)&vm_lock;
  for (int i = 0; waiting && i < 4096 && !__atomic_load_n(&vm_lock.locked, __ATOMIC_ACQUIRE); i++)
    __builtin_ia32_pause();
#endif
  *fl = vm_lock_acq(__LINE__);
}

int vm_mprotect(struct process *grp, uint64_t addr, uint64_t len, uint16_t prot) {
  if (!grp || !grp->as)
    return -1;
  struct addr_space *as = grp->as;
  if (len == 0 || (addr & 0xFFF))
    return -EINVAL;
  len = (len + 0xFFF) & ~0xFFFULL;
  if (!vm_range_is_user(as, addr, len))
    return as->layout == VM_LAYOUT_COMPAT ? -ENOMEM : -EINVAL;
  uint16_t p = mmap_prot_sanitize(prot);
  /* C1-k4: frames a PROT_NONE zap releases, and the flush a downgrade owes
     the other CPUs, are settled after vm_lock is dropped (vtb_finish). */
  struct vm_tlb_batch tb;
  vtb_init(&tb);
  uint16_t old_or = 0;
  uint64_t fl = vm_lock_acq(__LINE__);
  /* The range must be fully mapped (design 4.1: else -ENOMEM).  P1: walked
     region by region, not page by page -- a 64 GiB PROT_NONE reservation is
     16 M pages and this runs with IRQs off. */
  for (uint64_t a = addr; a < addr + len;) {
    struct vm_region *r = vm_region_find(as, a);
    if (!r) {
      vm_lock_rel(fl);
      return -ENOMEM;
    }
    old_or |= r->prot;
    a = r->base + r->len;
  }
  if (p == 0)
    vtb_hold_objects_locked(&tb, as, addr, len);
  /* Region records first, leaves second: if the span rewrite fails the PTE
     protection must not already disagree with the VMA (that state — VMA
     read-write, PTE read-only, no object frame under it — is what turned a
     refused mprotect into an unbounded refault loop). */
  int rc = vm_prot_set_span(as, addr, len, p);
  if (rc != 0) {
    vm_lock_rel(fl);
    return -ENOMEM;
  }
  /* Resident pages: re-encode in place, or ZAP for PROT_NONE (design
     section 4.4: documented divergence from Linux).  P1: absent tables are
     skipped whole.
     H7-fault round 2 (H7-10): the walk drops vm_lock every
     VM_MPROT_CHUNK resident pages.  An mprotect of 256 MiB resident held the
     lock 3-4.5 ms in one stretch and a concurrent fault waited up to 5.3 ms
     (linux_probe_vmhold).  Safe because the region records are already
     final (vm_prot_set_span above): a fault in the gap maps a new page with
     the new protection, an old leaf keeps its old rights only until this
     loop or the shootdown at the end reaches it (Linux: until its flush),
     and a page whose region changed under us in the gap (another thread's
     mprotect / mmap / munmap) is left to that call. */
  /* For PROT_NONE, also drop any swapped-out pages in [addr, addr+len) and
     release their swap slots cleanly. */
  if (p == 0 && as->swapped_frames > 0) {
    int nsw = vm_arch_swap_collect_and_clear(as, addr, addr + len,
                                             vm_swap_collect_free_cb, 0);
    if (nsw > 0) {
      as->swapped_frames -= nsw;
      if (as->swapped_frames < 0)
        as->swapped_frames = 0;
    }
  }
  int mprot_n = 0, mr_ok = 0;
  uint64_t mr_lo = 0, mr_hi = 0; /* the region last looked up, while held */
  for (uint64_t a = addr; a < addr + len; a += FRAME_SIZE) {
    uint64_t nx = vm_arch_skip_absent(as, a);
    if (nx != a) {
      a = nx - FRAME_SIZE;
      continue;
    }
    uint64_t raw_leaf = 0;
    if (vm_arch_walk_raw(as, a, &raw_leaf) != 0)
      continue;
    if (mmu_pte_is_swap(raw_leaf)) {
      if (p != 0)
        vm_arch_prot(as, a, p); /* keep saved prot inside swap PTE synced */
      continue;
    }
    if (!mmu_pte_is_present(raw_leaf))
      continue;
    if ((mprot_n & 63) == 63)
      vm_arch_tlb_poll(); /* H7-07: interrupts are off under vm_lock */
    if (++mprot_n % VM_MPROT_CHUNK == 0) {
      vm_lock_gap(&fl);
      mr_lo = mr_hi = 0; /* the region list may have changed in the gap */
      if (as->ver != AS_V2)
        break;
      if (vm_arch_walk(as, a, 0) != 0)
        continue;
    }
    if (a < mr_lo || a >= mr_hi) {
      struct vm_region *cr = vm_region_find(as, a);
      mr_ok = cr && cr->prot == p;
      mr_lo = cr ? cr->base : a;
      mr_hi = cr ? cr->base + cr->len : a + FRAME_SIZE;
    }
    if (!mr_ok)
      continue; /* changed in a gap: another call's page now */
    if (p == 0) {
      vtb_add(&tb, vm_arch_unmap_keep(as, a));
      as->resident_frames--;
    } else {
      if (old_or & (uint16_t)~p)
        tb.flush = 1; /* a right was taken away: stale TLB entries grant it */
      uint16_t lp = p;
      /* so-vm lane A (W^X, docs/shared-libs.md section 4 item 5): never
         hand out WRITE on an object frame in a MAP_PRIVATE region — the
         write fault breaks the copy instead (vm_handle_fault does it, and
         a later mprotect that DROPS PROT_WRITE leaves the leaf read-only,
         so a stale write faults cleanly).  This is what lets the interpreter map DSO
         text PROT_READ, mprotect it PROT_READ|PROT_WRITE for relocations,
         then mprotect it back with no shared text ever dirtied. */
      struct vm_region *mr = vm_region_find(as, a);
      uint64_t cur_leaf = 0;
      int have_cur = (vm_arch_walk(as, a, &cur_leaf) == 0);
      if (mr && (lp & VM_PROT_WRITE) && mr->obj &&
          (mr->flags & VM_MAP_PRIVATE) &&
          vm_page_is_obj_frame_locked(as, mr, a, 0))
        lp = (uint16_t)(lp & ~VM_PROT_WRITE);
      else if (mr && (lp & VM_PROT_WRITE) && mr->obj &&
               !(mr->flags & VM_MAP_PRIVATE) && mr->obj->pc_slot >= 0 &&
               have_cur && !vm_arch_leaf_writable(cur_leaf))
        lp = (uint16_t)(lp & ~VM_PROT_WRITE);
      vm_arch_prot(as, a, lp);
    }
  }
  if (mpr_diag_rows < 40) {
    struct vm_region *dr = vm_region_find(as, addr);
    if (dr && dr->obj && (dr->flags & VM_MAP_PRIVATE)) {
      /* H7-fault: one kline, printed after the release (vm_row) */
      mpr_diag_rows++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[MPROT] a=");
      kl_hex(&kl, (unsigned long)addr);
      kl_s(&kl, " len=");
      kl_hex(&kl, (unsigned long)len);
      kl_s(&kl, " prot=");
      kl_i(&kl, (int)p);
      kl_s(&kl, " rc=");
      kl_i(&kl, rc);
      kl_s(&kl, " r=");
      kl_hex(&kl, (unsigned long)dr->base);
      kl_c(&kl, '+');
      kl_hex(&kl, (unsigned long)dr->len);
      kl_s(&kl, " rprot=");
      kl_i(&kl, (int)dr->prot);
      kl_c(&kl, '\n');
      vm_row(&kl);
    }
  }
  vm_lock_rel(fl);
  vtb_finish_site(&tb, as, PFS_MPROT);
  return rc == 0 ? 0 : -ENOMEM;
}

static int vm_region_allows_wipeonfork(const struct vm_region *r) {
  if (!r) return 0;
  if (r->obj != 0) return 0;
  if (r->flags & VM_MAP_SHARED) return 0;
  if (!(r->flags & VM_MAP_PRIVATE)) return 0;
  if (r->kind != VMK_ANON && r->kind != VMK_HEAP && r->kind != VMK_STACK)
    return 0;
  return 1;
}

/* Update private kernel VMA flags over [addr, addr+len), splitting and
 * re-merging regions as needed (prot/kind/obj preserved).  Caller holds
 * vm_lock and has already verified coverage. */
static int vm_flag_update_span(struct addr_space *as, uint64_t addr,
                               uint64_t len, uint32_t set_bits,
                               uint32_t clr_bits) {
  uint64_t cur = addr;
  uint64_t end = addr + len;
  while (cur < end) {
    struct vm_region *r = vm_region_find(as, cur);
    if (!r || cur + FRAME_SIZE > r->base + r->len)
      return -ENOMEM;
    uint64_t lo = cur;
    uint64_t hi = (r->base + r->len < end) ? r->base + r->len : end;
    uint32_t nflags = (r->flags & ~clr_bits) | set_bits;
    if (nflags != r->flags) {
      uint16_t prot = r->prot;
      uint16_t kind = r->kind;
      struct vm_object *obj = r->obj;
      uint64_t oo = obj ? r->obj_off + (lo - r->base) : 0;
      if (obj)
        vm_object_ref_locked(obj);
      if (vm_region_remove_locked(as, lo, hi - lo) != 0) {
        if (obj)
          vm_object_unref_locked(obj);
        return -ENOMEM;
      }
      if (vm_region_insert_locked(as, lo, hi - lo, prot, kind, nflags, obj, oo) != 0) {
        if (obj)
          vm_object_unref_locked(obj);
        return -ENOMEM;
      }
      if (obj)
        vm_object_unref_locked(obj);
    }
    cur = hi;
  }
  return 0;
}

int vm_madvise(struct process *grp, uint64_t addr, uint64_t len, int advice) {
  if (!grp || !grp->as)
    return -1;
  struct addr_space *as = grp->as;
  if (len == 0 || (addr & 0xFFF) || len > ~0xFFFULL)
    return -EINVAL;
  len = (len + 0xFFF) & ~0xFFFULL;
  if (addr + len < addr || !vm_range_is_user(as, addr, len))
    return -EINVAL;
  if (advice == VM_MADV_WIPEONFORK || advice == VM_MADV_KEEPONFORK) {
    uint64_t fl = vm_lock_acq(__LINE__);
    for (uint64_t a = addr; a < addr + len;) {
      struct vm_region *r = vm_region_find(as, a);
      if (!r) {
        vm_lock_rel(fl);
        return -ENOMEM;
      }
      if (advice == VM_MADV_WIPEONFORK && !vm_region_allows_wipeonfork(r)) {
        vm_lock_rel(fl);
        return -EINVAL;
      }
      a = r->base + r->len;
    }
    uint32_t set_b = (advice == VM_MADV_WIPEONFORK) ? VM_MAP_WIPEONFORK : 0;
    uint32_t clr_b = (advice == VM_MADV_KEEPONFORK) ? VM_MAP_WIPEONFORK : 0;
    int rc = vm_flag_update_span(as, addr, len, set_b, clr_b);
    vm_lock_rel(fl);
    return rc;
  }
  if (advice == VM_MADV_PAGEOUT) {
    uint64_t fl = vm_lock_acq(__LINE__);
    int unmapped = 0;
    for (uint64_t cur = addr; cur < addr + len;) {
      struct vm_region *r = vm_region_find(as, cur);
      if (!r) {
        unmapped = 1;
        break;
      }
      cur = r->base + r->len;
    }
    vm_lock_rel(fl);
    if (unmapped)
      return -ENOMEM;
    (void)vm_swapout_range(as, addr, len);
    return 0;
  }
  if (advice != VM_MADV_DONTNEED && advice != VM_MADV_FREE)
    return 0; /* advisory: everything else is ignored (design 4.1) */
  /* Lazy MADV_FREE: under Linux semantics, MADV_FREE only marks pages as
   * lazily reclaimable under memory pressure; contents may remain intact until
   * reclaimed. When ample free frames exist (> 64 MiB), validate the mapped
   * range (still returning -ENOMEM on any unmapped hole) without zapping PTEs
   * or triggering cross-CPU TLB shootdowns + PartitionAlloc/V8 refault storms.
   * Under memory pressure (<= 16384 free frames) or for VM_MADV_DONTNEED
   * (which guarantees zeroed pages on next access), eagerly zap & shootdown. */
  if (advice == VM_MADV_FREE && frame_free_count() > 16384) {
    uint64_t fl = vm_lock_acq(__LINE__);
    int unmapped = 0;
    uint64_t cur = addr;
    uint64_t end = addr + len;
    while (cur < end) {
      struct vm_region *r = vm_region_find(as, cur);
      if (!r) {
        unmapped = 1;
        break;
      }
      uint64_t seg_end = r->base + r->len;
      cur = (seg_end > end) ? end : seg_end;
    }
    vm_lock_rel(fl);
    return unmapped ? -ENOMEM : 0;
  }
  /* Hold vm_lock across region lookup + PTE zap so concurrent mmap/munmap/
     mprotect from sibling threads cannot race as->regions[].  Per Linux
     madvise(MADV_DONTNEED), zap every mapped segment in [addr, addr+len)
     and report -ENOMEM if any sub-range was unmapped. */
  struct vm_tlb_batch b;
  vtb_init(&b);
  uint64_t fl = vm_lock_acq(__LINE__);
  int unmapped = 0;
  int zapped = 0;
  uint64_t cur = addr;
  uint64_t end = addr + len;
  while (cur < end) {
    struct vm_region *r = vm_region_find(as, cur);
    if (!r) {
      unmapped = 1;
      struct vm_region *nr = vm_region_above_locked(as, cur, end - cur);
      if (!nr || nr->base >= end || nr->base <= cur)
        break;
      cur = nr->base;
      continue;
    }
    uint64_t seg_end = r->base + r->len;
    if (seg_end > end)
      seg_end = end;
    if (r->obj && b.nobj < VTB_OBJS) {
      int dup = 0;
      for (int k = 0; k < b.nobj; k++)
        if (b.obj[k] == r->obj)
          dup = 1;
      if (!dup) {
        vm_object_ref_locked(r->obj);
        b.obj[b.nobj++] = r->obj;
      }
    }
    vm_zap_range_defer(as, cur, seg_end - cur, &b);
    zapped = 1;
    cur = seg_end;
  }
  vm_lock_rel(fl);
  if (zapped)
    vtb_finish_site(&b, as, PFS_ZAP); /* C1-k4: every CPU's TLB, then frames */
  return unmapped ? -ENOMEM : 0;
}

void vm_shootdown(struct addr_space *as) {
  if (!as || as->ver != AS_V2)
    return;
  vm_arch_shootdown(as);
}

int vm_frame_used_snapshot(void) { return frame_used_count(); }

uint64_t vm_futex_shared_phys(struct process *p, uint64_t uaddr) {
  if (!p) return 0;
  struct process *grp = process_group(p);
  if (!grp || !grp->as) return 0;
  uint64_t fl = vm_lock_acq(__LINE__);
  struct vm_region *r = vm_region_find(grp->as, uaddr);
  int is_shared = (r && (r->flags & VM_MAP_SHARED));
  vm_lock_rel(fl);
  if (!is_shared) return 0;
  if (vm_range_ok(p, uaddr, 4, 0) != 0) return 0;
  fl = vm_lock_acq(__LINE__);
  uint64_t leaf = 0;
  uint64_t pa = 0;
  if (vm_arch_walk(grp->as, uaddr & ~(uint64_t)0xFFFull, &leaf) == 0) {
    uint64_t frame_pa = vm_arch_leaf_phys(leaf);
    if (frame_pa) pa = frame_pa | (uaddr & 0xFFFull);
  }
  vm_lock_rel(fl);
  return pa;
}

/* ---------------------------------------------------------------------
 * P2.4 (S4, design sections 5.3/7.3): v2 fork clone + the fb slot.
 * ------------------------------------------------------------------- */

/* Copy `n` bytes between identity-mapped frames (kernel C is
 * -mgeneral-regs-only: no SIMD copying). */
static void vm_frame_copy(uint64_t dst, uint64_t src, uint64_t n) {
  /* C1-fork: frames are page-aligned, so copy 8 bytes at a time (plain
     integer loads/stores: no SIMD in the kernel, aligned on ARM).  The old
     byte loop was most of a fork's cost for a parent with 300+ MiB
     resident. */
  if (((dst | src | n) & 7) == 0) {
    volatile uint64_t *d = (volatile uint64_t *)phys_to_virt(dst);
    const volatile uint64_t *s = (const volatile uint64_t *)phys_to_virt(src);
    for (uint64_t i = 0; i < n / 8; i++)
      d[i] = s[i];
    return;
  }
  volatile unsigned char *d = (volatile unsigned char *)phys_to_virt(dst);
  const unsigned char *s = (const unsigned char *)phys_to_virt(src);
  for (uint64_t i = 0; i < n; i++)
    d[i] = s[i];
}

/* M6/L60: page identity/emptiness tests for the executable page-in gate. */
static int vm_page_eq(uint64_t x, uint64_t y) {
  const volatile uint64_t *a = (const volatile uint64_t *)phys_to_virt(x);
  const volatile uint64_t *b = (const volatile uint64_t *)phys_to_virt(y);
  for (int i = 0; i < (int)(FRAME_SIZE / 8); i++)
    if (a[i] != b[i])
      return 0;
  return 1;
}

static int vm_page_zero(uint64_t x) {
  const volatile uint64_t *a = (const volatile uint64_t *)phys_to_virt(x);
  for (int i = 0; i < (int)(FRAME_SIZE / 8); i++)
    if (a[i])
      return 0;
  return 1;
}

/* C1-fork: share the parent's private page at `a` copy-on-write with the
   child (caller holds vm_lock).  1 = shared (the parent's leaf is now
   read-only + COW, the count includes the child), 0 = copy it instead (ARM,
   an object/SHARED leaf, the table is full). */
static int vm_clone_cow_share(struct addr_space *src, uint64_t a, uint64_t phys) {
#ifdef __x86_64__
  if (vm_cow_frame_get(phys) != 0)
    return 0;
  if (vm_arch_cow_mark(src, a) != 0) {
    (void)vm_cow_frame_put(phys);
    return 0;
  }
  return 1;
#else
  (void)src; (void)a; (void)phys;
  return 0;
#endif
}

/* C1-fork: the last clone's lock batches and its longest single hold (the
   [FORKT] row in process.c; diagnostics only, written by the cloning CPU). */
uint64_t vm_clone_stat_batches, vm_clone_stat_max_us;
int vm_as_clone_into(struct addr_space *src, struct addr_space *dst) {
  /* GB-216: the caller prints one "[KERNEL] fork: AS clone failed" and the
     four silent returns here were indistinguishable from each other -- the
     threaded-fork defect could not be attributed past "it returned 1".  One
     record per failure names the clause, the region index and the VA;
     rate-limited to the first 3 per boot so a 47-start suite cannot flood
     the UART (the GB-146 console-storm lesson). */
  static int asclone_n;
  static int asclone_begin_n;
  #define ASCLONE(why, idx, va) do {                                  \
    if (asclone_n < 3) {                                              \
      asclone_n++;                                                    \
      struct kline k; kl_init(&k);                                    \
      kl_s(&k, "[ASCLONE] "); kl_s(&k, why);                          \
      kl_s(&k, " i="); kl_i(&k, idx);                                 \
      kl_s(&k, " va="); kl_hex(&k, (unsigned long)(va));              \
      kl_s(&k, " free="); kl_i(&k, frame_free_count());               \
      kl_s(&k, "\n"); kl_emit(&k);                                    \
    }                                                                 \
  } while (0)

  if (!src || !dst) {
    ASCLONE(src ? "dst-null" : "src-null", -1, 0);
    return -1;
  }
  if (src->ver != AS_V2 || dst->ver != AS_V2) {
    if (asclone_n < 3) {
      asclone_n++;
      struct kline k; kl_init(&k);
      kl_s(&k, "[ASCLONE] ver srcver="); kl_i(&k, src->ver);
      kl_s(&k, " dstver="); kl_i(&k, dst->ver);
      kl_s(&k, " srctgid="); kl_i(&k, (long)src->tgid);
      kl_s(&k, " dsttgid="); kl_i(&k, (long)dst->tgid);
      kl_s(&k, " srcnr="); kl_i(&k, src->nr);
      kl_s(&k, " free="); kl_i(&k, frame_free_count());
      kl_s(&k, "\n"); kl_emit(&k);
    }
    return -1;
  }
  if (dst->nr != 0) {
    ASCLONE("dst-not-fresh", dst->nr, 0); /* only into a fresh AS */
    return -1;
  }
  /* P1: fork inherits the layout (a compat parent's low mappings must be
     legal in the child before any region is copied). */
  if (src->layout != dst->layout &&
      vm_as_set_layout(dst, src->layout) != 0) {
    ASCLONE("layout", -1, 0);
    return -1;
  }
  dst->va_lo = src->va_lo;
  dst->va_hi = src->va_hi;

  /* One census per boot: the clone's own inputs, so a frame-OOM verdict can
     be read off the same record as the failure. */
  if (asclone_begin_n < 1) {
    asclone_begin_n++;
    struct kline k; kl_init(&k);
    kl_s(&k, "[ASCLONE] begin srcnr="); kl_i(&k, src->nr);
    kl_s(&k, " srcres="); kl_i(&k, (long)src->resident_frames);
    kl_s(&k, " dstnr="); kl_i(&k, dst->nr);
    kl_s(&k, " free="); kl_i(&k, frame_free_count());
    kl_s(&k, "\n"); kl_emit(&k);
  }

  /* L9 (pagein): the image source is process-group state (the same flat
     file backs both share spaces); a child that faults a lazy IMAGE page
     after a fork must be able to source it too. */
  dst->img_active = src->img_active;
  dst->img_file_size = src->img_file_size;
  dst->img_start_cluster = src->img_start_cluster;
  /* M6/L63: the child shares the image, so it shares the ground truth too
     (a copy: the two ASs' tables are freed independently). */
  if (src->img_sums && src->img_sums_pages) {
    uint32_t run = (src->img_sums_pages * 4 + FRAME_SIZE - 1) / FRAME_SIZE;
    uint64_t cp = frame_alloc_contig((int)run);
    if (cp) {
      const volatile uint8_t *from = (const volatile uint8_t *)phys_to_virt(src->img_sums);
      volatile uint8_t *to = (volatile uint8_t *)phys_to_virt(cp);
      for (uint32_t i = 0; i < run * FRAME_SIZE; i++)
        to[i] = from[i];
      dst->img_sums = cp;
      dst->img_sums_pages = src->img_sums_pages;
    }
  }

  /* M6/L38: the child inherits the JIT arena's placement.  The placeholder
     region is copied with the rest of the list, so a child that re-derived
     the arena would find the span taken and fall back to first-fit -- which
     is correct but needlessly un-clustered; copying the bump pointer keeps
     both processes' code in the same +-2 GiB window. */
  dst->jit_base = src->jit_base;
  dst->jit_end = src->jit_end;
  dst->jit_bump = src->jit_bump;
  dst->jit_anchor0 = src->jit_anchor0;
  dst->jit_nfree = src->jit_nfree;
  for (int j = 0; j < VM_JIT_FREE_MAX; j++) {
    dst->jit_free_off[j] = src->jit_free_off[j];
    dst->jit_free_len[j] = src->jit_free_len[j];
  }

  /* C1-fork: cost proportional to what is MAPPED, not to the reserved VA.
     The old walk visited every 4 KiB page of every region (a 64 GiB
     PROT_NONE reservation is 16 M pages) with one vm_lock irqsave per page
     and three per present page: [P9FORK] F2a 3.9 s where Linux takes 0.1 ms,
     and Cyberpunk's two forks for CreateProcess took ~17 s.  Now:
       - absent page-table levels are skipped whole (vm_arch_skip_absent:
         one step per absent 4 KiB-table / 2 MiB / 1 GiB / 512 GiB span);
       - vm_lock is taken once per batch of up to CLONE_BATCH present pages
         or CLONE_SCAN steps, never per page; the region record, the parent
         leaf, the object frame and the child's leaf are all read and written
         in the same critical section, so a peer thread's munmap/mprotect
         between "look" and "map" is no longer possible;
       - private pages are copied 8 bytes at a time into an UNzeroed frame.
     Resident private pages are still copied eagerly: there is no per-frame
     share count (a non-SHARED leaf is freed by whichever AS unmaps it), so
     sharing an anonymous frame copy-on-write between parent and child would
     double-free it (docs/cp-fork.md §3).  The parent's own leaves are never
     changed here, so the parent owes no shootdown (C1-pe's rules hold).
     Sibling threads of the parent may still mutate the list concurrently
     (D10/P1 OQ5: fork copies the CALLER); the walk re-finds its region by
     index under each lock and tolerates the list only shrinking. */
#define CLONE_BATCH 32  /* present pages copied per vm_lock hold */
  extern uint64_t timer_get_us(void);
  vm_clone_stat_batches = 0;
  vm_clone_stat_max_us = 0;
#define CLONE_SCAN 512  /* page steps (absent spans count one) per hold */
  int src_marked = 0; /* a parent leaf became read-only: shoot its CPUs down */
  int i = 0;
  while (i < src->nr) {
    struct vm_region r;
    uint64_t fl = vm_lock_acq(__LINE__);
    if (i >= src->nr) {
      vm_lock_rel(fl);
      break;
    }
    r = src->regions[i];
    uint64_t saved_hi = dst->va_hi;
    if (r.base == 0xFFFFE000ULL && r.len == FRAME_SIZE && saved_hi == 0xFFFF0000ULL)
      dst->va_hi = 0xFFFFF000ULL;
    int irc = vm_region_insert_locked(dst, r.base, r.len, r.prot, r.kind, r.flags,
                                      r.obj, r.obj_off);
    dst->va_hi = saved_hi;
    vm_lock_rel(fl);
    if (irc != 0) {
      uart_puts("[VM] clone: insert failed i=");
      print_int(i);
      uart_puts(" base=");
      uart_print_hex(r.base);
      uart_puts(" len=");
      uart_print_hex(r.len);
      uart_puts("\n");
      goto fail;
    }
    /* Gate C2 (MADV_WIPEONFORK): the child inherits the VMA (and the flag so
       subsequent forks also wipe), but receives zero resident mappings so its
       first touch demand-zeroes fresh frames while the parent keeps its data. */
    if (r.flags & VM_MAP_WIPEONFORK) {
      i++;
      continue;
    }
    int priv_obj = (r.flags & VM_MAP_PRIVATE) && r.obj;
    uint64_t end = r.base + r.len;
    uint64_t a = r.base;
    int fork_oom_retries = 0;
    while (a < end) {
      int copied = 0, steps = 0, err = 0;
      fl = vm_lock_acq(__LINE__);
      uint64_t bt0 = timer_get_us();
      /* The region must still be the one we copied (same index, same base):
         a peer's munmap may have shrunk the list. */
      if (i >= src->nr || src->regions[i].base != r.base) {
        vm_lock_rel(fl);
        break;
      }
      while (a < end && copied < CLONE_BATCH && steps < CLONE_SCAN) {
        steps++;
        uint64_t nx = vm_arch_skip_absent(src, a);
        if (nx != a) {
          a = nx > end || nx < a ? end : nx; /* a whole absent table */
          continue;
        }
        uint64_t leaf = 0;
        if (vm_arch_walk_raw(src, a, &leaf) != 0) {
          a += FRAME_SIZE; /* holes stay holes */
          continue;
        }
        /* Forking a swapped-out page: bump the swap slot's refcount and
           install the identical swap PTE in dst.  Both parent and child will
           fault in independent private copies on demand and decrement the
           slot refcount. */
        if (mmu_pte_is_swap(leaf)) {
          uint32_t slot = (uint32_t)mmu_swap_pte_slot(leaf);
          if (swap_slot_dup(slot) != 0) {
            err = 2;
            break;
          }
          if (vm_arch_set_swap_pte(dst, a, leaf, 0) != 0) {
            swap_free_slot(slot);
            err = 3;
            break;
          }
          dst->swapped_frames++;
          copied++;
          a += FRAME_SIZE;
          continue;
        }
        if (!mmu_pte_is_present(leaf)) {
          a += FRAME_SIZE;
          continue;
        }
        uint16_t mkind = r.kind;
        /* M6/L30 + cp/wine2: an object frame re-mapped into a MAP_PRIVATE
           child stays READ-ONLY (its first store must break the copy, not
           write the page cache); a page the parent already copied is copied
           again for the child and keeps the region's protection. */
        uint16_t mprot = r.prot;
        uint64_t phys;
        int fresh = 0; /* phys is a frame this clone allocated */
        int cow = 0;   /* phys is the parent's frame, shared copy-on-write */
        if (r.obj) {
          uint64_t objfr = vm_object_peek_locked(r.obj, (a - r.base) + r.obj_off);
          uint64_t lphys = vm_arch_leaf_phys(leaf);
          if (objfr && lphys == objfr) {
            phys = objfr; /* same backing frame, shared leaf */
            mkind = VMK_SHARED;
            if (priv_obj || (r.obj->pc_slot >= 0 && !vm_arch_leaf_writable(leaf)))
              mprot = (uint16_t)(mprot & ~VM_PROT_WRITE);
          } else if (!objfr && !priv_obj) {
            phys = vm_object_page_locked(r.obj, (a - r.base) + r.obj_off);
            if (!phys) {
              err = 1; /* not materialized and not fillable */
              break;
            }
            mkind = VMK_SHARED;
          } else if (vm_clone_cow_share(src, a, lphys)) {
            phys = lphys; /* the parent's private copy, now shared COW */
            cow = 1;
            src_marked = 1;
          } else {
            phys = frame_alloc(); /* private COW copy of the parent's page */
            if (!phys) {
              err = 2;
              break;
            }
            vm_frame_copy(phys, lphys, FRAME_SIZE);
            fresh = 1;
          }
        } else if (r.kind == VMK_FB) {
          phys = vm_arch_leaf_phys(leaf); /* kernel framebuffer frame(s) */
        } else if (vm_clone_cow_share(src, a, vm_arch_leaf_phys(leaf))) {
          phys = vm_arch_leaf_phys(leaf); /* shared copy-on-write */
          cow = 1;
          src_marked = 1;
        } else {
          phys = frame_alloc(); /* D10 resident-copy fork (ARM; COW table full) */
          if (!phys) {
            err = 2;
            break;
          }
          vm_frame_copy(phys, vm_arch_leaf_phys(leaf), FRAME_SIZE);
          fresh = 1;
        }
        int mrc;
#ifdef __x86_64__
        if (cow)
          mrc = vm_arch_map_cow(dst, a, phys, mprot); /* read-only + COW */
        else
#endif
          mrc = vm_arch_map(dst, a, phys, mprot, mkind);
        if (mrc != 0) {
          if (fresh)
            frame_free(phys);
          if (cow)
            (void)vm_cow_frame_put(phys); /* the child never got its share */
          err = 3;
          break;
        }
        dst->resident_frames++;
        if (dst->resident_frames > dst->peak_frames)
          dst->peak_frames = dst->resident_frames;
        copied++;
        a += FRAME_SIZE;
      }
      {
        uint64_t bus = timer_get_us() - bt0;
        vm_clone_stat_batches++;
        if (bus > vm_clone_stat_max_us)
          vm_clone_stat_max_us = bus;
      }
      vm_lock_rel(fl);
      if (err) {
        if ((err == 2 || err == 3) && fork_oom_retries < 4 &&
            vm_reclaim_pages_skip(32, 1, 1, src, a) > 0) {
          fork_oom_retries++;
          continue;
        }
        if (err == 2)
          ASCLONE("alloc-private", i, a);
        uart_puts("[VM] clone: page failed err=");
        print_int(err);
        uart_puts(" i=");
        print_int(i);
        uart_puts(" va=");
        uart_print_hex(a);
        uart_puts("\n");
        goto fail;
      }
      fork_oom_retries = 0;
    }
    i++;
  }
#undef CLONE_BATCH
#undef CLONE_SCAN
  /* C1-fork: the parent's shared leaves went read-only (local invlpg each);
     other threads of the parent may still hold writable translations, and a
     store through one after the child started would reach the child. */
  if (src_marked) {
    pfstat_shoot_site(PFS_FORK);
    vm_arch_shootdown(src);
  }
  return 0;

fail:
  /* The caller tears `dst` down (it may be a process PCB's AS). */
  if (src_marked) {
    pfstat_shoot_site(PFS_FORK);
    vm_arch_shootdown(src);
  }
  ASCLONE("fail", i, 0);
  #undef ASCLONE
  return -1;
}

struct addr_space *vm_as_clone(struct addr_space *src, uint64_t tgid) {
  struct addr_space *dst = vm_as_create(tgid);
  if (!dst) {
    uart_puts("[VM] clone: as_create failed tgid=");
    print_int((int)tgid);
    uart_puts("\n");
    return 0;
  }
  if (vm_as_clone_into(src, dst) != 0) {
    vm_as_teardown(dst);
    return 0;
  }
  return dst;
}

/* Virtual display (icewm.md §9, src/kernel/vdisplay.c): an attached
 * process's SYS_MAP_FB maps a memfd object at the same USER_FB slot the
 * real framebuffer would use (MAP_SHARED, demand-materialized from the
 * object like any memfd mapping).  Idempotent per address space. */
int64_t vm_map_fb_obj(struct process *grp, struct vm_object *obj, uint64_t len) {
  if (!grp || !grp->as || !obj)
    return -EINVAL;
  struct addr_space *as = grp->as;
  struct vm_region snap;
  if (vm_region_snapshot(as, USER_FB_BASE_V2, &snap, 0))
    return (int64_t)USER_FB_BASE_V2; /* idempotent (also across fork) */
  len = (len + 0xFFF) & ~0xFFFULL;
  if (len > USER_FB_SIZE)
    len = USER_FB_SIZE;
  uint64_t cap = (vm_object_size(obj) + 0xFFF) & ~0xFFFULL;
  if (len > cap)
    return -EINVAL;
  if (vm_region_insert(as, USER_FB_BASE_V2, len, VM_PROT_READ | VM_PROT_WRITE,
                       VMK_SHARED, VM_MAP_SHARED, obj, 0) != 0)
    return -ENOMEM;
  return (int64_t)USER_FB_BASE_V2;
}

int64_t vm_map_fb(struct process *grp, uint64_t fb_phys) {
  if (!grp || !grp->as)
    return -EINVAL;
  struct addr_space *as = grp->as;
  struct vm_region snap;
  if (vm_region_snapshot(as, USER_FB_BASE_V2, &snap, 0))
    return (int64_t)USER_FB_BASE_V2; /* idempotent */
  if (vm_region_insert(as, USER_FB_BASE_V2, USER_FB_SIZE,
                       VM_PROT_READ | VM_PROT_WRITE, VMK_FB, VM_MAP_SHARED,
                       0, 0) != 0)
    return -ENOMEM;
  /* The whole slot points at the kernel framebuffer static (identity
     mapped); VMK_FB leaves are never freed by teardown. */
  for (uint64_t off = 0; off < USER_FB_SIZE; off += FRAME_SIZE) {
    if (vm_map_page(as, USER_FB_BASE_V2 + off, fb_phys + off,
                    VM_PROT_READ | VM_PROT_WRITE, VMK_FB) != 0)
      return -ENOMEM;
  }
  return (int64_t)USER_FB_BASE_V2;
}

uint64_t vm_map_vdso(struct addr_space *as) {
#ifdef __x86_64__
  if (!as || as->layout != VM_LAYOUT_COMPAT)
    return 0;
  extern int x64_vdso_get_pages(uint64_t *vvar_pa, uint64_t *vdso_pa);
  uint64_t vvar_pa = 0, vdso_pa = 0;
  if (!x64_vdso_get_pages(&vvar_pa, &vdso_pa))
    return 0;
  struct vm_region snap;
  if (vm_region_snapshot(as, CP_VDSO_VA, &snap, 0))
    return CP_VDSO_VA; /* idempotent */
  if (vm_region_insert(as, CP_VVAR_VA, FRAME_SIZE, VM_PROT_READ, VMK_FB,
                       VM_MAP_SHARED, 0, 0) != 0)
    return 0;
  if (vm_region_insert(as, CP_VDSO_VA, FRAME_SIZE, VM_PROT_READ | VM_PROT_EXEC,
                       VMK_FB, VM_MAP_SHARED, 0, 0) != 0)
    return 0;
  if (vm_map_page(as, CP_VVAR_VA, vvar_pa, VM_PROT_READ, VMK_FB) != 0)
    return 0;
  if (vm_map_page(as, CP_VDSO_VA, vdso_pa, VM_PROT_READ | VM_PROT_EXEC,
                  VMK_FB) != 0)
    return 0;
  /* Anchor CLOCK_REALTIME base eagerly so g_vvar_page->rt_valid == 1 before
   * the first userspace vDSO CLOCK_REALTIME / CLOCK_REALTIME_COARSE call. */
  extern uint64_t hb_clock_realtime_ms(void);
  (void)hb_clock_realtime_ms();
  return CP_VDSO_VA;
#else
  if (!as || as->layout != VM_LAYOUT_COMPAT)
    return 0;
  extern int arm64_vdso_get_page(uint64_t *vdso_pa) __attribute__((weak));
  if (!arm64_vdso_get_page)
    return 0;
  uint64_t vdso_pa = 0;
  if (!arm64_vdso_get_page(&vdso_pa))
    return 0;
  struct vm_region snap;
  if (vm_region_snapshot(as, CP_VDSO_VA, &snap, 0))
    return CP_VDSO_VA; /* idempotent */
  if (vm_region_insert(as, CP_VDSO_VA, FRAME_SIZE, VM_PROT_READ | VM_PROT_EXEC,
                       VMK_FB, VM_MAP_SHARED, 0, 0) != 0)
    return 0;
  if (vm_map_page(as, CP_VDSO_VA, vdso_pa, VM_PROT_READ | VM_PROT_EXEC,
                  VMK_FB) != 0)
    return 0;
  return CP_VDSO_VA;
#endif
}

/* =========================================================================
 * Portable Swap Integration, Clock-Aged Page Reclamation, OOM Killer & kswapd
 * ========================================================================= */

static volatile int vm_reclaim_busy;
static uint64_t vm_swap_scratch_phys;
static int vm_clock_as = 1;
static int vm_clock_reg = 0;
static uint64_t vm_clock_va = 0;

static volatile uint64_t vm_stat_oom_kills;
static volatile uint64_t vm_stat_reclaim_cache;
static volatile uint64_t vm_stat_reclaim_swap;

static volatile int vm_kswapd_running;
static volatile int vm_kswapd_wake_flag;

static void vm_swap_collect_free_cb(void *ctx, uint64_t swap_pte) {
  (void)ctx;
  if (mmu_pte_is_swap(swap_pte)) {
    uint32_t slot = (uint32_t)mmu_swap_pte_slot(swap_pte);
    if (slot != SWAP_SLOT_INVALID)
      swap_free_slot(slot);
  }
}

static void vm_copy_page_u64(uint64_t dst_phys, uint64_t src_phys) {
  volatile uint64_t *d = (volatile uint64_t *)phys_to_virt(dst_phys);
  const volatile uint64_t *s = (const volatile uint64_t *)phys_to_virt(src_phys);
  for (int i = 0; i < (int)(FRAME_SIZE / sizeof(uint64_t)); i++)
    d[i] = s[i];
}

int vm_swap_init(void) {
  vm_arch_register_swap_free_cb(swap_free_slot_u64);
  if (__atomic_load_n(&vm_swap_scratch_phys, __ATOMIC_ACQUIRE) != 0)
    return 0;
  uint64_t fr = frame_alloc_zeroed();
  if (!fr)
    return -ENOMEM;
  uint64_t expect = 0;
  if (!__atomic_compare_exchange_n(&vm_swap_scratch_phys, &expect, fr, 0,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    frame_free(fr);
  }
  return 0;
}

void vm_swap_shutdown(void) {
  uint64_t fr = __atomic_exchange_n(&vm_swap_scratch_phys, 0, __ATOMIC_ACQ_REL);
  if (fr)
    frame_free(fr);
}

/* Fault-context-safe atomic serialization for reclaim (no spinlocks, no
 * schedule/ylock, works with DAIF.I=1 / IF=0). */
static int vm_reclaim_trylock(int bail_if_free) {
  uint64_t t0 = timer_get_ms();
  for (;;) {
    if (__atomic_exchange_n(&vm_reclaim_busy, 1, __ATOMIC_ACQUIRE) == 0)
      return 1;
    if (bail_if_free && frame_free_count() > 0)
      return 0;
    vm_arch_tlb_poll();
    cpu_relax();
    uint64_t now = timer_get_ms();
    uint32_t me = get_cpuid();
    if (me < MAX_CPUS)
      cpu_heartbeat_ms[me] = now;
    if (now - t0 >= 25)
      return 0;
  }
}

static void vm_reclaim_unlock(void) {
  __atomic_store_n(&vm_reclaim_busy, 0, __ATOMIC_RELEASE);
}

static int vm_region_swap_eligible(const struct vm_region *r) {
  if (!r || r->obj != 0)
    return 0;
  if (r->flags & (VM_MAP_SHARED | VM_MAP_LOCKED))
    return 0;
  if (r->kind != VMK_ANON && r->kind != VMK_HEAP && r->kind != VMK_STACK)
    return 0;
  return 1;
}

/* Race-free, zero-allocation swap-out of one private anonymous page at (as, va).
 * Caller MUST hold vm_reclaim_busy and NO spinlocks.
 * Returns:
 *   1       : 1 frame swapped out and freed
 *   0       : page skipped / gave second chance / aborted on concurrent write
 *  -ENOSPC  : swap space exhausted
 *  -EIO     : swap backing I/O error
 */
static int vm_swapout_page_at(struct addr_space *as, uint64_t va,
                              int force_ignore_accessed) {
  if (!as || !swap_is_active())
    return 0;
  uint64_t scratch = __atomic_load_n(&vm_swap_scratch_phys, __ATOMIC_ACQUIRE);
  if (!scratch) {
    if (vm_swap_init() != 0)
      return 0;
    scratch = __atomic_load_n(&vm_swap_scratch_phys, __ATOMIC_ACQUIRE);
    if (!scratch)
      return 0;
  }

  /* Step 1: Under vm_lock, inspect page, age Accessed bit, and write-protect
     writable leaves so no concurrent store can race our snapshot. */
  uint64_t fl = vm_lock_acq(__LINE__);
  if (as->ver != AS_V2 || as->mlock_all) {
    vm_lock_rel(fl);
    return 0;
  }
  struct vm_region *r = vm_region_find(as, va);
  if (!r || !vm_region_swap_eligible(r) ||
      va < r->base || va + FRAME_SIZE > r->base + r->len) {
    vm_lock_rel(fl);
    return 0;
  }
  uint64_t leaf = 0;
  if (vm_arch_walk_raw(as, va, &leaf) != 0 || !mmu_pte_is_present(leaf) ||
      vm_arch_leaf_is_shared(leaf)) {
    vm_lock_rel(fl);
    return 0;
  }
  uint64_t phys = vm_arch_leaf_phys(leaf);
  if (!phys || !frame_phys_in_pool(phys) || vm_cow_frame_shared(phys)) {
    vm_lock_rel(fl);
    return 0;
  }
  if (!force_ignore_accessed) {
    int acc = vm_arch_test_and_clear_accessed(as, va);
    if (acc == 1) {
      /* Second-chance clock aging: clear Accessed and move on. */
      vm_lock_rel(fl);
      return 0;
    }
  }
  int was_writable = vm_arch_leaf_is_writable(leaf);
  uint16_t orig_prot = r->prot;
  if (was_writable)
    vm_arch_prot(as, va, (uint16_t)(orig_prot & ~VM_PROT_WRITE));
  vm_lock_rel(fl);

  if (was_writable)
    vm_arch_shootdown(as);

  /* Step 2: Re-verify unchanged & RO, allocate swap slot, snapshot into the
     pre-allocated 4 KiB scratch frame (immune to concurrent munmap/teardown). */
  fl = vm_lock_acq(__LINE__);
  if (as->ver != AS_V2 || as->mlock_all) {
    vm_lock_rel(fl);
    return 0;
  }
  r = vm_region_find(as, va);
  if (!r || !vm_region_swap_eligible(r) ||
      vm_arch_walk_raw(as, va, &leaf) != 0 || !mmu_pte_is_present(leaf) ||
      vm_arch_leaf_is_shared(leaf) || vm_arch_leaf_phys(leaf) != phys ||
      vm_arch_leaf_is_writable(leaf) || vm_cow_frame_shared(phys)) {
    vm_lock_rel(fl);
    return 0;
  }
  uint32_t slot = swap_alloc_slot();
  if (slot == SWAP_SLOT_INVALID) {
    if (was_writable && (r->prot & VM_PROT_WRITE))
      vm_arch_prot(as, va, r->prot);
    vm_lock_rel(fl);
    return -ENOSPC;
  }
  vm_copy_page_u64(scratch, phys);
  vm_lock_rel(fl);

  /* Step 3: Perform synchronous 4 KiB raw write with NO spinlocks held. */
  int wrc = swap_write_page(slot, scratch);
  if (wrc != 0) {
    swap_free_slot(slot);
    fl = vm_lock_acq(__LINE__);
    if (as->ver == AS_V2) {
      r = vm_region_find(as, va);
      if (r && was_writable && (r->prot & VM_PROT_WRITE) &&
          vm_arch_walk_raw(as, va, &leaf) == 0 && mmu_pte_is_present(leaf) &&
          vm_arch_leaf_phys(leaf) == phys && !vm_arch_leaf_is_writable(leaf)) {
        vm_arch_prot(as, va, r->prot);
      }
    }
    vm_lock_rel(fl);
    return -EIO;
  }

  /* Step 4: Re-verify unchanged & still RO (no concurrent write broke WP),
     then atomically swap the present PTE for the non-present Swap PTE. */
  fl = vm_lock_acq(__LINE__);
  if (as->ver != AS_V2 || as->mlock_all) {
    vm_lock_rel(fl);
    swap_free_slot(slot);
    return 0;
  }
  r = vm_region_find(as, va);
  if (!r || !vm_region_swap_eligible(r) ||
      vm_arch_walk_raw(as, va, &leaf) != 0 || !mmu_pte_is_present(leaf) ||
      vm_arch_leaf_is_shared(leaf) || vm_arch_leaf_phys(leaf) != phys ||
      vm_arch_leaf_is_writable(leaf) || vm_cow_frame_shared(phys)) {
    vm_lock_rel(fl);
    swap_free_slot(slot);
    return 0;
  }
  uint64_t spte = mmu_make_swap_pte((uint64_t)slot, r->prot, r->kind, 0);
  uint64_t old_phys = 0;
  if (vm_arch_set_swap_pte(as, va, spte, &old_phys) != 0) {
    vm_lock_rel(fl);
    swap_free_slot(slot);
    return 0;
  }
  if (as->resident_frames > 0)
    as->resident_frames--;
  as->swapped_frames++;
  vm_lock_rel(fl);

  /* Step 5: Shoot down remote TLBs, then free the reclaimed physical frame. */
  vm_arch_shootdown(as);
  if (old_phys)
    frame_free(old_phys);
  __atomic_fetch_add(&vm_stat_reclaim_swap, 1, __ATOMIC_RELAXED);
  return 1;
}

int vm_swapout_range(struct addr_space *as, uint64_t addr, uint64_t len) {
  if (!as || as->ver != AS_V2 || len == 0 || !swap_is_active())
    return 0;
  if (lock_audit_in_irq() || lock_audit_held_depth() != 0 ||
      vm_lock_is_held_by_cpu())
    return 0;
  uint64_t a = addr & ~(uint64_t)(FRAME_SIZE - 1);
  uint64_t end = (addr + len + FRAME_SIZE - 1) & ~(uint64_t)(FRAME_SIZE - 1);
  if (end < a)
    return -EINVAL;
  if (!vm_reclaim_trylock(0))
    return 0;

  int swapped = 0;
  while (a < end) {
    uint64_t cand = 0;
    uint64_t fl = vm_lock_acq(__LINE__);
    if (as->ver != AS_V2 || as->mlock_all) {
      vm_lock_rel(fl);
      break;
    }
    int steps = 0;
    while (a < end && steps < 128) {
      steps++;
      struct vm_region *r = vm_region_find(as, a);
      if (!r) {
        struct vm_region *nr = vm_region_above_locked(as, a, end - a);
        if (!nr || nr->base >= end || nr->base <= a) {
          a = end;
          break;
        }
        a = nr->base;
        continue;
      }
      if (!vm_region_swap_eligible(r)) {
        a = r->base + r->len;
        continue;
      }
      uint64_t nx = vm_arch_skip_absent(as, a);
      if (nx != a) {
        a = (nx > end || nx < a) ? end : nx;
        continue;
      }
      uint64_t leaf = 0;
      if (vm_arch_walk_raw(as, a, &leaf) == 0 && mmu_pte_is_present(leaf) &&
          !vm_arch_leaf_is_shared(leaf)) {
        cand = a;
        a += FRAME_SIZE;
        break;
      }
      a += FRAME_SIZE;
    }
    vm_lock_rel(fl);

    if (cand) {
      int rc = vm_swapout_page_at(as, cand, 1);
      if (rc > 0)
        swapped++;
      else if (rc == -ENOSPC || rc == -EIO)
        break;
    }
  }
  vm_reclaim_unlock();
  return swapped;
}

/* Clock / second-chance anonymous page scanner across all live user ASes.
 * Caller holds vm_reclaim_busy and NO spinlocks. */
static int vm_reclaim_swap_anon(uint64_t target_frames,
                                struct addr_space *skip_as, uint64_t skip_va) {
  if (!swap_is_active() || swap_free_slots() == 0 || target_frames == 0)
    return 0;

  int reclaimed = 0;
  /* Two laps: lap 0 ages Accessed bits (giving hot pages a second chance);
     lap 1 reclaims pages whose Accessed bit was cleared on lap 0. */
  for (int pass = 0; pass < 2 && (uint64_t)reclaimed < target_frames; pass++) {
    int as_checked = 0;
    while (as_checked < MAX_PROCESSES && (uint64_t)reclaimed < target_frames) {
      int t = vm_clock_as;
      if (t <= 0 || t >= MAX_PROCESSES)
        t = 1;
      struct addr_space *as = &vm_as_pool[t];

      int eligible = (__atomic_load_n(&as->ver, __ATOMIC_ACQUIRE) == AS_V2 &&
                      as->resident_frames > 0 && !as->mlock_all);
      if (eligible) {
        int proc_ok = process_as_swap_eligible(t, pass);
#ifdef KERNEL_MODE_UNIT_TEST
        /* Unit tests may allocate standalone ASes via vm_as_create(t) without
           a proc_table[t] entry; allow swapping those when the PCB is FREE. */
        if (!proc_ok) {
          struct process *pcb = process_get_pcb(t);
          if (!pcb || pcb->state == PROC_STATE_FREE)
            proc_ok = 1;
        }
#endif
        eligible = proc_ok;
      }
      if (!eligible) {
        vm_clock_as = (t + 1 < MAX_PROCESSES) ? (t + 1) : 1;
        vm_clock_reg = 0;
        vm_clock_va = 0;
        as_checked++;
        continue;
      }

      /* Scan a bounded slice of this AS under vm_lock to find the next
         candidate VA without holding vm_lock across disk I/O. */
      uint64_t cand_va = 0;
      int advance_as = 0;
      uint64_t fl = vm_lock_acq(__LINE__);
      if (as->ver != AS_V2 || as->mlock_all || !as->regions || as->nr <= 0) {
        advance_as = 1;
      } else {
        int budget = 128;
        while (vm_clock_reg < as->nr && budget > 0) {
          struct vm_region *r = &as->regions[vm_clock_reg];
          if (!vm_region_swap_eligible(r)) {
            vm_clock_reg++;
            vm_clock_va = 0;
            continue;
          }
          uint64_t rend = r->base + r->len;
          if (vm_clock_va < r->base || vm_clock_va >= rend)
            vm_clock_va = r->base;

          while (vm_clock_va < rend && budget > 0) {
            budget--;
            uint64_t nx = vm_arch_skip_absent(as, vm_clock_va);
            if (nx != vm_clock_va) {
              vm_clock_va = (nx > rend || nx < vm_clock_va) ? rend : nx;
              continue;
            }
            uint64_t va = vm_clock_va;
            vm_clock_va += FRAME_SIZE;
            if (as == skip_as && va == skip_va)
              continue;
            uint64_t leaf = 0;
            if (vm_arch_walk_raw(as, va, &leaf) != 0 ||
                !mmu_pte_is_present(leaf) || vm_arch_leaf_is_shared(leaf))
              continue;
            uint64_t ph = vm_arch_leaf_phys(leaf);
            if (!ph || !frame_phys_in_pool(ph) || vm_cow_frame_shared(ph))
              continue;
            if (pass == 0 && vm_arch_test_and_clear_accessed(as, va) == 1)
              continue; /* hot page: cleared A, second chance */
            cand_va = va;
            break;
          }
          if (cand_va)
            break;
          if (vm_clock_va >= rend) {
            vm_clock_reg++;
            vm_clock_va = 0;
          }
        }
        if (!cand_va && vm_clock_reg >= as->nr)
          advance_as = 1;
      }
      vm_lock_rel(fl);

      if (advance_as) {
        vm_clock_as = (t + 1 < MAX_PROCESSES) ? (t + 1) : 1;
        vm_clock_reg = 0;
        vm_clock_va = 0;
        as_checked++;
        continue;
      }
      if (cand_va) {
        int src = vm_swapout_page_at(as, cand_va, 1 /* already aged above */);
        if (src > 0)
          reclaimed++;
        else if (src == -ENOSPC || src == -EIO)
          return reclaimed;
      }
    }
  }
  return reclaimed;
}

/* Transparent swap-in for a page whose PTE holds swap `slot` (caller already
 * took a temporary reference via swap_slot_dup(slot) and released vm_lock). */
static int vm_swapin_page(struct process *grp, struct addr_space *as,
                          uint64_t a, uint32_t slot, int allow_oom) {
  uint64_t fr = frame_alloc();
  for (int attempt = 0; !fr && attempt < 6; attempt++) {
    int prog = vm_reclaim_pages_skip(16, 1, allow_oom, as, a);
    if (grp && grp->oom_killed) {
      swap_free_slot(slot);
      return -ENOMEM;
    }
    fr = frame_alloc();
    if (!fr && prog <= 0)
      break;
  }
  if (!fr) {
    swap_free_slot(slot);
    return -ENOMEM;
  }

  int rrc = swap_read_page(slot, fr);
  if (rrc != 0) {
    frame_free(fr);
    swap_free_slot(slot);
    return -EIO;
  }
  __builtin___clear_cache((char *)phys_to_virt(fr),
                          (char *)phys_to_virt(fr) + FRAME_SIZE);

  uint64_t fl = vm_lock_acq(__LINE__);
  if (as->ver != AS_V2) {
    vm_lock_rel(fl);
    frame_free(fr);
    swap_free_slot(slot);
    return 0;
  }
  struct vm_region *r = vm_region_find(as, a);
  uint64_t cur_raw = 0;
  if (!r || a < r->base || a + FRAME_SIZE > r->base + r->len ||
      vm_arch_walk_raw(as, a, &cur_raw) != 0 || !mmu_pte_is_swap(cur_raw) ||
      (uint32_t)mmu_swap_pte_slot(cur_raw) != slot) {
    /* Peer thread swapped it in or munmap/madvise removed it while we did I/O. */
    vm_lock_rel(fl);
    frame_free(fr);
    swap_free_slot(slot);
    return 0;
  }
  (void)vm_arch_clear_swap_pte(as, a);
  int mrc = vm_arch_map(as, a, fr, r->prot, r->kind);
  if (mrc != 0) {
    /* Restore the swap PTE if mapping unexpectedly failed. */
    (void)vm_arch_set_swap_pte(as, a, cur_raw, 0);
    vm_lock_rel(fl);
    frame_free(fr);
    swap_free_slot(slot);
    return -ENOMEM;
  }
  as->resident_frames++;
  if (as->resident_frames > as->peak_frames)
    as->peak_frames = as->resident_frames;
  if (as->swapped_frames > 0)
    as->swapped_frames--;
  vm_fault_resolved(as);
  vm_lock_rel(fl);

  vm_arch_flush_va(as, a);
  /* Drop both the PTE's slot reference and our temporary swap-in reference. */
  swap_free_slot(slot);
  swap_free_slot(slot);
  return 0;
}

int vm_oom_kill_one(struct process *caller_grp, int *killed_self_out) {
  if (killed_self_out)
    *killed_self_out = 0;
  if (lock_audit_in_irq() || lock_audit_held_depth() != 0 ||
      vm_lock_is_held_by_cpu())
    return 0;

  int vpid = 0;
  int vadj = 0;
  int64_t vscore = 0;
  uint64_t vrss_kb = 0, vswap_kb = 0;
  char vname[32];
  vname[0] = '\0';

  if (process_oom_select_victim(&vpid, vname, (int)sizeof(vname), &vscore,
                                &vadj, &vrss_kb, &vswap_kb) <= 0) {
    return 0;
  }

  __atomic_fetch_add(&vm_stat_oom_kills, 1, __ATOMIC_RELAXED);
  {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[OOM] Out of memory: Killed process ");
    kl_i(&kl, (long)vpid);
    kl_s(&kl, " (");
    kl_s(&kl, vname[0] ? vname : "?");
    kl_s(&kl, ") rss=");
    kl_i(&kl, (long)vrss_kb);
    kl_s(&kl, "kB swap=");
    kl_i(&kl, (long)vswap_kb);
    kl_s(&kl, "kB score=");
    kl_i(&kl, (long)vscore);
    kl_s(&kl, " adj=");
    kl_i(&kl, (long)vadj);
    kl_s(&kl, "\n");
    kl_emit(&kl);
  }

  if (caller_grp && caller_grp->pid == vpid) {
    caller_grp->oom_killed = 1;
    if (killed_self_out)
      *killed_self_out = 1;
    return 1;
  }

  struct process *victim = process_get_pcb(vpid);
  if (!victim)
    return 0;
  victim->oom_killed = 1;
  process_kill_group_sig(victim, HO_SIGKILL);
  process_oom_wait_and_reap(vpid, 500);
  return 1;
}

static int vm_reclaim_pages_skip(uint64_t target_frames, int allow_io,
                                 int allow_oom, struct addr_space *skip_as,
                                 uint64_t skip_va) {
  if (target_frames == 0)
    target_frames = 16;
  if (lock_audit_in_irq() || lock_audit_held_depth() != 0 ||
      vm_lock_is_held_by_cpu())
    return 0;

  uint64_t reclaimed = 0;

  /* Tier 0 (Zero-I/O fast reclaim): dead-AS reap + unpark + clean caches. */
  (void)process_reap_parked_now();
  uint64_t unp = vm_pagein_unpark();
  reclaimed += unp;
  if (reclaimed < target_frames) {
    uint64_t need = target_frames - reclaimed;
    uint64_t b = blk_cache_evict_pages(need);
    reclaimed += b;
    __atomic_fetch_add(&vm_stat_reclaim_cache, b, __ATOMIC_RELAXED);
  }
  if (reclaimed < target_frames) {
    int fo = file_obj_reclaim_unmapped();
    if (fo > 0) {
      reclaimed += (uint64_t)fo;
      __atomic_fetch_add(&vm_stat_reclaim_cache, (uint64_t)fo, __ATOMIC_RELAXED);
    }
  }
  if (reclaimed < target_frames) {
    uint64_t need = target_frames - reclaimed;
    uint64_t pc = pcache_evict_pages(need);
    reclaimed += pc;
    __atomic_fetch_add(&vm_stat_reclaim_cache, pc, __ATOMIC_RELAXED);
  }
  if (reclaimed >= target_frames ||
      (reclaimed > 0 && frame_bitmap_free_count() >= (int)target_frames))
    return (int)reclaimed;

  /* Tier 1 (Clock-aged anonymous page swap-out): only when swap is active. */
  if (allow_io && swap_is_active() && swap_free_slots() > 0) {
    if (vm_reclaim_trylock(1)) {
      uint64_t need = (target_frames > reclaimed) ? (target_frames - reclaimed) : 1;
      int sw = vm_reclaim_swap_anon(need, skip_as, skip_va);
      vm_reclaim_unlock();
      if (sw > 0)
        reclaimed += (uint64_t)sw;
    } else {
      /* Another CPU owns vm_reclaim_busy and is actively reclaiming (possibly
         swap-out while ageing a large address space).  Do NOT fall through to
         the OOM killer here: a concurrent faulting process used to kill a
         large unrelated process (e.g. a game compiling shaders) while swap-out
         was still in flight.  Report progress so the fault path retries after
         the peer finishes or frees frames. */
      return 1;
    }
  }
  if (reclaimed > 0 || frame_bitmap_free_count() > 0)
    return reclaimed > 0 ? (int)reclaimed : 1;

  /* Tier 2 (OOM killer): memory + clean cache + swap exhausted. */
  if (allow_oom && frame_bitmap_free_count() == 0) {
    struct process *cur = current_process();
    struct process *grp = cur ? process_group(cur) : 0;
    int killed_self = 0;
    if (vm_oom_kill_one(grp, &killed_self)) {
      if (killed_self)
        return 0; /* caller observes grp->oom_killed and exits with SIGKILL */
      return 1;   /* victim killed & reaped; caller retries allocation */
    }
  }
  return (int)reclaimed;
}

int vm_reclaim_pages(uint64_t target_frames, int allow_io, int allow_oom) {
  return vm_reclaim_pages_skip(target_frames, allow_io, allow_oom, 0, 0);
}

void vm_oom_get_stats(uint64_t *kills_out, uint64_t *reclaim_cache_out,
                      uint64_t *reclaim_swap_out) {
  if (kills_out)
    *kills_out = __atomic_load_n(&vm_stat_oom_kills, __ATOMIC_RELAXED);
  if (reclaim_cache_out)
    *reclaim_cache_out = __atomic_load_n(&vm_stat_reclaim_cache, __ATOMIC_RELAXED);
  if (reclaim_swap_out)
    *reclaim_swap_out = __atomic_load_n(&vm_stat_reclaim_swap, __ATOMIC_RELAXED);
}

int vm_mlock_range(struct process *grp, uint64_t addr, uint64_t len, int lock) {
  if (!grp || !grp->as)
    return -ENOMEM;
  struct addr_space *as = grp->as;
  if (len == 0)
    return 0;
  uint64_t start = addr & ~(uint64_t)(FRAME_SIZE - 1);
  uint64_t end = addr + len;
  if (end < addr)
    return -ENOMEM;
  end = (end + FRAME_SIZE - 1) & ~(uint64_t)(FRAME_SIZE - 1);
  if (end < start || !vm_range_is_user(as, start, end - start))
    return -ENOMEM;

  uint64_t fl = vm_lock_acq(__LINE__);
  for (uint64_t cur = start; cur < end;) {
    struct vm_region *r = vm_region_find(as, cur);
    if (!r) {
      vm_lock_rel(fl);
      return -ENOMEM;
    }
    cur = r->base + r->len;
  }
  int rc = vm_flag_update_span(as, start, end - start,
                               lock ? VM_MAP_LOCKED : 0,
                               lock ? 0 : VM_MAP_LOCKED);
  vm_lock_rel(fl);
  if (rc != 0)
    return rc;
  if (lock) {
    /* Materialize / swap back in locked pages so they reside in RAM. */
    int trc = vm_touch(grp, start, end - start, 0);
    if (trc == -2)
      return -ENOMEM;
  }
  return 0;
}

int vm_mlock_all(struct process *grp, int lock) {
  if (!grp || !grp->as)
    return -ENOMEM;
  struct addr_space *as = grp->as;
  uint64_t fl = vm_lock_acq(__LINE__);
  if (as->ver == AS_V2)
    as->mlock_all = lock ? 1 : 0;
  vm_lock_rel(fl);
  return 0;
}

int64_t vm_as_swap_frames(struct addr_space *as) {
  if (!as || as->ver != AS_V2)
    return 0;
  uint64_t fl = vm_lock_acq(__LINE__);
  int64_t sw = (as->ver == AS_V2 && as->swapped_frames > 0) ? as->swapped_frames : 0;
  vm_lock_rel(fl);
  return sw;
}

int vm_as_oom_pages(struct addr_space *as, uint64_t *rss_pages_out,
                    uint64_t *swap_pages_out) {
  if (!as || as->ver != AS_V2) {
    if (rss_pages_out) *rss_pages_out = 0;
    if (swap_pages_out) *swap_pages_out = 0;
    return -1;
  }
  uint64_t fl = vm_lock_acq(__LINE__);
  if (as->ver != AS_V2) {
    vm_lock_rel(fl);
    if (rss_pages_out) *rss_pages_out = 0;
    if (swap_pages_out) *swap_pages_out = 0;
    return -1;
  }
  int64_t res = as->resident_frames > 0 ? as->resident_frames : 0;
  int64_t tbl = as->table_frames > 0 ? as->table_frames : 0;
  int64_t swp = as->swapped_frames > 0 ? as->swapped_frames : 0;
  vm_lock_rel(fl);
  if (rss_pages_out) *rss_pages_out = (uint64_t)(res + tbl);
  if (swap_pages_out) *swap_pages_out = (uint64_t)swp;
  return 0;
}

uint64_t vm_total_anon_frames(void) {
  uint64_t total = 0;
  uint64_t fl = vm_lock_acq(__LINE__);
  for (int t = 1; t < MAX_PROCESSES; t++) {
    struct addr_space *as = &vm_as_pool[t];
    if (as->ver == AS_V2 && as->resident_frames > 0)
      total += (uint64_t)as->resident_frames;
  }
  vm_lock_rel(fl);
  return total;
}

/* ---- Background kswapd daemon ------------------------------------------- */
static void vm_kswapd_watermarks(int *low_out, int *high_out) {
  uint64_t lim = frame_get_soft_limit();
  if (lim != 0) {
    *low_out = 32;
    *high_out = 64;
  } else {
    *low_out = 1024; /* 4 MiB */
    *high_out = 2048; /* 8 MiB */
  }
}

void vm_kswapd_maybe_wake(void) {
  if (!__atomic_load_n(&vm_kswapd_running, __ATOMIC_RELAXED))
    return;
  int low = 0, high = 0;
  vm_kswapd_watermarks(&low, &high);
  if (frame_bitmap_free_count() < low)
    __atomic_store_n(&vm_kswapd_wake_flag, 1, __ATOMIC_RELEASE);
}

/* Stay alive while any user process or the test wave loader ([kwave]) is alive.
 * Do NOT count other background daemons (ext2flush, vmzero) so daemons never
 * keep each other alive at test-wave shutdown. */
static int vm_kswapd_users_alive(int self) {
  for (int i = 1; i < MAX_PROCESSES; i++) {
    if (i == self)
      continue;
    struct process *q = process_get_pcb(i);
    if (!q)
      continue;
    int st = __atomic_load_n(&q->state, __ATOMIC_RELAXED);
    if (st == PROC_STATE_FREE || st == PROC_STATE_EXITED ||
        st == PROC_STATE_ALLOCATED || st == PROC_STATE_THREAD_DONE)
      continue;
    if (!q->is_kernel_process)
      return 1;
    if (q->name[0] == '[' && q->name[1] == 'k' && q->name[2] == 'w' &&
        q->name[3] == 'a' && q->name[4] == 'v' && q->name[5] == 'e')
      return 1;
  }
  return 0;
}

static void vm_kswapd_task(void *arg) {
  (void)arg;
  struct process *me = current_process();
  int self = me ? me->pid : -1;
  int seen_other = 0;
  extern void process_nap_ms(uint32_t ms);

  for (;;) {
    int others = vm_kswapd_users_alive(self);
    if (others)
      seen_other = 1;
    if (seen_other && !others) {
      __atomic_store_n(&vm_kswapd_running, 0, __ATOMIC_SEQ_CST);
      kernel_exit();
      return;
    }

    int low = 0, high = 0;
    vm_kswapd_watermarks(&low, &high);
    int free_now = frame_bitmap_free_count();
    int woken = __atomic_exchange_n(&vm_kswapd_wake_flag, 0, __ATOMIC_ACQ_REL);
    if (free_now < low || (woken && free_now < high)) {
      int want = high - free_now;
      if (want < 16)
        want = 16;
      if (want > 128)
        want = 128;
      /* kswapd reclaims clean cache + swaps cold anon pages proactively,
         and NEVER invokes the OOM killer (allow_oom = 0). */
      (void)vm_reclaim_pages((uint64_t)want, 1, 0);
      process_nap_ms(5);
    } else {
      process_nap_ms(50);
    }
  }
}

void vm_kswapd_start(void) {
  int expect = 0;
  if (!__atomic_compare_exchange_n(&vm_kswapd_running, &expect, 1, 0,
                                   __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
    return;
  int pid = process_create_kernel_nowait(vm_kswapd_task, 0);
  if (pid <= 0) {
    __atomic_store_n(&vm_kswapd_running, 0, __ATOMIC_SEQ_CST);
    return;
  }
  process_set_kernel_name(pid, "[kswapd]");
}
