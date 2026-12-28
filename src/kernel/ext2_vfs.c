/*
 * ext2_vfs.c - multi-instance ext2 VFS backend and /EXT compatibility shims.
 * Contract: src/include/ext2_vfs.h and src/include/vfs.h.
 *
 * State for each mounted ext2 filesystem lives in a frame-allocated
 * struct ext2_mount_ctx attached to mnt->fs_data, supporting >= 4 concurrent
 * ext2 mounts (EXT2V_MAX_MOUNTS = 8).
 *
 * Kernel constraints: no FP/SIMD, no unaligned wide access (records handed
 * to user space are assembled byte-wise), each mount's lock is a ylock
 * because it is held across device I/O.
 */

#include "ext2_vfs.h"
#include "ext4_fsck.h"
#include "part.h"
#include "arch/cpu.h"

#include "errno.h"
#include "fat16.h"
#include "frame.h"
#include "kmem.h"
#include "fs.h"
#include "kline.h"
#include "linux_compat_cred.h"
#include "lock.h"
#include "virtio_blk.h"
#include "vfs.h"
#include "ext2_obj.h"
#include "page_cache.h"
#include "process.h"
#include "vm.h"

extern uint64_t hb_clock_realtime_ms(void);
extern uint64_t timer_get_ms(void);
extern void *memcpy(void *dst, const void *src, size_t n);
extern int process_create_kernel_nowait(void (*entry)(void *), void *arg);
extern int process_kill(int pid);
extern void kernel_exit(void);
extern void safe_wfi(void);
extern void process_nap_ms(uint32_t ms);

#define K_DEV_EXT2 0x00000707u
#define EXT2_MAGIC 0xEF53u

#define O_ACCMODE_   0x3
#define O_WRONLY_    0x1
#define O_RDWR_      0x2
#define O_CREAT_     0x40
#define O_EXCL_      0x80
#define O_TRUNC_     0x200
#define O_APPEND_    0x400
#define O_DIRECTORY_ 0x10000
#define O_NOFOLLOW_  0x20000

#define EXT2V_UMASK 022
#define EXT2W_HOLD_REPORT_MS 2000u
#define EXT2W_TIMER_MS       1000u
#define FG_WORDS 32
#define EXT2V_BOUNCE_MAX (64u * 1024u)

/* Linux-ABI callers pass open(2)/mkdir(2) modes that must be masked by the
 * process umask(2) (e.g. ssh-keygen umask(077) around a 0600 private key).
 * Native HobbyOS callers keep the historical fixed 022 mask. */
extern uint32_t linux_compat_umask(void) __attribute__((weak));
extern struct process *current_process(void);
static uint32_t ext2v_umask(void) {
  if (linux_compat_umask) {
    struct process *p = current_process();
    if (p && (p->abi_flags & PROC_FLAG_LINUX_ABI))
      return linux_compat_umask();
  }
  return EXT2V_UMASK;
}

#define EXT2V_UNLINKED_MAX 512

struct ext2_mount_ctx {
  struct ext2_fs fs;
  ylock_t lock;
  int mounted;
  int is_ext_obj; /* 1 for the /EXT mount backed by ext2_obj.c */
  uint32_t dev_id;
  char mountpoint[256];
  struct vfs_mount *mnt;

  /* Inodes unlinked/overwritten while still mapped via page_cache; pinned
     with an ext2_iget ref until all open FDs AND mappings release them. */
  uint32_t unlinked_inos[EXT2V_UNLINKED_MAX];
  int nunlinked_inos;

  /* Lock-hold diagnostics */
  const void *volatile hold_site;
  volatile uint64_t hold_ms;
  volatile int hold_pid;
  volatile int hold_reported;

  /* Write-back flusher state */
  volatile int flusher;
  volatile int stop_flusher;
  volatile int fl_started;
  volatile int fl_exited;
  volatile uint64_t dirty_since;
  uint64_t ncommit_timer, ncommit_sync, ncommit_close, ncommit_press;
  int flusher_pid;
  int fl_inside;
  volatile int fl_last_cpu;

  /* Profiling counters */
  uint64_t pw_n, pw_pf, pw_lock, pw_core, pw_note, pw_unl;
  uint64_t sy_n, sy_obj, sy_commit, sy_cmds;

  /* Frame-backed allocation of this context */
  uint64_t ctx_phys;
  uint32_t ctx_pages;
};

static struct vfs_mount *g_ext2_ext_mnt;
static struct vfs_mount *g_ext2_root_mnt;
static struct {
  uint64_t lba;
  uint64_t nsecs;
} g_root_part;

static int root_part_read(void *ctx, uint64_t sector, void *buf, uint32_t n) {
  (void)ctx;
  return virtio_blk_read_part(g_root_part.lba, g_root_part.nsecs, sector, buf, n);
}

static int root_part_write(void *ctx, uint64_t sector, const void *buf, uint32_t n) {
  (void)ctx;
  return virtio_blk_write_part(g_root_part.lba, g_root_part.nsecs, sector, buf, n);
}

static int root_part_rwv(void *ctx, uint64_t sector, void *const *bufs,
                         uint32_t nbuf, uint32_t nsec_each, int wr) {
  (void)ctx;
  return virtio_blk_rw_part_vec(g_root_part.lba, g_root_part.nsecs, sector,
                                bufs, nbuf, nsec_each, wr);
}

/* ---- host services for the core --------------------------------------- */

static int dd_read(void *ctx, uint64_t sector, void *buf, uint32_t n) {
  (void)ctx;
  return blk_data_read(sector, buf, n);
}

static int dd_write(void *ctx, uint64_t sector, const void *buf, uint32_t n) {
  (void)ctx;
  return blk_data_write(sector, buf, n);
}

static int dd_rwv(void *ctx, uint64_t sector, void *const *bufs, uint32_t nbuf,
                  uint32_t nsec_each, int wr) {
  (void)ctx;
  return blk_data_rw_vec(sector, bufs, nbuf, nsec_each, wr);
}

static void *dd_alloc(uint32_t n) {
  (void)n; /* always 4096 == FRAME_SIZE */
  uint64_t fr = frame_alloc();
  return fr ? phys_to_virt(fr) : 0;
}

static uint32_t dd_now(void) {
  return (uint32_t)(hb_clock_realtime_ms() / 1000ull);
}

/* ---- small helpers ------------------------------------------------------ */

static int v_len(const char *s) {
  int n = 0;
  while (s[n]) n++;
  return n;
}

static void v_copy(char *dst, const char *src, int cap) {
  int i = 0;
  for (; src[i] && i < cap - 1; i++) dst[i] = src[i];
  dst[i] = '\0';
}

static int v_eq(const char *a, const char *b) {
  int i = 0;
  while (a[i] && b[i]) {
    if (a[i] != b[i]) return 0;
    i++;
  }
  return a[i] == b[i];
}

static inline uint64_t e2w_tsc(void) {
#if defined(__x86_64__)
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | lo;
#else
  return 0;
#endif
}

/* ---- per-context locking and flusher ----------------------------------- */

static void lock_note(struct ext2_mount_ctx *ctx, const void *site) {
  struct process *c = current_process();
  ctx->hold_site = site;
  ctx->hold_pid = c ? c->pid : -1;
  ctx->hold_ms = timer_get_ms();
}

static __attribute__((noinline)) void ctx_lock(struct ext2_mount_ctx *ctx) {
  const void *site = __builtin_return_address(0);
  if (!ctx->hold_reported &&
      __atomic_load_n(&ctx->lock.locked, __ATOMIC_ACQUIRE)) {
    uint64_t t0 = timer_get_ms();
    uint64_t spins = 0;
    while (__atomic_load_n(&ctx->lock.locked, __ATOMIC_ACQUIRE) &&
           !ctx->hold_reported) {
      if ((spins++ & 63u) == 63u) {
#if defined(__x86_64__) && !defined(HOST_TEST)
        extern void vm_arch_tlb_poll(void);
        vm_arch_tlb_poll();
#endif
      }
      if (timer_get_ms() - t0 >= EXT2W_HOLD_REPORT_MS) {
        ctx->hold_reported = 1;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[E2W] ext2_lock wait ");
        kl_i(&kl, (long)(timer_get_ms() - t0));
        kl_s(&kl, " ms: holder pid=");
        kl_i(&kl, (long)ctx->hold_pid);
        kl_s(&kl, " site=");
        const void *hs = ctx->hold_site;
        uint64_t hv = 0, wv = 0;
        memcpy(&hv, &hs, sizeof hs);
        memcpy(&wv, &site, sizeof site);
        kl_hex(&kl, (unsigned long)hv);
        kl_s(&kl, " held_ms=");
        kl_i(&kl, (long)(timer_get_ms() - ctx->hold_ms));
        kl_s(&kl, " waiter site=");
        kl_hex(&kl, (unsigned long)wv);
        kl_c(&kl, '\n');
        kl_emit(&kl);
      }
      __asm__ volatile("" ::: "memory");
    }
  }
  ylock_acquire(&ctx->lock);
  lock_note(ctx, site);
}

static void e2w_row(struct ext2_mount_ctx *ctx, const char *why) {
  static uint32_t nrows;
  if (nrows++ >= 16 && (nrows & 63) != 0) return;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[E2W] ");
  kl_s(&kl, why);
  kl_s(&kl, " commits=");
  kl_i(&kl, (long)ctx->fs.st_commits);
  kl_s(&kl, " timer=");
  kl_i(&kl, (long)ctx->ncommit_timer);
  kl_s(&kl, " sync=");
  kl_i(&kl, (long)ctx->ncommit_sync);
  kl_s(&kl, " closewb=");
  kl_i(&kl, (long)ctx->ncommit_close);
  kl_s(&kl, " press=");
  kl_i(&kl, (long)ctx->ncommit_press);
  kl_s(&kl, " midop=");
  kl_i(&kl, (long)ctx->fs.st_midop);
  kl_s(&kl, " evictwb=");
  kl_i(&kl, (long)ctx->fs.st_evict_wb);
  kl_s(&kl, " blk_w=");
  kl_i(&kl, (long)ctx->fs.st_dev_writes);
  kl_s(&kl, " blk_r=");
  kl_i(&kl, (long)ctx->fs.st_dev_reads);
  kl_s(&kl, " cmds=");
  kl_i(&kl, (long)ctx->fs.st_cmds);
  kl_s(&kl, " ra=");
  kl_i(&kl, (long)ctx->fs.st_ra);
  kl_s(&kl, " nopre=");
  kl_i(&kl, (long)ctx->fs.st_nopre);
  if (ctx->sy_n) {
    kl_s(&kl, " sync_n=");
    kl_i(&kl, (long)ctx->sy_n);
    kl_s(&kl, " kcyc/sync obj=");
    kl_i(&kl, (long)(ctx->sy_obj / ctx->sy_n / 1000));
    kl_s(&kl, " commit=");
    kl_i(&kl, (long)(ctx->sy_commit / ctx->sy_n / 1000));
    kl_s(&kl, " cmds/sync*10=");
    kl_i(&kl, (long)(ctx->sy_cmds * 10 / ctx->sy_n));
  }
  if (ctx->pw_n) {
    kl_s(&kl, " write_n=");
    kl_i(&kl, (long)ctx->pw_n);
    kl_s(&kl, " kcyc/write pf=");
    kl_i(&kl, (long)(ctx->pw_pf / ctx->pw_n / 1000));
    kl_s(&kl, " lock=");
    kl_i(&kl, (long)(ctx->pw_lock / ctx->pw_n / 1000));
    kl_s(&kl, " core=");
    kl_i(&kl, (long)(ctx->pw_core / ctx->pw_n / 1000));
    kl_s(&kl, " note=");
    kl_i(&kl, (long)(ctx->pw_note / ctx->pw_n / 1000));
    kl_s(&kl, " unlock=");
    kl_i(&kl, (long)(ctx->pw_unl / ctx->pw_n / 1000));
  }
  kl_c(&kl, '\n');
  kl_emit(&kl);
}

static int commit_locked(struct ext2_mount_ctx *ctx, uint64_t *counter) {
  if (!ext2_dirty(&ctx->fs)) return 0;
  int rc = ext2_flush(&ctx->fs);
  if (counter) (*counter)++;
  if (rc == 0 && !ext2_dirty(&ctx->fs)) ctx->dirty_since = 0;
  return rc;
}

static void flusher_guard_row(const char *why, long a, unsigned long b) {
  static int nrows;
  if (nrows >= 8) return;
  nrows++;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[E2W-KSTACK] ");
  kl_s(&kl, why);
  kl_s(&kl, " cpu=");
  kl_i(&kl, (long)get_cpuid());
  kl_s(&kl, " a=");
  kl_i(&kl, a);
  kl_s(&kl, " b=");
  kl_hex(&kl, b);
  kl_c(&kl, '\n');
  kl_emit(&kl);
}

static void flusher_guard_check(struct ext2_mount_ctx *ctx,
                                volatile uint64_t *g) {
  for (int i = 0; i < FG_WORDS; i++) {
    uint64_t want = 0xE2F1A5E000000000ull ^ (uint64_t)i;
    if (g[i] != want) {
      flusher_guard_row("flusher stack guard clobbered (word, found)", i, g[i]);
      g[i] = want;
    }
  }
  struct process *c = current_process();
  if (!c || c->pid != ctx->flusher_pid)
    flusher_guard_row("flusher code running on a CPU whose current pid is",
                      c ? c->pid : -1, (unsigned long)ctx->flusher_pid);
}

static void ext2v_reap_unlinked(struct ext2_mount_ctx *ctx, int force_shutdown);

static void flusher_task(void *arg) {
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)arg;
  __atomic_store_n(&ctx->fl_started, 1, __ATOMIC_RELEASE);
  int seen_other = 0;
  volatile uint64_t guard[FG_WORDS];
  for (int i = 0; i < FG_WORDS; i++)
    guard[i] = 0xE2F1A5E000000000ull ^ (uint64_t)i;

  for (;;) {
    if (__atomic_load_n(&ctx->stop_flusher, __ATOMIC_ACQUIRE)) {
      ctx_lock(ctx);
      (void)commit_locked(ctx, &ctx->ncommit_timer);
      __atomic_store_n(&ctx->flusher, 0, __ATOMIC_SEQ_CST);
      ylock_release(&ctx->lock);
      __atomic_store_n(&ctx->fl_exited, 1, __ATOMIC_RELEASE);
      kernel_exit();
      return;
    }
    int inside = __atomic_fetch_add(&ctx->fl_inside, 1, __ATOMIC_SEQ_CST);
    if (inside != 0)
      flusher_guard_row("flusher loop entered by a second CPU (copies inside)",
                        inside, (unsigned long)ctx->fl_last_cpu);
    ctx->fl_last_cpu = (int)get_cpuid();
    flusher_guard_check(ctx, guard);
    uint64_t now = timer_get_ms();
    uint64_t ds = ctx->dirty_since;
    if (ds && now - ds >= EXT2W_TIMER_MS) {
      ctx_lock(ctx);
      (void)commit_locked(ctx, &ctx->ncommit_timer);
      ylock_release(&ctx->lock);
    }
    int others = process_others_alive(ctx->flusher_pid);
    if (others) seen_other = 1;
    if (seen_other && !others) {
      if (__atomic_load_n(&ctx->nunlinked_inos, __ATOMIC_ACQUIRE) > 0)
        ext2v_reap_unlinked(ctx, 0);
      ctx_lock(ctx);
      if (!ext2_dirty(&ctx->fs)) {
        ctx->dirty_since = 0;
        __atomic_store_n(&ctx->flusher, 0, __ATOMIC_SEQ_CST);
        ylock_release(&ctx->lock);
        e2w_row(ctx, "flusher exit (nothing else alive, cache clean)");
        __atomic_fetch_sub(&ctx->fl_inside, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&ctx->fl_exited, 1, __ATOMIC_RELEASE);
        interrupts_disable();
        {
          struct process *cur = current_process();
          if (cur)
            __atomic_store_n(&cur->state, PROC_STATE_EXITED, __ATOMIC_SEQ_CST);
        }
        schedule(0, 0);
        kernel_exit();
        return;
      }
      (void)commit_locked(ctx, &ctx->ncommit_timer);
      ylock_release(&ctx->lock);
    }
    process_nap_ms(50);
    flusher_guard_check(ctx, guard);
    if (__atomic_load_n(&ctx->nunlinked_inos, __ATOMIC_ACQUIRE) > 0)
      ext2v_reap_unlinked(ctx, 0);
    __atomic_fetch_sub(&ctx->fl_inside, 1, __ATOMIC_SEQ_CST);
  }
}

static int flusher_start(struct ext2_mount_ctx *ctx) {
  int pid = process_create_kernel_nowait(flusher_task, ctx);
  if (pid > 0) {
    ctx->flusher_pid = pid;
    struct process *fp = process_get_pcb(pid);
    if (fp) {
      const char *nm = "ext2flush";
      int i = 0;
      for (; nm[i] && i < 31; i++) fp->name[i] = nm[i];
      fp->name[i] = 0;
    }
  }
  return pid;
}

static void ctx_unlock_flush(struct ext2_mount_ctx *ctx, int mutated) {
  (void)mutated;
  int spawn = 0;
  if (ext2_dirty(&ctx->fs)) {
    if (ctx->fs.ndirty > ctx->fs.cache_cap / 2)
      (void)commit_locked(ctx, &ctx->ncommit_press);
    if (ext2_dirty(&ctx->fs)) {
      if (!ctx->dirty_since) ctx->dirty_since = timer_get_ms();
#ifndef KERNEL_MODE_UNIT_TEST
      if (!ctx->flusher && !ctx->stop_flusher) {
        ctx->flusher = 1;
        spawn = 1;
      }
#endif
    }
  }
  ylock_release(&ctx->lock);
  if (spawn && flusher_start(ctx) < 0) {
    ctx_lock(ctx);
    (void)commit_locked(ctx, &ctx->ncommit_press);
    ctx->flusher = 0;
    ylock_release(&ctx->lock);
  }
}

static void ctx_unlock(struct ext2_mount_ctx *ctx) {
  ylock_release(&ctx->lock);
}

/* ---- path helpers ------------------------------------------------------ */

/* Build canonical absolute path from mountpoint + rel. */
static void ctx_make_abs(const struct ext2_mount_ctx *ctx, const char *rel,
                         char *abs_out, int cap) {
  if (ctx->mountpoint[0] == '/' && ctx->mountpoint[1] == '\0') {
    v_copy(abs_out, (rel && rel[0]) ? rel : "/", cap);
    return;
  }
  v_copy(abs_out, ctx->mountpoint, cap);
  if (!rel || !rel[0] || (rel[0] == '/' && rel[1] == '\0')) return;
  int pos = v_len(abs_out);
  if (rel[0] != '/' && pos < cap - 1) abs_out[pos++] = '/';
  for (int i = 0; rel[i] && pos < cap - 1; i++) abs_out[pos++] = rel[i];
  abs_out[pos] = '\0';
}

/* Resolve `rel` under ctx->lock.  Returns 0, -errno, or VFS_REDIRECT with
 * `redir` filled. */
static int ctx_resolve(struct ext2_mount_ctx *ctx, const char *rel, int follow,
                       struct ext2_res *r, char *redir, int redir_cap) {
  char abs[VFS_PATH_MAX];
  ctx_make_abs(ctx, rel, abs, sizeof abs);
  const char *mnt_arg =
      (ctx->mountpoint[0] == '/' && ctx->mountpoint[1] == '\0')
          ? ""
          : ctx->mountpoint;
  int rc = ext2_resolve(&ctx->fs, mnt_arg, abs, follow ? EXT2_RES_FOLLOW : 0, r);
  if (rc == EXT2_EXTERNAL) {
    if (redir && redir_cap > 0) v_copy(redir, r->path, redir_cap);
    return VFS_REDIRECT;
  }
  /* If a root ext2 mount followed a symlink into a submount (e.g. /EXT or /tmp),
     redirect to that submount cleanly.  Drop ctx->lock before acquiring
     vfs_mnt_lock so lock ordering (vfs_mnt_lock < ext2_lock) is preserved. */
  if (ctx->mnt && ctx->mountpoint[1] == '\0' && !v_eq(r->path, abs)) {
    char resolved[VFS_PATH_MAX];
    v_copy(resolved, r->path, sizeof resolved);
    ctx_unlock(ctx);
    struct vfs_mount *target_mnt = vfs_resolve_mount(resolved, 0);
    if (target_mnt && target_mnt != ctx->mnt) {
      if (redir && redir_cap > 0) v_copy(redir, resolved, redir_cap);
      ctx_lock(ctx);
      return VFS_REDIRECT;
    }
    ctx_lock(ctx);
    rc = ext2_resolve(&ctx->fs, mnt_arg, resolved,
                      follow ? EXT2_RES_FOLLOW : 0, r);
    if (rc == EXT2_EXTERNAL) {
      if (redir && redir_cap > 0) v_copy(redir, r->path, redir_cap);
      return VFS_REDIRECT;
    }
  }
  if (rc == 0) {
    extern struct process *current_process(void);
    extern int linux_ns_has_chroot(struct process *p) __attribute__((weak));
    extern int linux_ns_chroot_allows(struct process *p, const char *p_abs)
        __attribute__((weak));
    struct process *cp = current_process();
    if (cp && (cp->abi_flags & PROC_FLAG_LINUX_ABI) &&
        linux_ns_has_chroot && linux_ns_has_chroot(cp) &&
        linux_ns_chroot_allows && !linux_ns_chroot_allows(cp, r->path)) {
      return -ENOENT;
    }
  }
  return rc;
}

static uint32_t ext2v_open_refs_locked(const struct ext2_fs *fs, uint32_t ino) {
  for (uint32_t i = 0; i < fs->open_hi; i++) {
    if (fs->open[i].refs && fs->open[i].ino == ino)
      return fs->open[i].refs;
  }
  return 0;
}

static int ext2v_track_unlinked_locked(struct ext2_mount_ctx *ctx,
                                       uint32_t ino) {
  if (!ctx || ino == 0) return 0;
  for (int i = 0; i < ctx->nunlinked_inos; i++) {
    if (ctx->unlinked_inos[i] == ino) return 0;
  }
  if (ctx->nunlinked_inos >= EXT2V_UNLINKED_MAX) return 0;
  ctx->unlinked_inos[ctx->nunlinked_inos++] = ino;
  return 1;
}

static void ext2v_reap_unlinked(struct ext2_mount_ctx *ctx, int force_shutdown) {
  if (!ctx || !ctx->mounted || !ctx->mnt) return;
  if (__atomic_load_n(&ctx->nunlinked_inos, __ATOMIC_ACQUIRE) == 0) return;

  uint32_t mid =
      pcache_is_ready() ? pcache_mount_id(ctx->mnt) : PCACHE_DOM_NONE;
  uint32_t drop[EXT2V_UNLINKED_MAX];
  int ndrop = 0;

  ctx_lock(ctx);
  for (int i = 0; i < ctx->nunlinked_inos;) {
    uint32_t ino = ctx->unlinked_inos[i];
    if (ext2v_open_refs_locked(&ctx->fs, ino) == 1 &&
        (force_shutdown || !pcache_is_ready() ||
         !pcache_key_in_use(mid, (uint64_t)ino))) {
      if (ndrop < EXT2V_UNLINKED_MAX) drop[ndrop++] = ino;
      ctx->unlinked_inos[i] = ctx->unlinked_inos[--ctx->nunlinked_inos];
    } else {
      i++;
    }
  }
  ctx_unlock(ctx);

  if (ndrop == 0) return;
  if (pcache_is_ready()) {
    for (int i = 0; i < ndrop; i++)
      pcache_drop_key(mid, (uint64_t)drop[i], 1);
  }
  ctx_lock(ctx);
  int mutated = 0;
  for (int i = 0; i < ndrop; i++) {
    if (ext2_iput(&ctx->fs, drop[i]) == 0) mutated = 1;
  }
  ctx_unlock_flush(ctx, mutated);
}

static void ext2v_overlay_pcache_stat(struct vfs_mount *mnt, uint32_t ino,
                                      struct ext2_stat *es) {
  uint64_t pc_sz = 0;
  if (!pcache_is_ready())
    return;
  if (pcache_lookup_size(pcache_mount_id(mnt), (uint64_t)ino, &pc_sz) != 0)
    return;
  es->size = pc_sz;
  if (es->size > 0) {
    uint64_t bs = es->blksize ? (uint64_t)es->blksize : 4096u;
    uint64_t min_blk = ((es->size + bs - 1u) / bs) * (bs / 512u);
    if (es->blocks < min_blk)
      es->blocks = min_blk;
  }
}

static void stat_fill(const struct ext2_mount_ctx *ctx, struct k_stat *st,
                      const struct ext2_stat *es) {
  st->st_dev = ctx->dev_id;
  st->st_ino = es->ino;
  st->st_mode = es->mode;
  st->st_nlink = es->nlink ? es->nlink : 1;
  st->st_uid = es->uid;
  st->st_gid = es->gid;
  st->st_rdev = 0;
  st->st_size = (long)es->size;
  st->st_blksize = es->blksize;
  st->st_blocks = (long)es->blocks;
  st->st_atime = (long)(int32_t)es->atime;
  st->st_mtime = (long)(int32_t)es->mtime;
  st->st_ctime = (long)(int32_t)es->ctime;
}

/* ---- bounce buffer for user copies outside ctx->lock ------------------- */

struct kbounce {
  uint8_t *p;
  uint64_t phys;
  uint32_t cap, pages;
  uint8_t small[512];
};

static void kb_get(struct kbounce *kb, uint32_t want) {
  kb->phys = 0;
  kb->pages = 0;
  if (want <= sizeof kb->small) {
    kb->p = kb->small;
    kb->cap = sizeof kb->small;
    return;
  }
  if (want > EXT2V_BOUNCE_MAX) want = EXT2V_BOUNCE_MAX;
  uint32_t pages = (want + FRAME_SIZE - 1) / FRAME_SIZE;
  uint64_t ph = pages > 1 ? frame_alloc_contig((int)pages) : 0;
  if (!ph) {
    pages = 1;
    ph = frame_alloc();
  }
  if (!ph) {
    kb->p = kb->small;
    kb->cap = sizeof kb->small;
    return;
  }
  kb->phys = ph;
  kb->pages = pages;
  kb->p = (uint8_t *)phys_to_virt(ph);
  kb->cap = pages * FRAME_SIZE;
}

static void kb_put(struct kbounce *kb) {
  for (uint32_t i = 0; kb->phys && i < kb->pages; i++)
    frame_free(kb->phys + (uint64_t)i * FRAME_SIZE);
  kb->phys = 0;
}

static int io_ret(int64_t v) {
  if (v == -1 || v == -2) return -EIO;
  if (v > 0x7FFFFFFF) return 0x7FFFFFFF;
  return (int)v;
}

/* ---- vfs_fs_ops implementation ----------------------------------------- */

static void free_ext2_buffers(struct ext2_fs *fs) {
  for (uint32_t i = 0; i < fs->ncache; i++) {
    if (fs->cache[i].data) {
      frame_free(virt_to_phys(fs->cache[i].data));
      fs->cache[i].data = 0;
    }
    if (fs->cache[i].pre) {
      frame_free(virt_to_phys(fs->cache[i].pre));
      fs->cache[i].pre = 0;
    }
  }
  for (uint32_t i = 0; i < fs->npre_free; i++) {
    if (fs->prepool[i]) {
      frame_free(virt_to_phys(fs->prepool[i]));
      fs->prepool[i] = 0;
    }
  }
  for (uint32_t i = 0; i < fs->nscratch; i++) {
    if (fs->scratch[i]) {
      frame_free(virt_to_phys(fs->scratch[i]));
      fs->scratch[i] = 0;
    }
  }
}

static int arch_irqs_masked(void) {
#if defined(__aarch64__)
  uint64_t daif;
  __asm__ volatile("mrs %0, daif" : "=r"(daif));
  return (daif & (1ULL << 7)) != 0; /* DAIF.I */
#elif defined(__x86_64__)
  uint64_t rflags;
  __asm__ volatile("pushfq\n\tpop %0" : "=r"(rflags));
  return (rflags & (1ULL << 9)) == 0; /* RFLAGS.IF == 0 */
#else
  return 0;
#endif
}

static int ext2_vfs_unmount_ex(struct vfs_mount *mnt, int shutdown) {
  if (!mnt || !mnt->fs_data) return -EINVAL;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  if (!ctx->mounted) return -EINVAL;

  int no_wfi = shutdown || arch_irqs_masked() || lock_audit_in_irq() ||
               kernel_preempt_count() > 0;

  if (pcache_is_ready()) {
    uint32_t mid = pcache_mount_id(mnt);
    (void)pcache_sync_mount(mid);
    (void)pcache_invalidate_mount(mid, 1);
  }

  __atomic_store_n(&ctx->stop_flusher, 1, __ATOMIC_RELEASE);
  if (ctx->flusher_pid > 0) {
    struct process *cur = current_process();
    int is_self = (cur && cur->pid == ctx->flusher_pid);
    if (!is_self) {
      if (!__atomic_load_n(&ctx->fl_started, __ATOMIC_ACQUIRE)) {
        (void)process_kill(ctx->flusher_pid);
        __atomic_store_n(&ctx->flusher, 0, __ATOMIC_RELEASE);
      } else {
        uint64_t wait_ms = no_wfi ? 250u : 2000u;
        uint64_t deadline = timer_get_ms() + wait_ms;
        while (!__atomic_load_n(&ctx->fl_exited, __ATOMIC_ACQUIRE)) {
          struct process *fp = process_get_pcb(ctx->flusher_pid);
          if (!fp || fp->state == PROC_STATE_FREE ||
              fp->state == PROC_STATE_EXITED ||
              fp->state == PROC_STATE_THREAD_DONE) {
            break;
          }
          if (timer_get_ms() >= deadline) {
            (void)process_kill(ctx->flusher_pid);
            break;
          }
          if (no_wfi) {
            cpu_relax();
          } else {
            safe_wfi();
          }
        }
        __atomic_store_n(&ctx->flusher, 0, __ATOMIC_RELEASE);
      }
    }
  }

  ext2v_reap_unlinked(ctx, shutdown);

  ctx_lock(ctx);
  if (ctx->mounted) {
    (void)ext2_umount(&ctx->fs);
    ctx->mounted = 0;
  }
  ctx_unlock(ctx);

  if (g_ext2_ext_mnt == mnt) g_ext2_ext_mnt = 0;
  if (g_ext2_root_mnt == mnt) g_ext2_root_mnt = 0;
  mnt->fs_data = 0;
  if (mnt->active) (void)vfs_mount_unregister(mnt);

  if (!shutdown) {
    free_ext2_buffers(&ctx->fs);
    uint64_t pa = ctx->ctx_phys;
    uint32_t pages = ctx->ctx_pages;
    for (uint32_t i = 0; pa && i < pages; i++) {
      frame_free(pa + (uint64_t)i * FRAME_SIZE);
    }
  }
  return 0;
}

static int ext2_vfs_unmount(struct vfs_mount *mnt) {
  return ext2_vfs_unmount_ex(mnt, 0);
}

static void ext2v_stamp_owner_locked(struct ext2_fs *fs, uint32_t ino) {
  struct process *cp = current_process();
  if (!cp || !(cp->abi_flags & PROC_FLAG_LINUX_ABI)) return;
  struct linux_cred cr;
  if (linux_cred_get_snapshot(cp, &cr) != 0) return;
  if (cr.fsuid == 0 && cr.fsgid == 0) return;
  struct ext2_attr ea;
  ea.valid = EXT2_ATTR_UID | EXT2_ATTR_GID;
  ea.mode = 0;
  ea.uid = cr.fsuid;
  ea.gid = cr.fsgid;
  ea.atime = 0;
  ea.mtime = 0;
  (void)ext2_setattr(fs, ino, &ea);
}

static int ext2_vfs_open(struct vfs_mount *mnt, const char *rel, int flags,
                         int mode, struct file *f, char *redir, int redir_cap) {
  if (!mnt || !mnt->fs_data) return -ENODEV;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  int acc = flags & O_ACCMODE_;
  int wants_write = (acc == O_WRONLY_ || acc == O_RDWR_);
  struct ext2_res r;

  ctx_lock(ctx);
  int mutated = ctx->is_ext_obj ? ext2_obj_reap_locked() : 0;
  int rc = ctx_resolve(ctx, rel, !(flags & O_NOFOLLOW_), &r, redir, redir_cap);
  if (rc == VFS_REDIRECT) {
    if (mutated) (void)ext2_flush(&ctx->fs);
    ctx_unlock(ctx);
    return VFS_REDIRECT;
  }

  uint32_t ino = 0;
  uint16_t imode = 0;
  int created = 0;
  if (rc == -ENOENT && r.parent && (flags & O_CREAT_)) {
    if (ctx->fs.ro) {
      ctx_unlock(ctx);
      return -EROFS;
    }
    rc = ext2_create(&ctx->fs, r.parent, r.name, r.name_len,
                     (uint16_t)(mode & ~ext2v_umask() & 07777), &ino);
    if (rc == 0) ext2v_stamp_owner_locked(&ctx->fs, ino);
    mutated = 1;
    imode = EXT2_S_IFREG;
    if (rc == 0) {
      created = 1;
      if (r.path[0]) v_copy(f->path, r.path, VFS_PATH_MAX);
    }
  } else if (rc == 0) {
    if ((flags & O_CREAT_) && (flags & O_EXCL_)) rc = -EEXIST;
    ino = r.ino;
    imode = r.mode;
    v_copy(f->path, r.path, VFS_PATH_MAX);
  }

  if (rc == 0) {
    uint16_t fmt = imode & EXT2_S_IFMT;
    if (fmt == EXT2_S_IFLNK) {
      if ((flags & 0x200000 /* O_PATH */) && !(flags & O_DIRECTORY_)) {
        /* O_PATH | O_NOFOLLOW opens the symlink fd itself for fstat/readlinkat. */
      } else if ((flags & 0x200000) && (flags & O_DIRECTORY_)) {
        rc = -ENOTDIR;
      } else {
        rc = -ELOOP;
      }
    } else if (fmt == EXT2_S_IFDIR) {
      if (wants_write) rc = -EISDIR;
    } else if (flags & O_DIRECTORY_) {
      rc = -ENOTDIR;
    } else if (fmt != EXT2_S_IFREG) {
      if (!(flags & 0x200000 /* O_PATH */)) rc = -ENXIO;
    } else if (wants_write && ctx->fs.ro) {
      rc = -EROFS;
    }
  }

  if (rc == 0) rc = ext2_iget(&ctx->fs, ino);
  int trunc_done = 0;
  if (rc == 0 && (imode & EXT2_S_IFMT) == EXT2_S_IFREG && wants_write &&
      (flags & O_TRUNC_)) {
    uint64_t osz = 0;
    (void)ext2_file_size(&ctx->fs, ino, &osz);
    rc = ext2_truncate(&ctx->fs, ino, 0);
    mutated = 1;
    if (rc == 0) trunc_done = 1;
    if (rc == 0 && ctx->is_ext_obj && !pcache_is_ready())
      ext2_obj_note_truncate_locked(ino, osz, 0);
    if (rc) (void)ext2_iput(&ctx->fs, ino);
  }
  ctx_unlock_flush(ctx, mutated);
  if (rc) return rc;
  if (created && pcache_is_ready()) {
    pcache_drop_key(pcache_mount_id(mnt), (uint64_t)ino, 1);
  } else if (trunc_done && pcache_is_ready()) {
    struct vm_object *po = pcache_lookup(pcache_mount_id(mnt), (uint64_t)ino);
    if (po) {
      (void)pcache_truncate(po, 0);
      vm_object_unref(po);
    }
  }

  f->type = ((imode & EXT2_S_IFMT) == EXT2_S_IFDIR) ? FILE_TYPE_EXT2DIR
                                                    : FILE_TYPE_EXT2;
  f->ext2.ino = ino;
  f->ext2.cursor = 0;
  f->open_flags = (uint32_t)flags;
  f->vfs_mnt = mnt;
  if (created && f->path[0] == '/')
    vfs_notify_event(f->path, VFS_EV_CREATE, 0);
  else if (trunc_done && f->path[0] == '/')
    vfs_notify_event(f->path, VFS_EV_MODIFY, 0);
  if (__atomic_load_n(&ctx->nunlinked_inos, __ATOMIC_ACQUIRE) > 0)
    ext2v_reap_unlinked(ctx, 0);
  return 0;
}

static int ext2_vfs_close(struct vfs_mount *mnt, struct file *f) {
  if (!mnt || !mnt->fs_data) return 0;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  if (!ctx->mounted) return 0;
  uint32_t mid = pcache_is_ready() ? pcache_mount_id(mnt) : PCACHE_DOM_NONE;
  int drop_pcache = 0;
  int need_sync = 0;
  if (pcache_is_ready() && f->type == FILE_TYPE_EXT2) {
    ctx_lock(ctx);
    struct ext2_stat es;
    uint32_t orefs = ext2v_open_refs_locked(&ctx->fs, f->ext2.ino);
    int unlinked_last = (orefs == 1 &&
                         !pcache_key_in_use(mid, (uint64_t)f->ext2.ino) &&
                         (ext2_stat(&ctx->fs, f->ext2.ino, &es) != 0 ||
                          es.nlink == 0));
    ctx_unlock(ctx);
    if (unlinked_last)
      pcache_drop_key(mid, (uint64_t)f->ext2.ino, 1);
    else
      need_sync = 1;
  }
  if (need_sync) {
    struct vm_object *po =
        pcache_lookup(mid, (uint64_t)f->ext2.ino);
    if (po) {
      (void)pcache_sync(po);
      vm_object_unref(po);
    }
  }
  ctx_lock(ctx);
  if (ctx->is_ext_obj && !pcache_is_ready())
    (void)ext2_obj_writeback_locked(f->ext2.ino);
  int transferred_to_unlinked = 0;
  if (pcache_is_ready() && f->type == FILE_TYPE_EXT2) {
    struct ext2_stat es;
    uint32_t orefs = ext2v_open_refs_locked(&ctx->fs, f->ext2.ino);
    if (orefs == 1 && pcache_key_in_use(mid, (uint64_t)f->ext2.ino) &&
        ext2_stat(&ctx->fs, f->ext2.ino, &es) == 0 && es.nlink == 0) {
      transferred_to_unlinked = ext2v_track_unlinked_locked(ctx, f->ext2.ino);
    }
  }
  if (!transferred_to_unlinked)
    (void)ext2_iput(&ctx->fs, f->ext2.ino);
  if (pcache_is_ready() && f->type == FILE_TYPE_EXT2 &&
      !transferred_to_unlinked) {
    struct ext2_stat es;
    if (ext2v_open_refs_locked(&ctx->fs, f->ext2.ino) == 0 &&
        !pcache_key_in_use(mid, (uint64_t)f->ext2.ino) &&
        (ext2_stat(&ctx->fs, f->ext2.ino, &es) != 0 || es.nlink == 0)) {
      drop_pcache = 1;
    }
  }
  if (ctx->is_ext_obj && !pcache_is_ready()) (void)ext2_obj_reap_locked();
  int acc = f->open_flags & O_ACCMODE_;
  if (acc == O_WRONLY_ || acc == O_RDWR_) {
    if (ext2_writeback_early(&ctx->fs) > 0) ctx->ncommit_close++;
  }
  ctx_unlock_flush(ctx, 1);
  if (drop_pcache)
    pcache_drop_key(mid, (uint64_t)f->ext2.ino, 1);
  if (__atomic_load_n(&ctx->nunlinked_inos, __ATOMIC_ACQUIRE) > 0)
    ext2v_reap_unlinked(ctx, 0);
  return 0;
}

/* Flush and drop a cached file object when an operation extends beyond the
 * 4 GiB per-object page-cache ceiling (VM_OBJ_MAX_BYTES) so 64-bit ext4 I/O
 * proceeds coherently without -EFBIG or stale cache state. Consumes the
 * caller's reference on `po`. Returns 0 when the slot is clear, -EFBIG if a
 * live mapping still pins the object, or the sync error. */
static int ext2_pcache_evict_over_cap(struct vfs_mount *mnt, uint32_t ino,
                                      struct vm_object *po) {
  uint32_t mid = pcache_mount_id(mnt);
  for (int tries = 0; tries < 4; tries++) {
    int sret = pcache_sync(po);
    vm_object_unref(po);
    if (sret != 0)
      return sret;
    pcache_drop_key(mid, (uint64_t)ino, 0);
    struct vm_object *still = pcache_lookup(mid, (uint64_t)ino);
    if (!still)
      return 0;
    if (tries + 1 < 4 && pcache_dirty_count(still) > 0) {
      po = still;
      continue;
    }
    vm_object_unref(still);
    return -EFBIG;
  }
  return -EFBIG;
}

/* Re-check after on-disk size has crossed VM_OBJ_MAX_BYTES and flush/drop any
 * <= 4 GiB object that raced into pcache before the on-disk size updated. */
static void ext2_pcache_drain_over_cap(struct vfs_mount *mnt, uint32_t ino) {
  if (!pcache_is_ready() || !mnt)
    return;
  struct vm_object *po = pcache_lookup(pcache_mount_id(mnt), (uint64_t)ino);
  if (po)
    (void)ext2_pcache_evict_over_cap(mnt, ino, po);
}

static struct vm_object *ext2_pcache_get_obj(struct ext2_mount_ctx *ctx,
                                             struct vfs_mount *mnt,
                                             uint32_t ino) {
  uint32_t mid = pcache_mount_id(mnt);
  struct vm_object *po = pcache_lookup(mid, (uint64_t)ino);
  if (po)
    return po;
  uint64_t fsz = 0;
  ctx_lock(ctx);
  int rc = ext2_file_size(&ctx->fs, ino, &fsz);
  ctx_unlock(ctx);
  if (rc != 0 || fsz > VM_OBJ_MAX_BYTES)
    return 0;
  return pcache_get(mid, (uint64_t)ino, mnt, fsz, VM_OBJ_EXT2, 1);
}

static int ext2_vfs_read_at(struct ext2_mount_ctx *ctx, struct file *f,
                            void *buf, int size, int64_t *pos) {
  if ((f->open_flags & O_ACCMODE_) == O_WRONLY_) return -EBADF;
  if (f->type == FILE_TYPE_EXT2DIR) return -EISDIR;
  if (size <= 0) return 0;
  if (pcache_is_ready() && ctx->mnt) {
    uint64_t at = pos ? (uint64_t)*pos : f->ext2.cursor;
    int over_cap =
        (at > VM_OBJ_MAX_BYTES || (uint64_t)size > VM_OBJ_MAX_BYTES - at);
    struct vm_object *po =
        over_cap
            ? pcache_lookup(pcache_mount_id(ctx->mnt), (uint64_t)f->ext2.ino)
            : ext2_pcache_get_obj(ctx, ctx->mnt, f->ext2.ino);
    if (po) {
      int64_t r = pcache_read(po, at, buf, (uint64_t)size);
      if (r > 0) {
        if (pos) *pos += r;
        else f->ext2.cursor += (uint64_t)r;
      }
      vm_object_unref(po);
      return io_ret(r);
    }
  }
  struct kbounce kb;
  kb_get(&kb, (uint32_t)size);
  uint8_t *dst = (uint8_t *)buf;
  int64_t done = 0, r = 0;
  while (done < size) {
    uint32_t n = (uint32_t)(size - done) < kb.cap ? (uint32_t)(size - done) : kb.cap;
    ctx_lock(ctx);
    int wb = ctx->is_ext_obj ? ext2_obj_writeback_locked(f->ext2.ino) : 0;
    uint64_t at = pos ? (uint64_t)*pos : f->ext2.cursor;
    r = ext2_read(&ctx->fs, f->ext2.ino, at, kb.p, (uint64_t)n);
    if (r > 0) {
      if (pos) *pos += r;
      else f->ext2.cursor += (uint64_t)r;
    }
    ctx_unlock_flush(ctx, wb > 0);
    if (r <= 0) break;
    memcpy(dst + done, kb.p, (size_t)r);
    done += r;
    if ((uint64_t)r < n) break;
  }
  kb_put(&kb);
  if (done > 0) return io_ret(done);
  return io_ret(r);
}

static int ext2_vfs_read(struct vfs_mount *mnt, struct file *f, void *buf,
                         int size) {
  if (!mnt || !mnt->fs_data) return -EBADF;
  return ext2_vfs_read_at((struct ext2_mount_ctx *)mnt->fs_data, f, buf, size, 0);
}

static int ext2_vfs_pread(struct vfs_mount *mnt, struct file *f, void *buf,
                          int size, int64_t off) {
  if (!mnt || !mnt->fs_data) return -EBADF;
  if (off < 0) return -EINVAL;
  return ext2_vfs_read_at((struct ext2_mount_ctx *)mnt->fs_data, f, buf, size,
                          &off);
}

static int ext2_vfs_write_at(struct ext2_mount_ctx *ctx, struct file *f,
                             const void *buf, int size, int64_t *pos) {
  int acc = f->open_flags & O_ACCMODE_;
  if (acc != O_WRONLY_ && acc != O_RDWR_) return -EBADF;
  if (f->type == FILE_TYPE_EXT2DIR) return -EISDIR;
  if (ctx->fs.ro) return -EROFS;
  if (size <= 0) return 0;
  if (pcache_is_ready() && ctx->mnt) {
    int is_append = (f->open_flags & O_APPEND_) != 0;
    uint64_t off = pos ? (uint64_t)*pos : f->ext2.cursor;
    int over_cap = !is_append &&
                   (off > VM_OBJ_MAX_BYTES ||
                    (uint64_t)size > VM_OBJ_MAX_BYTES - off);
    struct vm_object *po =
        over_cap
            ? pcache_lookup(pcache_mount_id(ctx->mnt), (uint64_t)f->ext2.ino)
            : ext2_pcache_get_obj(ctx, ctx->mnt, f->ext2.ino);
    if (po) {
      if (is_append) {
        off = pcache_obj_size(po);
        over_cap = (off > VM_OBJ_MAX_BYTES ||
                    (uint64_t)size > VM_OBJ_MAX_BYTES - off);
      }
      if (over_cap) {
        int er = ext2_pcache_evict_over_cap(ctx->mnt, f->ext2.ino, po);
        if (er != 0)
          return er;
      } else {
        int64_t w = pcache_write(po, off, buf, (uint64_t)size);
        if (w > 0) {
          if (pos) *pos = (int64_t)(off + (uint64_t)w);
          else f->ext2.cursor = off + (uint64_t)w;
        }
        vm_object_unref(po);
        if (w > 0 && f->path[0] == '/')
          vfs_notify_event(f->path, VFS_EV_MODIFY, 0);
        return io_ret(w);
      }
    }
  }
  struct kbounce kb;
  kb_get(&kb, (uint32_t)size);
  const uint8_t *src = (const uint8_t *)buf;
  int64_t done = 0, w = 0;
  uint64_t max_end = 0;
  while (done < size) {
    uint32_t n = (uint32_t)(size - done) < kb.cap ? (uint32_t)(size - done) : kb.cap;
    uint64_t t0 = e2w_tsc();
    memcpy(kb.p, src + done, n);
    uint64_t t1 = e2w_tsc();
    ctx_lock(ctx);
    uint64_t t2 = e2w_tsc();
    uint64_t off = pos ? (uint64_t)*pos : f->ext2.cursor;
    uint64_t sz = 0;
    (void)ext2_file_size(&ctx->fs, f->ext2.ino, &sz);
    if (f->open_flags & O_APPEND_) off = sz;
    w = ext2_write(&ctx->fs, f->ext2.ino, off, kb.p, (uint64_t)n);
    uint64_t t3 = e2w_tsc();
    if (w > 0) {
      uint64_t end = off + (uint64_t)w;
      if (end > max_end) max_end = end;
      if (pos) *pos = (int64_t)end;
      else f->ext2.cursor = end;
      if (ctx->is_ext_obj)
        ext2_obj_note_write_locked(f->ext2.ino, off, (uint64_t)w, sz);
    }
    uint64_t t4 = e2w_tsc();
    ctx_unlock_flush(ctx, 1);
    uint64_t t5 = e2w_tsc();
    ctx->pw_n++;
    ctx->pw_pf += t1 - t0;
    ctx->pw_lock += t2 - t1;
    ctx->pw_core += t3 - t2;
    ctx->pw_note += t4 - t3;
    ctx->pw_unl += t5 - t4;
    if (w <= 0) break;
    done += w;
    if ((uint64_t)w < n) break;
  }
  kb_put(&kb);
  if (done > 0) {
    if (max_end > VM_OBJ_MAX_BYTES)
      ext2_pcache_drain_over_cap(ctx->mnt, f->ext2.ino);
    if (f->path[0] == '/') vfs_notify_event(f->path, VFS_EV_MODIFY, 0);
    return io_ret(done);
  }
  return io_ret(w);
}

static int ext2_vfs_write(struct vfs_mount *mnt, struct file *f,
                          const void *buf, int size) {
  if (!mnt || !mnt->fs_data) return -EBADF;
  return ext2_vfs_write_at((struct ext2_mount_ctx *)mnt->fs_data, f, buf, size,
                           0);
}

static int ext2_vfs_pwrite(struct vfs_mount *mnt, struct file *f,
                           const void *buf, int size, int64_t off) {
  if (!mnt || !mnt->fs_data) return -EBADF;
  if (off < 0) return -EINVAL;
  return ext2_vfs_write_at((struct ext2_mount_ctx *)mnt->fs_data, f, buf, size,
                           &off);
}

static int ext2_vfs_fstat(struct vfs_mount *mnt, struct file *f,
                          struct k_stat *st) {
  if (!mnt || !mnt->fs_data || !st) return -EBADF;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  struct ext2_stat es;
  ctx_lock(ctx);
  int rc = ext2_stat(&ctx->fs, f->ext2.ino, &es);
  ctx_unlock(ctx);
  if (rc) return rc;
  if (f->type == FILE_TYPE_EXT2)
    ext2v_overlay_pcache_stat(mnt, f->ext2.ino, &es);
  stat_fill(ctx, st, &es);
  return 0;
}

static int ext2_vfs_stat(struct vfs_mount *mnt, const char *rel, int follow,
                         struct k_stat *st, char *redir, int redir_cap) {
  if (!mnt || !mnt->fs_data || !st) return -ENODEV;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  struct ext2_res r;
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, rel, follow, &r, redir, redir_cap);
  struct ext2_stat es;
  if (rc == 0) rc = ext2_stat(&ctx->fs, r.ino, &es);
  ctx_unlock(ctx);
  if (rc) return rc;
  if ((es.mode & EXT2_S_IFMT) == EXT2_S_IFREG)
    ext2v_overlay_pcache_stat(mnt, r.ino, &es);
  stat_fill(ctx, st, &es);
  return 0;
}

static void sa_to_attr(const struct vfs_setattr *sa, struct ext2_attr *a) {
  a->valid = 0;
  a->mode = sa->mode;
  a->uid = sa->uid;
  a->gid = sa->gid;
  a->atime = sa->atime_sec;
  a->mtime = sa->mtime_sec;
  if (sa->valid & VFS_SA_MODE) a->valid |= EXT2_ATTR_MODE;
  if (sa->valid & VFS_SA_UID) a->valid |= EXT2_ATTR_UID;
  if (sa->valid & VFS_SA_GID) a->valid |= EXT2_ATTR_GID;
  if (sa->valid & VFS_SA_ATIME) a->valid |= EXT2_ATTR_ATIME;
  if (sa->valid & VFS_SA_MTIME) a->valid |= EXT2_ATTR_MTIME;
  if (sa->valid & VFS_SA_ATIME_NOW) a->valid |= EXT2_ATTR_ATIME_NOW;
  if (sa->valid & VFS_SA_MTIME_NOW) a->valid |= EXT2_ATTR_MTIME_NOW;
}

static int ext2_vfs_setattr(struct vfs_mount *mnt, const char *rel, int follow,
                            const struct vfs_setattr *sa, char *redir,
                            int redir_cap) {
  if (!mnt || !mnt->fs_data || !sa) return -EINVAL;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  struct ext2_attr a;
  sa_to_attr(sa, &a);
  struct ext2_res r;
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, rel, follow, &r, redir, redir_cap);
  int mutated = 0;
  int is_dir = 0;
  if (rc == 0) {
    is_dir = ((r.mode & EXT2_S_IFMT) == EXT2_S_IFDIR);
    rc = ext2_setattr(&ctx->fs, r.ino, &a);
    mutated = (a.valid != 0);
  }
  ctx_unlock_flush(ctx, mutated);
  if (rc == 0 && mutated && r.path[0] == '/')
    vfs_notify_event(r.path, VFS_EV_ATTRIB, is_dir);
  return rc;
}

static int ext2_vfs_fsetattr(struct vfs_mount *mnt, struct file *f,
                             const struct vfs_setattr *sa) {
  if (!mnt || !mnt->fs_data || !sa) return -EINVAL;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  struct ext2_attr a;
  sa_to_attr(sa, &a);
  ctx_lock(ctx);
  int rc = ext2_setattr(&ctx->fs, f->ext2.ino, &a);
  ctx_unlock_flush(ctx, a.valid != 0);
  if (rc == 0 && a.valid != 0 && f->path[0] == '/')
    vfs_notify_event(f->path, VFS_EV_ATTRIB, f->type == FILE_TYPE_EXT2DIR);
  return rc;
}

static int ext2_vfs_access(struct vfs_mount *mnt, const char *rel, int mode,
                           int follow, char *redir, int redir_cap) {
  if (!mnt || !mnt->fs_data) return -ENODEV;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  struct ext2_res r;
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, rel, follow, &r, redir, redir_cap);
  ctx_unlock(ctx);
  if (rc) return rc;
  if ((mode & 2) && ctx->fs.ro) return -EROFS;
  if ((mode & 1) && (r.mode & EXT2_S_IFMT) != EXT2_S_IFDIR &&
      !(r.mode & 0111))
    return -EACCES;
  return 0;
}

static int ext2_vfs_mkdir(struct vfs_mount *mnt, const char *rel, int mode,
                          char *redir, int redir_cap) {
  if (!mnt || !mnt->fs_data) return -ENODEV;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  struct ext2_res r;
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, rel, 0, &r, redir, redir_cap);
  int mutated = 0;
  if (rc == 0) {
    rc = -EEXIST;
  } else if (rc == -ENOENT && r.parent) {
    uint32_t ino;
    rc = ext2_mkdir(&ctx->fs, r.parent, r.name, r.name_len,
                    (uint16_t)(mode & ~ext2v_umask() & 07777), &ino);
    if (rc == 0) ext2v_stamp_owner_locked(&ctx->fs, ino);
    mutated = 1;
  }
  ctx_unlock_flush(ctx, mutated);
  if (rc == 0 && r.path[0] == '/')
    vfs_notify_event(r.path, VFS_EV_CREATE, 1);
  return rc;
}

static int ext2_vfs_mknod(struct vfs_mount *mnt, const char *rel, int mode,
                          char *redir, int redir_cap) {
  if (!mnt || !mnt->fs_data) return -ENODEV;
  if ((mode & 0170000) != K_S_IFIFO) return -EPERM;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  if (ctx->fs.ro) return -EROFS;
  struct ext2_res r;
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, rel, 0, &r, redir, redir_cap);
  int mutated = 0;
  if (rc == 0) {
    rc = -EEXIST;
  } else if (rc == -ENOENT && r.parent) {
    uint32_t ino = 0;
    rc = ext2_mknod(&ctx->fs, r.parent, r.name, r.name_len,
                    (uint16_t)(EXT2_S_IFIFO | (mode & ~ext2v_umask() & 07777)),
                    &ino);
    if (rc == 0) {
      ext2v_stamp_owner_locked(&ctx->fs, ino);
      mutated = 1;
    }
  }
  ctx_unlock_flush(ctx, mutated);
  if (rc == 0 && r.path[0] == '/')
    vfs_notify_event(r.path, VFS_EV_CREATE, 0);
  return rc;
}

static int ext2_vfs_rmdir(struct vfs_mount *mnt, const char *rel,
                          char *redir, int redir_cap) {
  if (!mnt || !mnt->fs_data) return -ENODEV;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  struct ext2_res r;
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, rel, 0, &r, redir, redir_cap);
  int mutated = 0;
  if (rc == 0) {
    if (r.name_len == 0)
      rc = -EBUSY;
    else {
      rc = ext2_rmdir(&ctx->fs, r.parent, r.name, r.name_len);
      mutated = 1;
    }
  }
  ctx_unlock_flush(ctx, mutated);
  if (rc == 0 && r.path[0] == '/')
    vfs_notify_event(r.path, VFS_EV_DELETE, 1);
  return rc;
}

static int ext2_vfs_unlink(struct vfs_mount *mnt, const char *rel,
                           char *redir, int redir_cap) {
  if (!mnt || !mnt->fs_data) return -ENODEV;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  if (__atomic_load_n(&ctx->nunlinked_inos, __ATOMIC_ACQUIRE) > 0)
    ext2v_reap_unlinked(ctx, 0);
  uint32_t mid = pcache_is_ready() ? pcache_mount_id(mnt) : PCACHE_DOM_NONE;
  struct ext2_res r;
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, rel, 0, &r, redir, redir_cap);
  int mutated = 0;
  uint32_t dead_ino = 0;
  int pinned_here = 0;
  if (rc == 0) {
    if (r.name_len == 0)
      rc = -EISDIR;
    else {
      dead_ino = r.ino;
      if (dead_ino && pcache_is_ready() &&
          pcache_key_in_use(mid, (uint64_t)dead_ino)) {
        if (ext2_iget(&ctx->fs, dead_ino) == 0) pinned_here = 1;
      }
      rc = ext2_unlink(&ctx->fs, r.parent, r.name, r.name_len);
      if (ctx->is_ext_obj && !pcache_is_ready()) (void)ext2_obj_reap_locked();
      mutated = 1;
    }
  }
  int drop_pcache = 0;
  if (pinned_here) {
    struct ext2_stat es;
    int keep_pin = (rc == 0 && ext2_stat(&ctx->fs, dead_ino, &es) == 0 &&
                    es.nlink == 0 && pcache_is_ready() &&
                    pcache_key_in_use(mid, (uint64_t)dead_ino));
    if (!keep_pin || !ext2v_track_unlinked_locked(ctx, dead_ino)) {
      (void)ext2_iput(&ctx->fs, dead_ino);
    }
  }
  if (rc == 0 && dead_ino && pcache_is_ready()) {
    struct ext2_stat es;
    if (ext2v_open_refs_locked(&ctx->fs, dead_ino) == 0 &&
        !pcache_key_in_use(mid, (uint64_t)dead_ino) &&
        (ext2_stat(&ctx->fs, dead_ino, &es) != 0 || es.nlink == 0)) {
      drop_pcache = 1;
    }
  }
  ctx_unlock_flush(ctx, mutated);
  if (drop_pcache)
    pcache_drop_key(mid, (uint64_t)dead_ino, 1);
  if (rc == 0 && r.path[0] == '/')
    vfs_notify_event(r.path, VFS_EV_DELETE, 0);
  return rc;
}

static int ext2_vfs_rename(struct vfs_mount *mnt, const char *old_rel,
                           const char *new_rel, int flags) {
  if (!mnt || !mnt->fs_data) return -ENODEV;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  if (__atomic_load_n(&ctx->nunlinked_inos, __ATOMIC_ACQUIRE) > 0)
    ext2v_reap_unlinked(ctx, 0);
  uint32_t mid = pcache_is_ready() ? pcache_mount_id(mnt) : PCACHE_DOM_NONE;
  struct ext2_res a, b;
  int is_dir = 0;
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, old_rel, 0, &a, 0, 0);
  uint32_t over_ino = 0;
  if (rc == 0) {
    is_dir = ((a.mode & EXT2_S_IFMT) == EXT2_S_IFDIR);
    int rb = ctx_resolve(ctx, new_rel, 0, &b, 0, 0);
    if (rb == VFS_REDIRECT)
      rc = -EXDEV;
    else if (rb != 0 && !(rb == -ENOENT && b.parent))
      rc = rb;
    else if (rb == 0 && (flags & 1))
      rc = -EEXIST;
    else if (a.name_len == 0 || b.name_len == 0)
      rc = -EBUSY;
    else if (rb == 0 && b.ino != a.ino)
      over_ino = b.ino;
  } else if (rc == VFS_REDIRECT) {
    rc = -EXDEV;
  }
  int mutated = 0;
  uint32_t drop_ino = 0;
  int pinned_here = 0;
  if (rc == 0) {
    if (over_ino && pcache_is_ready() &&
        pcache_key_in_use(mid, (uint64_t)over_ino)) {
      if (ext2_iget(&ctx->fs, over_ino) == 0) pinned_here = 1;
    }
    rc = ext2_rename(&ctx->fs, a.parent, a.name, a.name_len, b.parent, b.name,
                     b.name_len);
    mutated = 1;
    if (pinned_here) {
      struct ext2_stat es;
      int keep_pin = (rc == 0 && ext2_stat(&ctx->fs, over_ino, &es) == 0 &&
                      es.nlink == 0 && pcache_is_ready() &&
                      pcache_key_in_use(mid, (uint64_t)over_ino));
      if (!keep_pin || !ext2v_track_unlinked_locked(ctx, over_ino)) {
        (void)ext2_iput(&ctx->fs, over_ino);
      }
    }
    if (rc == 0 && over_ino && pcache_is_ready()) {
      struct ext2_stat es;
      if (ext2v_open_refs_locked(&ctx->fs, over_ino) == 0 &&
          !pcache_key_in_use(mid, (uint64_t)over_ino) &&
          (ext2_stat(&ctx->fs, over_ino, &es) != 0 || es.nlink == 0)) {
        drop_ino = over_ino;
      }
    }
  }
  ctx_unlock_flush(ctx, mutated);
  if (drop_ino)
    pcache_drop_key(mid, (uint64_t)drop_ino, 1);
  if (rc == 0 && a.path[0] == '/' && b.path[0] == '/')
    vfs_notify_rename(a.path, b.path, is_dir);
  return rc;
}

static int ext2_vfs_link(struct vfs_mount *mnt, const char *old_rel,
                         const char *new_rel) {
  if (!mnt || !mnt->fs_data) return -ENODEV;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  struct ext2_res a, b;
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, old_rel, 0, &a, 0, 0);
  if (rc == VFS_REDIRECT) rc = -EXDEV;
  if (rc == 0) {
    int rb = ctx_resolve(ctx, new_rel, 0, &b, 0, 0);
    if (rb == VFS_REDIRECT)
      rc = -EXDEV;
    else if (rb == 0)
      rc = -EEXIST;
    else if (!(rb == -ENOENT && b.parent))
      rc = rb;
  }
  int mutated = 0;
  if (rc == 0) {
    rc = ext2_link(&ctx->fs, a.ino, b.parent, b.name, b.name_len);
    mutated = 1;
  }
  ctx_unlock_flush(ctx, mutated);
  if (rc == 0 && b.path[0] == '/')
    vfs_notify_event(b.path, VFS_EV_CREATE, 0);
  return rc;
}

static int ext2_vfs_symlink(struct vfs_mount *mnt, const char *target,
                            const char *link_rel, char *redir, int redir_cap) {
  if (!mnt || !mnt->fs_data) return -ENODEV;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  int tl = v_len(target);
  struct ext2_res r;
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, link_rel, 0, &r, redir, redir_cap);
  int mutated = 0;
  if (rc == 0) {
    rc = -EEXIST;
  } else if (rc == -ENOENT && r.parent) {
    uint32_t ino;
    rc = ext2_symlink(&ctx->fs, r.parent, r.name, r.name_len, target, tl, &ino);
    if (rc == 0) ext2v_stamp_owner_locked(&ctx->fs, ino);
    mutated = 1;
  }
  ctx_unlock_flush(ctx, mutated);
  if (rc == 0 && r.path[0] == '/')
    vfs_notify_event(r.path, VFS_EV_CREATE, 0);
  return rc;
}

static int ext2_vfs_readlink(struct vfs_mount *mnt, const char *rel, char *buf,
                             int cap, int *len_out, char *redir,
                             int redir_cap) {
  if (!mnt || !mnt->fs_data || !len_out) return -EINVAL;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  *len_out = 0;
  struct ext2_res r;
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, rel, 0, &r, redir, redir_cap);
  if (rc == 0) {
    int n = ext2_readlink(&ctx->fs, r.ino, buf, cap);
    if (n < 0) rc = n;
    else *len_out = n;
  }
  ctx_unlock(ctx);
  return rc;
}

static int ext2_vfs_truncate(struct vfs_mount *mnt, const char *rel,
                             int64_t len, char *redir, int redir_cap) {
  if (!mnt || !mnt->fs_data) return -ENODEV;
  if (len < 0) return -EINVAL;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  if (ctx->fs.ro) return -EROFS;
  struct ext2_res r;
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, rel, 1, &r, redir, redir_cap);
  uint32_t tino = (rc == 0) ? r.ino : 0;
  if (rc == 0) {
    uint32_t ft = r.mode & EXT2_S_IFMT;
    if (ft == EXT2_S_IFDIR)
      rc = -EISDIR;
    else if (ft != EXT2_S_IFREG)
      rc = -EINVAL;
  }
  if (rc == 0 && (uint64_t)len > VM_OBJ_MAX_BYTES && tino &&
      pcache_is_ready()) {
    int grc = ext2_iget(&ctx->fs, tino);
    if (grc != 0) {
      ctx_unlock(ctx);
      return grc;
    }
    ctx_unlock(ctx);
    struct vm_object *po =
        pcache_lookup(pcache_mount_id(mnt), (uint64_t)tino);
    int er = 0;
    if (po)
      er = ext2_pcache_evict_over_cap(mnt, tino, po);
    ctx_lock(ctx);
    if (er == 0) {
      uint64_t osz = 0;
      (void)ext2_file_size(&ctx->fs, tino, &osz);
      rc = ext2_truncate(&ctx->fs, tino, (uint64_t)len);
      if (rc == 0 && ctx->is_ext_obj && !pcache_is_ready())
        ext2_obj_note_truncate_locked(tino, osz, (uint64_t)len);
    } else {
      rc = er;
    }
    (void)ext2_iput(&ctx->fs, tino);
    ctx_unlock_flush(ctx, rc == 0);
    if (rc == 0)
      ext2_pcache_drain_over_cap(mnt, tino);
    if (rc == 0 && r.path[0] == '/')
      vfs_notify_event(r.path, VFS_EV_MODIFY, 0);
    return rc;
  }
  int mutated = 0;
  uint64_t osz = 0;
  if (rc == 0) {
    (void)ext2_file_size(&ctx->fs, r.ino, &osz);
    rc = ext2_truncate(&ctx->fs, r.ino, (uint64_t)len);
    if (rc == 0 && ctx->is_ext_obj && !pcache_is_ready())
      ext2_obj_note_truncate_locked(r.ino, osz, (uint64_t)len);
    mutated = 1;
  }
  ctx_unlock_flush(ctx, mutated);
  if (rc == 0 && tino && pcache_is_ready() &&
      (uint64_t)len <= VM_OBJ_MAX_BYTES) {
    struct vm_object *po = pcache_lookup(pcache_mount_id(mnt), (uint64_t)tino);
    if (po) {
      (void)pcache_truncate(po, (uint64_t)len);
      vm_object_unref(po);
    }
  }
  if (rc == 0 && r.path[0] == '/') vfs_notify_event(r.path, VFS_EV_MODIFY, 0);
  return rc;
}

static int ext2_vfs_ftruncate(struct vfs_mount *mnt, struct file *f,
                              int64_t len) {
  if (!mnt || !mnt->fs_data) return -EBADF;
  if (f->type == FILE_TYPE_EXT2DIR) return -EISDIR;
  int acc = f->open_flags & O_ACCMODE_;
  if (acc != O_WRONLY_ && acc != O_RDWR_) return -EINVAL;
  if (len < 0) return -EINVAL;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  if (ctx->fs.ro) return -EROFS;
  if (pcache_is_ready()) {
    struct vm_object *po =
        pcache_lookup(pcache_mount_id(mnt), (uint64_t)f->ext2.ino);
    if (po) {
      if ((uint64_t)len > VM_OBJ_MAX_BYTES) {
        int er = ext2_pcache_evict_over_cap(mnt, f->ext2.ino, po);
        if (er != 0)
          return er;
      } else {
        (void)pcache_truncate(po, (uint64_t)len);
        vm_object_unref(po);
      }
    }
  }
  ctx_lock(ctx);
  uint64_t osz = 0;
  (void)ext2_file_size(&ctx->fs, f->ext2.ino, &osz);
  int rc = ext2_truncate(&ctx->fs, f->ext2.ino, (uint64_t)len);
  if (rc == 0 && ctx->is_ext_obj && !pcache_is_ready())
    ext2_obj_note_truncate_locked(f->ext2.ino, osz, (uint64_t)len);
  ctx_unlock_flush(ctx, 1);
  if (rc == 0 && (uint64_t)len > VM_OBJ_MAX_BYTES)
    ext2_pcache_drain_over_cap(mnt, f->ext2.ino);
  if (rc == 0 && f->path[0] == '/') vfs_notify_event(f->path, VFS_EV_MODIFY, 0);
  return rc;
}

static int ext2_vfs_fsync(struct vfs_mount *mnt, struct file *f) {
  if (!mnt || !mnt->fs_data) return 0;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  if (!ctx->mounted) return 0;
  int wrc = 0;
  if (pcache_is_ready()) {
    if (f && f->type == FILE_TYPE_EXT2) {
      struct vm_object *po =
          pcache_lookup(pcache_mount_id(mnt), (uint64_t)f->ext2.ino);
      if (po) {
        wrc = pcache_sync(po);
        vm_object_unref(po);
      }
    } else {
      wrc = pcache_sync_mount(pcache_mount_id(mnt));
    }
  }
  ctx_lock(ctx);
  if (ctx->is_ext_obj && !pcache_is_ready()) {
    (void)ext2_obj_writeback_locked(0);
    (void)ext2_obj_reap_locked();
  }
  int rc = ext2_dirty(&ctx->fs) ? ext2_flush_file(&ctx->fs) : 0;
  ctx->ncommit_sync++;
  if (!ext2_dirty(&ctx->fs)) ctx->dirty_since = 0;
  ctx_unlock_flush(ctx, 1);
  if (__atomic_load_n(&ctx->nunlinked_inos, __ATOMIC_ACQUIRE) > 0)
    ext2v_reap_unlinked(ctx, 0);
  return wrc ? wrc : rc;
}

static uint8_t ft_to_dt(uint8_t ft) {
  switch (ft) {
  case EXT2_FT_REG: return 8;
  case EXT2_FT_DIR: return 4;
  case EXT2_FT_SYMLINK: return 10;
  case EXT2_FT_CHR: return 2;
  case EXT2_FT_BLK: return 6;
  case EXT2_FT_FIFO: return 1;
  case EXT2_FT_SOCK: return 12;
  default: return 0;
  }
}

static int ext2_vfs_getdents64(struct vfs_mount *mnt, struct file *f,
                               void *ubuf, int bufsize) {
  if (!mnt || !mnt->fs_data) return -EBADF;
  if (f->type != FILE_TYPE_EXT2DIR) return -ENOTDIR;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  int used = 0;
  char name[EXT2_NAME_MAX + 1];
  struct kbounce kb;
  kb_get(&kb, bufsize > 0 ? (uint32_t)bufsize : 0);
  int cap = bufsize < (int)kb.cap ? bufsize : (int)kb.cap;
  uint8_t *out = kb.p;
  int err = 0;
  ctx_lock(ctx);
  for (;;) {
    uint64_t pos = f->ext2.cursor;
    uint32_t ino;
    uint8_t ft;
    int nl;
    int rc = ext2_readdir(&ctx->fs, f->ext2.ino, &pos, &ino, &ft, name, &nl);
    if (rc < 0) {
      if (!used) err = rc;
      break;
    }
    if (rc == 0) break;
    int reclen = (19 + nl + 1 + 7) & ~7;
    if (used + reclen > cap) {
      if (used == 0) err = -EINVAL;
      break;
    }
    uint8_t *pb = out + used;
    uint64_t d_ino = ino, d_off = pos;
    for (int k = 0; k < 8; k++) pb[k] = (uint8_t)(d_ino >> (k * 8));
    for (int k = 0; k < 8; k++) pb[8 + k] = (uint8_t)(d_off >> (k * 8));
    pb[16] = (uint8_t)(reclen & 0xFF);
    pb[17] = (uint8_t)((reclen >> 8) & 0xFF);
    pb[18] = ft_to_dt(ft);
    for (int k = 0; k < nl; k++) pb[19 + k] = (uint8_t)name[k];
    for (int k = 19 + nl; k < reclen; k++) pb[k] = 0;
    used += reclen;
    f->ext2.cursor = pos;
  }
  ctx_unlock(ctx);
  if (used > 0) memcpy(ubuf, out, (size_t)used);
  kb_put(&kb);
  return err ? err : used;
}

static int ext2_vfs_read_dir(struct vfs_mount *mnt, const char *rel, int index,
                             char *name, int ncap, uint8_t *attr,
                             uint32_t *size, char *redir, int redir_cap) {
  if (!mnt || !mnt->fs_data) return -ENODEV;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  struct ext2_res r;
  char nm[EXT2_NAME_MAX + 1];
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, rel, 1, &r, redir, redir_cap);
  if (rc) {
    ctx_unlock(ctx);
    return rc;
  }
  uint64_t pos = 0;
  int seen = 0;
  for (;;) {
    uint32_t ino;
    uint8_t ft;
    int nl;
    rc = ext2_readdir(&ctx->fs, r.ino, &pos, &ino, &ft, nm, &nl);
    if (rc <= 0) {
      ctx_unlock(ctx);
      return -1;
    }
    if ((nl == 1 && nm[0] == '.') ||
        (nl == 2 && nm[0] == '.' && nm[1] == '.'))
      continue;
    if (seen++ < index) continue;
    struct ext2_stat es;
    es.size = 0;
    (void)ext2_stat(&ctx->fs, ino, &es);
    ctx_unlock(ctx);
    v_copy(name, nm, ncap);
    if (attr) *attr = (ft == EXT2_FT_DIR) ? 0x10 : 0x20;
    if (size) *size = es.size > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)es.size;
    return 0;
  }
}

static int ext2_vfs_chdir(struct vfs_mount *mnt, const char *rel,
                          char *out_abs, int out_cap,
                          char *redir, int redir_cap) {
  if (!mnt || !mnt->fs_data) return -ENODEV;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  struct ext2_res r;
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, rel, 1, &r, redir, redir_cap);
  ctx_unlock(ctx);
  if (rc) return rc;
  if ((r.mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -ENOTDIR;
  if (v_len(r.path) >= out_cap) return -ENAMETOOLONG;
  v_copy(out_abs, r.path, out_cap);
  return 0;
}

static int ext2_vfs_statfs(struct vfs_mount *mnt, const char *rel,
                           struct vfs_statfs *out) {
  (void)rel;
  if (!mnt || !mnt->fs_data || !out) return -ENODEV;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  if (__atomic_load_n(&ctx->nunlinked_inos, __ATOMIC_ACQUIRE) > 0)
    ext2v_reap_unlinked(ctx, 0);
  struct ext2_statfs sf;
  ctx_lock(ctx);
  int rc = ext2_statfs(&ctx->fs, &sf);
  ctx_unlock(ctx);
  if (rc) return rc;
  out->f_type = EXT2_MAGIC;
  out->bsize = sf.bsize;
  out->blocks = sf.blocks;
  out->bfree = sf.bfree;
  out->bavail = sf.bavail;
  out->files = sf.files;
  out->ffree = sf.ffree;
  out->fsid = ctx->dev_id;
  out->namelen = sf.namelen;
  out->flags = ctx->fs.ro ? 1 : 0;
  return 0;
}

static int ext2_vfs_read_image(struct vfs_mount *mnt, const char *rel,
                               uint8_t **buf_out, uint32_t *size_out,
                               uint32_t *pages_out, uint32_t max,
                               char *redir, int redir_cap) {
  if (!mnt || !mnt->fs_data) return -ENODEV;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  struct ext2_res r;
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, rel, 1, &r, redir, redir_cap);
  if (rc) {
    ctx_unlock(ctx);
    return rc;
  }
  if ((r.mode & EXT2_S_IFMT) == EXT2_S_IFDIR) rc = -EISDIR;
  else if ((r.mode & EXT2_S_IFMT) != EXT2_S_IFREG) rc = -EACCES;
  else if (!(r.mode & 0111)) rc = -EACCES;
  uint64_t size = 0;
  if (rc == 0) rc = ext2_file_size(&ctx->fs, r.ino, &size);
  if (rc == 0 && (size == 0 || size > max)) rc = -ENOEXEC;
  uint64_t buf = 0;
  uint32_t pages = 0;
  if (rc == 0) {
    pages = (uint32_t)((size + FRAME_SIZE - 1) / FRAME_SIZE);
    buf = frame_alloc_contig((int)pages);
    if (!buf) rc = -ENOMEM;
  }
  if (rc == 0) {
    int64_t n = ext2_read(&ctx->fs, r.ino, 0, phys_to_virt(buf), size);
    if (n != (int64_t)size) rc = -EIO;
  }
  ctx_unlock(ctx);
  if (rc) {
    for (uint32_t i = 0; buf && i < pages; i++)
      frame_free(buf + (uint64_t)i * FRAME_SIZE);
    return rc;
  }
  *buf_out = (uint8_t *)phys_to_virt(buf);
  *size_out = (uint32_t)size;
  *pages_out = pages;
  return 0;
}

static int ext2_vfs_read_page(struct vfs_mount *mnt, struct vfs_vnode *vn,
                              uint64_t off, void *page_buf) {
  if (!mnt || !mnt->fs_data || !vn || !page_buf) return -EINVAL;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  ctx_lock(ctx);
  int64_t n = ext2_read(&ctx->fs, (uint32_t)vn->ino, off, page_buf, FRAME_SIZE);
  ctx_unlock(ctx);
  if (n < 0) return (int)n;
  uint8_t *p = (uint8_t *)page_buf;
  for (uint32_t i = (uint32_t)n; i < FRAME_SIZE; i++) p[i] = 0;
  return (int)n;
}

static int ext2_vfs_write_page(struct vfs_mount *mnt, struct vfs_vnode *vn,
                               uint64_t off, const void *page_buf) {
  if (!mnt || !mnt->fs_data || !vn || !page_buf) return -EINVAL;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  if (ctx->fs.ro) return -EROFS;
  if (vn->size <= off) return 0;
  uint64_t wlen = FRAME_SIZE;
  if (vn->size - off < wlen) wlen = vn->size - off;
  ctx_lock(ctx);
  int64_t n = ext2_write(&ctx->fs, (uint32_t)vn->ino, off, page_buf, wlen);
  ctx_unlock_flush(ctx, n > 0);
  if (n == -ENOENT) return 0; /* inode already deleted; discard stale writeback */
  return (int)n;
}

static struct vfs_fs_ops ext2_vfs_ops_rt;
static volatile int ext2_vfs_ops_ready;

static const struct vfs_fs_ops *ext2_get_vfs_ops(void) {
  if (!__atomic_load_n(&ext2_vfs_ops_ready, __ATOMIC_ACQUIRE)) {
    static volatile int init_lock;
    while (__atomic_exchange_n(&init_lock, 1, __ATOMIC_ACQUIRE)) {}
    if (!ext2_vfs_ops_ready) {
      ext2_vfs_ops_rt.unmount    = ext2_vfs_unmount;
      ext2_vfs_ops_rt.open       = ext2_vfs_open;
      ext2_vfs_ops_rt.close      = ext2_vfs_close;
      ext2_vfs_ops_rt.read       = ext2_vfs_read;
      ext2_vfs_ops_rt.write      = ext2_vfs_write;
      ext2_vfs_ops_rt.pread      = ext2_vfs_pread;
      ext2_vfs_ops_rt.pwrite     = ext2_vfs_pwrite;
      ext2_vfs_ops_rt.stat       = ext2_vfs_stat;
      ext2_vfs_ops_rt.fstat      = ext2_vfs_fstat;
      ext2_vfs_ops_rt.setattr    = ext2_vfs_setattr;
      ext2_vfs_ops_rt.fsetattr   = ext2_vfs_fsetattr;
      ext2_vfs_ops_rt.access     = ext2_vfs_access;
      ext2_vfs_ops_rt.mkdir      = ext2_vfs_mkdir;
      ext2_vfs_ops_rt.mknod      = ext2_vfs_mknod;
      ext2_vfs_ops_rt.rmdir      = ext2_vfs_rmdir;
      ext2_vfs_ops_rt.unlink     = ext2_vfs_unlink;
      ext2_vfs_ops_rt.rename     = ext2_vfs_rename;
      ext2_vfs_ops_rt.link       = ext2_vfs_link;
      ext2_vfs_ops_rt.symlink    = ext2_vfs_symlink;
      ext2_vfs_ops_rt.readlink   = ext2_vfs_readlink;
      ext2_vfs_ops_rt.truncate   = ext2_vfs_truncate;
      ext2_vfs_ops_rt.ftruncate  = ext2_vfs_ftruncate;
      ext2_vfs_ops_rt.fsync      = ext2_vfs_fsync;
      ext2_vfs_ops_rt.getdents64 = ext2_vfs_getdents64;
      ext2_vfs_ops_rt.read_dir   = ext2_vfs_read_dir;
      ext2_vfs_ops_rt.chdir      = ext2_vfs_chdir;
      ext2_vfs_ops_rt.statfs     = ext2_vfs_statfs;
      ext2_vfs_ops_rt.read_image = ext2_vfs_read_image;
      ext2_vfs_ops_rt.read_page  = ext2_vfs_read_page;
      ext2_vfs_ops_rt.write_page = ext2_vfs_write_page;
      __atomic_store_n(&ext2_vfs_ops_ready, 1, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&init_lock, 0, __ATOMIC_RELEASE);
  }
  return &ext2_vfs_ops_rt;
}

/* ---- multi-instance mount entry point ---------------------------------- */

struct vfs_mount *ext2v_mount_dev(const char *mountpoint, const char *source,
                                  const struct ext2_dev *dev, int force_ro,
                                  uint32_t cache_cap, int start_flusher) {
  if (!mountpoint || mountpoint[0] != '/' || !dev) return 0;

  uint32_t pages =
      (uint32_t)((sizeof(struct ext2_mount_ctx) + FRAME_SIZE - 1) / FRAME_SIZE);
  uint64_t pa = frame_alloc_contig((int)pages);
  if (!pa) return 0;

  volatile uint8_t *zp = (volatile uint8_t *)phys_to_virt(pa);
  for (uint64_t i = 0; i < (uint64_t)pages * FRAME_SIZE; i++) zp[i] = 0;

  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)phys_to_virt(pa);
  ctx->ctx_phys = pa;
  ctx->ctx_pages = pages;
  ctx->flusher_pid = -1;
  ctx->fl_last_cpu = -1;
  v_copy(ctx->mountpoint, mountpoint, sizeof ctx->mountpoint);
  int mlen = v_len(ctx->mountpoint);
  while (mlen > 1 && ctx->mountpoint[mlen - 1] == '/')
    ctx->mountpoint[--mlen] = '\0';

  ylock_init(&ctx->lock);
  lock_register(&ctx->lock, "ext2_lock", LOCK_RANK_FAT, LOCK_CLASS_PROCESS);

  ctx->fs.now = dd_now;
  ctx->fs.alloc_buf = dd_alloc;
  ctx->fs.cache_cap = cache_cap ? cache_cap : 4096;

  ctx_lock(ctx);
  int rc = ext2_mount(&ctx->fs, dev, force_ro);
  char desc[160];
  desc[0] = '\0';
  if (rc == 0) ext2_describe(&ctx->fs, desc, sizeof desc);
  ctx_unlock(ctx);

  if (rc != 0) {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[EXT2] disk present for ");
    kl_s(&kl, ctx->mountpoint);
    kl_s(&kl, " but NOT mounted: rc=");
    kl_i(&kl, rc);
    kl_s(&kl, rc == -ENOTSUP ? " (unsupported INCOMPAT feature)"
                             : " (not an acceptable ext2 superblock)");
    kl_c(&kl, '\n');
    kl_emit(&kl);
    free_ext2_buffers(&ctx->fs);
    for (uint32_t i = 0; i < pages; i++)
      frame_free(pa + (uint64_t)i * FRAME_SIZE);
    return 0;
  }

  struct vfs_mount *mnt = vfs_mount_register(
      VFS_FS_EXT2, ctx->mountpoint, source ? source : "ext2",
      ctx->fs.ro ? VFS_MNT_RO : 0u, ext2_get_vfs_ops(), ctx);
  if (!mnt) {
    ctx_lock(ctx);
    (void)ext2_umount(&ctx->fs);
    ctx_unlock(ctx);
    free_ext2_buffers(&ctx->fs);
    for (uint32_t i = 0; i < pages; i++)
      frame_free(pa + (uint64_t)i * FRAME_SIZE);
    return 0;
  }

  ctx->mnt = mnt;
  ctx->mounted = 1;
  ctx->is_ext_obj = v_eq(ctx->mountpoint, EXT2V_MNT);
  ctx->dev_id = ctx->is_ext_obj ? K_DEV_EXT2
                                : (K_DEV_EXT2 + (uint32_t)mnt->id);

  if (start_flusher) {
    ctx->flusher = 1;
    if (flusher_start(ctx) < 0) ctx->flusher = 0;
  }

  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[EXT2] mounted ");
  kl_s(&kl, ctx->mountpoint);
  kl_c(&kl, ' ');
  kl_s(&kl, desc);
  kl_c(&kl, '\n');
  kl_emit(&kl);
  return mnt;
}

struct vfs_mount *ext2v_ext_mount(void) {
  return g_ext2_ext_mnt;
}

struct vfs_mount *ext2v_root_mount(void) {
  return g_ext2_root_mnt;
}

struct fsck_part_ctx {
  uint64_t lba;
  uint64_t nsecs;
};

static int fsck_part_read(void *ctx, uint64_t sector, void *buf, uint32_t n) {
  const struct fsck_part_ctx *pc = (const struct fsck_part_ctx *)ctx;
  return virtio_blk_read_part(pc->lba, pc->nsecs, sector, buf, n);
}

static int fsck_part_write(void *ctx, uint64_t sector, const void *buf, uint32_t n) {
  const struct fsck_part_ctx *pc = (const struct fsck_part_ctx *)ctx;
  return virtio_blk_write_part(pc->lba, pc->nsecs, sector, buf, n);
}

#define FSCK_ALLOC_MAGIC 0x4653434B414C4C4FULL
struct fsck_alloc_hdr {
  uint64_t magic;
  uint32_t pages;
  uint32_t pad;
};
_Static_assert(sizeof(struct fsck_alloc_hdr) == 16,
               "fsck_alloc_hdr must be 16 bytes so 4080B fits in 1 frame");

static void *fsck_frame_alloc(size_t sz) {
  size_t total = sz + sizeof(struct fsck_alloc_hdr);
  if (total < sz || total > (size_t)-1 - (FRAME_SIZE - 1u)) return 0;
  uint32_t pages = (uint32_t)((total + FRAME_SIZE - 1u) / FRAME_SIZE);
  if (pages == 0) pages = 1;
  uint64_t pa = (pages == 1u) ? frame_alloc() : frame_alloc_contig((int)pages);
  if (!pa) return 0;
  struct fsck_alloc_hdr *h = (struct fsck_alloc_hdr *)phys_to_virt(pa);
  h->magic = FSCK_ALLOC_MAGIC;
  h->pages = pages;
  h->pad = 0;
  return (void *)(h + 1);
}

static void fsck_frame_free(void *ptr) {
  if (!ptr) return;
  struct fsck_alloc_hdr *h = ((struct fsck_alloc_hdr *)ptr) - 1;
  if (h->magic != FSCK_ALLOC_MAGIC || h->pages == 0) return;
  uint32_t pages = h->pages;
  h->magic = 0;
  uint64_t pa = virt_to_phys((void *)h);
  for (uint32_t i = 0; i < pages; i++) {
    frame_free(pa + (uint64_t)i * FRAME_SIZE);
  }
}

static void fsck_klog(const char *msg) {
  if (!msg || !msg[0]) return;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, msg);
  int n = v_len(msg);
  if (n > 0 && msg[n - 1] != '\n') kl_c(&kl, '\n');
  kl_emit(&kl);
}

static void kl_u64(struct kline *k, uint64_t u) {
  char t[24];
  int i = 0;
  if (u == 0) t[i++] = '0';
  while (u > 0 && i < 23) {
    t[i++] = (char)('0' + (u % 10u));
    u /= 10u;
  }
  while (i > 0) kl_c(k, t[--i]);
}

int ext2v_boot_fsck_root(uint64_t part_lba, uint64_t part_nsecs) {
  struct fsck_part_ctx pctx;
  pctx.lba = part_lba;
  pctx.nsecs = part_nsecs;

  struct ext2_dev dev;
  dev.ctx = &pctx;
  dev.read = fsck_part_read;
  dev.write = fsck_part_write;
  dev.rwv = 0;
  dev.nsectors = part_nsecs;

  struct ext4_fsck_opts opts;
  opts.check_only = 0;
  opts.preen = 1;
  opts.force = 0;
  opts.verbose = 0;
  opts.replay_journal = 1;

  struct ext4_fsck_stats st;
  volatile uint8_t *zp = (volatile uint8_t *)&st;
  for (unsigned i = 0; i < sizeof st; i++) zp[i] = 0;

  int rc = ext4_fsck_run(&dev, &opts, fsck_frame_alloc, fsck_frame_free,
                         fsck_klog, &st);

  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[FSCK] / (");
  kl_s(&kl, st.is_ext4 ? "ext4" : "ext2");
  kl_s(&kl, "): ");
  if (rc == EXT4_FSCK_OK) {
    kl_s(&kl, "clean");
  } else if (rc == EXT4_FSCK_FIXED) {
    kl_s(&kl, "repaired");
  } else if (rc == EXT4_FSCK_UNFIXED) {
    kl_s(&kl, "unfixed errors");
  } else {
    kl_s(&kl, "error rc=");
    kl_i(&kl, rc);
  }
  kl_s(&kl, ", ");
  kl_u64(&kl, st.inodes_used);
  kl_c(&kl, '/');
  kl_u64(&kl, st.inodes_total);
  kl_s(&kl, " inodes, ");
  kl_u64(&kl, st.blocks_used);
  kl_c(&kl, '/');
  kl_u64(&kl, st.blocks_total);
  kl_s(&kl, " blocks");
  if (st.txns_replayed > 0) {
    kl_s(&kl, ", replayed=");
    kl_u64(&kl, st.txns_replayed);
  }
  if (st.issues_fixed > 0) {
    kl_s(&kl, ", fixed=");
    kl_u64(&kl, st.issues_fixed);
  }
  if (st.issues_unfixed > 0) {
    kl_s(&kl, ", unfixed=");
    kl_u64(&kl, st.issues_unfixed);
  }
  if (st.used_backup_sb) {
    kl_s(&kl, ", backup_sb=1");
  }
  kl_c(&kl, '\n');
  kl_emit(&kl);
  return rc;
}

int ext2v_root_info(int *is_ext4, int *is_ro, uint16_t *sb_magic) {
  if (!g_ext2_root_mnt || !g_ext2_root_mnt->fs_data) return -ENODEV;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)g_ext2_root_mnt->fs_data;
  if (!ctx->mounted) return -ENODEV;
  ctx_lock(ctx);
  if (is_ext4) *is_ext4 = ctx->fs.is_ext4;
  if (is_ro) *is_ro = ctx->fs.ro;
  if (sb_magic) {
    *sb_magic = (uint16_t)ctx->fs.sb_raw[56] |
                ((uint16_t)ctx->fs.sb_raw[57] << 8);
  }
  ctx_unlock(ctx);
  return 0;
}

int ext2v_part_sb_info(uint64_t part_lba, uint64_t part_nsecs,
                       int *is_ext4_out, uint16_t *s_errors_out) {
  uint8_t sb[1024];
  if (virtio_blk_read_part(part_lba, part_nsecs, 2, sb, 2) != 0)
    return -1;
  uint16_t magic = (uint16_t)sb[56] | ((uint16_t)sb[57] << 8);
  if (magic != EXT2_MAGIC)
    return -1;
  if (is_ext4_out)
    *is_ext4_out = part_is_ext4_sb(sb);
  if (s_errors_out)
    *s_errors_out = (uint16_t)sb[60] | ((uint16_t)sb[61] << 8);
  return 0;
}

static volatile int g_ext2v_shutdown_state = 0; /* 0=idle, 1=running, 2=done */
static volatile int g_ext2v_shutdown_cpu = -1;

void ext2v_shutdown_all(void) {
  int expected = 0;
  if (!__atomic_compare_exchange_n(&g_ext2v_shutdown_state, &expected, 1, 0,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    if (expected == 2 ||
        __atomic_load_n(&g_ext2v_shutdown_cpu, __ATOMIC_ACQUIRE) ==
            (int)get_cpuid()) {
      return;
    }
    uint64_t deadline = timer_get_ms() + 5000u;
    while (__atomic_load_n(&g_ext2v_shutdown_state, __ATOMIC_ACQUIRE) != 2) {
      if (timer_get_ms() >= deadline) break;
      cpu_relax();
    }
    return;
  }
  __atomic_store_n(&g_ext2v_shutdown_cpu, (int)get_cpuid(), __ATOMIC_RELEASE);

  struct vfs_mount *list[VFS_MAX_MOUNTS];
  int n = 0;
  for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
    struct vfs_mount *m = vfs_mount_at(i);
    if (!m || !m->active || m->type != VFS_FS_EXT2) continue;
    if (m == g_ext2_root_mnt) continue;
    list[n++] = m;
  }
  for (int i = 0; i < n; i++) {
    (void)ext2_vfs_unmount_ex(list[i], 1);
  }
  if (g_ext2_ext_mnt) {
    (void)ext2_vfs_unmount_ex(g_ext2_ext_mnt, 1);
  }
  if (g_ext2_root_mnt) {
    (void)ext2_vfs_unmount_ex(g_ext2_root_mnt, 1);
  }

  __atomic_store_n(&g_ext2v_shutdown_cpu, -1, __ATOMIC_RELEASE);
  __atomic_store_n(&g_ext2v_shutdown_state, 2, __ATOMIC_RELEASE);
}

static struct vfs_mount *ext2v_init_root_opts(uint64_t part_lba,
                                              uint64_t part_nsecs,
                                              int force_ro) {
  if (g_ext2_root_mnt) return g_ext2_root_mnt;
  g_root_part.lba = part_lba;
  g_root_part.nsecs = part_nsecs;
  struct ext2_dev dev;
  dev.ctx = 0;
  dev.read = root_part_read;
  dev.write = root_part_write;
  dev.rwv = root_part_rwv;
  dev.nsectors = part_nsecs;
#ifdef KERNEL_MODE_UNIT_TEST
  int flusher = 0;
#else
  int flusher = force_ro ? 0 : 1;
#endif
  g_ext2_root_mnt = ext2v_mount_dev("/", "disk0p2", &dev, force_ro ? 1 : 0,
                                    4096, flusher);
  return g_ext2_root_mnt;
}

struct vfs_mount *ext2v_init_root(uint64_t part_lba, uint64_t part_nsecs) {
  return ext2v_init_root_opts(part_lba, part_nsecs, 0);
}

struct vfs_mount *ext2v_init_root_ro(uint64_t part_lba, uint64_t part_nsecs) {
  return ext2v_init_root_opts(part_lba, part_nsecs, 1);
}

/* ---- /EXT compatibility shims ------------------------------------------ */

static struct ext2_mount_ctx *ext_ctx(void) {
  return g_ext2_ext_mnt ? (struct ext2_mount_ctx *)g_ext2_ext_mnt->fs_data : 0;
}

static const char *ext_rel(const char *abs) {
  if (!abs) return "/";
  const char *rel = 0;
  if (g_ext2_ext_mnt && vfs_rel_from_mount(g_ext2_ext_mnt, abs, &rel) == 0)
    return rel;
  return abs;
}

void ext2v_lock(void) {
  struct ext2_mount_ctx *ctx = ext_ctx();
  if (ctx) ctx_lock(ctx);
}

void ext2v_unlock(int flush) {
  struct ext2_mount_ctx *ctx = ext_ctx();
  if (ctx) ctx_unlock_flush(ctx, flush);
}

struct ext2_fs *ext2v_fs(void) {
  struct ext2_mount_ctx *ctx = ext_ctx();
  return ctx ? &ctx->fs : 0;
}

void ext2v_init(void) {
  if (g_ext2_ext_mnt || !blk_data_present()) return;
  struct ext2_dev dev;
  dev.ctx = 0;
  dev.read = dd_read;
  dev.write = dd_write;
  dev.rwv = dd_rwv;
  dev.nsectors = blk_data_sectors();
  (void)vfs_mkdir(EXT2V_MNT);
#ifdef KERNEL_MODE_UNIT_TEST
  int flusher = 0;
#else
  int flusher = 1;
#endif
  g_ext2_ext_mnt = ext2v_mount_dev(EXT2V_MNT, "blk_data", &dev, 0, 4096, flusher);
}

int ext2v_mounted(void) {
  struct ext2_mount_ctx *ctx = ext_ctx();
  return ctx ? ctx->mounted : 0;
}

int ext2v_readonly(void) {
  struct ext2_mount_ctx *ctx = ext_ctx();
  return (ctx && ctx->mounted) ? ctx->fs.ro : 1;
}

int ext2v_owns(const char *abs) {
  struct ext2_mount_ctx *ctx = ext_ctx();
  if (!ctx || !ctx->mounted || !abs) return 0;
  const char *m = ctx->mountpoint;
  int i = 0;
  while (m[i]) {
    if (abs[i] != m[i]) return 0;
    i++;
  }
  return abs[i] == '\0' || abs[i] == '/';
}

int ext2v_open(char *abs, int flags, int mode, struct file *f) {
  if (!g_ext2_ext_mnt || !abs || !f) return -ENODEV;
  const char *rel = ext_rel(abs);
  char redir[VFS_PATH_MAX];
  redir[0] = '\0';
  v_copy(f->path, abs, VFS_PATH_MAX);
  int rc = ext2_vfs_open(g_ext2_ext_mnt, rel, flags, mode, f, redir,
                         sizeof redir);
  if (rc == VFS_REDIRECT) {
    v_copy(abs, redir, VFS_PATH_MAX);
    return EXT2_EXTERNAL;
  }
  if (rc == 0) {
    v_copy(abs, f->path, VFS_PATH_MAX);
    if (flags & (O_CREAT_ | O_TRUNC_))
      vfs_dcache_invalidate_path(g_ext2_ext_mnt, rel);
  }
  return rc;
}

void ext2v_close(struct file *f) {
  struct vfs_mount *m = (f && f->vfs_mnt) ? f->vfs_mnt : g_ext2_ext_mnt;
  if (m) (void)ext2_vfs_close(m, f);
}

int ext2v_read(struct file *f, void *buf, int size) {
  struct vfs_mount *m = (f && f->vfs_mnt) ? f->vfs_mnt : g_ext2_ext_mnt;
  return ext2_vfs_read(m, f, buf, size);
}

int ext2v_pread(struct file *f, void *buf, int size, int64_t off) {
  struct vfs_mount *m = (f && f->vfs_mnt) ? f->vfs_mnt : g_ext2_ext_mnt;
  return ext2_vfs_pread(m, f, buf, size, off);
}

int ext2v_write(struct file *f, const void *buf, int size) {
  struct vfs_mount *m = (f && f->vfs_mnt) ? f->vfs_mnt : g_ext2_ext_mnt;
  int r = ext2_vfs_write(m, f, buf, size);
  if (r > 0 && m) vfs_dcache_invalidate_file(m, f->path);
  return r;
}

int ext2v_pwrite(struct file *f, const void *buf, int size, int64_t off) {
  struct vfs_mount *m = (f && f->vfs_mnt) ? f->vfs_mnt : g_ext2_ext_mnt;
  int r = ext2_vfs_pwrite(m, f, buf, size, off);
  if (r > 0 && m) vfs_dcache_invalidate_file(m, f->path);
  return r;
}

int ext2v_mnt_file_size(struct vfs_mount *mnt, uint32_t ino, uint64_t *sz) {
  if (!mnt || !mnt->fs_data || !sz) return -ENODEV;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  ctx_lock(ctx);
  int rc = ext2_file_size(&ctx->fs, ino, sz);
  ctx_unlock(ctx);
  return rc;
}

int64_t ext2v_size(struct file *f) {
  struct vfs_mount *m = (f && f->vfs_mnt) ? f->vfs_mnt : g_ext2_ext_mnt;
  if (!m || !m->fs_data) return -ENODEV;
  if (f->type == FILE_TYPE_EXT2DIR) return 0;
  uint64_t pc_sz = 0;
  if (pcache_is_ready() &&
      pcache_lookup_size(pcache_mount_id(m), (uint64_t)f->ext2.ino, &pc_sz) == 0) {
    return (int64_t)pc_sz;
  }
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)m->fs_data;
  uint64_t sz = 0;
  ctx_lock(ctx);
  int rc = ext2_file_size(&ctx->fs, f->ext2.ino, &sz);
  ctx_unlock(ctx);
  return rc ? rc : (int64_t)sz;
}

int ext2v_ftruncate(struct file *f, int64_t len) {
  struct vfs_mount *m = (f && f->vfs_mnt) ? f->vfs_mnt : g_ext2_ext_mnt;
  int r = ext2_vfs_ftruncate(m, f, len);
  if (r == 0 && m) vfs_dcache_invalidate_file(m, f->path);
  return r;
}

int ext2v_fsync(struct file *f) {
  struct vfs_mount *m = (f && f->vfs_mnt) ? f->vfs_mnt : g_ext2_ext_mnt;
  return ext2_vfs_fsync(m, f);
}

static int ext2v_sync_ctx(struct ext2_mount_ctx *ctx) {
  if (!ctx || !ctx->mounted) return 0;
  if (pcache_is_ready() && ctx->mnt)
    (void)pcache_sync_mount(pcache_mount_id(ctx->mnt));
  ctx_lock(ctx);
  uint64_t t0 = e2w_tsc();
  if (ctx->is_ext_obj && !pcache_is_ready()) {
    (void)ext2_obj_writeback_locked(0);
    (void)ext2_obj_reap_locked();
  }
  uint64_t t1 = e2w_tsc(), c0 = ctx->fs.st_cmds;
  int rc = commit_locked(ctx, &ctx->ncommit_sync);
  ctx->sy_n++;
  ctx->sy_obj += t1 - t0;
  ctx->sy_commit += e2w_tsc() - t1;
  ctx->sy_cmds += ctx->fs.st_cmds - c0;
  if (!ext2_dirty(&ctx->fs)) ctx->dirty_since = 0;
  ctx_unlock(ctx);
  e2w_row(ctx, "sync");
  return rc;
}

int ext2v_sync(void) {
  int rc = 0;
  if (g_ext2_root_mnt && g_ext2_root_mnt->fs_data) {
    int r = ext2v_sync_ctx((struct ext2_mount_ctx *)g_ext2_root_mnt->fs_data);
    if (r != 0 && rc == 0) rc = r;
  }
  struct ext2_mount_ctx *ectx = ext_ctx();
  if (ectx && (!g_ext2_root_mnt || ectx != g_ext2_root_mnt->fs_data)) {
    int r = ext2v_sync_ctx(ectx);
    if (r != 0 && rc == 0) rc = r;
  }
  return rc;
}

int ext2v_fstat(struct file *f, struct k_stat *st) {
  struct vfs_mount *m = (f && f->vfs_mnt) ? f->vfs_mnt : g_ext2_ext_mnt;
  return ext2_vfs_fstat(m, f, st);
}

int ext2v_getdents64(struct file *f, void *ubuf, int bufsize) {
  struct vfs_mount *m = (f && f->vfs_mnt) ? f->vfs_mnt : g_ext2_ext_mnt;
  return ext2_vfs_getdents64(m, f, ubuf, bufsize);
}

int ext2v_stat(char *abs, int follow, struct k_stat *st) {
  if (!g_ext2_ext_mnt || !abs) return -ENODEV;
  const char *rel = ext_rel(abs);
  char redir[VFS_PATH_MAX];
  redir[0] = '\0';
  int rc = ext2_vfs_stat(g_ext2_ext_mnt, rel, follow, st, redir, sizeof redir);
  if (rc == VFS_REDIRECT) {
    v_copy(abs, redir, VFS_PATH_MAX);
    return EXT2_EXTERNAL;
  }
  if (rc == -ENOENT) {
    extern int usock_path_stat(const char *abs_path, struct k_stat *st)
        __attribute__((weak));
    if (usock_path_stat && usock_path_stat(abs, st)) return 0;
  }
  return rc;
}

int ext2v_mkdir(char *abs, int mode) {
  if (!g_ext2_ext_mnt || !abs) return -ENODEV;
  const char *rel = ext_rel(abs);
  char redir[VFS_PATH_MAX];
  redir[0] = '\0';
  int rc = ext2_vfs_mkdir(g_ext2_ext_mnt, rel, mode, redir, sizeof redir);
  if (rc == VFS_REDIRECT) {
    v_copy(abs, redir, VFS_PATH_MAX);
    return EXT2_EXTERNAL;
  }
  if (rc == 0) vfs_dcache_invalidate_path(g_ext2_ext_mnt, rel);
  return rc;
}

int ext2v_rmdir(char *abs) {
  if (!g_ext2_ext_mnt || !abs) return -ENODEV;
  const char *rel = ext_rel(abs);
  char redir[VFS_PATH_MAX];
  redir[0] = '\0';
  int rc = ext2_vfs_rmdir(g_ext2_ext_mnt, rel, redir, sizeof redir);
  if (rc == VFS_REDIRECT) {
    v_copy(abs, redir, VFS_PATH_MAX);
    return EXT2_EXTERNAL;
  }
  if (rc == 0) vfs_dcache_invalidate_path(g_ext2_ext_mnt, rel);
  return rc;
}

int ext2v_unlink(char *abs) {
  if (!g_ext2_ext_mnt || !abs) return -ENODEV;
  const char *rel = ext_rel(abs);
  char redir[VFS_PATH_MAX];
  redir[0] = '\0';
  int rc = ext2_vfs_unlink(g_ext2_ext_mnt, rel, redir, sizeof redir);
  if (rc == VFS_REDIRECT) {
    v_copy(abs, redir, VFS_PATH_MAX);
    return EXT2_EXTERNAL;
  }
  if (rc == 0) {
    extern int usock_path_unlink(const char *abs_path) __attribute__((weak));
    if (usock_path_unlink) (void)usock_path_unlink(abs);
    vfs_dcache_invalidate_path(g_ext2_ext_mnt, rel);
  } else if (rc == -ENOENT) {
    extern int usock_path_unlink(const char *abs_path) __attribute__((weak));
    if (usock_path_unlink && usock_path_unlink(abs)) {
      vfs_notify_event(abs, VFS_EV_DELETE, 0);
      return 0;
    }
  }
  return rc;
}

int ext2v_rename(char *from, char *to, int flags) {
  if (!g_ext2_ext_mnt || !from || !to) return -ENODEV;
  int rc = ext2_vfs_rename(g_ext2_ext_mnt, ext_rel(from), ext_rel(to), flags);
  if (rc == 0) vfs_dcache_invalidate_mount(g_ext2_ext_mnt);
  return rc;
}

int ext2v_link(char *from, char *to) {
  if (!g_ext2_ext_mnt || !from || !to) return -ENODEV;
  const char *new_rel = ext_rel(to);
  int rc = ext2_vfs_link(g_ext2_ext_mnt, ext_rel(from), new_rel);
  if (rc == 0) vfs_dcache_invalidate_path(g_ext2_ext_mnt, new_rel);
  return rc;
}

int ext2v_symlink(const char *target, char *linkpath) {
  if (!g_ext2_ext_mnt || !linkpath) return -ENODEV;
  const char *rel = ext_rel(linkpath);
  char redir[VFS_PATH_MAX];
  redir[0] = '\0';
  int rc = ext2_vfs_symlink(g_ext2_ext_mnt, target, rel, redir, sizeof redir);
  if (rc == VFS_REDIRECT) {
    v_copy(linkpath, redir, VFS_PATH_MAX);
    return EXT2_EXTERNAL;
  }
  if (rc == 0) vfs_dcache_invalidate_path(g_ext2_ext_mnt, rel);
  return rc;
}

int ext2v_readlink(char *abs, char *buf, int cap) {
  if (!g_ext2_ext_mnt || !abs) return -ENODEV;
  char redir[VFS_PATH_MAX];
  redir[0] = '\0';
  int len_out = 0;
  int rc = ext2_vfs_readlink(g_ext2_ext_mnt, ext_rel(abs), buf, cap, &len_out,
                             redir, sizeof redir);
  if (rc == VFS_REDIRECT) return -EINVAL; /* FAT16/NFS hold no symlinks */
  return rc == 0 ? len_out : rc;
}

int ext2v_truncate(char *abs, int64_t len) {
  if (!g_ext2_ext_mnt || !abs) return -ENODEV;
  const char *rel = ext_rel(abs);
  char redir[VFS_PATH_MAX];
  redir[0] = '\0';
  int rc = ext2_vfs_truncate(g_ext2_ext_mnt, rel, len, redir, sizeof redir);
  if (rc == VFS_REDIRECT) {
    v_copy(abs, redir, VFS_PATH_MAX);
    return EXT2_EXTERNAL;
  }
  if (rc == 0) vfs_dcache_invalidate_path(g_ext2_ext_mnt, rel);
  return rc;
}

int ext2v_chdir(char *abs) {
  if (!g_ext2_ext_mnt || !abs) return -ENODEV;
  char out[VFS_PATH_MAX], redir[VFS_PATH_MAX];
  redir[0] = '\0';
  int rc = ext2_vfs_chdir(g_ext2_ext_mnt, ext_rel(abs), out, sizeof out, redir,
                          sizeof redir);
  if (rc == VFS_REDIRECT) {
    v_copy(abs, redir, VFS_PATH_MAX);
    return EXT2_EXTERNAL;
  }
  if (rc == 0) v_copy(abs, out, VFS_PATH_MAX);
  return rc;
}

int ext2v_read_dir(char *abs, int index, char *name, int ncap, uint8_t *attr,
                   uint32_t *size) {
  if (!g_ext2_ext_mnt || !abs) return -ENODEV;
  char redir[VFS_PATH_MAX];
  redir[0] = '\0';
  int rc = ext2_vfs_read_dir(g_ext2_ext_mnt, ext_rel(abs), index, name, ncap,
                             attr, size, redir, sizeof redir);
  if (rc == VFS_REDIRECT) {
    v_copy(abs, redir, VFS_PATH_MAX);
    return EXT2_EXTERNAL;
  }
  return rc;
}

int ext2v_statfs(struct ext2_statfs *out) {
  struct ext2_mount_ctx *ctx = ext_ctx();
  if ((!ctx || !ctx->mounted) && g_ext2_root_mnt && g_ext2_root_mnt->fs_data)
    ctx = (struct ext2_mount_ctx *)g_ext2_root_mnt->fs_data;
  if (!ctx || !ctx->mounted) return -ENODEV;
  ctx_lock(ctx);
  int rc = ext2_statfs(&ctx->fs, out);
  ctx_unlock(ctx);
  return rc;
}

int ext2v_setattr(char *abs, int follow, const struct vfs_setattr *sa) {
  if (!g_ext2_ext_mnt || !abs) return -ENODEV;
  const char *rel = ext_rel(abs);
  char redir[VFS_PATH_MAX];
  redir[0] = '\0';
  int rc = ext2_vfs_setattr(g_ext2_ext_mnt, rel, follow, sa, redir, sizeof redir);
  if (rc == VFS_REDIRECT) {
    v_copy(abs, redir, VFS_PATH_MAX);
    return EXT2_EXTERNAL;
  }
  if (rc == 0) vfs_dcache_invalidate_path(g_ext2_ext_mnt, rel);
  return rc;
}

int ext2v_fsetattr(struct file *f, const struct vfs_setattr *sa) {
  struct vfs_mount *m = (f && f->vfs_mnt) ? f->vfs_mnt : g_ext2_ext_mnt;
  int rc = ext2_vfs_fsetattr(m, f, sa);
  if (rc == 0 && m) vfs_dcache_invalidate_file(m, f->path);
  return rc;
}

int ext2v_access(char *abs, int mode, int follow) {
  if (!g_ext2_ext_mnt || !abs) return -ENODEV;
  char redir[VFS_PATH_MAX];
  redir[0] = '\0';
  int rc = ext2_vfs_access(g_ext2_ext_mnt, ext_rel(abs), mode, follow, redir,
                           sizeof redir);
  if (rc == VFS_REDIRECT) {
    v_copy(abs, redir, VFS_PATH_MAX);
    return EXT2_EXTERNAL;
  }
  return rc;
}

int ext2v_read_image(char *abs, uint8_t **buf_out, uint32_t *size_out,
                     uint32_t *pages_out, uint32_t max) {
  if (!g_ext2_ext_mnt || !abs) return -ENODEV;
  char redir[VFS_PATH_MAX];
  redir[0] = '\0';
  int rc = ext2_vfs_read_image(g_ext2_ext_mnt, ext_rel(abs), buf_out, size_out,
                               pages_out, max, redir, sizeof redir);
  if (rc == VFS_REDIRECT) {
    v_copy(abs, redir, VFS_PATH_MAX);
    return EXT2_EXTERNAL;
  }
  return rc;
}

int ext2v_open_exec_obj(char *abs, int cap, struct vm_object **obj_out,
                        uint64_t *size_out) {
  if (!abs || cap <= 0 || !obj_out || !size_out) return -EINVAL;
  *obj_out = 0;
  *size_out = 0;
  if (!pcache_is_ready()) return -ENOSYS;
  struct vfs_mount *mnt = 0;
  const char *rel = 0;
  if (ext2v_owns(abs)) {
    mnt = g_ext2_ext_mnt;
    rel = ext_rel(abs);
  } else {
    mnt = vfs_resolve_mount(abs, &rel);
  }
  if (!mnt || mnt->type != VFS_FS_EXT2 || !mnt->fs_data) return -ENOSYS;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  char redir[VFS_PATH_MAX];
  redir[0] = '\0';
  struct ext2_res r;
  ctx_lock(ctx);
  int rc = ctx_resolve(ctx, rel, 1, &r, redir, sizeof redir);
  if (rc == VFS_REDIRECT) {
    ctx_unlock(ctx);
    v_copy(abs, redir, cap);
    return EXT2_EXTERNAL;
  }
  if (rc != 0) {
    ctx_unlock(ctx);
    return rc;
  }
  if ((r.mode & EXT2_S_IFMT) == EXT2_S_IFDIR) rc = -EISDIR;
  else if ((r.mode & EXT2_S_IFMT) != EXT2_S_IFREG) rc = -EACCES;
  else if (!(r.mode & 0111)) rc = -EACCES;
  uint64_t size = 0;
  if (rc == 0) rc = ext2_file_size(&ctx->fs, r.ino, &size);
  if (rc == 0 && (size == 0 || size > VM_OBJ_MAX_BYTES)) rc = -ENOEXEC;
  uint32_t ino = r.ino;
  ctx_unlock(ctx);
  if (rc != 0) return rc;
  struct vm_object *obj = ext2_obj_get_mnt(mnt, ino, size, 0);
  if (!obj) return -ENOMEM;
  *obj_out = obj;
  *size_out = size;
  return 0;
}

int ext2v_pin_file_extents(struct vfs_mount *mnt, const char *rel_path,
                           int (*on_page)(void *cb_ctx, uint32_t page_idx,
                                          uint64_t abs_lba),
                           void *cb_ctx, uint32_t *num_pages_out,
                           int *dev_id_out, uint32_t *pinned_ino_out) {
  if (!mnt || mnt->type != VFS_FS_EXT2 || !mnt->fs_data || !rel_path || !on_page)
    return -EINVAL;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  if (!ctx->mounted) return -ENODEV;

  uint64_t part_lba = 0;
  int dev_id = -1;
  if (mnt == g_ext2_root_mnt) {
    part_lba = g_root_part.lba;
    dev_id = 0; /* SWAP_DEV_BOOT */
  } else if (mnt == g_ext2_ext_mnt) {
    part_lba = 0;
    dev_id = 1; /* SWAP_DEV_DATA */
  } else {
    return -ENODEV;
  }

  /* Resolve inode first so we can flush any dirty page-cache pages for it
   * before taking ctx_lock for the ext2 commit + bmap walk. */
  char redir[VFS_PATH_MAX];
  redir[0] = '\0';
  struct ext2_res r;
  ctx_lock(ctx);
  if (ctx->fs.ro) {
    ctx_unlock(ctx);
    return -EROFS;
  }
  int rc = ctx_resolve(ctx, rel_path, 1, &r, redir, sizeof redir);
  if (rc == VFS_REDIRECT) {
    ctx_unlock(ctx);
    return -EINVAL;
  }
  if (rc != 0) {
    ctx_unlock(ctx);
    return rc;
  }
  if ((r.mode & EXT2_S_IFMT) != EXT2_S_IFREG) {
    ctx_unlock(ctx);
    return -EINVAL;
  }
  uint32_t ino = r.ino;
  ctx_unlock(ctx);

  /* Flush dirty page-cache buffers for this inode outside ctx_lock. */
  if (pcache_is_ready()) {
    struct vm_object *po = pcache_lookup(pcache_mount_id(mnt), (uint64_t)ino);
    if (po) {
      int wrc = pcache_sync(po);
      vm_object_unref(po);
      if (wrc < 0) return wrc;
    }
  }

  ctx_lock(ctx);
  if (ext2_dirty(&ctx->fs)) {
    rc = ext2_flush(&ctx->fs);
    if (rc != 0) {
      ctx_unlock(ctx);
      return rc;
    }
  }
  uint64_t size = 0;
  rc = ext2_file_size(&ctx->fs, ino, &size);
  if (rc != 0) {
    ctx_unlock(ctx);
    return rc;
  }
  if (size < 8192u || (size & 4095u) != 0) {
    ctx_unlock(ctx);
    return -EINVAL;
  }
  uint32_t bs = ctx->fs.bs;
  if (bs == 0 || bs > 4096u || (4096u % bs) != 0) {
    ctx_unlock(ctx);
    return -EINVAL;
  }
  uint32_t bpp = 4096u / bs; /* ext2 blocks per 4 KiB page */
  uint32_t spb = ctx->fs.spb;
  uint32_t num_pages = (uint32_t)(size >> 12);

  /* Pin inode so unlinking while swap is active cannot reclaim its blocks. */
  rc = ext2_iget(&ctx->fs, ino);
  if (rc != 0) {
    ctx_unlock(ctx);
    return rc;
  }

  for (uint32_t pg = 0; pg < num_pages; pg++) {
    uint64_t pblk0 = 0;
    uint64_t lblk_base = (uint64_t)pg * bpp;
    rc = ext2_bmap_blk(&ctx->fs, ino, lblk_base, &pblk0);
    if (rc != 0) break;
    if (pblk0 == 0) {
      rc = -EINVAL; /* sparse hole or unwritten extent */
      break;
    }
    for (uint32_t sub = 1; sub < bpp; sub++) {
      uint64_t pblk_s = 0;
      rc = ext2_bmap_blk(&ctx->fs, ino, lblk_base + sub, &pblk_s);
      if (rc != 0) break;
      if (pblk_s != pblk0 + sub) {
        rc = -EINVAL; /* non-contiguous sub-4 KiB blocks */
        break;
      }
    }
    if (rc != 0) break;
    uint64_t abs_lba = part_lba + pblk0 * spb;
    rc = on_page(cb_ctx, pg, abs_lba);
    if (rc != 0) break;
  }

  if (rc != 0) {
    (void)ext2_iput(&ctx->fs, ino);
    ctx_unlock(ctx);
    return rc;
  }

  ctx_unlock(ctx);
  if (num_pages_out) *num_pages_out = num_pages;
  if (dev_id_out) *dev_id_out = dev_id;
  if (pinned_ino_out) *pinned_ino_out = ino;
  return 0;
}

void ext2v_unpin_file(struct vfs_mount *mnt, uint32_t ino) {
  if (!mnt || mnt->type != VFS_FS_EXT2 || !mnt->fs_data || ino == 0) return;
  struct ext2_mount_ctx *ctx = (struct ext2_mount_ctx *)mnt->fs_data;
  if (!ctx->mounted) return;
  ctx_lock(ctx);
  (void)ext2_iput(&ctx->fs, ino);
  ctx_unlock_flush(ctx, 1);
}
