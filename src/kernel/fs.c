#include "fs.h"
#include "ntsync.h" /* C2-ntsync */
#include "kline.h"
#include "process.h"
#include "pipe.h"
#include "unix.h"
#include "lock.h"
#include "net.h"
#include "nfs.h"
#include "vfs.h"
#include "vfs_bind.h"
#include "errno.h"
#include "file_obj.h" /* so-vm lane A (CROSS-LANE): page-cache invalidation */
#include "page_cache.h" /* Unified Page Cache */
#include "timer.h"
#include "vm.h" /* P2.4 (S4): memfd objects */
#include "input_node.h"   /* GB-171: evdev record fill for /dev/input/event0 */
#include "virtio_input.h" /* GB-171: the key ring that node drains */
#include "frame.h" /* M5: fs_read_image contiguous image frames */
#include "vfs_lock.h" /* cp/ext2b: the generic lock manager */
#include "kmem.h"
#include "gpu_abi.h" /* M1: /dev/gpu ioctl surface + release hook */
#include "ext2_vfs.h" /* cp/ext2: the /EXT data disk */
#include "tmpfs.h" /* cp/sys: the compat /tmp */
#include "arch/cpu.h" /* C1-k6: get_cpuid for the per-CPU poll cap */
#include "linux_snd.h" /* C4-audio: /dev/snd ALSA nodes */
#include "linux_compat_sysfs_drm.h" /* Gate C7: /sys/dev/char/226:* DRM PCI discovery */
#include "nv_drm.h"    /* AD102 DRM /dev/dri/{renderD128,card0} */
#include "virtio_snd.h"
#include "virtio_serial.h"
#include "hbrdp.h"
#include "linux_compat_procfs.h"
#include "blkdev.h"
#include "blk_cache.h"
#include "virtio_blk.h"
#include "part.h"

/* Linux PTY (/dev/ptmx + /dev/pts/N) handlers implemented in linux_compat_fd.c. */
extern int l_pty_open_ptmx(struct file *f, struct process *cur, uint32_t flags);
extern int l_pty_open_slave(struct file *f, struct process *cur, int pty_num,
                            uint32_t flags);
extern void l_pty_release(int slot, int is_master);
extern int l_pty_read(struct file *f, void *buf, int size);
extern int l_pty_write(struct file *f, const void *buf, int size);
extern int l_pty_avail(struct file *f);
extern const void *l_pty_poll_key(struct file *f);
extern void l_pty_poll_probe(struct file *f, int *r, int *w, int *e, int *hup,
                             uint32_t *rx_gen, uint32_t *tx_gen);
extern int l_pty_stat_fd(struct file *f, struct k_stat *st, int *errp);
extern int l_pty_stat_path(int pty_num, struct k_stat *st, int *errp);
extern int l_pty_getdents64(uint32_t *cursor, void *ubuf, int bufsize);
extern int l_pty_ioctl_file(struct process *p, struct file *f, uint32_t req,
                            uint64_t arg, int *handled);
extern int l_pty_chown_file(struct process *p, struct file *f, uint32_t uid,
                            uint32_t gid);

extern int linux_fifo_open(struct process *task, struct file *f,
                           const struct k_stat *ks, int kflags)
    __attribute__((weak));
extern int linux_fifo_reopen_desc(struct process *task, struct file *orig,
                                  int kflags, struct file *nf)
    __attribute__((weak));
extern void linux_fifo_close(int slot, uint32_t acc) __attribute__((weak));
extern struct pipe *linux_fifo_pipe(const struct file *f)
    __attribute__((weak));
extern int linux_fifo_read(struct file *f, void *buf, int size)
    __attribute__((weak));
extern int linux_fifo_writev(struct file *f, const struct pipe_seg *seg,
                             int nseg, uint64_t key, struct trap_frame *tf)
    __attribute__((weak));
extern int linux_fifo_avail(struct file *f) __attribute__((weak));
extern int linux_fifo_probe(struct file *f, int *r, int *w, int *e, int *hup,
                            uint32_t *rx_gen, uint32_t *tx_gen)
    __attribute__((weak));
extern int linux_fifo_fstat(struct file *f, int g_fd, struct k_stat *st)
    __attribute__((weak));

static int fs_parse_pts_num(const char *s) {
  if (!s || s[0] < '0' || s[0] > '9') return -1;
  if (s[0] == '0') return s[1] == '\0' ? 0 : -1;
  unsigned v = 0;
  for (int i = 0; s[i]; i++) {
    if (s[i] < '0' || s[i] > '9') return -1;
    v = v * 10u + (unsigned)(s[i] - '0');
    if (v >= 32u) return -1;
  }
  return (int)v;
}

/* C1-k5 (docs/cp-k5.md §1): the system-wide open-file table is MAX_GLOBAL_FILES
 * (16384 on x86_64) slots.  One slot is ~1.2 KiB (path[VFS_PATH_MAX]), so a
 * static array would add ~19 MiB of BSS -- most of the ~25 MiB the x86_64
 * image has left below CP_KHOLE_HI.  The first GFT_STATIC slots stay static
 * (boot and every small workload never leave them); the rest come in chunks
 * of GFT_CHUNK slots from the frame pool, allocated the first time file_alloc
 * finds every materialised slot busy, and never freed (a struct file pointer
 * must stay valid for as long as anything may hold it).  Every access goes
 * through gfile(): an index whose chunk does not exist yet names gft_dead, an
 * always-EMPTY slot, which is exactly what an unused static slot used to look
 * like to the index-checking callers.  Chunk slots' locks are not entered in
 * the lock registry (LS_REG_SLOTS 4096 could not hold 16384 of them); the
 * static 512 are, as before. */
static struct file gft_static[GFT_STATIC];
#define GFT_CHUNK 64
#define GFT_NCHUNK ((MAX_GLOBAL_FILES - GFT_STATIC + GFT_CHUNK - 1) / GFT_CHUNK + 1)
#define GFT_CHUNK_PAGES ((int)((GFT_CHUNK * sizeof(struct file) + 4095) / 4096))
static struct file *volatile gft_chunk[GFT_NCHUNK];
static struct file gft_dead;
static int gft_hint;      /* chunk-area scan start, relative (fs_lock) */
static int gft_live;      /* materialised slots (GFT_STATIC + chunks) */
static spinlock_t fs_lock;

static inline struct file *gfile(int i) {
  if ((unsigned)i < (unsigned)GFT_STATIC) return &gft_static[i];
  if (i < 0 || i >= MAX_GLOBAL_FILES) return &gft_dead;
  unsigned k = (unsigned)(i - GFT_STATIC);
  struct file *c = gft_chunk[k / GFT_CHUNK];
  return c ? &c[k % GFT_CHUNK] : &gft_dead;
}

/* Test/diagnostic: materialised slot count. */
int fs_gft_live(void) { return gft_live; }

/* Set up one fresh slot (static or chunk). */
static void gft_slot_init(struct file *f, int idx) {
  uint8_t *b = (uint8_t *)f;
  for (uint64_t k = 0; k < sizeof *f; k++) b[k] = 0;
  f->type = FILE_TYPE_EMPTY;
  f->ref_count = 0;
  f->gidx = idx;
  ylock_init(&f->lock);
  ylock_init(&f->pos_lock);
}

/* GB-173: the process that owns the evdev key channel.  A static-musl game
   draws straight into /dev/fb0 and has no desktop window, so "focused window"
   cannot route its keys; whoever opened /dev/input/event0 last is the owner
   and receives what the desktop handles.  Cleared when the process exits (the
   queue dies with the struct, so a stale pointer would be fatal). */
static struct process *evdev_owner;
static int evdev_owner_pid = -1;

int hb_evdev_push(unsigned short code, int value) {
  struct process *p = evdev_owner;
  if (!p) return -ENODEV;
  /* GB-173 hardening: the pointer is only valid while the same pid owns it.
     A recycled process slot would otherwise receive (and overwrite) a queue
     that belongs to someone else. */
  if (p->pid != evdev_owner_pid || p->pid <= 0) {
    evdev_owner = 0;
    evdev_owner_pid = -1;
    return -ENODEV;
  }
  int next = (p->evdev_qhead + 1) % 64;
  if (next == p->evdev_qtail) return -EAGAIN; /* full: drop, never block */
  /* GB-173: nothing is delivered until the owner has polled the node once.
     The launch ENTER is otherwise the engine's first key, mid-initialisation. */
  if (!p->evdev_read_once) return -EAGAIN;
  p->evdev_q[p->evdev_qhead].code = code;
  p->evdev_q[p->evdev_qhead].value = value;
  __atomic_store_n(&p->evdev_qhead, next, __ATOMIC_RELEASE);
  poll_notify_obj(virtio_input_poll_key());
  return 0;
}

void hb_evdev_owner_clear(struct process *p) {
  if (p && evdev_owner == p) {
    evdev_owner = 0;
    evdev_owner_pid = -1;
  }
}

/* GB-108: fds 0-2 are the process's stdio and must never be handed out by an
 * implicit fd allocation (open/pipe/socket/dup/accept/memfd/msg-install).
 * A process launched by the boot wave starts with open_fds[0..2] == -1, and
 * file_write()'s fd-1/2 console fallback relies on that.  Without a floor the
 * first open takes fd 0 and the second takes fd 1 — which silently redirects
 * stdout into whatever was opened.  Measured in-guest (t4_fd_diag):
 *   [DIAG] null_w_fd=0   [DIAG] urandom_fd=1
 * and the golden T4 probe's open("/dev/urandom") -> 0 followed by
 * open("/dev/null", O_WRONLY) -> 1 swallowed 22 probe rows with no syscall
 * error at all.  Linux reserves 0-2 for every process; so does this. */
#define FD_STDIO_FIRST 3

/* POSIX lowest-unused-fd floor:
 * Native HobbyOS processes start with open_fds[0..2] == -1 and rely on
 * file_write()'s implicit console fallback for fds 1/2 (GB-108), so implicit
 * allocations start at FD_STDIO_FIRST (3).
 * Linux-ABI processes (PROC_FLAG_LINUX_ABI) always have real file objects on
 * fds 0..2 at spawn (child_ensure_console_stdio), so an empty slot in 0..2
 * means the process explicitly closed it (e.g. PulseAudio pa_nullify_stdfds:
 * close(0..2) then open("/dev/null", O_RDONLY) == STDIN_FILENO) and POSIX
 * requires returning the lowest unused fd starting at 0. */
static inline int fd_alloc_floor(const struct process *p) {
  return (p && (p->abi_flags & PROC_FLAG_LINUX_ABI)) ? 0 : FD_STDIO_FIRST;
}

/* P6.1 / cp/ext2b: advisory record locks live in the generic lock manager
 * (src/kernel/vfs_lock.c, src/include/vfs_lock.h); this file only gives every
 * open file its key (file_lock_key) and calls the release hooks on close. */

extern void uart_puts(const char *s);
extern void print_int(int val);

/* P4: one user-range helper per arch (trap.c); the msghdr/iovec/cmsg blocks
 * are range-checked through it before the kernel touches them. */
extern int sys_user_range_ok(uint64_t ptr, uint64_t len);

/* GB-308: the native layer has only a CURSOR, so pread64/pwrite64 are a
 * seek-read-restore sequence.  That sequence is not atomic by itself, and the
 * JVM preads its jimage from several class-loading threads at once: thread A
 * seeks, B seeks elsewhere, A reads B's offset.  It surfaced as
 *   ClassFormatError: Unknown constant tag 47 in class file
 *   java/util/concurrent/ThreadLocalRandom
 * -- a byte of a PATH string where a constant-pool tag belonged, i.e. data
 * read from the wrong offset.  One lock over the whole sequence makes
 * positioned I/O what POSIX says it is: atomic and cursor-neutral.
 *
 * The lock is PER GLOBAL FD, not global.  It is held across the read, and a
 * read can block in FAT/virtio I/O (measured: `keytool -genkeypair` parked a
 * pread64 with the single global lock held and the whole machine wedged behind
 * it, [YLOCK-WEDGE] f1_pos_lock).  Per-fd confines a stuck read to the fd that
 * caused it.  Residual, accepted: two different fds on the SAME file still
 * race their cursors -- the fix for that is offset-passing inside file_read,
 * not a wider lock. */
/* C1-k5: the lock lives IN the slot (struct file pos_lock, initialised with
   the slot by gft_slot_init), so it grows with the chunked table; a static
   16384-entry ylock_t array would be ~1.2 MiB of BSS. */

/* Index a process fd to its global slot for the positioned-I/O lock, or -1. */
static int f1_pos_index(struct process *pg, int fd) {
  if (!pg || fd < 0 || fd >= MAX_OPEN_FDS) return -1;
  int g = pg->open_fds[fd];
  return (g >= 0 && g < MAX_GLOBAL_FILES) ? g : -1;
}

/**
 * Initializes the virtual file system layer.
 * Sets up the global file table and initializes the FS spinlock.
 */
void fs_init(void) {
  spinlock_init(&fs_lock);
  gft_hint = 0;
  gft_live = GFT_STATIC;
  gft_slot_init(&gft_dead, -1);
  for (int i = 0; i < GFT_STATIC; i++) {
    gft_slot_init(&gft_static[i], i);
    /* Registration is ALWAYS ON (not unit-test only): the class is what tells
     * the audit that an irqsave acquisition of this lock is the defect being
     * removed, and the rank is what the debug tracker orders.  Registering
     * only in test builds is how the first version lost both properties.
     * file_locks_lock stays unregistered: it is a leaf taken only after
     * f->lock drops, never nesting anything above (cp/ext2b: that lock is
     * now vfs_lock.c's lk_lock, with the same leaf discipline). */
    lock_register(&gft_static[i].lock, "f->lock", LOCK_RANK_FILE,
                  LOCK_CLASS_PROCESS);
  }
  lock_register(&fs_lock, "fs_lock", LOCK_RANK_FS, LOCK_CLASS_PROCESS);
}

/**
 * Allocates a free file structure from the global file table.
 *
 * Returns:
 *   Pointer to the allocated struct file, or 0 if no slots are available.
 */
static struct file *file_alloc(void) {
  for (;;) {
    spinlock_acquire(&fs_lock);
    int live = gft_live;
    int span = live - GFT_STATIC;
    int h = (gft_hint >= 0 && gft_hint < span) ? gft_hint : 0;
    /* C1-k5: the static slots first, lowest first (exactly the old order, so
       a workload that fits in them never touches a chunk), then one pass
       over the chunks from a rotating hint (a close never has to touch the
       hint; 16000 slots are not rescanned from the start each time). */
    for (int n = 0; n < live; n++) {
      int i = n < GFT_STATIC ? n
                             : GFT_STATIC + ((h + n - GFT_STATIC) % (span > 0 ? span : 1));
      struct file *f = gfile(i);
      if (f->type == FILE_TYPE_EMPTY) {
        f->ref_count = 1;
        /* SEC-6: UNINIT, not FAT16.  A caller that fails between allocation
           and setting the real type used to leave a slot claiming to be a
           FAT16 file with garbage start_cluster/cursor — any later operation
           on it read/wrote arbitrary disk sectors.  UNINIT is rejected by the
           invariants in file_read/file_write/file_close/stat, so an abandoned
           slot can only ever halt loudly, never corrupt. */
        f->type = FILE_TYPE_UNINIT;
        f->vfs_mnt = 0;
        /* C1-k4: a recycled slot must not hand its last occupant's status
           flags (O_NONBLOCK above all) or stale pathname to the next file --
           pipe/socket opens rely on path[0] == '\0' for /dev/fd/<N>. */
        f->open_flags = 0;
        f->path[0] = '\0';
        f->linux_mnt_id = 0;
        f->linux_mnt_rel[0] = '\0';
        if (i >= GFT_STATIC) gft_hint = i + 1 - GFT_STATIC;
        spinlock_release(&fs_lock);
        return f;
      }
    }
    spinlock_release(&fs_lock);
    /* C1-k5: every materialised slot is busy -- add a chunk (frames are
       taken with no fs_lock held), publish it under the lock, retry. */
    if (live >= MAX_GLOBAL_FILES) return 0;
    uint64_t pa = frame_alloc_contig(GFT_CHUNK_PAGES);
    if (!pa) return 0;
    struct file *c = (struct file *)phys_to_virt(pa);
    int ci = (live - GFT_STATIC) / GFT_CHUNK;
    for (int k = 0; k < GFT_CHUNK; k++) gft_slot_init(&c[k], live + k);
    spinlock_acquire(&fs_lock);
    int mine = (gft_live == live && !gft_chunk[ci]);
    if (mine) {
      gft_chunk[ci] = c;
      gft_live = live + GFT_CHUNK > MAX_GLOBAL_FILES ? MAX_GLOBAL_FILES : live + GFT_CHUNK;
    }
    spinlock_release(&fs_lock);
    if (!mine) /* another CPU grew the table first: give ours back */
      for (int k = 0; k < GFT_CHUNK_PAGES; k++) frame_free(pa + (uint64_t)k * 4096);
  }
}


/* ---- L57: NFS read-path self-check -------------------------------------
 *
 * "Some defs are missing and nothing was logged" is either a transport that
 * returns bytes it never read, or a game-side enumeration/parse loss.  Hash
 * one file the game definitely loads, through the SAME nfs_read_file() the
 * file layer uses, and print (bytes, size, nul, fnv).  A digest equal to the
 * host's FNV over the same bytes proves the transport is byte-exact, so a
 * missing def is not a short/corrupt read.
 */
static void nfs_selfcheck(struct file *f) {
  static int once;
  if (once) return;
  if (!f || f->type != FILE_TYPE_NFS || f->nfs.is_dir) return;
  const char *p = f->path;
  const char *want = "World_Oneshots_ProjectileImpacts.xml";
  int hit = 0, pl = 0, wl = 0;
  while (p[pl]) pl++;
  while (want[wl]) wl++;
  if (pl >= wl) {
    hit = 1;
    for (int i = 0; i < wl; i++)
      if (p[pl - wl + i] != want[i]) { hit = 0; break; }
  }
  if (!hit) return;
  once = 1;
  const struct nfs_mount *m = nfs_mount_at(f->nfs.mount_idx);
  if (!m) return;
  static uint8_t b[16384];
  unsigned long long h = 1469598103934665603ULL;
  long tot = 0, nul = 0;
  uint64_t off = 0;
  while (off < f->nfs.size && tot < (long)sizeof b) {
    uint64_t left = f->nfs.size - off;
    uint32_t w = left > 4096 ? 4096 : (uint32_t)left;
    if ((long)w > (long)sizeof b - tot) w = (uint32_t)((long)sizeof b - tot);
    int got = nfs_read_file(m, &f->nfs.fh, off, b + tot, w);
    if (got <= 0) break;
    for (int i = 0; i < got; i++) {
      if (b[tot + i] == 0) nul++;
      h ^= (unsigned long long)b[tot + i];
      h *= 1099511628211ULL;
    }
    tot += got;
    off += (uint32_t)got;
  }
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[NFSCHK] bytes=");
  kl_i(&kl, tot);
  kl_s(&kl, " size=");
  kl_i(&kl, (long)f->nfs.size);
  kl_s(&kl, " nul=");
  kl_i(&kl, nul);
  kl_s(&kl, " fnv=0x");
  kl_hex(&kl, (unsigned long)h);
  kl_s(&kl, " ");
  kl_s(&kl, p);
  kl_c(&kl, '\n');
  kl_emit(&kl);
}

/* ---- L57: fd-lifecycle flight recorder ---------------------------------
 *
 * The EBADF on a Keyed XML read arrives with no history: `read()` answers
 * EBADF, Mono names one path, and nothing in the serial log says who closed
 * that fd — or whether the fd was alive at all (fs.c's `return -1` for a
 * failed NFS READ reaches Mono as EBADF too, because trap.c maps -1 to
 * -EBADF).  Both halves of that question are the same row here.
 *
 * Every open/close/dup/dup2/close_range touching a `/NFS/` path is recorded
 * in a small in-kernel ring (fd, global slot, generation, tid, tgid, path
 * tail), and the ring is printed ONLY when a read on a /NFS file fails.  The
 * hot path costs a handful of stores per event and the serial line stays
 * silent until the failure the ring exists to explain, so the recorder does
 * not change the timing it is measuring.
 *
 * Generation is bumped per install, so "the reader's fd now names a different
 * file" (a slot reused under a live reader) is visible as a gen mismatch
 * rather than inferred.
 */
#define FD_EV_MAX 1024
#define FD_EV_TAIL 56
#define FDEV_OPEN 1
#define FDEV_CLOSE 2
#define FDEV_DUP 3
#define FDEV_DUP2 4
#define FDEV_FAIL 5
#define FDEV_RANGE 6

struct fd_ev {
  uint32_t seq;
  uint32_t tid;
  uint32_t tgid;
  uint32_t gen;
  int16_t fd;
  int16_t gfd;
  uint8_t kind;
  uint8_t pad;
  char tail[FD_EV_TAIL];
};

static struct fd_ev fd_ev_ring[FD_EV_MAX];
static uint32_t fd_ev_seq;
static uint32_t fd_slot_gen[MAX_OPEN_FDS];

static int fs_has_nfs(const char *p) {
  if (!p) return 0;
  for (int i = 0; p[i]; i++)
    if (p[i] == '/' && p[i + 1] == 'N' && p[i + 2] == 'F' && p[i + 3] == 'S' &&
        p[i + 4] == '/')
      return 1;
  return 0;
}

/* The informative part of a path is its tail; keep it, mark a truncation. */
static void fs_path_tail(char *dst, const char *src) {
  int n = 0;
  while (src && src[n]) n++;
  int start = 0;
  if (n > FD_EV_TAIL - 2) { start = n - (FD_EV_TAIL - 2); dst[0] = '~'; }
  int w = (start ? 1 : 0);
  for (int i = start; i < n && w < FD_EV_TAIL - 1; i++) dst[w++] = src[i];
  if (w == 0) dst[w++] = '?';
  dst[w] = '\0';
}

static void fd_ev_note(int kind, struct process *pg, int fd, int gfd,
                       const char *path) {
  if (!pg || fd < 0 || fd >= MAX_OPEN_FDS || !fs_has_nfs(path)) return;
  uint32_t s = fd_ev_seq++;
  struct fd_ev *e = &fd_ev_ring[s % FD_EV_MAX];
  struct process *cur = current_process();
  e->seq = s;
  e->tid = cur ? (uint32_t)cur->pid : 0;
  e->tgid = (uint32_t)pg->pid;
  e->gen = fd_slot_gen[fd];
  e->fd = (int16_t)fd;
  e->gfd = (int16_t)(gfd < 32767 ? gfd : 32767);
  e->kind = (uint8_t)kind;
  e->pad = 0;
  fs_path_tail(e->tail, path);
}

static const char *fd_ev_kind_name(int k) {
  switch (k) {
  case FDEV_OPEN: return "open";
  case FDEV_CLOSE: return "close";
  case FDEV_DUP: return "dup";
  case FDEV_DUP2: return "dup2";
  case FDEV_FAIL: return "readfail";
  case FDEV_RANGE: return "close_range";
  default: return "?";
  }
}

/* Print the last 22 events of THIS fd in this group, then the last 6 events
 * of the group overall (an fd number reused for another file shows up there).
 * Bounded to four dumps per boot: a real failure is one event, not a flood. */
static void fd_ev_dump(struct process *pg, int fd, const char *why) {
  static int dumps;
  if (!pg || dumps >= 4) return;
  dumps++;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[FDR] fail fd=");
  kl_i(&kl, (long)fd);
  kl_s(&kl, " gen=");
  kl_i(&kl, (long)((fd >= 0 && fd < MAX_OPEN_FDS) ? (int)fd_slot_gen[fd] : -1));
  kl_s(&kl, " tgid=");
  kl_i(&kl, (long)pg->pid);
  kl_s(&kl, " cur=");
  {
    struct process *cur = current_process();
    kl_i(&kl, cur ? (long)cur->pid : -1L);
  }
  kl_s(&kl, " why=");
  kl_s(&kl, why);
  kl_s(&kl, " open_fds=");
  kl_i(&kl, (long)((fd >= 0 && fd < MAX_OPEN_FDS) ? pg->open_fds[fd] : -2));
  kl_s(&kl, " nfd=");
  kl_i(&kl, (long)pg->num_open_fds);
  kl_c(&kl, '\n');
  kl_emit(&kl);

  uint32_t first = fd_ev_seq > FD_EV_MAX ? fd_ev_seq - FD_EV_MAX : 0;
  int shown = 0;
  for (uint32_t s = fd_ev_seq; s > first && shown < 22; s--) {
    struct fd_ev *e = &fd_ev_ring[(s - 1) % FD_EV_MAX];
    if (e->fd != fd || e->tgid != (uint32_t)pg->pid) continue;
    shown++;
    struct kline kr;
    kl_init(&kr);
    kl_s(&kr, "[FDR]  #");
    kl_i(&kr, (long)e->seq);
    kl_s(&kr, " ");
    kl_s(&kr, fd_ev_kind_name(e->kind));
    kl_s(&kr, " fd=");
    kl_i(&kr, (long)e->fd);
    kl_s(&kr, " gfd=");
    kl_i(&kr, (long)e->gfd);
    kl_s(&kr, " gen=");
    kl_i(&kr, (long)e->gen);
    kl_s(&kr, " tid=");
    kl_i(&kr, (long)e->tid);
    kl_s(&kr, " ");
    kl_s(&kr, e->tail);
    kl_c(&kr, '\n');
    kl_emit(&kr);
  }
  shown = 0;
  for (uint32_t s = fd_ev_seq; s > first && shown < 6; s--) {
    struct fd_ev *e = &fd_ev_ring[(s - 1) % FD_EV_MAX];
    if (e->tgid != (uint32_t)pg->pid || e->fd == fd) continue;
    shown++;
    struct kline kx;
    kl_init(&kx);
    kl_s(&kx, "[FDR]  (other) #");
    kl_i(&kx, (long)e->seq);
    kl_s(&kx, " ");
    kl_s(&kx, fd_ev_kind_name(e->kind));
    kl_s(&kx, " fd=");
    kl_i(&kx, (long)e->fd);
    kl_s(&kx, " gfd=");
    kl_i(&kx, (long)e->gfd);
    kl_s(&kx, " tid=");
    kl_i(&kx, (long)e->tid);
    kl_s(&kx, " ");
    kl_s(&kx, e->tail);
    kl_c(&kx, '\n');
    kl_emit(&kx);
  }
}

/* L55: local-fd allocation was a check-then-set on shared group state.  Two
 * threads opening at once (RimWorld's four `DirectXmlLoader` threads each
 * MemoryMappedFile a def) could take the SAME slot: one file object was
 * orphaned, and the winner's fd number silently named the other file — the
 * measured shape was `mmap fd=19 ... -> -95` for a path that had just been
 * opened on /NFS, plus sporadic failed opens during the 1,209-XML load.
 * One leaf lock makes the scan+install atomic; it is never held across any
 * other lock or any I/O. */
static spinlock_t fdtab_lock;

static int get_global_fd(struct file *f);

static int fd_install(struct process *p, struct file *f) {
  if (!p || !f) return -1;
  uint64_t fl = spinlock_acquire_irqsave(&fdtab_lock);
  int fd = -1;
  for (int i = fd_alloc_floor(p); i < process_fd_limit(p); i++) {
    if (p->open_fds[i] == -1) {
      p->open_fds[i] = get_global_fd(f);
      p->num_open_fds++;
      fd_slot_gen[i]++;
      fd = i;
      break;
    }
  }
  spinlock_release_irqrestore(&fdtab_lock, fl);
  /* L57: record outside the lock (the row goes to the UART). */
  if (fd >= 0) fd_ev_note(FDEV_OPEN, p, fd, get_global_fd(f), f->path);
  return fd;
}

/* C1-k6 (docs/cp-k6.md §6): fd_install plus the FD_CLOEXEC bit, set or
 * cleared under the same lock as the slot, so no fork/exec can see the new
 * fd without its flag.  The fd-creating calls that still scanned and filled
 * the table with no lock (eventfd, timerfd, epoll_create, memfd_create,
 * signalfd, the two accept paths) all come through here now. */
static int fd_install_cloexec(struct process *p, struct file *f, int cloexec) {
  if (!p || !f) return -1;
  uint64_t fl = spinlock_acquire_irqsave(&fdtab_lock);
  int fd = -1;
  for (int i = fd_alloc_floor(p); i < process_fd_limit(p); i++) {
    if (p->open_fds[i] == -1) {
      p->open_fds[i] = get_global_fd(f);
      p->num_open_fds++;
      fd_slot_gen[i]++;
      if (cloexec) fd_cloexec_set(p->fd_cloexec, i);
      else fd_cloexec_clear(p->fd_cloexec, i);
      fd = i;
      break;
    }
  }
  spinlock_release_irqrestore(&fdtab_lock, fl);
  if (fd >= 0) fd_ev_note(FDEV_OPEN, p, fd, get_global_fd(f), f->path);
  return fd;
}

/* C1-k5: the two-fd form of fd_install (pipe, socketpair): find two free
 * slots below the soft RLIMIT_NOFILE and install both under fdtab_lock.  The
 * old open-coded scan+install had no lock, so two threads creating pipes at
 * once (every new Wine thread makes its reply and wait pipes) could pick
 * the same fd numbers; with 4096 slots and a scan placed before the
 * allocation that window became wide enough to hit (measured: thrstorm's
 * clients read EBADF on their reply fd).  Returns 0, or -EMFILE with
 * nothing installed. */
static int fd_install2(struct process *p, struct file *f0, struct file *f1,
                       int fds[2]) {
  uint64_t fl = spinlock_acquire_irqsave(&fdtab_lock);
  int a = -1, b = -1;
  for (int i = fd_alloc_floor(p); i < process_fd_limit(p); i++) {
    if (p->open_fds[i] == -1) {
      if (a == -1) a = i;
      else { b = i; break; }
    }
  }
  if (b < 0) {
    spinlock_release_irqrestore(&fdtab_lock, fl);
    return -EMFILE;
  }
  p->open_fds[a] = get_global_fd(f0);
  p->open_fds[b] = get_global_fd(f1);
  p->num_open_fds += 2;
  fd_slot_gen[a]++;
  fd_slot_gen[b]++;
  spinlock_release_irqrestore(&fdtab_lock, fl);
  fds[0] = a;
  fds[1] = b;
  return 0;
}

/* Public: close_range is rare, so one row per call is affordable and answers
 * "does anything close a whole range, and over which slots" directly. */
void fs_fd_ev_range(struct process *p, int first, int last) {
  struct process *pg = process_group(p);
  if (!pg) return;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[FDR] close_range first=");
  kl_i(&kl, (long)first);
  kl_s(&kl, " last=");
  kl_i(&kl, (long)last);
  kl_s(&kl, " nfd=");
  kl_i(&kl, (long)pg->num_open_fds);
  kl_s(&kl, " cur=");
  {
    struct process *cur = current_process();
    kl_i(&kl, cur ? (long)cur->pid : -1L);
  }
  kl_c(&kl, '\n');
  kl_emit(&kl);
}

/* SEC-6: invariant violated — an fd reached a slot whose type is not one of
 * the real file types.  UNINIT slots are unreachable through legitimate fds
 * (the fd only becomes visible after the creator sets the real type), so
 * hitting this means memory corruption or a new caller that publishes too
 * early: halt with a clear message rather than act on garbage fields. */
static void fs_slot_panic(const char *op) {
  uart_puts("KERNEL BUG (SEC-6): file slot used before its type was set (");
  uart_puts(op);
  uart_puts(")\n");
  for (;;)
    ;
}

#define FS_SLOT_CHECK(f)                              \
  do {                                                \
    if ((f)->type == FILE_TYPE_UNINIT)                \
      fs_slot_panic(__func__);                        \
  } while (0)

/**
 * Calculates the global file descriptor index for a given file structure pointer.
 *
 * Parameters:
 *   f - Pointer to a file structure in the global table.
 *
 * Returns:
 *   Index in the global_file_table, or -1 if the pointer is null.
 */
static int get_global_fd(struct file *f) {
  if (!f) return -1;
  return f->gidx; /* C1-k5: chunked table, so no pointer arithmetic */
}

/**
 * Opens a file by name and assigns a local file descriptor to the current process.
 *
 * Parameters:
 *   filename - Name of the file to open.
 *
 * Returns:
 *   Local file descriptor index on success, or -1 on failure.
 */
/* Open flags, matching the sysroot's fcntl.h values. */
#ifndef O_CREAT
#define O_CREAT 0x40
#define O_EXCL  0x80
#define O_TRUNC 0x200
#define O_NOCTTY 0x100
#endif
/* GB-020: Linux open(2) flag for directories.  Gets routed to a directory-fd
 * (FILE_TYPE_FAT16DIR) instead of the regular file path; getdents64 reads it.
 * 0200000 octal = 0x10000, the Linux O_DIRECTORY value the compat sysroot uses. */
#ifndef O_DIRECTORY
#define O_DIRECTORY 0x10000
#endif

/* ---- /proc/self/maps: a real rendering of this AS's region list ----------
 *
 * Mono opens /proc/self/maps at startup (measured on the host: 3 opens, then
 * 1024-byte reads until EOF, plus one access(F_OK); fstat reports S_IFREG|
 * 0444 with st_size 0 and the reader ignores the size).  The file is
 * therefore a STREAM, not a stored object: every line below is one region
 * this address space genuinely holds, rendered in Linux's
 *   start-end perms offset dev inode pathname
 * shape.  Nothing is invented: a region the AS does not have is not printed,
 * and no synthetic heap/stack/vdso rows are added.  The IMAGE region is
 * labelled with the executable path (the only mapping name the kernel
 * actually knows); DSO and anonymous regions print an empty pathname, which
 * is exactly how Linux renders an unnamed mapping.
 *
 * The read cursor is (region_index << 8) | byte_offset_in_line.  A rendered
 * line is bounded by two 16-digit hex numbers plus a 159-byte path, well
 * under 256, so 8 bits of line offset cannot overflow.
 */

static int fs_streq(const char *a, const char *b) {
  if (!a || !b) return 0;
  while (*a && *a == *b) { a++; b++; }
  return *a == '\0' && *b == '\0';
}

static int fs_has_prefix(const char *s, const char *p) {
  if (!s || !p) return 0;
  while (*p) {
    if (*s++ != *p++) return 0;
  }
  return 1;
}

static void fs_copy_path(char *dst, const char *src) {
  int i = 0;
  if (src)
    for (; src[i] && i < VFS_PATH_MAX - 1; i++) dst[i] = src[i];
  dst[i] = '\0';
}

static int maps_hex(char *out, uint64_t v) {
  char tmp[16];
  int n = 0;
  if (v == 0) { out[0] = '0'; return 1; }
  while (v && n < 16) { tmp[n++] = "0123456789abcdef"[v & 0xF]; v >>= 4; }
  for (int i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
  return n;
}

/* One rendered line for a snapshotted region `r`.  Returns the length (> 0). */
static int maps_line(struct process *p, const struct vm_region *r,
                     char *out, int cap) {
  int n = 0;
#define MPUT(ch) do { if (n < cap - 1) out[n++] = (ch); } while (0)
  n += maps_hex(out + n, r->base);
  MPUT('-');
  n += maps_hex(out + n, r->base + r->len);
  MPUT(' ');
  MPUT((r->prot & VM_PROT_READ) ? 'r' : '-');
  MPUT((r->prot & VM_PROT_WRITE) ? 'w' : '-');
  MPUT((r->prot & VM_PROT_EXEC) ? 'x' : '-');
  MPUT((r->flags & VM_MAP_SHARED) ? 's' : 'p');
  MPUT(' ');
  /* offset: 8 lowercase hex digits, zero-padded, like the kernel's %08llx.
     A VMK_LIB region carries the interpreter's own file offset (ld.so sets
     it); the kernel-loaded IMAGE is carved from the file start, so its
     segment offset is base - USER_IMG_BASE. */
  {
    uint64_t off = (r->kind == VMK_IMG) ? (r->base - USER_IMG_BASE) : r->obj_off;
    for (int sh = 28; sh >= 0; sh -= 4) MPUT("0123456789abcdef"[(off >> sh) & 0xF]);
  }
  MPUT(' ');
  MPUT('0'); MPUT('0'); MPUT(':'); MPUT('0'); MPUT('0');
  MPUT(' ');
  MPUT('0'); /* inode: this VFS has no inode numbers for mapped objects */
  if (r->kind == VMK_IMG && p && p->exe_path[0]) {
    MPUT(' ');
    for (int i = 0; p->exe_path[i] && n < cap - 2; i++) out[n++] = p->exe_path[i];
  }
  MPUT('\n');
#undef MPUT
  out[n] = '\0';
  return n;
}

static int file_read_maps(struct process *p, struct file *f, char *ubuf,
                          int size) {
  struct addr_space *as = p ? p->as : 0;
  if (!as || size <= 0) return 0;
  int used = 0;
  unsigned idx = f->maps_cursor >> 8;
  unsigned off = f->maps_cursor & 0xFF;
  char line[256];
  while (used < size) {
    struct vm_region snap;
    if (!vm_region_snapshot_at(as, (int)idx, &snap)) break;
    int n = maps_line(p, &snap, line, (int)sizeof line);
    if (off >= (unsigned)n) { idx++; off = 0; continue; }
    int chunk = n - (int)off;
    if (chunk > size - used) chunk = size - used;
    for (int k = 0; k < chunk; k++) ubuf[used + k] = line[off + (unsigned)k];
    used += chunk;
    off += (unsigned)chunk;
    if ((int)off >= n) { idx++; off = 0; }
  }
  f->maps_cursor = (idx << 8) | (off & 0xFF);
  return used;
}

/* ---- Virtual /proc/cpuinfo and /sys/devices/system/{cpu,node} topology --- */

static void pi_s(char *out, int *n, int cap, const char *s) {
  while (*s && *n < cap - 1) out[(*n)++] = *s++;
}

static void pi_u(char *out, int *n, int cap, uint64_t v) {
  char t[24];
  int k = 0;
  if (v == 0) t[k++] = '0';
  while (v && k < 23) { t[k++] = (char)('0' + (v % 10)); v /= 10; }
  while (k && *n < cap - 1) out[(*n)++] = t[--k];
}

static void pi_hex_mask(char *out, int *n, int cap, uint32_t mask) {
  static const char hx[] = "0123456789abcdef";
  int started = 0;
  for (int sh = 28; sh >= 0; sh -= 4) {
    uint32_t d = (mask >> sh) & 0xFu;
    if (d || started || sh <= 4) {
      if (*n < cap - 1) out[(*n)++] = hx[d];
      started = 1;
    }
  }
}

static uint32_t proc_cpu_count(void) {
#if defined(__x86_64__)
  extern uint32_t smp_init_count(void);
  uint32_t n = smp_init_count();
  if (n < 1) n = 1;
  if (n > MAX_CPUS) n = MAX_CPUS;
  return n;
#else
  return MAX_CPUS;
#endif
}

static int pi_prefix(const char *s, const char *pfx, const char **rest) {
  while (*pfx) {
    if (*s != *pfx) return 0;
    s++; pfx++;
  }
  *rest = s;
  return 1;
}

static int pi_parse_u32(const char *s, uint32_t *val, const char **end) {
  if (*s < '0' || *s > '9') return 0;
  uint32_t v = 0;
  while (*s >= '0' && *s <= '9') {
    if (v > 100000u) return 0;
    v = v * 10u + (uint32_t)(*s - '0');
    s++;
  }
  *val = v;
  *end = s;
  return 1;
}

static void pi_range(char *out, int *n, int cap, uint32_t ncpu) {
  pi_u(out, n, cap, 0);
  if (ncpu > 1) {
    pi_s(out, n, cap, "-");
    pi_u(out, n, cap, ncpu - 1u);
  }
  pi_s(out, n, cap, "\n");
}

static int proc_sysfs_render(const char *path, char *out, int cap) {
  if (!path || path[0] != '/') return -1;
  uint32_t ncpu = proc_cpu_count();
  uint32_t all_mask = (ncpu >= 32u) ? 0xFFFFFFFFu : ((1u << ncpu) - 1u);
  int n = 0;
  const char *r = 0;

  if (pi_prefix(path, "/sys/devices/system/cpu/", &r)) {
    if (fs_streq(r, "online") || fs_streq(r, "possible") || fs_streq(r, "present")) {
      pi_range(out, &n, cap, ncpu);
      out[n] = '\0';
      return n;
    }
    const char *after_cpu = 0;
    uint32_t cid = 0;
    if (pi_prefix(r, "cpu", &after_cpu) &&
        pi_parse_u32(after_cpu, &cid, &r) && cid < ncpu) {
      const char *leaf = 0;
      if (pi_prefix(r, "/topology/", &leaf)) {
        if (fs_streq(leaf, "physical_package_id")) {
          pi_s(out, &n, cap, "0\n");
        } else if (fs_streq(leaf, "core_id") ||
                   fs_streq(leaf, "thread_siblings_list") ||
                   fs_streq(leaf, "core_cpus_list")) {
          pi_u(out, &n, cap, cid);
          pi_s(out, &n, cap, "\n");
        } else if (fs_streq(leaf, "thread_siblings") ||
                   fs_streq(leaf, "core_cpus")) {
          pi_hex_mask(out, &n, cap, 1u << cid);
          pi_s(out, &n, cap, "\n");
        } else if (fs_streq(leaf, "core_siblings") ||
                   fs_streq(leaf, "package_cpus")) {
          pi_hex_mask(out, &n, cap, all_mask);
          pi_s(out, &n, cap, "\n");
        } else if (fs_streq(leaf, "core_siblings_list") ||
                   fs_streq(leaf, "package_cpus_list")) {
          pi_range(out, &n, cap, ncpu);
        } else {
          return -1;
        }
        out[n] = '\0';
        return n;
      }
      if (fs_streq(r, "/regs/identification/midr_el1")) {
        pi_s(out, &n, cap, "0x00000000410fd034\n");
        out[n] = '\0';
        return n;
      }
      if (fs_streq(r, "/cpufreq/cpuinfo_max_freq")) {
        pi_s(out, &n, cap, "2400000\n");
        out[n] = '\0';
        return n;
      }
      if (fs_streq(r, "/cpufreq/cpuinfo_min_freq")) {
        pi_s(out, &n, cap, "600000\n");
        out[n] = '\0';
        return n;
      }
      const char *after_idx = 0;
      uint32_t cidx = 0;
      if (pi_prefix(r, "/cache/index", &after_idx) &&
          pi_parse_u32(after_idx, &cidx, &r) && cidx < 4u &&
          r[0] == '/') {
        leaf = r + 1;
        static const char *const c_lvl[4]  = {"1\n", "1\n", "2\n", "3\n"};
        static const char *const c_typ[4]  = {"Data\n", "Instruction\n", "Unified\n", "Unified\n"};
        static const char *const c_sz[4]   = {"32K\n", "32K\n", "1024K\n", "32768K\n"};
        static const char *const c_ways[4] = {"8\n", "8\n", "8\n", "16\n"};
        static const char *const c_sets[4] = {"64\n", "64\n", "2048\n", "32768\n"};
        if (fs_streq(leaf, "level")) {
          pi_s(out, &n, cap, c_lvl[cidx]);
        } else if (fs_streq(leaf, "type")) {
          pi_s(out, &n, cap, c_typ[cidx]);
        } else if (fs_streq(leaf, "size")) {
          pi_s(out, &n, cap, c_sz[cidx]);
        } else if (fs_streq(leaf, "coherency_line_size")) {
          pi_s(out, &n, cap, "64\n");
        } else if (fs_streq(leaf, "ways_of_associativity")) {
          pi_s(out, &n, cap, c_ways[cidx]);
        } else if (fs_streq(leaf, "number_of_sets")) {
          pi_s(out, &n, cap, c_sets[cidx]);
        } else if (fs_streq(leaf, "physical_line_partition")) {
          pi_s(out, &n, cap, "1\n");
        } else if (fs_streq(leaf, "shared_cpu_map")) {
          pi_hex_mask(out, &n, cap, cidx < 3u ? (1u << cid) : all_mask);
          pi_s(out, &n, cap, "\n");
        } else if (fs_streq(leaf, "shared_cpu_list")) {
          if (cidx < 3u) {
            pi_u(out, &n, cap, cid);
            pi_s(out, &n, cap, "\n");
          } else {
            pi_range(out, &n, cap, ncpu);
          }
        } else {
          return -1;
        }
        out[n] = '\0';
        return n;
      }
    }
    return -1;
  }

  if (pi_prefix(path, "/sys/devices/system/node/", &r)) {
    if (fs_streq(r, "online") || fs_streq(r, "possible")) {
      pi_s(out, &n, cap, "0\n");
    } else if (fs_streq(r, "node0/cpumap")) {
      pi_hex_mask(out, &n, cap, all_mask);
      pi_s(out, &n, cap, "\n");
    } else if (fs_streq(r, "node0/cpulist")) {
      pi_range(out, &n, cap, ncpu);
    } else {
      return -1;
    }
    out[n] = '\0';
    return n;
  }

  return -1;
}

static int proc_info_is_file(const char *path) {
  if (!path) return 0;
  if (fs_streq(path, "/proc/cpuinfo")) return 1;
  char tmp[64];
  return proc_sysfs_render(path, tmp, (int)sizeof tmp) >= 0;
}

static int proc_info_is_dir(const char *path) {
  if (!path || path[0] != '/') return 0;
  if (fs_streq(path, "/sys") || fs_streq(path, "/sys/devices") ||
      fs_streq(path, "/sys/devices/system") ||
      fs_streq(path, "/sys/devices/system/cpu") ||
      fs_streq(path, "/sys/devices/system/node") ||
      fs_streq(path, "/sys/devices/system/node/node0"))
    return 1;
  const char *r = 0;
  uint32_t cid = 0, cidx = 0;
  if (pi_prefix(path, "/sys/devices/system/cpu/cpu", &r) &&
      pi_parse_u32(r, &cid, &r) && cid < proc_cpu_count()) {
    if (r[0] == '\0' || fs_streq(r, "/topology") || fs_streq(r, "/cache") ||
        fs_streq(r, "/regs") || fs_streq(r, "/regs/identification") ||
        fs_streq(r, "/cpufreq"))
      return 1;
    const char *idxp = 0;
    if (pi_prefix(r, "/cache/index", &idxp) &&
        pi_parse_u32(idxp, &cidx, &r) && cidx < 4u && r[0] == '\0')
      return 1;
  }
  return 0;
}

static int proc_cpuinfo_block(uint32_t idx, uint32_t ncpu, char *out, int cap) {
#if defined(__x86_64__)
  char vendor[16];
  char brand[52];
  uint32_t family = 6, model = 0, stepping = 0, mhz = 3000;
  uint32_t a, b, c, d;
  __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0u));
  *(uint32_t *)(vendor + 0) = b;
  *(uint32_t *)(vendor + 4) = d;
  *(uint32_t *)(vendor + 8) = c;
  vendor[12] = '\0';
  __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1u));
  stepping = a & 0xFu;
  model = (a >> 4) & 0xFu;
  family = (a >> 8) & 0xFu;
  if (family == 0xFu) family += (a >> 20) & 0xFFu;
  if (family == 6u || family >= 0xFu) model += ((a >> 16) & 0xFu) << 4;
  uint32_t ext_max = 0;
  __asm__ volatile("cpuid" : "=a"(ext_max), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u));
  brand[0] = '\0';
  if (ext_max >= 0x80000004u) {
    for (uint32_t leaf = 0; leaf < 3u; leaf++) {
      __asm__ volatile("cpuid"
                       : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                       : "a"(0x80000002u + leaf));
      *(uint32_t *)(brand + leaf * 16u + 0u) = a;
      *(uint32_t *)(brand + leaf * 16u + 4u) = b;
      *(uint32_t *)(brand + leaf * 16u + 8u) = c;
      *(uint32_t *)(brand + leaf * 16u + 12u) = d;
    }
    brand[48] = '\0';
  }
  if (brand[0] == '\0') {
    const char *fb = "HobbyOS x86_64 Processor";
    int k = 0;
    while (fb[k] && k < 48) { brand[k] = fb[k]; k++; }
    brand[k] = '\0';
  }
  extern uint64_t timer_tsc_per_ms(void);
  uint64_t tpm = timer_tsc_per_ms();
  if (tpm >= 100000u) mhz = (uint32_t)(tpm / 1000u);
  const char *btrim = brand;
  while (*btrim == ' ') btrim++;

  int n = 0;
  pi_s(out, &n, cap, "processor\t: "); pi_u(out, &n, cap, idx); pi_s(out, &n, cap, "\n");
  pi_s(out, &n, cap, "vendor_id\t: "); pi_s(out, &n, cap, vendor); pi_s(out, &n, cap, "\n");
  pi_s(out, &n, cap, "cpu family\t: "); pi_u(out, &n, cap, family); pi_s(out, &n, cap, "\n");
  pi_s(out, &n, cap, "model\t\t: "); pi_u(out, &n, cap, model); pi_s(out, &n, cap, "\n");
  pi_s(out, &n, cap, "model name\t: "); pi_s(out, &n, cap, btrim); pi_s(out, &n, cap, "\n");
  pi_s(out, &n, cap, "stepping\t: "); pi_u(out, &n, cap, stepping); pi_s(out, &n, cap, "\n");
  pi_s(out, &n, cap, "cpu MHz\t\t: "); pi_u(out, &n, cap, mhz); pi_s(out, &n, cap, ".000\n");
  pi_s(out, &n, cap, "cache size\t: 1024 KB\n");
  pi_s(out, &n, cap, "physical id\t: 0\n");
  pi_s(out, &n, cap, "siblings\t: "); pi_u(out, &n, cap, ncpu); pi_s(out, &n, cap, "\n");
  pi_s(out, &n, cap, "core id\t\t: "); pi_u(out, &n, cap, idx); pi_s(out, &n, cap, "\n");
  pi_s(out, &n, cap, "cpu cores\t: "); pi_u(out, &n, cap, ncpu); pi_s(out, &n, cap, "\n");
  pi_s(out, &n, cap, "apicid\t\t: "); pi_u(out, &n, cap, idx); pi_s(out, &n, cap, "\n");
  pi_s(out, &n, cap, "initial apicid\t: "); pi_u(out, &n, cap, idx); pi_s(out, &n, cap, "\n");
  pi_s(out, &n, cap, "fpu\t\t: yes\nfpu_exception\t: yes\ncpuid level\t: 13\nwp\t\t: yes\n");
  pi_s(out, &n, cap, "flags\t\t: fpu vme de pse tsc msr pae mce cx8 apic sep mtrr pge mca cmov pat pse36 clflush mmx fxsr sse sse2 ht syscall nx lm tsc_known_freq pni pclmulqdq ssse3 fma cx16 sse4_1 sse4_2 x2apic movbe popcnt aes xsave avx f16c rdrand hypervisor avx2 bmi1 bmi2\n");
  pi_s(out, &n, cap, "bogomips\t: "); pi_u(out, &n, cap, (uint64_t)mhz * 2u); pi_s(out, &n, cap, ".00\n");
  pi_s(out, &n, cap, "clflush size\t: 64\ncache_alignment\t: 64\naddress sizes\t: 48 bits physical, 48 bits virtual\n\n");
  out[n] = '\0';
  return n;
#else
  (void)ncpu;
  /* Authentic Linux AArch64 /proc/cpuinfo (required by Chrome ARM64 cpuinfo
     / XNNPACK / TFLite initialization, which parses CPU implementer & part). */
  int n = 0;
  pi_s(out, &n, cap, "processor\t: "); pi_u(out, &n, cap, idx); pi_s(out, &n, cap, "\n");
  pi_s(out, &n, cap, "BogoMIPS\t: 125.00\n");
  pi_s(out, &n, cap, "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 cpuid\n");
  pi_s(out, &n, cap, "CPU implementer\t: 0x41\n");
  pi_s(out, &n, cap, "CPU architecture: 8\n");
  pi_s(out, &n, cap, "CPU variant\t: 0x0\n");
  pi_s(out, &n, cap, "CPU part\t: 0xd03\n");
  pi_s(out, &n, cap, "CPU revision\t: 4\n\n");
  out[n] = '\0';
  return n;
#endif
}

static int file_read_procinfo(struct process *cur, struct file *f, char *ubuf,
                              int size) {
  if (!f || size <= 0) return 0;
  {
    extern int linux_compat_procfs_read(struct process *p, const char *path,
                                        uint32_t *cursor, char *ubuf, int size)
        __attribute__((weak));
    if (linux_compat_procfs_read) {
      int pr = linux_compat_procfs_read(current_process(), f->path,
                                        &f->maps_cursor, ubuf, size);
      if (pr >= 0) return pr;
    }
  }
  {
    int pr = linux_procfs_read(cur, f, ubuf, size);
    if (pr >= 0) return pr;
  }
  if (fs_streq(f->path, "/proc/cpuinfo")) {
    uint32_t ncpu = proc_cpu_count();
    uint32_t idx = f->maps_cursor >> 10;
    uint32_t off = f->maps_cursor & 0x3FFu;
    int used = 0;
    char blk[768];
    while (used < size && idx < ncpu) {
      int n = proc_cpuinfo_block(idx, ncpu, blk, (int)sizeof blk);
      if (off >= (uint32_t)n) { idx++; off = 0; continue; }
      int chunk = n - (int)off;
      if (chunk > size - used) chunk = size - used;
      for (int k = 0; k < chunk; k++) ubuf[used + k] = blk[off + (uint32_t)k];
      used += chunk;
      off += (uint32_t)chunk;
      if ((int)off >= n) { idx++; off = 0; }
    }
    f->maps_cursor = (idx << 10) | (off & 0x3FFu);
    return used;
  }
  int sr = linux_sysfs_drm_read(f->path, f->maps_cursor, ubuf, size);
  if (sr >= 0) {
    f->maps_cursor += (uint32_t)sr;
    return sr;
  }
  char tmp[64];
  int len = proc_sysfs_render(f->path, tmp, (int)sizeof tmp);
  if (len <= 0 || f->maps_cursor >= (uint32_t)len) return 0;
  int rem = len - (int)f->maps_cursor;
  int chunk = rem < size ? rem : size;
  for (int k = 0; k < chunk; k++) ubuf[k] = tmp[f->maps_cursor + (uint32_t)k];
  f->maps_cursor += (uint32_t)chunk;
  return chunk;
}

int file_open(struct process *cur, const char *filename, int flags) {
  return file_open_mode(cur, filename, flags, 0666);
}

/* cp/ext2: open(2) with its mode argument.  Only the ext2 volume stores
 * permission bits; FAT16/NFS ignore `mode` exactly as file_open always did. */
int file_open_mode(struct process *cur, const char *filename, int flags,
                   int mode) {
  cur = process_group(cur); /* P1 (D7): the fd table + cwd are group state */
  if (!cur || cur->num_open_fds >= MAX_OPEN_FDS) return -EMFILE;

  /* L58 probe: the walker's directory opens failed with ENOENT while stat()
   * on the same path succeeded.  One row per open of an /NFS path names the
   * flags the kernel actually received and the fd count it started from. */
  if (filename && filename[0] == '/' && filename[1] == 'N' &&
      filename[2] == 'F' && filename[3] == 'S') {
    static int opn_rows;
    if (opn_rows < 40) {
      opn_rows++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[OPN] path=");
      kl_s(&kl, filename);
      kl_s(&kl, " flags=");
      kl_i(&kl, flags);
      kl_s(&kl, " nfds=");
      kl_i(&kl, cur->num_open_fds);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }

  /* M5c: a VFS bind may move this path onto another filesystem, so a native
   * absolute open() must see the same namespace a compat openat() does (that
   * path canonicalises through vfs_abs_path before calling in here).  Only an
   * actually-translated name is substituted; with no bind registered this is
   * one table-length check and `filename` is untouched. */
  char vpath[VFS_PATH_MAX];
  if (filename && vfs_bind_count() != 0) {
    char vabs[VFS_PATH_MAX];
    if (vfs_abs_path(filename, vabs, sizeof vabs) == 0 &&
        vfs_bind_translate(vabs, vpath, sizeof vpath) == 1)
      filename = vpath;
  }

  struct file *f = file_alloc();
  if (!f) return -ENFILE; /* C1-k5 (C8-game stop 2): the SYSTEM table, as Linux */
  f->open_flags = (uint32_t)flags;
  /* Remember the name this fd was opened under: /proc/self/fd/N is a link to
     it, and re-opening through that link must go back to the SAME file.  The
     VFS-resolved absolute form is what Linux prints. */
  f->path[0] = '\0';
  if (filename) {
    char absp[VFS_PATH_MAX];
    if (vfs_abs_path(filename, absp, sizeof absp) == 0)
      fs_copy_path(f->path, absp);
    else
      fs_copy_path(f->path, filename);
  }
  f->maps_cursor = 0;

  /* Defense-in-depth chroot confinement before virtual /dev or /proc shortcuts. */
  struct process *caller_task = current_process();
  if (caller_task && (caller_task->abi_flags & PROC_FLAG_LINUX_ABI)) {
    extern int linux_ns_has_chroot(struct process *p) __attribute__((weak));
    extern int linux_ns_chroot_allows(struct process *p, const char *abs)
        __attribute__((weak));
    if (linux_ns_has_chroot && linux_ns_has_chroot(caller_task)) {
      const char *chk = f->path[0] ? f->path : filename;
      if (!chk || !linux_ns_chroot_allows ||
          !linux_ns_chroot_allows(caller_task, chk)) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return -ENOENT;
      }
    }
  }

  /* GB-017: /dev/null and /dev/urandom are virtual device nodes served by
   * the file layer (independent of GB-014's syscall-table routing, per the
   * coordinator's 2026-10-18 note).  /dev/null: write-sink, EOF-on-read.
   * /dev/urandom: entropy file backed by the F1.4 pool (net_get_random_bytes),
   * never a silently-short read.  O_WRONLY/O_RDONLY are not enforced on the
   * node itself; Linux tolerates either for these.  The kernel is
   * freestanding, so the equality check is byte-wise (no libc strcmp). */
  if (filename && filename[0] == '/' &&
      filename[1] == 'd' && filename[2] == 'e' && filename[3] == 'v' &&
      filename[4] == '/') {
    const char *rest = filename + 4;
    int isnull = fs_streq(rest, "/null");
    int iszero = fs_streq(rest, "/zero");
    int isurand = fs_streq(rest, "/urandom") || fs_streq(rest, "/random");
    int isinput = fs_streq(rest, "/input/event0");
    int isfb = fs_streq(rest, "/fb0");
    int isconsole = fs_streq(rest, "/console") || fs_streq(rest, "/tty");
    int isgpu = fs_streq(rest, "/gpu");
    int isntsync = fs_streq(rest, "/ntsync");
    int isvport = fs_has_prefix(rest, "/virtio-ports/");
    int isptmx = fs_streq(rest, "/ptmx");
    int isptsdir = fs_streq(rest, "/pts") || fs_streq(rest, "/pts/");
    int pts_num = fs_has_prefix(rest, "/pts/") ? fs_parse_pts_num(rest + 5) : -1;
    /* /dev/fd -> /proc/self/fd, /dev/fd/<N>, /dev/stdin|stdout|stderr */
    int fd_alias = -1;
    if (fs_streq(rest, "/stdin")) fd_alias = 0;
    else if (fs_streq(rest, "/stdout")) fd_alias = 1;
    else if (fs_streq(rest, "/stderr")) fd_alias = 2;
    else if (rest[0] == '/' && rest[1] == 'f' && rest[2] == 'd' && rest[3] == '/') {
      const char *np = rest + 4;
      if (*np >= '0' && *np <= '9') {
        unsigned v = 0;
        int ok = 1;
        for (; *np; np++) {
          if (*np < '0' || *np > '9') { ok = 0; break; }
          v = v * 10u + (unsigned)(*np - '0');
          if (v > 100000u) { ok = 0; break; }
        }
        if (ok) fd_alias = (int)v;
      }
    }
    if (fd_alias >= 0) {
      f->type = FILE_TYPE_EMPTY;
      f->ref_count = 0;
      char target[VFS_PATH_MAX];
      int rr = file_path_of(cur, fd_alias, target, sizeof target);
      if (rr == -EBADF) return -ENOENT;
      if (rr == 0 && target[0] == '/')
        return file_open_mode(cur, target, flags, mode);
      /* Nameless fd (pipe, socket, memfd, console — e.g. bash process substitution
         `exec > >(exec cat)` opening /dev/fd/63): dup the open description. */
      int dupfd = file_dup(cur, fd_alias);
      return dupfd >= 0 ? dupfd : -ENOENT;
    }
    if (fs_streq(rest, "/fd")) {
      f->type = FILE_TYPE_PROCFD;
      f->procfd.target_pid = 0;
      f->procfd.cursor = 0;
      f->open_flags = (uint32_t)flags;
      int pdfd = fd_install(cur, f);
      if (pdfd == -1) { f->type = FILE_TYPE_EMPTY; f->ref_count = 0; return -EMFILE; }
      return pdfd;
    }
    int matched_dev = 1;
    if (isntsync) {
      int nr = ntsync_dev_open(f);
      if (nr < 0) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return nr;
      }
      f->type = FILE_TYPE_NTSYNC;
      f->open_flags = (uint32_t)flags;
    } else if (isnull) {
      f->type = FILE_TYPE_DEVNULL;
      f->open_flags = (uint32_t)flags;
    } else if (iszero) {
      f->type = FILE_TYPE_DEVZERO;
      f->open_flags = (uint32_t)flags;
    } else if (isurand) {
      f->type = FILE_TYPE_DEVURANDO;
      f->open_flags = (uint32_t)flags;
    } else if (isinput) {
      f->type = FILE_TYPE_DEVINPUT;
      f->open_flags = (uint32_t)flags;
      /* GB-173: opening the node claims the key channel for this process. */
      evdev_owner = cur;
      evdev_owner_pid = cur->pid;
      cur->evdev_qhead = 0;
      cur->evdev_qtail = 0;
      cur->evdev_read_once = 0;
    } else if (isfb) {
      f->type = FILE_TYPE_DEVFB;
      f->open_flags = (uint32_t)flags;
    } else if (isconsole) {
      f->type = FILE_TYPE_CONSOLE;
      f->open_flags = (uint32_t)flags;
    } else if (isgpu) {
      f->type = FILE_TYPE_DEVGPU;
      f->open_flags = (uint32_t)flags;
    } else if (nv_drm_present() &&
               (fs_streq(rest, "/dri") || fs_streq(rest, "/dri/"))) {
      f->type = FILE_TYPE_DRIDIR;
      f->dridir.cursor = 0;
      f->open_flags = (uint32_t)flags;
    } else if (nv_drm_present() && fs_streq(rest, "/dri/renderD128")) {
      int dr = nv_drm_open_node(f, NV_DRM_FD_RENDER, (uint32_t)flags);
      if (dr < 0) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return dr;
      }
    } else if (nv_drm_present() && fs_streq(rest, "/dri/card0")) {
      int dr = nv_drm_open_node(f, NV_DRM_FD_CARD, (uint32_t)flags);
      if (dr < 0) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return dr;
      }
    } else if (linux_snd_path_minor(filename) >= 0) {
      int sminor = linux_snd_path_minor(filename);
      int sr = linux_snd_open(sminor, (uint32_t)flags);
      if (sr < 0) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return sr;
      }
      f->type = FILE_TYPE_DEVSND;
      f->snd.minor = sminor;
      f->open_flags = (uint32_t)flags;
    } else if (fs_streq(rest, "/hbrdp")) {
      void *hp = 0;
      int hr = hbrdp_file_open(f, &hp);
      if (hr < 0) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return hr;
      }
      f->type = FILE_TYPE_HBRDP;
      f->drm.priv = hp;
      f->open_flags = (uint32_t)flags;
    } else if (isptmx) {
      if (flags & O_DIRECTORY) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return -ENOTDIR;
      }
      int pr = l_pty_open_ptmx(f, cur, (uint32_t)flags);
      if (pr < 0) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return pr;
      }
    } else if (isptsdir) {
      if ((flags & 3) != 0) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return -EISDIR;
      }
      f->type = FILE_TYPE_PTSDIR;
      f->ptsdir.cursor = 0;
      f->open_flags = (uint32_t)flags;
    } else if (pts_num >= 0) {
      if (flags & O_DIRECTORY) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return -ENOTDIR;
      }
      int pr = l_pty_open_slave(f, cur, pts_num, (uint32_t)flags);
      if (pr < 0) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return pr;
      }
    } else if (isvport) {
      const char *vname = rest + 14; /* skip "/virtio-ports/" */
      if (*vname == '\0') {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return -ENOENT;
      }
      int vid = virtio_serial_port_open(vname);
      if (vid < 0) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return vid;
      }
      f->type = FILE_TYPE_VPORT;
      f->vport.port_id = vid;
      f->open_flags = (uint32_t)flags;
    } else if (blkdev_find_by_path(f->path[0] ? f->path : filename) >= 0) {
      int bid = blkdev_find_by_path(f->path[0] ? f->path : filename);
      const struct blkdev_info *bd = blkdev_get(bid);
      if (flags & O_DIRECTORY) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return -ENOTDIR;
      }
      if (bd && bd->ro && ((flags & 3) != 0)) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return -EROFS;
      }
      f->type = FILE_TYPE_BLKDEV;
      f->blkdev.dev_id = bid;
      f->blkdev.cursor = 0;
      f->open_flags = (uint32_t)flags;
    } else {
      /* Do NOT shadow /dev/shm (tmpfs) or on-disk ext2 /dev entries:
         fall through to VFS mount resolution below. */
      matched_dev = 0;
    }
    if (matched_dev) {
      int dfd = fd_install(cur, f);
      if (dfd == -1) {
        if (f->type == FILE_TYPE_NTSYNC) ntsync_file_release(f); /* C2-ntsync */
        else if (f->type == FILE_TYPE_DRM) nv_drm_file_release(f);
        else if (f->type == FILE_TYPE_HBRDP) {
          hbrdp_file_release(f->drm.priv);
          f->drm.priv = 0;
        } else if (f->type == FILE_TYPE_PTY) {
          l_pty_release(f->pty.slot, f->pty.is_master);
        } else if (f->type == FILE_TYPE_VPORT) {
          (void)virtio_serial_port_release(f->vport.port_id);
        }
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return -EMFILE;
      }
      return dfd;
    }
  }

  /* M6 launch plumbing: /proc/self/maps and /proc/<own-pid>/maps */
  if (f->path[0] && (fs_streq(f->path, "/proc/self/maps") ||
                     linux_procfs_is_pid_maps(cur, f->path))) {
    if (flags & O_DIRECTORY) {
      f->type = FILE_TYPE_EMPTY;
      f->ref_count = 0;
      return -ENOTDIR;
    }
    f->type = FILE_TYPE_PROCMAPS;
    f->maps_cursor = 0;
    int mpfd = fd_install(cur, f);
    if (mpfd == -1) { f->type = FILE_TYPE_EMPTY; f->ref_count = 0; return -EMFILE; }
    return mpfd;
  }

  /* Gate C1/C2: /proc/self/task and /proc/<pid>/task directory */
  {
    int tgrp_pid = 0;
    if (f->path[0] && linux_procfs_is_task_dir(cur, f->path, &tgrp_pid)) {
      f->type = FILE_TYPE_PROCTASK;
      f->proctask.target_pid = tgrp_pid;
      f->proctask.cursor = 0;
      f->open_flags = (uint32_t)flags;
      int tfd = fd_install(cur, f);
      if (tfd == -1) { f->type = FILE_TYPE_EMPTY; f->ref_count = 0; return -EMFILE; }
      return tfd;
    }
  }

  /* Synthetic /proc/cpuinfo, /sys/devices/system/{cpu,node}, sysfs DRM PCI
     discovery files, Gate C1/C2 /proc + /etc/resolv.conf, and sandbox
     /proc/self/{status,uid_map,gid_map,setgroups} + /proc/sys streams. */
  {
    int pferr = 0;
    if (f->path[0] && linux_procfs_open_file_check(cur, f->path, &pferr) < 0) {
      f->type = FILE_TYPE_EMPTY;
      f->ref_count = 0;
      return pferr;
    }
    extern int linux_compat_procfs_is_file(struct process *p, const char *path)
        __attribute__((weak));
    int is_lproc =
        (f->path[0] && linux_compat_procfs_is_file &&
         linux_compat_procfs_is_file(caller_task, f->path));
    if (f->path[0] &&
        (proc_info_is_file(f->path) || linux_sysfs_drm_is_file(f->path) ||
         is_lproc || linux_procfs_is_file(cur, f->path, flags))) {
      if (flags & O_DIRECTORY) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return -ENOTDIR;
      }
      f->type = FILE_TYPE_PROCINFO;
      f->maps_cursor = 0;
      int pifd = fd_install(cur, f);
      if (pifd == -1) { f->type = FILE_TYPE_EMPTY; f->ref_count = 0; return -EMFILE; }
      return pifd;
    }
  }
  if (f->path[0] && linux_sysfs_drm_is_dir(f->path)) {
    f->type = FILE_TYPE_DRIDIR;
    f->dridir.cursor = 0;
    f->open_flags = (uint32_t)flags;
    int sdf = fd_install(cur, f);
    if (sdf == -1) { f->type = FILE_TYPE_EMPTY; f->ref_count = 0; return -EMFILE; }
    return sdf;
  }

  /* Virtual /proc, /proc/net, /proc/<pid>/{,fd,fdinfo,net,attr} dirs */
  {
    int pd_pid = 0, pd_err = 0;
    int pdr = f->path[0]
                  ? linux_procfs_open_dir(cur, f->path, &pd_pid, &pd_err)
                  : 0;
    if (pdr < 0) {
      f->type = FILE_TYPE_EMPTY;
      f->ref_count = 0;
      return pd_err;
    }
    if (pdr > 0) {
      f->type = FILE_TYPE_PROCFD;
      f->procfd.target_pid = pd_pid;
      f->procfd.cursor = 0;
      f->open_flags = (uint32_t)flags;
      int pdfd = fd_install(cur, f);
      if (pdfd == -1) { f->type = FILE_TYPE_EMPTY; f->ref_count = 0; return -EMFILE; }
      return pdfd;
    }
  }

  /* Virtual sandbox procfs directories (e.g. /proc/self/fdinfo, /proc/sys). */
  {
    extern int linux_compat_procfs_is_dir(struct process *p, const char *path)
        __attribute__((weak));
    if (f->path[0] && linux_compat_procfs_is_dir &&
        linux_compat_procfs_is_dir(caller_task, f->path)) {
      f->type = FILE_TYPE_PROCFD;
      f->procfd.target_pid = 0;
      f->procfd.cursor = 0;
      int pdfd = fd_install(cur, f);
      if (pdfd == -1) { f->type = FILE_TYPE_EMPTY; f->ref_count = 0; return -EMFILE; }
      return pdfd;
    }
  }

  /* GB-020: O_DIRECTORY opens a directory fd (getdents64).  Route it before
   * the regular FAT16 file path so a directory never reaches the file open
   * (which refuses dirs for boot-sector safety).  Missing target => ENOENT.
   *
   * L54: an NFS directory is a directory too.  This used to fall straight
   * into fat16_open_dir(), whose resolve fails for /NFS/... and returns
   * ENOENT — glibc/Mono turn that into DirectoryNotFoundException.  That is
   * exactly what killed Verse.ModLister.RebuildModList() the moment the
   * PLINQ stall was fixed.  Route NFS first, and only fall back to FAT16.
   *
   * The check runs whether or not O_DIRECTORY is set: Linux allows
   * open("/dir", O_RDONLY) and only fails read(2) with EISDIR, so a runtime
   * that opens the directory without the flag must get a directory fd too. */
  /* cp/ext2: a path on the /EXT data disk is opened by the ext2 driver.  A
   * symlink in it that leads off the volume (Wine's dosdevices/z: -> /)
   * hands back the redirected path, which then takes the normal FAT16/NFS
   * route below. */
  /* cp/sys: /tmp for a compat process is the tmpfs (tmpfs.h).  A symlink in
   * it that leaves /tmp hands back the redirected path, which then takes the
   * ext2 / FAT16 / NFS routes below. */
  /* Dispatch regular files & directories through the unified kernel VFS. */
  if (cur && (cur->abi_flags & PROC_FLAG_LINUX_ABI)) {
    extern int linux_cred_open_check(struct process *p, const char *abs_path,
                                     int flags) __attribute__((weak));
    if (linux_cred_open_check) {
      int perm_rc = linux_cred_open_check(current_process(),
                                          f->path[0] ? f->path : filename,
                                          flags);
      if (perm_rc != 0) {
        f->type = FILE_TYPE_EMPTY;
        f->ref_count = 0;
        return perm_rc;
      }
    }
    if (!(flags & 0x200000 /* L_O_PATH */) && linux_fifo_open) {
      const char *open_abs = f->path[0] ? f->path : filename;
      struct k_stat fks;
      int ffollow = (flags & 0x20000 /* O_NOFOLLOW */) ? 0 : 1;
      if (vfs_stat(open_abs, ffollow, &fks) == 0 &&
          (fks.st_mode & K_S_IFMT) == K_S_IFIFO) {
        if ((flags & O_CREAT) && (flags & O_EXCL)) {
          f->type = FILE_TYPE_EMPTY;
          f->ref_count = 0;
          return -EEXIST;
        }
        if (flags & O_DIRECTORY) {
          f->type = FILE_TYPE_EMPTY;
          f->ref_count = 0;
          return -ENOTDIR;
        }
        struct process *fifo_task =
            (caller_task && process_group(caller_task) == cur) ? caller_task
                                                               : cur;
        int frc = linux_fifo_open(fifo_task, f, &fks, flags);
        if (frc != 0) {
          f->vfs_mnt = 0;
          f->type = FILE_TYPE_EMPTY;
          f->ref_count = 0;
          return frc;
        }
        int ffd = fd_install(cur, f);
        if (ffd == -1) {
          if (linux_fifo_close) linux_fifo_close(f->fifo.slot, f->fifo.acc);
          f->type = FILE_TYPE_EMPTY;
          f->ref_count = 0;
          return -EMFILE;
        }
        return ffd;
      }
    }
  }
  int orc = vfs_open(f->path[0] ? f->path : filename, flags, mode, f);
  if (orc != 0) {
    f->vfs_mnt = 0;
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
    return orc;
  }
  if (f->type == FILE_TYPE_NFS) nfs_selfcheck(f);
  int fd = fd_install(cur, f);
  if (fd == -1) {
    if (f->vfs_mnt && f->vfs_mnt->ops && f->vfs_mnt->ops->close) {
      (void)f->vfs_mnt->ops->close(f->vfs_mnt, f);
    }
    f->vfs_mnt = 0;
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
    return -EMFILE;
  }

  return fd;
}

int file_connect(struct process *cur, uint32_t ip, uint16_t port, int protocol) {
  cur = process_group(cur); /* P1 (D7): fd table is group state */
  if (!cur || cur->num_open_fds >= MAX_OPEN_FDS) return -1;

  struct file *f = file_alloc();
  if (!f) return -1;

  struct socket_pcb* pcb = net_socket_create(protocol);
  if (!pcb) {
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
    return -1;
  }

  if (net_socket_connect(pcb, ip, port) != 0) {
    net_socket_close(pcb);
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
    return -1;
  }

  f->type = FILE_TYPE_SOCKET;
  f->socket.pcb = pcb;

  int fd = -1;
  fd = fd_install(cur, f);

  if (fd == -1) {
    net_socket_close(pcb);
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
  }

  return fd;
}

/* --- Phase F1 (browser.md A.1a): socket/select syscall support ---------- */

extern spinlock_t proc_lock;

/* A socket fd's global file slot, or NULL with *errp set: EBADF for an fd
 * outside the table, ENOTSOCK when the fd is open but is not a socket. */
static struct file *f1_socket_file(struct process *p, int fd, int *errp) {
  p = process_group(p); /* P1 (D7): the fd table is group state */
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) {
    *errp = EBADF;
    return 0;
  }
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) {
    *errp = EBADF;
    return 0;
  }
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->type != FILE_TYPE_SOCKET || !f->socket.pcb) {
    *errp = ENOTSOCK;
    return 0;
  }
  return f;
}

/* P4: shared AF_UNIX type validation for socket()/socketpair().  Returns the
 * K_UNIX_* type, or -errno.  SOCK_RAW and unknown types collapse to
 * EPROTONOSUPPORT (no ESOCKTNOSUPPORT in the frozen errno set, matching the
 * existing IP branch's documented v1 choice); stray bits are EINVAL. */
static int unix_type_of(int type) {
  if (type & ~(0xF | K_SOCK_CLOEXEC | K_SOCK_NONBLOCK)) return -EINVAL;
  switch (type & 0xF) {
  case K_SOCK_STREAM:
    return K_UNIX_STREAM;
  case K_SOCK_DGRAM:
    return K_UNIX_DGRAM;
  case K_SOCK_SEQPACKET:
    return K_UNIX_SEQPACKET;
  default:
    return -EPROTONOSUPPORT; /* SOCK_RAW etc. */
  }
}

int file_socket(struct process *p, int domain, int type, int protocol) {
  p = process_group(p); /* P1 (D7): fd table is group state */
  if (!p) return -EINVAL;

  if (domain == K_AF_UNIX) { /* P4 (D9) */
    if (protocol != 0) return -EPROTONOSUPPORT;
    int utype = unix_type_of(type);
    if (utype < 0) return utype;
    if (p->num_open_fds >= MAX_OPEN_FDS) return -EMFILE;

    struct file *f = file_alloc();
    if (!f) return -ENFILE; /* C1-k5: the system table */
    struct usock *u = usock_alloc_single(utype);
    if (!u) {
      f->type = FILE_TYPE_EMPTY;
      f->ref_count = 0;
      return -EMFILE;
    }
    f->type = FILE_TYPE_UNIXSOCK;
    f->usock.ptr = u;
    f->usock.end = 0;

    int fd = -1;
    fd = fd_install(p, f);
    if (fd == -1) {
      usock_close(u, 0);
      f->type = FILE_TYPE_EMPTY;
      f->ref_count = 0;
      return -EMFILE;
    }
    if (type & K_SOCK_CLOEXEC) fd_cloexec_set(p->fd_cloexec, fd);
    if (type & K_SOCK_NONBLOCK) usock_set_nonblock(u, 0, 1);
    return fd;
  }

  if (domain != K_AF_INET) return -EAFNOSUPPORT;

  int proto;
  if (type == K_SOCK_STREAM) {
    if (protocol != 0 && protocol != K_IPPROTO_TCP) return -EPROTONOSUPPORT;
    proto = IP_PROTO_TCP;
  } else if (type == K_SOCK_DGRAM) {
    if (protocol != 0 && protocol != K_IPPROTO_UDP) return -EPROTONOSUPPORT;
    proto = IP_PROTO_UDP;
  } else {
    /* No ESOCKTNOSUPPORT in the frozen errno set; documented v1 choice. */
    return -EPROTONOSUPPORT;
  }

  if (p->num_open_fds >= MAX_OPEN_FDS) return -EMFILE;

  struct file *f = file_alloc();
  if (!f) return -ENFILE; /* C1-k5: the system table */

  struct socket_pcb *pcb = net_socket_create(proto);
  if (!pcb) {
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
    return -ENFILE;
  }

  f->type = FILE_TYPE_SOCKET;
  f->socket.pcb = pcb;

  int fd = -1;
  fd = fd_install(p, f);

  if (fd == -1) {
    net_socket_close(pcb);
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
    return -EMFILE;
  }
  return fd;
}

/* P4 (D4): connect() on an AF_UNIX endpoint is -EOPNOTSUPP (pairs are born
 * connected; no pathname namespace in v1). */
static int f1_unix_guard(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return 0;
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return 0;
  return gfile(g_fd)->type == FILE_TYPE_UNIXSOCK;
}

int file_socket_connect(struct process *p, int fd, uint32_t ip_be,
                        uint16_t port_be) {
  if (f1_unix_guard(p, fd)) return -EOPNOTSUPP;
  int err = 0;
  struct file *f = f1_socket_file(p, fd, &err);
  if (!f) return -err;

  struct socket_pcb *pcb = f->socket.pcb;
  uint16_t port = ntohs(port_be); /* the stack keeps ports host-order */

  /* GB-308: 127.0.0.1 is answered in-kernel -- pair with the listener and
   * return, so a loopback connect never waits on a SYN that no stack sends. */
  {
    int lo = net_socket_connect_lo(pcb, ip_be, port_be);
    if (lo > 0) {
      pcb->connect_started = 1;
      pcb->connect_err = 0;
      return 0;
    }
    if (lo < 0) return lo;
  }

  if (pcb->state == SOCKET_ESTABLISHED && pcb->connect_started &&
      pcb->connect_err == 0) {
    /* Already connected.  Linux says EISCONN; that errno is not in the
     * frozen set, so v1 reports EINVAL (documented in the report). */
    return -EINVAL;
  }

  if (pcb->nonblock) {
    if (net_socket_connect_start(pcb, ip_be, port) != 0) return -EIO;
    /* TCP: handshake in flight.  Completion is observed through select()
     * writability (F1.2/F1.3) and getsockopt(SO_ERROR). */
    return (pcb->protocol == IP_PROTO_TCP) ? -EINPROGRESS : 0;
  }

  if (net_socket_connect(pcb, ip_be, port) != 0) {
    return -(pcb->connect_err ? pcb->connect_err : ETIMEDOUT);
  }
  return 0;
}

/* ---- P6.1 (browser.md section 6): advisory record locks -----------------
 *
 * cp/ext2b: the lock table moved to the generic manager (vfs_lock.c), keyed
 * by (filesystem id, inode) so every filesystem -- not only FAT16 -- and both
 * the native and the compat syscall faces share one namespace.  What SQLite
 * relies on is unchanged: locks belong to the PROCESS (process-group pid); a
 * process never conflicts with itself (its overlapping request replaces its
 * own range); closing any fd of the file drops that process's locks on it;
 * len == 0 means "to EOF".
 *
 * FAT16 identity: the directory-entry location, unique per file -- stable
 * across separate opens of one file and distinct for empty files (whose
 * start_cluster is 0 for all of them).
 *
 * cp-sync (merge of main): main's GB-308 made F_SETLKW block here, because on
 * main this function also served the compat (glibc) fcntl.  On this tree the
 * compat F_SETLK/F_SETLKW/F_OFD_* rows are vfs_compat.c's vx_fcntl, which
 * really waits (the rewound-syscall park, EDEADLK on a POSIX cycle) and is the
 * path OpenJDK's FileChannel.lock() takes.  This function is the NATIVE face
 * only, and keeps its one-attempt contract below.
 */

static uint64_t file_lock_id(const struct file *f) {
  return ((uint64_t)f->fat16.dir_sector << 16) |
         ((uint64_t)f->fat16.dir_offset & 0xFFFFu);
}

/* cp/ext2b: the lock key of an open file (vfs_lock.h).  A key names the FILE,
 * not the open: two opens of one file must see each other's locks.  Types
 * with no inode identity (pipes, sockets, /dev nodes, memfd) get a key unique
 * to their open file description, which is what Linux's per-inode locks
 * amount to for an object that has exactly one description family. */
void file_lock_key(const struct file *f, struct vfs_lock_key *key) {
  key->fsid = VFS_LKFS_ANON;
  key->ino = (uint64_t)(int64_t)f->gidx + 1;
  switch (f->type) {
  case FILE_TYPE_FAT16:
    key->fsid = VFS_LKFS_FAT16;
    key->ino = file_lock_id(f);
    break;
  case FILE_TYPE_EXT2:
  case FILE_TYPE_EXT2DIR:
    key->fsid = VFS_LKFS_EXT2;
    key->ino = f->ext2.ino;
    break;
  case FILE_TYPE_NFS:
  case FILE_TYPE_NFSDIR: {
    /* FNV-1a over the file handle: stable for the file across opens. */
    uint64_t h = 1469598103934665603ULL;
    uint32_t n = f->nfs.fh.len <= NFS_FH_MAX ? f->nfs.fh.len : 0;
    for (uint32_t i = 0; i < n; i++) {
      h ^= f->nfs.fh.data[i];
      h *= 1099511628211ULL;
    }
    key->fsid = VFS_LKFS_NFS | ((uint32_t)f->nfs.mount_idx & 0xFFu);
    key->ino = h;
    break;
  }
  case FILE_TYPE_TMPFS:
  case FILE_TYPE_TMPFSDIR:
    /* cp/sys's identity, unchanged: (K_DEV_TMPFS, ino) with the top bit set */
    key->fsid = VFS_LKFS_TMPFS;
    key->ino = VFS_LK_TMPFS_ID_BIT | tmpfs_file_ino((struct file *)f);
    break;
  default:
    break;
  }
}

/* User-ABI struct flock (LP64: 2 + 2 + 8 + 8 + 4 bytes + 4 pad = 32,
 * K_FLOCK_SIZE in fs.h).  Parsed byte-wise: never a wide load through a
 * user pointer. */
#define K_FLOCK_OFF_TYPE   0
#define K_FLOCK_OFF_WHENCE 2
#define K_FLOCK_OFF_START  8
#define K_FLOCK_OFF_LEN    16
#define K_FLOCK_OFF_PID    24

static int64_t fs_ld64(const uint8_t *p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; i++) v |= ((uint64_t)p[i]) << (8 * i);
  return (int64_t)v;
}

static void fs_st64(uint8_t *p, int64_t v) {
  uint64_t u = (uint64_t)v;
  for (int i = 0; i < 8; i++) p[i] = (uint8_t)(u >> (8 * i));
}

static void fs_st32(uint8_t *p, int v) {
  uint32_t u = (uint32_t)v;
  p[0] = (uint8_t)u;
  p[1] = (uint8_t)(u >> 8);
  p[2] = (uint8_t)(u >> 16);
  p[3] = (uint8_t)(u >> 24);
}

/* The pre-manager single-id API: a FAT16 dir-entry id, or (cp-sys) a tmpfs
 * id with the top bit set.  Kept so callers written against it still release
 * the right locks. */
void file_locks_release(int pid, uint64_t file_id) {
  struct vfs_lock_key k;
  k.fsid = (file_id & VFS_LK_TMPFS_ID_BIT) ? VFS_LKFS_TMPFS : VFS_LKFS_FAT16;
  k.ino = file_id;
  vfs_lock_release_posix(pid, &k);
}

void file_locks_release_pid(int pid) { vfs_lock_release_tgid(pid); }

/* The NATIVE F_GETLK/F_SETLK/F_SETLKW face (SYS_FCNTL 68, SQLite's unix
 * VFS), now on the generic manager so native and compat processes share one
 * lock namespace.  Its documented native contract is kept: the kernel never
 * blocks (F_SETLKW is one attempt; the libc wrapper supplies the bounded
 * retry), the descriptor's access mode is not checked, len == 0 means "to
 * EOF", and `uarg` is a user pointer whose range + alignment the trap layer
 * has validated.  The compat rows (vfs_compat.c) implement the full Linux
 * semantics (blocking, EBADF on access mode, negative l_len, OFD locks). */
static int file_lock_fcntl(struct process *pg, struct file *f, int cmd,
                           uint64_t uarg) {
  /* cp/sys + cp/ext2b: FAT16, ext2 and tmpfs files take native record locks
     (the key is file_lock_key's: tmpfs keeps cp-sys's identity). */
  int is_tmpfs = (f->type == FILE_TYPE_TMPFS || f->type == FILE_TYPE_TMPFSDIR);
  if (f->type != FILE_TYPE_FAT16 && f->type != FILE_TYPE_EXT2 && !is_tmpfs)
    return -EINVAL;
  if (!uarg) return -EFAULT;
  const uint8_t *u = (const uint8_t *)uarg;
  int type = (int)(int16_t)((uint16_t)u[K_FLOCK_OFF_TYPE] |
                            ((uint16_t)u[K_FLOCK_OFF_TYPE + 1] << 8));
  int whence = (int)(int16_t)((uint16_t)u[K_FLOCK_OFF_WHENCE] |
                              ((uint16_t)u[K_FLOCK_OFF_WHENCE + 1] << 8));
  int64_t start = fs_ld64(u + K_FLOCK_OFF_START);
  int64_t len = fs_ld64(u + K_FLOCK_OFF_LEN);
  if (type != K_F_RDLCK && type != K_F_WRLCK && type != K_F_UNLCK)
    return -EINVAL;
  if (len < 0) return -EINVAL;

  /* Resolve whence against the open handle's cursor / size (SQLite uses
   * SEEK_SET; CUR/END are supported for completeness). */
  if (whence == 1) { /* SEEK_CUR */
    start += f->type == FILE_TYPE_EXT2 ? (int64_t)f->ext2.cursor
             : is_tmpfs                ? (int64_t)f->tmpfs.cursor
                                       : (int64_t)f->fat16.cursor;
  } else if (whence == 2) { /* SEEK_END */
    start += f->type == FILE_TYPE_EXT2 ? ext2v_size(f)
             : is_tmpfs                ? tmpfs_size(f)
                                       : (int64_t)f->fat16.entry.file_size;
  } else if (whence != 0) {
    return -EINVAL;
  }
  if (start < 0) return -EINVAL;

  struct vfs_lock_req rq;
  file_lock_key(f, &rq.key);
  rq.kind = VFS_LK_POSIX;
  rq.owner = pg->pid;
  rq.pid = pg->pid;
  rq.type = type;
  rq.start = start;
  rq.end = len == 0 ? VFS_LK_EOF : start + len - 1;

  if (cmd == K_F_GETLK) {
    struct vfs_lock_info bi;
    int rtype = K_F_UNLCK;
    int64_t rstart = 0, rlen = 0;
    int rpid = 0;
    if (vfs_lock_test(&rq, &bi)) {
      rtype = bi.type;
      rstart = bi.start;
      rlen = bi.end == VFS_LK_EOF ? 0 : bi.end - bi.start + 1;
      rpid = bi.pid;
    }
    uint8_t *w = (uint8_t *)uarg;
    w[K_FLOCK_OFF_TYPE] = (uint8_t)rtype;
    w[K_FLOCK_OFF_TYPE + 1] = 0;
    w[K_FLOCK_OFF_WHENCE] = 0;
    w[K_FLOCK_OFF_WHENCE + 1] = 0;
    fs_st64(w + K_FLOCK_OFF_START, rstart);
    fs_st64(w + K_FLOCK_OFF_LEN, rlen);
    fs_st32(w + K_FLOCK_OFF_PID, rpid);
    return 0;
  }
  int r = vfs_lock_set(&rq, 0, 0);
  return r == -ENOLCK ? -EAGAIN : r; /* table exhausted: transient (P6.1) */
}

/* SYS_FTRUNCATE (row 33): resize an open fd.  FAT16 gets cluster-granular
 * shrink + zero-fill extend from fat16_truncate_to; a memfd (S4, design
 * 4.3) sets its object size (SHRINK/GROW seals enforced). */
int file_ftruncate(struct process *p, int fd, int64_t length) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->type == FILE_TYPE_MEMFD) {
    if ((f->open_flags & 3u) == 0u) return -EINVAL;
    if (length < 0 || (uint64_t)length > VM_OBJ_MAX_BYTES) return -EINVAL;
    /* cp/sys: serialised against memfd read/write (tmpfs object I/O). */
    return tmpfs_obj_truncate(f->memfd.obj, (uint64_t)length);
  }
  if (f->vfs_mnt && f->vfs_mnt->ops && f->vfs_mnt->ops->ftruncate) {
    int r = f->vfs_mnt->ops->ftruncate(f->vfs_mnt, f, length);
    if (r == 0) vfs_dcache_invalidate_file(f->vfs_mnt, f->path);
    return r;
  }
  return -EINVAL;
}

int file_fsync(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->type == FILE_TYPE_BLKDEV) {
    const struct blkdev_info *bd = blkdev_get(f->blkdev.dev_id);
    if (!bd) return -ENODEV;
    return 0;
  }
  if (f->vfs_mnt && f->vfs_mnt->ops && f->vfs_mnt->ops->fsync)
    return f->vfs_mnt->ops->fsync(f->vfs_mnt, f);
  return -EINVAL;
}

/* P4 (§6): F_GETFD/F_SETFD are handled on the fd_cloexec mask for every fd
 * type; F_GETFL/F_SETFL keep their socket-only behavior (now also for
 * AF_UNIX).  Non-socket fds keep today's ENOTSOCK for other commands. */
int file_fcntl(struct process *p, int fd, int cmd, uint64_t arg) {
  /* P2.4 (S4): memfd sealing (F_ADD_SEALS/F_GET_SEALS, Linux numbers). */
  if (cmd == K_F_ADD_SEALS || cmd == K_F_GET_SEALS)
    return file_memfd_seals(p, fd, cmd, (int)arg);
  struct process *pg = process_group(p);
  if (!pg) return -EINVAL;
  if (fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  /* cp/exec: F_GETFD/F_SETFD on a closed fd is EBADF (Linux fcntl(2)); the
     mask bit of a closed slot is meaningless.  Measured: F_GETFD answered 0
     for the fd an execve had just closed, so a program could not tell. */
  if ((cmd == K_F_GETFD || cmd == K_F_SETFD) &&
      (pg->open_fds[fd] < 0 || pg->open_fds[fd] >= MAX_GLOBAL_FILES))
    return -EBADF;
  if (cmd == K_F_GETFD) return fd_cloexec_test(pg->fd_cloexec, fd) ? K_FD_CLOEXEC : 0;
  if (cmd == K_F_SETFD) {
    /* Replaces the whole flag word (only FD_CLOEXEC exists). */
    if (arg & K_FD_CLOEXEC)
      fd_cloexec_set(pg->fd_cloexec, fd);
    else
      fd_cloexec_clear(pg->fd_cloexec, fd);
    return 0;
  }

  int g_fd = pg->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);

  /* P6.1: record-lock commands (FAT16 regular files). */
  if (cmd == K_F_GETLK || cmd == K_F_SETLK || cmd == K_F_SETLKW)
    return file_lock_fcntl(pg, f, cmd, arg);

  if (f->type == FILE_TYPE_SOCKET && f->socket.pcb) {
    struct socket_pcb *pcb = f->socket.pcb;
    switch (cmd) {
    case K_F_GETFL:
      return net_socket_get_nonblock(pcb) ? K_O_NONBLOCK : 0;
    case K_F_SETFL:
      net_socket_set_nonblock(pcb, (arg & K_O_NONBLOCK) != 0);
      return 0;
    default:
      return -EINVAL;
    }
  }
  if (f->type == FILE_TYPE_UNIXSOCK && f->usock.ptr) {
    switch (cmd) {
    case K_F_GETFL:
      return usock_get_nonblock(f->usock.ptr, f->usock.end) ? K_O_NONBLOCK : 0;
    case K_F_SETFL:
      usock_set_nonblock(f->usock.ptr, f->usock.end,
                         (arg & K_O_NONBLOCK) != 0);
      return 0;
    default:
      return -EINVAL;
    }
  }
  /* GB-019: a non-socket fd's F_GETFL returns the O_* flags it was opened with
     (Linux semantics; previously fell through to -ENOTSOCK, so a regular file
     or /dev/null answered -88 instead of its flags).  F_SETFL applies the
     status bits (O_NONBLOCK/O_APPEND) onto that stored word.
     GB-148: Linux's F_GETFL does NOT report the creation-only bits — open()
     strips O_CREAT|O_EXCL|O_NOCTTY|O_TRUNC from f_flags before it is stored.
     Returning them raw made a probe opened O_RDWR|O_CREAT answer 0x8042 where
     Linux answers 0x8002 (GB-108's fcntl_getfl rows). */
  switch (cmd) {
  case K_F_GETFL:
    return (int)(f->open_flags &
                 ~(uint32_t)(O_CREAT | O_EXCL | O_NOCTTY | O_TRUNC));
  case K_F_SETFL: {
    uint32_t setfl_mask = (uint32_t)(K_O_NONBLOCK | K_O_APPEND);
    if (f->type == FILE_TYPE_PIPE || f->type == FILE_TYPE_FIFO)
      setfl_mask |= (uint32_t)K_O_DIRECT;
    f->open_flags = (f->open_flags & ~setfl_mask) |
                    ((uint32_t)arg & setfl_mask);
    return 0;
  }
  default:
    return -EINVAL;
  }
}

/* Readiness probe for one fd, setting the r/w/e/hup out-parameters.
 * POLLHUP is its own channel now (poll); select folds hup into its
 * exception set.  Returns 0, or -1 when the fd is not open (select then
 * fails the whole call with EBADF, like Linux; poll reports POLLNVAL). */
/* C1-k6: a poll/select/epoll scan that sees an armed, not-yet-expired
 * timerfd remembers its expiry here, and the park that follows wakes then
 * instead of at the 10 ms re-scan slice.  Per CPU: a scan runs on one CPU
 * from reset to park (a syscall is never preempted in kernel mode). */
static uint64_t fs_poll_cap[MAX_CPUS];
/* C1-k6 round 2: and the key filter of what it scanned (poll_key_bit of
   every pipe/eventfd; ~0 for an fd whose notifications carry no key). */
static uint64_t fs_poll_bloom[MAX_CPUS];
void fs_poll_cap_reset(void) {
  uint32_t c = get_cpuid();
  if (c < MAX_CPUS) {
    fs_poll_cap[c] = 0;
    fs_poll_bloom[c] = 0;
  }
}
static void fs_poll_bloom_note(uint64_t bits) {
  uint32_t c = get_cpuid();
  if (c < MAX_CPUS) fs_poll_bloom[c] |= bits;
}
uint64_t fs_poll_bloom_get(void) {
  uint32_t c = get_cpuid();
  return c < MAX_CPUS ? fs_poll_bloom[c] : ~0ull;
}
/* C1-k6 round 2: the notification key of fd's object: 0..63 (a pipe, an
   eventfd: poll_notify_obj), 64 (notifies without a key: AF_UNIX,
   signalfd, /dev/null), 65 (does not notify: the scan's slice finds it). */
/* H4-kglitch round 2 (K8/K9): the Linux errno for fs.c's generic -1 on
 * `fd`.  The syscall routes used to map every -1 to EBADF (read/write) or
 * pass it through as -EPERM (readv/writev/pread64/pwrite64).  A tmpfs or
 * memfd write's only -1 is a real -EPERM (a sealed or immutable object,
 * tmpfs.c / vm.c), which Linux reports as EPERM; everything else that
 * answers the generic -1 (a closed fd, the wrong pipe end, ...) is EBADF. */
int file_fail_errno(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return EBADF;
  int g = p->open_fds[fd];
  if (g < 0 || g >= MAX_GLOBAL_FILES) return EBADF;
  struct file *f = gfile(g);
  if (f->type == FILE_TYPE_MEMFD || f->type == FILE_TYPE_TMPFS ||
      f->type == FILE_TYPE_PROCINFO)
    return EPERM;
  return EBADF;
}

static volatile int g_pidfd_live = 0;

int file_pidfd_live(void) {
  return __atomic_load_n(&g_pidfd_live, __ATOMIC_ACQUIRE);
}

int file_poll_keybit(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return 64;
  int g = p->open_fds[fd];
  if (g < 0 || g >= MAX_GLOBAL_FILES) return 64;
  struct file *f = gfile(g);
  if (f->type == FILE_TYPE_PIPE) return f->pipe.ptr ? poll_key_bit(f->pipe.ptr) : 64;
  if (f->type == FILE_TYPE_FIFO) {
    struct pipe *fp = linux_fifo_pipe ? linux_fifo_pipe(f) : 0;
    return fp ? poll_key_bit(fp) : 64;
  }
  if (f->type == FILE_TYPE_EVENTFD) {
    extern const void *l_eventfd_key(int slot);
    return poll_key_bit(l_eventfd_key(f->eventfd.slot));
  }
  if (f->type == FILE_TYPE_INOTIFY) {
    extern const void *l_inotify_key(int slot);
    const void *ik = l_inotify_key(f->inotify.slot);
    return ik ? poll_key_bit(ik) : 64;
  }
  if (f->type == FILE_TYPE_TIMERFD) {
    extern const void *lt_timerfd_key(int slot);
    const void *tk = lt_timerfd_key(f->timerfd.slot);
    return tk ? poll_key_bit(tk) : 64;
  }
  if (f->type == FILE_TYPE_UNIXSOCK)
    return f->usock.ptr ? poll_key_bit(f->usock.ptr) : 64;
  if (f->type == FILE_TYPE_SOCKET)
    return f->socket.pcb ? poll_key_bit(f->socket.pcb) : 64;
  if (f->type == FILE_TYPE_DEVINPUT)
    return poll_key_bit(virtio_input_poll_key());
  if (f->type == FILE_TYPE_SIGNALFD || f->type == FILE_TYPE_DEVNULL ||
      f->type == FILE_TYPE_DEVZERO || f->type == FILE_TYPE_PIDFD)
    return 64;
  if (f->type == FILE_TYPE_DEVSND) return poll_key_bit(linux_snd_poll_key()); /* C4-audio */
  if (f->type == FILE_TYPE_DRM) {
    const void *dk = nv_drm_poll_key(f);
    return dk ? poll_key_bit(dk) : 64;
  }
  if (f->type == FILE_TYPE_HBRDP) return poll_key_bit(hbrdp_poll_key());
  if (f->type == FILE_TYPE_PTY) {
    const void *pk = l_pty_poll_key(f);
    return pk ? poll_key_bit(pk) : 64;
  }
  if (f->type == FILE_TYPE_VPORT) return 64;
  return 65;
}
void fs_poll_cap_note(uint64_t us) {
  uint32_t c = get_cpuid();
  if (c < MAX_CPUS && us && (!fs_poll_cap[c] || us < fs_poll_cap[c])) fs_poll_cap[c] = us;
}
uint64_t fs_poll_cap_get(void) {
  uint32_t c = get_cpuid();
  return c < MAX_CPUS ? fs_poll_cap[c] : 0;
}

static int f1_probe_fd_ex(struct process *p, int fd, int *r, int *w, int *e,
                          int *hup, int *rdhup, uint32_t *rx_gen,
                          uint32_t *tx_gen) {
  struct process *orig_p = p;
  p = process_group(p); /* P1 (D7): the fd table is group state */
  *r = 0;
  *w = 0;
  *e = 0;
  *hup = 0;
  if (rdhup) *rdhup = 0;
  if (rx_gen) *rx_gen = 0;
  if (tx_gen) *tx_gen = 0;
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -1;
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -1;
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);

  if (f->type == FILE_TYPE_TIMERFD) {
    extern int lt_timerfd_pending(int slot);
    extern uint64_t lt_timerfd_next(int slot);
    extern const void *lt_timerfd_key(int slot);
    extern uint32_t lt_timerfd_rx_gen(int slot);
    const void *tk = lt_timerfd_key(f->timerfd.slot);
    if (tk) fs_poll_bloom_note(1ull << poll_key_bit(tk));
    if (rx_gen) *rx_gen = lt_timerfd_rx_gen(f->timerfd.slot);
    if (lt_timerfd_pending(f->timerfd.slot)) *r = 1;
    else fs_poll_cap_note(lt_timerfd_next(f->timerfd.slot));
    return 0;
  }

  if (f->type == FILE_TYPE_PIPE) {
    struct pipe *pp = f->pipe.ptr;
    if (!pp) return -1;
    fs_poll_bloom_note(1ull << poll_key_bit(pp)); /* C1-k6 round 2 */
    /* C1-k6 round 2 (docs/cp-k6.md §12): no pipe lock.  A readiness probe
       is a snapshot either way, and the poll protocol covers the race: a
       writer updates count under the lock and THEN bumps poll_event_seq
       (poll_notify), and a poller snapshots the sequence BEFORE it scans,
       so a stale "not ready" read here makes poll_park_locked refuse the
       park.  The lock pair (irqsave, lock audit, two get_cpuid) per fd was
       most of an epoll scan: wineserver rescans ~200 pipes per wake. */
    uint32_t count = __atomic_load_n(&pp->count, __ATOMIC_ACQUIRE);
    uint32_t readers = __atomic_load_n(&pp->reader_count, __ATOMIC_ACQUIRE);
    uint32_t writers = __atomic_load_n(&pp->writer_count, __ATOMIC_ACQUIRE);
    uint32_t cap = __atomic_load_n(&pp->cap, __ATOMIC_ACQUIRE);
    uint32_t space = cap > count ? cap - count : 0;
    uint16_t *pkt_ring = __atomic_load_n(&pp->pkt_ring, __ATOMIC_ACQUIRE);
    uint16_t pkt_cnt = __atomic_load_n(&pp->pkt_count, __ATOMIC_ACQUIRE);
    int writable = (cap > PIPE_BUF_ATOMIC ? space >= PIPE_BUF_ATOMIC : space > 0) &&
                   (!pkt_ring || pkt_cnt < (uint16_t)PIPE_PKT_CAP);

    if (f->pipe.end == 0) {
      if (rx_gen) *rx_gen = __atomic_load_n(&pp->rx_gen, __ATOMIC_ACQUIRE);
      /* Read end: data ready; EOF (last writer closed) also reports
       * readable so the reader observes the close, plus HUP (poll) /
       * exception (select, an fd_set has no separate POLLHUP channel). */
      if (count > 0) *r = 1;
      if (writers == 0) {
        *r = 1;
        *hup = 1;
      }
    } else {
      if (tx_gen) *tx_gen = __atomic_load_n(&pp->tx_gen, __ATOMIC_ACQUIRE);
      /* Write end: space available; with no readers left a write fails
       * (EPIPE), reported as writable + error, i.e. POLLOUT|POLLERR. */
      if (readers == 0) {
        *w = 1;
        *e = 1;
      } else if (writable) {
        *w = 1;
      }
    }
    return 0;
  }

  if (f->type == FILE_TYPE_FIFO) {
    struct pipe *fp = linux_fifo_pipe ? linux_fifo_pipe(f) : 0;
    if (fp) fs_poll_bloom_note(1ull << poll_key_bit(fp));
    if (linux_fifo_probe)
      return linux_fifo_probe(f, r, w, e, hup, rx_gen, tx_gen);
    return -1;
  }

  if (f->type == FILE_TYPE_UNIXSOCK) { /* P4 */
    if (!f->usock.ptr) return -1;
    fs_poll_bloom_note(1ull << poll_key_bit(f->usock.ptr));
    usock_probe_ex(f->usock.ptr, f->usock.end, r, w, e, hup, rdhup);
    if (rx_gen || tx_gen) usock_edge_gen(f->usock.ptr, f->usock.end, rx_gen, tx_gen);
    return 0;
  }

  if (f->type == FILE_TYPE_SOCKET) {
    struct socket_pcb *pcb = f->socket.pcb;
    if (!pcb) return -1;
    fs_poll_bloom_note(1ull << poll_key_bit(pcb));
    /* These fields are written by the RX IRQ handler; peeking without the
     * net lock is deliberate — a racy peek can only report stale readiness
     * and the caller re-polls.  net_socket_ready() also drives handshake
     * retransmission for a socket parked in connect. */
    if (net_socket_ready(pcb, 0)) *r = 1;
    if (net_socket_ready(pcb, 1)) *w = 1;
    if (pcb->connect_err != 0) *e = 1;
    if (pcb->protocol == IP_PROTO_TCP && pcb->connect_started &&
        pcb->state == SOCKET_CLOSED && pcb->connect_err == 0) {
      *hup = 1; /* cleanly closed: readable EOF + POLLHUP (select: exception) */
      *r = 1;
    }
    if (rdhup && net_socket_peer_shut_wr(pcb)) *rdhup = 1;
    if (rx_gen || tx_gen) net_socket_edge_gen(pcb, rx_gen, tx_gen);
    return 0;
  }

  if (f->type == FILE_TYPE_DEVINPUT) {
    fs_poll_bloom_note(1ull << poll_key_bit(virtio_input_poll_key()));
    int ready = virtio_input_has_events();
    if (!ready && orig_p && orig_p == evdev_owner &&
        __atomic_load_n(&orig_p->evdev_qtail, __ATOMIC_ACQUIRE) !=
        __atomic_load_n(&orig_p->evdev_qhead, __ATOMIC_ACQUIRE)) {
      ready = 1;
    }
    if (ready) *r = 1;
    if (rx_gen) *rx_gen = virtio_input_rx_gen();
    return 0;
  }

  if (f->type == FILE_TYPE_FAT16 || f->type == FILE_TYPE_NFS) {
    /* Regular files are always readable (a read may return 0 at EOF). */
    *r = 1;
    return 0;
  }
  /* cp/sys: tmpfs/ext2 regular files, memfds, /dev/null, /dev/zero,
   * /dev/urandom, and virtual proc/dir nodes are always ready per POSIX
   * select(2)/poll(2). */
  if (f->type == FILE_TYPE_TMPFS || f->type == FILE_TYPE_TMPFSDIR ||
      f->type == FILE_TYPE_EXT2 || f->type == FILE_TYPE_EXT2DIR ||
      f->type == FILE_TYPE_MEMFD || f->type == FILE_TYPE_DEVZERO ||
      f->type == FILE_TYPE_DEVNULL || f->type == FILE_TYPE_DEVURANDO ||
      f->type == FILE_TYPE_PROCINFO || f->type == FILE_TYPE_PROCFD ||
      f->type == FILE_TYPE_PROCTASK || f->type == FILE_TYPE_PROCMAPS ||
      f->type == FILE_TYPE_FAT16DIR || f->type == FILE_TYPE_NFSDIR ||
      f->type == FILE_TYPE_DRIDIR || f->type == FILE_TYPE_PTSDIR ||
      f->type == FILE_TYPE_BLKDEV) {
    *r = 1;
    *w = 1;
    return 0;
  }
  if (f->type == FILE_TYPE_CONSOLE) {
    *w = 1;
    return 0;
  }
  if (f->type == FILE_TYPE_EVENTFD) {
    extern void l_eventfd_probe(int slot, int *r, int *w);
    extern void l_eventfd_edge_gen(int slot, uint32_t *rx_gen, uint32_t *tx_gen);
    extern const void *l_eventfd_key(int slot);
    fs_poll_bloom_note(1ull << poll_key_bit(l_eventfd_key(f->eventfd.slot)));
    l_eventfd_probe(f->eventfd.slot, r, w);
    if (rx_gen || tx_gen) l_eventfd_edge_gen(f->eventfd.slot, rx_gen, tx_gen);
    return 0;
  }
  if (f->type == FILE_TYPE_DEVSND) {
    /* C4-audio: a playback PCM is writable at avail >= avail_min; the TX
       completion IRQ notifies with this key, and the scan's slice covers a
       device without a usable INTx line. */
    fs_poll_bloom_note(1ull << poll_key_bit(linux_snd_poll_key()));
    linux_snd_poll_probe(f->snd.minor, r, w, e);
    return 0;
  }
  if (f->type == FILE_TYPE_DRM) {
    const void *dk = nv_drm_poll_key(f);
    if (dk) fs_poll_bloom_note(1ull << poll_key_bit(dk));
    else fs_poll_bloom_note(POLL_KEYLESS_BIT);
    nv_drm_poll_probe(f, r, w, e);
    return 0;
  }
  if (f->type == FILE_TYPE_HBRDP) {
    fs_poll_bloom_note(1ull << poll_key_bit(hbrdp_poll_key()));
    hbrdp_poll_probe(f->drm.priv, r, w, e);
    return 0;
  }
  if (f->type == FILE_TYPE_PTY) {
    const void *pk = l_pty_poll_key(f);
    if (pk) fs_poll_bloom_note(1ull << poll_key_bit(pk));
    else fs_poll_bloom_note(POLL_KEYLESS_BIT);
    l_pty_poll_probe(f, r, w, e, hup, rx_gen, tx_gen);
    return 0;
  }
  if (f->type == FILE_TYPE_VPORT) {
    fs_poll_bloom_note(POLL_KEYLESS_BIT);
    virtio_serial_port_poll(f->vport.port_id, r, w, e);
    return 0;
  }
  if (f->type == FILE_TYPE_SIGNALFD) {
    fs_poll_bloom_note(POLL_KEYLESS_BIT); /* C1-k6 round 2: keyless */
    /* C1-k6: readable when the POLLING thread has a signal of the mask
       pending (Linux signalfd_poll checks current's pending sets). */
    extern int l_signalfd_ready(struct file *f);
    if (l_signalfd_ready(f)) *r = 1;
    if (rx_gen) {
      uint32_t sg = orig_p ? __atomic_load_n(&orig_p->sig_gen, __ATOMIC_ACQUIRE) : 0;
      if (p != orig_p) sg += __atomic_load_n(&p->sig_gen, __ATOMIC_ACQUIRE);
      *rx_gen = sg;
    }
    return 0;
  }
  if (f->type == FILE_TYPE_INOTIFY) {
    extern int l_inotify_ready(int slot);
    extern const void *l_inotify_key(int slot);
    extern uint32_t l_inotify_rx_gen(int slot);
    const void *ik = l_inotify_key(f->inotify.slot);
    if (ik) fs_poll_bloom_note(1ull << poll_key_bit(ik));
    if (rx_gen) *rx_gen = l_inotify_rx_gen(f->inotify.slot);
    if (l_inotify_ready(f->inotify.slot)) *r = 1;
    return 0;
  }
  if (f->type == FILE_TYPE_PIDFD) {
    fs_poll_bloom_note(POLL_KEYLESS_BIT);
    struct process *t = process_get_pcb(f->pidfd.pid);
    uint32_t cur_seq = process_slot_seq(f->pidfd.pid);
    int dead = (!t || (f->pidfd.seq != 0 && cur_seq != f->pidfd.seq) ||
                t->state == PROC_STATE_FREE || t->state == PROC_STATE_EXITED ||
                t->state == PROC_STATE_THREAD_DONE);
    if (dead) *r = 1;
    if (rx_gen) *rx_gen = dead ? 1u : 0u;
    return 0;
  }
  return -1;
}

static int f1_probe_fd(struct process *p, int fd, int *r, int *w, int *e,
                       int *hup) {
  return f1_probe_fd_ex(p, fd, r, w, e, hup, 0, 0, 0);
}

/* select()/poll() wake strategy (F1.2, P4): never busy-spin.  A wait with
 * nothing ready parks the process through the scheduler exactly like
 * sys_sleep() (PROC_STATE_BLOCKED + a short wake_ms slice) and the syscall
 * restarts on wake (-2 convention), re-polling all fds.  The caller's
 * timeout is made exact by remembering the absolute deadline per pid across
 * the restarts; the table is shared by select and poll.  A stale entry (a
 * process that died inside a wait) can cost the slot's next occupant one
 * early wake, never a longer-than-requested wait, and it is cleared by the
 * next wait's completion. */
static struct {
  uint64_t deadline_us; /* absolute (timer_get_us); 0 = wait forever.  C1-k6: us */
  int valid;
} select_wait[MAX_PROCESSES];

/* P1: forget a pid's remembered select deadline (group teardown / thread
 * death).  Callers hold proc_lock; never takes it itself so the exit paths
 * can call this while already holding it. */
void file_select_forget(int pid) {
  if (pid < 0 || pid >= MAX_PROCESSES)
    return;
  select_wait[pid].valid = 0;
  select_wait[pid].deadline_us = 0;
}

#define SELECT_POLL_SLICE_MS 10
/* C1-k4: a set made only of notifying fds (pipe, AF_UNIX, eventfd) is woken
 * by poll_notify(); the slice is only a safety net then. */
#define POLL_NOTIFY_SLICE_MS 250

int file_fd_notifies(struct process *p, int fd);

/* C1-k4: park a poller that found nothing ready.  Returns -2 (parked: the
 * syscall restarts) or 1 when an event raced the scan (scan again). */
static int fs_poll_park(struct process *p, uint64_t seen, int all_notify,
                        uint64_t now_us) {
  uint64_t wake = now_us + 1000ULL * (all_notify ? POLL_NOTIFY_SLICE_MS : SELECT_POLL_SLICE_MS);
  if (select_wait[p->pid].deadline_us != 0 &&
      select_wait[p->pid].deadline_us < wake) {
    wake = select_wait[p->pid].deadline_us;
  }
  {
    uint64_t cap = fs_poll_cap_get(); /* C1-k6: a timerfd in the set expires */
    if (cap && cap < wake) wake = cap > now_us ? cap : now_us + 1;
  }
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  if (!process_park_ok_locked(p)) { /* C1-k4: killed inside the syscall */
    file_select_forget(p->pid);
    spinlock_release_irqrestore(&proc_lock, flags);
    return -2;
  }
  /* C1-k6 round 2: woken only by the objects this scan named (a set with
     an fd that notifies without a key has ~0; an empty filter still wakes
     on keyless notifications) */
  if (poll_park_bloom_locked(p, seen, fs_poll_bloom_get())) {
    spinlock_release_irqrestore(&proc_lock, flags);
    return 1;
  }
  proc_set_deadline_us(p, wake); /* C1-k6: met by the one-shot */
  p->state = PROC_STATE_BLOCKED;
  spinlock_release_irqrestore(&proc_lock, flags);
  return -2;
}

int file_select(struct process *p, int nfds, struct fd_set_k *rd,
                struct fd_set_k *wr, struct fd_set_k *ex, int timeout_ms) {
  if (nfds < 0 || nfds > K_FD_SETSIZE) return -EINVAL;
  return file_select_words(p, nfds, rd ? rd->bits : 0, wr ? wr->bits : 0,
                           ex ? ex->bits : 0, K_FD_SET_WORDS, timeout_ms);
}

/* C1-k6: the engines take microseconds; the millisecond entry points stay
 * for the native callers (-1 = forever). */
static void fs_wait_arm(struct process *p, int64_t timeout_us, uint64_t now) {
  if (!select_wait[p->pid].valid) {
    select_wait[p->pid].valid = 1;
    select_wait[p->pid].deadline_us =
        (timeout_us < 0) ? 0 : now + (uint64_t)timeout_us;
  } else if (timeout_us >= 0) {
    uint64_t cap = now + (uint64_t)timeout_us;
    if (select_wait[p->pid].deadline_us == 0 ||
        select_wait[p->pid].deadline_us > cap) {
      /* Only reachable through a stale entry (pid reuse): never wait past
       * what this caller asked for. */
      select_wait[p->pid].deadline_us = cap;
    }
  }
}

int file_select_words(struct process *p, int nfds, uint32_t *rd, uint32_t *wr,
                      uint32_t *ex, int nwords, int timeout_ms) {
  return file_select_words_us(p, nfds, rd, wr, ex, nwords,
                              timeout_ms < 0 ? -1 : (int64_t)timeout_ms * 1000);
}

int file_poll(struct process *p, struct k_pollfd *fds, int nfds,
              int timeout_ms) {
  return file_poll_us(p, fds, nfds,
                      timeout_ms < 0 ? -1 : (int64_t)timeout_ms * 1000);
}

/* C1-k5: the select engine over sets of `nwords` 32-bit words (the native
 * fd_set_k is 8 words; the compat select/pselect6 pass ceil(nfds/64) longs,
 * up to MAX_OPEN_FDS bits -- Linux's FDS_BYTES).  The result sets are
 * written back into rd/wr/ex. */
#define SEL_MAX_WORDS ((MAX_OPEN_FDS + 31) / 32)
int file_select_words_us(struct process *p, int nfds, uint32_t *rd, uint32_t *wr,
                         uint32_t *ex, int nwords, int64_t timeout_us) {
  if (!p) return -EINVAL;
  if (nfds < 0 || nwords < 0 || nwords > SEL_MAX_WORDS || nfds > nwords * 32)
    return -EINVAL;
  uint64_t now = timer_get_us();
  fs_wait_arm(p, timeout_us, now);

  poll_unpark(p);
  for (;;) {
  uint64_t seen = poll_seq_snapshot(); /* C1-k4: before the scan */
  fs_poll_cap_reset(); /* C1-k6 */
  int all_notify = 1;
  uint32_t out_rd[SEL_MAX_WORDS], out_wr[SEL_MAX_WORDS], out_ex[SEL_MAX_WORDS];
  for (int i = 0; i < nwords; i++) {
    out_rd[i] = 0;
    out_wr[i] = 0;
    out_ex[i] = 0;
  }

  int ready = 0;
  for (int word = 0; word < nwords && word * 32 < nfds; word++) {
    uint32_t bits = 0;
    if (rd) bits |= rd[word];
    if (wr) bits |= wr[word];
    if (ex) bits |= ex[word];
    while (bits) {
      int bit = __builtin_ctz(bits);
      bits &= bits - 1;
      int fd = word * 32 + bit;
      if (fd >= nfds) continue; /* POSIX: only fds < nfds are examined */

      int r = 0, w = 0, e = 0, hup = 0;
      if (f1_probe_fd(p, fd, &r, &w, &e, &hup) != 0) {
        select_wait[p->pid].valid = 0;
        return -EBADF;
      }
      e |= hup || 0; /* select folds POLLHUP into its exception set */
      if (all_notify && !file_fd_notifies(p, fd)) all_notify = 0;
      uint32_t m = 1u << bit;
      if (rd && (rd[word] & m) && r) {
        out_rd[word] |= m;
        ready++;
      }
      if (wr && (wr[word] & m) && w) {
        out_wr[word] |= m;
        ready++;
      }
      if (ex && (ex[word] & m) && e) {
        out_ex[word] |= m;
        ready++;
      }
    }
  }

  if (ready > 0) {
    select_wait[p->pid].valid = 0;
    for (int i = 0; i < nwords; i++) {
      if (rd) rd[i] = out_rd[i];
      if (wr) wr[i] = out_wr[i];
      if (ex) ex[i] = out_ex[i];
    }
    return ready;
  }

  int expired = (timeout_us == 0) ||
                (select_wait[p->pid].deadline_us != 0 &&
                 now >= select_wait[p->pid].deadline_us);
  if (expired) {
    select_wait[p->pid].valid = 0;
    for (int i = 0; i < nwords; i++) {
      if (rd) rd[i] = 0;
      if (wr) wr[i] = 0;
      if (ex) ex[i] = 0;
    }
    return 0;
  }

  if (fs_poll_park(p, seen, all_notify, now) == -2) return -2;
  now = timer_get_us();
  } /* C1-k4: an event raced the scan -- scan again */
}

/* P4 (docs/browser/p4-ipc-design.md §4.3): the SYS_POLL engine.  A pure
 * read-only pass over the caller's array; revents is written back per entry
 * (-EBADF is never a poll error; bad fds are POLLNVAL).  Not-ready parks
 * through the shared deadline table exactly like file_select. */
int file_poll_us(struct process *p, struct k_pollfd *fds, int nfds,
                 int64_t timeout_us) {
  if (!p) return -EINVAL;
  /* C1-k5: up to the fd table (the compat layer bounds it by RLIMIT_NOFILE
     first, as Linux does); the engine itself has no fixed array. */
  if (nfds < 0 || nfds > MAX_OPEN_FDS) return -EINVAL;

  uint64_t now = timer_get_us();
  fs_wait_arm(p, timeout_us, now);

  poll_unpark(p);
  for (;;) {
  uint64_t seen = poll_seq_snapshot(); /* C1-k4: before the scan */
  fs_poll_cap_reset(); /* C1-k6 */
  int all_notify = 1;
  int ready = 0;
  for (int i = 0; i < nfds; i++) {
    short revents = 0;
    int fd = fds[i].fd;
    if (fd >= 0) {
      int r = 0, w = 0, e = 0, hup = 0, rdhup = 0;
      if (fd >= MAX_OPEN_FDS ||
          f1_probe_fd_ex(p, fd, &r, &w, &e, &hup, &rdhup, 0, 0) != 0) {
        revents = K_POLLNVAL;
      } else {
        revents = ipc_poll_map(r, w, e, hup, fds[i].events);
        if (rdhup && (fds[i].events & K_POLLRDHUP)) revents |= K_POLLRDHUP;
        if (all_notify && !file_fd_notifies(p, fd)) all_notify = 0;
      }
    }
    fds[i].revents = revents;
    if (revents) ready++;
  }

  if (ready > 0) {
    select_wait[p->pid].valid = 0;
    return ready;
  }

  int expired = (timeout_us == 0) ||
                (select_wait[p->pid].deadline_us != 0 &&
                 now >= select_wait[p->pid].deadline_us);
  if (expired) {
    select_wait[p->pid].valid = 0;
    return 0;
  }

  if (fs_poll_park(p, seen, all_notify, now) == -2) return -2;
  now = timer_get_us();
  } /* C1-k4: an event raced the scan -- scan again */
}

struct socket_pcb *file_socket_pcb(struct process *p, int fd) {
  int err = 0;
  struct file *f = f1_socket_file(p, fd, &err);
  return f ? f->socket.pcb : 0;
}

/* Gate C2/C6: translate host-canonical ucred (host_pid, kuid, kgid) into
 * `recv`'s PID and user namespaces for SO_PEERCRED / SCM_CREDENTIALS. */
static void fs_translate_ucred_for_receiver(struct process *recv,
                                            struct k_ucred *uc) {
  if (!recv || !uc) return;
  extern int linux_ns_vpid_in_caller(struct process *caller,
                                     struct process *target)
      __attribute__((weak));
  extern int linux_ns_in_root_pidns(struct process *p) __attribute__((weak));
  extern uint32_t linux_ns_from_kuid(struct process *p, uint32_t kuid)
      __attribute__((weak));
  extern uint32_t linux_ns_from_kgid(struct process *p, uint32_t kgid)
      __attribute__((weak));
  if (uc->pid > 0 && linux_ns_vpid_in_caller) {
    struct process *peer = process_get_pcb(uc->pid);
    if (peer && peer->state != PROC_STATE_FREE) {
      int vp = linux_ns_vpid_in_caller(recv, peer);
      uc->pid = (vp > 0) ? (int32_t)vp : 0;
    } else if (!linux_ns_in_root_pidns || !linux_ns_in_root_pidns(recv)) {
      uc->pid = 0;
    }
  }
  if (uc->uid != ~0u && linux_ns_from_kuid)
    uc->uid = linux_ns_from_kuid(recv, uc->uid);
  if (uc->gid != ~0u && linux_ns_from_kgid)
    uc->gid = linux_ns_from_kgid(recv, uc->gid);
}

int file_socket_getopt(struct process *p, int fd, int level, int optname,
                       void *val, int *len) {
  /* P4: unix endpoints answer SO_ERROR/SO_TYPE/SO_DOMAIN (libc probes). */
  {
    struct process *pg = process_group(p);
    if (pg && fd >= 0 && fd < MAX_OPEN_FDS) {
      int g = pg->open_fds[fd];
      if (g >= 0 && g < MAX_GLOBAL_FILES &&
          gfile(g)->type == FILE_TYPE_UNIXSOCK) {
        struct file *uf = gfile(g);
        if (level != K_SOL_SOCKET) return -ENOPROTOOPT;
        if (!val || !len) return -EINVAL;
        if (optname == K_SO_PEERCRED) {
          /* Gate C2: real peer struct ucred { pid, uid, gid } captured at
           * connect/listen/socketpair time, translated to caller's ns. */
          if (*len < K_UCRED_SIZE) return -EINVAL;
          struct k_ucred uc;
          usock_get_peercred(uf->usock.ptr, uf->usock.end, &uc);
          fs_translate_ucred_for_receiver(p, &uc);
          uint8_t *dst = (uint8_t *)val;
          uint32_t w[3] = { (uint32_t)uc.pid, uc.uid, uc.gid };
          for (int wi = 0; wi < 3; wi++) {
            dst[wi * 4 + 0] = (uint8_t)(w[wi] & 0xFFu);
            dst[wi * 4 + 1] = (uint8_t)((w[wi] >> 8) & 0xFFu);
            dst[wi * 4 + 2] = (uint8_t)((w[wi] >> 16) & 0xFFu);
            dst[wi * 4 + 3] = (uint8_t)((w[wi] >> 24) & 0xFFu);
          }
          *len = K_UCRED_SIZE;
          return 0;
        }
        if (*len < (int)sizeof(int)) return -EINVAL;
        int value;
        switch (optname) {
        case K_SO_ERROR:
          value = 0;
          break;
        case K_SO_SNDBUF: /* IceWM M1: the per-direction ring */
        case K_SO_RCVBUF:
          value = K_UNIX_RING;
          break;
        case K_SO_PRIORITY:
          value = usock_get_priority(uf->usock.ptr, uf->usock.end);
          break;
        case K_SO_ACCEPTCONN:
          value = usock_is_listening(uf->usock.ptr) ? 1 : 0;
          break;
        case K_SO_PASSCRED:
          value = usock_get_passcred(uf->usock.ptr, uf->usock.end);
          break;
        case K_SO_TYPE:
          switch (usock_type(uf->usock.ptr)) {
          case K_UNIX_DGRAM: value = K_SOCK_DGRAM; break;
          case K_UNIX_SEQPACKET: value = K_SOCK_SEQPACKET; break;
          default: value = K_SOCK_STREAM; break;
          }
          break;
        case K_SO_DOMAIN:
          value = K_AF_UNIX;
          break;
        default:
          return -ENOPROTOOPT;
        }
        *(int *)val = value;
        *len = (int)sizeof(int);
        return 0;
      }
    }
  }
  int err = 0;
  struct file *f = f1_socket_file(p, fd, &err);
  if (!f) return -err;
  struct socket_pcb *pcb = f->socket.pcb;

  if (level != K_SOL_SOCKET) {
    /* TCP_NODELAY is readable because java.net's getTcpNoDelay() asks, and the
     * honest answer for this stack is "on": there is no Nagle delay to observe
     * (net.c sends each write as segments immediately). */
    if (level == K_IPPROTO_TCP) {
      int v;
      switch (optname) {
      case K_TCP_NODELAY: v = 1; break;
      case K_TCP_MAXSEG:  v = 1446; break;   /* TCP_MAX_PAYLOAD, net.c */
      default: return -ENOPROTOOPT;
      }
      *(int *)val = v;
      *len = (int)sizeof(int);
      return 0;
    }
    return -ENOPROTOOPT;
  }
  if (!val || !len) return -EINVAL;
  if (*len < (int)sizeof(int)) return -EINVAL;

  int value;
  switch (optname) {
  case K_SO_ERROR:
    value = net_socket_error(pcb);
    break;
  case K_SO_TYPE:
    value = (pcb->protocol == IP_PROTO_TCP) ? K_SOCK_STREAM : K_SOCK_DGRAM;
    break;
  case K_SO_REUSEADDR:
    value = 0; /* we never "reuse" an address: every socket has its own port */
    break;
  case K_SO_KEEPALIVE:
    value = 0; /* no keepalive timer */
    break;
  case K_SO_SNDBUF:
  case K_SO_RCVBUF:
    value = SOCKET_RX_BUF_SIZE;    /* the one ring this stack has */
    break;
  default:
    return -ENOPROTOOPT;
  }
  *(int *)val = value;
  *len = (int)sizeof(int);
  return 0;
}

int file_socket_setopt(struct process *p, int fd, int level, int optname,
                       const void *val, int len) {
  (void)val;
  (void)len;
  /* IceWM M1: unix endpoints accept the buffer/credential knobs X
   * transports set (Xtrans raises SO_SNDBUF) as no-ops. */
  {
    struct process *pg = process_group(p);
    if (pg && fd >= 0 && fd < MAX_OPEN_FDS) {
      int g = pg->open_fds[fd];
      if (g >= 0 && g < MAX_GLOBAL_FILES &&
          gfile(g)->type == FILE_TYPE_UNIXSOCK) {
        struct file *uf = gfile(g);
        if (level != K_SOL_SOCKET) return -ENOPROTOOPT;
        switch (optname) {
        case K_SO_PASSCRED: {
          if (!val || len < (int)sizeof(int)) return -EINVAL;
          const uint8_t *b = (const uint8_t *)val;
          uint32_t v = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
                       ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
          usock_set_passcred(uf->usock.ptr, uf->usock.end, v != 0);
          return 0;
        }
        case K_SO_PRIORITY: {
          if (!val || len < (int)sizeof(int)) return -EINVAL;
          const uint8_t *b = (const uint8_t *)val;
          int v = (int)((uint32_t)b[0] | ((uint32_t)b[1] << 8) |
                        ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24));
          usock_set_priority(uf->usock.ptr, uf->usock.end, v);
          return 0;
        }
        case K_SO_ATTACH_FILTER:
          if (!val || len < 8) return -EINVAL;
          return 0;
        case K_SO_DETACH_FILTER:
          return 0;
        case K_SO_SNDBUF:
        case K_SO_RCVBUF:
        case K_SO_SNDBUFFORCE:
        case K_SO_RCVBUFFORCE:
          if (!val || len < (int)sizeof(int)) return -EINVAL;
          return 0;
        case K_SO_REUSEADDR:
        case K_SO_KEEPALIVE:
          return 0;
        default:
          return -ENOPROTOOPT;
        }
      }
    }
  }
  int err = 0;
  struct file *f = f1_socket_file(p, fd, &err);
  if (!f) return -err;

  /* IPPROTO_TCP: accepted as no-ops.  There is no Nagle batching to disable
   * (each write becomes segments immediately) and no keepalive timer, so the
   * behaviour asked for is already what this stack does.  Refusing them broke
   * every java.net.Socket -- NioSocketImpl sets TCP_NODELAY and maps
   * ENOPROTOOPT to "SocketException: Protocol not available"
   * (tools/jdk/tests/TcpProbe).  SO_RCVTIMEO/SO_SNDTIMEO stay unsupported on
   * purpose: silently accepting a timeout would turn a hang into a hang with
   * a flag set. */
  if (level == K_IPPROTO_TCP) {
    switch (optname) {
    case K_TCP_NODELAY:
    case K_TCP_MAXSEG:
    case K_TCP_KEEPIDLE:
    case K_TCP_KEEPINTVL:
    case K_TCP_KEEPCNT:
    case K_TCP_USER_TIMEOUT:
      return 0;
    default:
      return -ENOPROTOOPT;
    }
  }
  if (level == K_IPPROTO_IP && optname == K_IP_RECVERR) {
    if (!val || len < (int)sizeof(int)) return -EINVAL;
    return 0;
  }
  if (level == K_SOL_SOCKET &&
      (optname == K_SO_KEEPALIVE || optname == K_SO_SNDBUF ||
       optname == K_SO_RCVBUF || optname == K_SO_SNDBUFFORCE ||
       optname == K_SO_RCVBUFFORCE || optname == K_SO_PRIORITY))
    return 0;                      /* advisory buffer sizes / priority */
  if (level == K_SOL_SOCKET && optname == K_SO_ATTACH_FILTER) {
    if (!val || len < 8) return -EINVAL;
    return 0;
  }
  if (level == K_SOL_SOCKET && optname == K_SO_DETACH_FILTER)
    return 0;

  if (level != K_SOL_SOCKET) return -ENOPROTOOPT;
  if (optname == K_SO_REUSEADDR) {
    return 0; /* accepted no-op (each socket owns a unique ephemeral port) */
  }
  return -ENOPROTOOPT;
}

/* --- Phase 3: lseek/stat --------------------------------------------- */

int64_t file_seek(struct process *p, int fd, int64_t offset, int whence,
                  int *errp) {
  p = process_group(p); /* P1 (D7): the fd table is group state */
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) { *errp = EBADF; return -1; }
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) { *errp = EBADF; return -1; }
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->open_flags & 0x200000 /* L_O_PATH */) { *errp = EBADF; return -1; }
  int64_t base, size;
  if (f->type == FILE_TYPE_PROCFD) {
    base = f->procfd.cursor;
    size = 0;
  } else if (f->type == FILE_TYPE_PROCTASK) {
    base = f->proctask.cursor;
    size = 0;
  } else if (f->type == FILE_TYPE_PROCINFO) {
    base = f->maps_cursor;
    size = 0;
  } else if (f->type == FILE_TYPE_MEMFD) {
    base = (int64_t)f->memfd.cursor; /* cp/sys: memfds are seekable files */
    size = (int64_t)vm_object_size(f->memfd.obj);
  } else if (f->type == FILE_TYPE_DRM && f->drm.kind == NV_DRM_FD_PRIME) {
    /* Mesa/Vulkan queries exported dma-buf size via lseek(fd, 0, SEEK_END). */
    base = 0;
    size = nv_drm_file_size(f);
  } else if (f->type == FILE_TYPE_BLKDEV) {
    const struct blkdev_info *bd = blkdev_get(f->blkdev.dev_id);
    if (!bd) { *errp = ENODEV; return -1; }
    base = (int64_t)f->blkdev.cursor;
    size = (int64_t)(bd->sectors * BLKDEV_SECTOR_SIZE);
  } else if (f->vfs_mnt && f->vfs_mnt->ops && f->vfs_mnt->ops->fstat) {
    struct k_stat kst;
    int sr = f->vfs_mnt->ops->fstat(f->vfs_mnt, f, &kst);
    if (sr != 0) { *errp = -sr; return -1; }
    size = ((kst.st_mode & K_S_IFMT) == K_S_IFDIR) ? 0 : (int64_t)kst.st_size;
    if (f->type == FILE_TYPE_FAT16 || f->type == FILE_TYPE_FAT16DIR)
      base = f->fat16.cursor;
    else if (f->type == FILE_TYPE_EXT2 || f->type == FILE_TYPE_EXT2DIR)
      base = (int64_t)f->ext2.cursor;
    else if (f->type == FILE_TYPE_TMPFS || f->type == FILE_TYPE_TMPFSDIR)
      base = (int64_t)f->tmpfs.cursor;
    else if (f->type == FILE_TYPE_NFS || f->type == FILE_TYPE_NFSDIR)
      base = (int64_t)f->nfs.cursor;
    else
      base = 0;
  } else {
    *errp = (f->type == FILE_TYPE_PIPE || f->type == FILE_TYPE_FIFO ||
             f->type == FILE_TYPE_UNIXSOCK ||
             f->type == FILE_TYPE_CONSOLE || f->type == FILE_TYPE_DEVNULL ||
             f->type == FILE_TYPE_DEVFB || f->type == FILE_TYPE_DEVGPU ||
             f->type == FILE_TYPE_DEVSND || f->type == FILE_TYPE_DRM ||
             f->type == FILE_TYPE_HBRDP || f->type == FILE_TYPE_PTY ||
             f->type == FILE_TYPE_VPORT)
                ? ESPIPE : EINVAL;
    return -1;
  }

  int64_t newpos;
  switch (whence) {
  case 0: newpos = offset;          break;  /* SEEK_SET */
  case 1: newpos = base + offset;   break;  /* SEEK_CUR */
  case 2: newpos = size + offset;   break;  /* SEEK_END */
  default: *errp = EINVAL; return -1;
  }
  if (newpos < 0) { *errp = EINVAL; return -1; }

  ylock_acquire(&f->lock);
  if (f->type == FILE_TYPE_FAT16 || f->type == FILE_TYPE_FAT16DIR)
    f->fat16.cursor = (uint32_t)newpos;
  else if (f->type == FILE_TYPE_PROCFD)
    f->procfd.cursor = (uint32_t)newpos;
  else if (f->type == FILE_TYPE_PROCTASK)
    f->proctask.cursor = (int)newpos;
  else if (f->type == FILE_TYPE_PROCINFO)
    f->maps_cursor = (uint32_t)newpos;
  else if (f->type == FILE_TYPE_TMPFS || f->type == FILE_TYPE_TMPFSDIR)
    f->tmpfs.cursor = (uint64_t)newpos;
  else if (f->type == FILE_TYPE_MEMFD)
    f->memfd.cursor = (uint64_t)newpos;
  else if (f->type == FILE_TYPE_NFS || f->type == FILE_TYPE_NFSDIR)
    f->nfs.cursor = (uint64_t)newpos;
  else if (f->type == FILE_TYPE_EXT2 || f->type == FILE_TYPE_EXT2DIR)
    f->ext2.cursor = (uint64_t)newpos;
  else if (f->type == FILE_TYPE_BLKDEV)
    f->blkdev.cursor = (uint64_t)newpos;
  /* Note: FILE_TYPE_DRM (NV_DRM_FD_PRIME) is a stateless dma-buf seek; never
   * fall into ext2.cursor which shares union offset +8 with f->drm.priv. */
  ylock_release(&f->lock);
  *errp = 0;
  return newpos;
}

/* FAT16 has no on-disk inode numbers: a file's identity is its directory
 * entry.  Like Linux's vfat driver, synthesize a stable number from the
 * location of that entry (the sector holding it plus the entry's index
 * within the 512-byte sector, 16 entries per sector).  Distinct live files
 * always report distinct st_ino values, and repeated opens of one file
 * report the same value, which is what tools such as diffutils' cmp rely
 * on to tell "same file" from "same contents". */
static unsigned long fat16_synth_ino(uint32_t dir_sector, uint32_t dir_offset) {
  return ((unsigned long)dir_sector << 4) | (dir_offset & 0xF);
}

/* NFSv3 file handles are the server-side identity of a file; fold one into
 * a 64-bit number for st_ino (BKDR hash).  Distinct handles collide only
 * with negligible probability. */
static unsigned long nfs_synth_ino(const struct nfs_fh *fh) {
  unsigned long h = 0;
  uint32_t i;
  for (i = 0; i < fh->len && i < sizeof fh->data; i++) {
    h = (h << 5) - h + fh->data[i];
  }
  return h;
}

/* Volume identity.  Linux's (st_dev, st_ino) pair is what a loader keys a
 * "is this object already mapped?" lookup on: glibc's
 * _dl_map_object_from_fd() compares l_ino/l_dev against fstat() and returns
 * the EXISTING link map when both match, so two distinct files that report
 * the same pair become ONE handle.  Reporting st_dev = 0 for every file type
 * (the old behaviour) left the pair keyed on the synthetic inode alone, so a
 * FAT16 file and an NFS file whose hashes collided — or any two files the
 * inode synthesis could not separate — silently shared a handle.  Give each
 * volume its own device number, exactly as Linux does for two mounts. */
#define K_DEV_FAT16 0x00000101u
#define K_DEV_NFS 0x00000202u
#define K_DEV_PIPE 0x00000303u
#ifndef K_DEV_SOCK
#define K_DEV_SOCK 0x00000404u
#endif
#define K_DEV_PROCFS 0x00000505u
#define K_DEV_DEVFS 0x00000606u
/* cp/wine2: Linux's device numbers (major << 8 | minor) for the char nodes.
   All of them used to report st_rdev 0, so a console fd and /dev/null were
   the same device: Wine's debug init (dlls/ntdll/unix/debug.c init_options)
   compares fstat(2) with stat("/dev/null") and, on equal st_rdev, turns
   every debug channel off for the process. */
#define K_RDEV_NULL 0x0103u    /* 1:3 */
#define K_RDEV_URANDOM 0x0109u /* 1:9 */
#define K_RDEV_CONSOLE 0x0501u /* 5:1 */

static void k_stat_fill(struct k_stat *st, unsigned long dev,
                        unsigned long ino, unsigned long mode, long size) {
  st->st_dev = dev;
  st->st_ino = ino;
  st->st_mode = mode;
  st->st_nlink = 1;
  st->st_uid = 0;
  st->st_gid = 0;
  st->st_rdev = 0;
  st->st_size = size;
  st->st_blksize = 512;
  st->st_blocks = (size + 511) / 512;
  st->st_atime = st->st_mtime = st->st_ctime = 0;
}

int fs_fd_stat(struct process *owner, int fd, struct k_stat *st, int *errp) {
  int dummy_err = 0;
  return file_stat_fd(owner, fd, st, errp ? errp : &dummy_err);
}

int fs_fd_info(struct process *owner, int fd, uint32_t *open_flags_out,
               uint64_t *ino_out) {
  owner = process_group(owner);
  if (!owner || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g_fd = owner->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g_fd);
  if (f->type == FILE_TYPE_EMPTY || f->type == FILE_TYPE_UNINIT) return -EBADF;
  if (open_flags_out) *open_flags_out = f->open_flags;
  if (ino_out) {
    struct k_stat st;
    int err = 0;
    if (file_stat_fd(owner, fd, &st, &err) == 0)
      *ino_out = st.st_ino;
    else
      *ino_out = (uint64_t)g_fd + 1u;
  }
  return 0;
}

int fs_fd_link_target(struct process *owner, int fd, char *out, int cap) {
  owner = process_group(owner);
  if (!owner || fd < 0 || fd >= MAX_OPEN_FDS || !out || cap <= 0) return -EBADF;
  int g_fd = owner->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g_fd);
  if (f->type == FILE_TYPE_EMPTY || f->type == FILE_TYPE_UNINIT) return -EBADF;
  const char *pfx = 0;
  uint64_t ino = 0;
  if (f->type == FILE_TYPE_SOCKET) {
    pfx = "socket:[";
    ino = f->socket.pcb ? net_socket_ino(f->socket.pcb) : 0;
    if (!ino) ino = (uint64_t)g_fd + 1u;
  } else if (f->type == FILE_TYPE_UNIXSOCK) {
    pfx = "socket:[";
    ino = f->usock.ptr ? usock_ino(f->usock.ptr, f->usock.end) : 0;
    if (!ino) ino = (uint64_t)g_fd + 1u;
  } else if (f->type == FILE_TYPE_PIPE) {
    pfx = "pipe:[";
    ino = f->pipe.ptr ? pipe_get_ino(f->pipe.ptr) : 0;
    if (!ino) ino = (uint64_t)g_fd + 1u;
  } else {
    return -ENOENT;
  }
  int n = 0;
  while (*pfx && n < cap - 1) out[n++] = *pfx++;
  char d[24];
  int k = 0;
  if (ino == 0) d[k++] = '0';
  while (ino > 0 && k < 23) { d[k++] = (char)('0' + (ino % 10u)); ino /= 10u; }
  while (k > 0 && n < cap - 1) out[n++] = d[--k];
  if (n < cap - 1) out[n++] = ']';
  out[n] = '\0';
  return n;
}

int file_stat_fd(struct process *p, int fd, struct k_stat *st, int *errp) {
  p = process_group(p); /* P1 (D7): the fd table is group state */
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) { *errp = EBADF; return -1; }
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) { *errp = EBADF; return -1; }
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->type == FILE_TYPE_HBRDP) {
    k_stat_fill(st, K_DEV_DEVFS, 230, K_S_IFCHR | 0666, 0);
    st->st_rdev = (230u << 8) | 0u;
    return 0;
  }
  if (f->vfs_mnt && f->vfs_mnt->ops && f->vfs_mnt->ops->fstat) {
    int r = f->vfs_mnt->ops->fstat(f->vfs_mnt, f, st);
    if (r) { *errp = -r; return -1; }
    return 0;
  }
  switch (f->type) {
  /* Anonymous objects: Linux gives each pipe/socket its own inode on its own
     pseudo-filesystem.  Deriving the inode from the global slot keeps two
     distinct pipes from reporting the same (dev, ino) pair — the property a
     caller comparing two fds relies on. */
  case FILE_TYPE_PIPE: {
    uint64_t sino = f->pipe.ptr ? pipe_get_ino(f->pipe.ptr) : 0;
    if (!sino) sino = (unsigned long)g_fd + 1;
    k_stat_fill(st, K_DEV_PIPE, sino, K_S_IFIFO | 0600, 0);
    return 0;
  }
  case FILE_TYPE_FIFO:
    if (linux_fifo_fstat) return linux_fifo_fstat(f, g_fd, st);
    k_stat_fill(st, K_DEV_PIPE, (unsigned long)g_fd + 1, K_S_IFIFO | 0600, 0);
    return 0;
  case FILE_TYPE_SOCKET: {
    uint64_t sino = f->socket.pcb ? net_socket_ino(f->socket.pcb) : 0;
    if (!sino) sino = (unsigned long)g_fd + 1;
    k_stat_fill(st, K_DEV_SOCK, sino, K_S_IFSOCK | 0600, 0);
    return 0;
  }
  case FILE_TYPE_UNIXSOCK: { /* P4: F_GETFD-probing tools stat caches use this */
    uint64_t sino = f->usock.ptr ? usock_ino(f->usock.ptr, f->usock.end) : 0;
    if (!sino) sino = (unsigned long)g_fd + 1;
    k_stat_fill(st, K_DEV_SOCK, sino, K_S_IFSOCK | 0600, 0);
    return 0;
  }
  case FILE_TYPE_PROCMAPS:
  case FILE_TYPE_PROCINFO: {
    /* Linux reports procfs/sysfs text streams as 0444 regular files (0644 for
       writable /proc/<pid>/oom_score_adj); sysfs DRM binary files report their
       exact byte size. */
    extern int linux_procfs_is_writable(struct process *cur, const char *path)
        __attribute__((weak));
    uint32_t sm = K_S_IFREG | 0444;
    if (f->type == FILE_TYPE_PROCINFO && f->path[0] &&
        linux_procfs_is_writable && linux_procfs_is_writable(p, f->path))
      sm = K_S_IFREG | 0644;
    uint64_t sino = (unsigned long)g_fd + 1;
    int64_t ssz = 0;
    if (f->type == FILE_TYPE_PROCINFO && f->path[0])
      (void)linux_sysfs_drm_stat(f->path, 1, &sm, &sino, &ssz);
    k_stat_fill(st, K_DEV_PROCFS, sino, sm, (long)ssz);
    return 0;
  }
  case FILE_TYPE_PROCFD:
    k_stat_fill(st, K_DEV_PROCFS, (unsigned long)g_fd + 1, K_S_IFDIR | 0555, 0);
    return 0;
  case FILE_TYPE_PROCTASK: {
    k_stat_fill(st, K_DEV_PROCFS, (unsigned long)g_fd + 1, K_S_IFDIR | 0555, 0);
    struct process *tg = (f->proctask.target_pid > 0 && f->proctask.target_pid < MAX_PROCESSES)
                             ? process_get_pcb(f->proctask.target_pid)
                             : 0;
    int nl = (tg && tg->live_threads > 0) ? (2 + tg->live_threads) : 3;
    st->st_nlink = (uint32_t)nl;
    return 0;
  }
  case FILE_TYPE_CONSOLE:
    k_stat_fill(st, K_DEV_DEVFS, 1, K_S_IFCHR | 0644, 0);
    st->st_rdev = K_RDEV_CONSOLE;
    return 0;
  case FILE_TYPE_DEVNULL:
    k_stat_fill(st, K_DEV_DEVFS, 2, K_S_IFCHR | 0666, 0);
    st->st_rdev = K_RDEV_NULL;
    return 0;
  case FILE_TYPE_DEVZERO:
    k_stat_fill(st, K_DEV_DEVFS, 6, K_S_IFCHR | 0666, 0);
    st->st_rdev = (1u << 8) | 5u;
    return 0;
  case FILE_TYPE_DEVURANDO:
    k_stat_fill(st, K_DEV_DEVFS, 3, K_S_IFCHR | 0666, 0);
    st->st_rdev = K_RDEV_URANDOM;
    return 0;
  case FILE_TYPE_DEVFB:
    k_stat_fill(st, K_DEV_DEVFS, 4, K_S_IFCHR | 0644, 0);
    return 0;
  case FILE_TYPE_DEVGPU:
    /* M1: the 3D ABI node -- character device, root-only in spirit but 0666
       like the other device nodes (there is no uid model on this node). */
    k_stat_fill(st, K_DEV_DEVFS, 5, K_S_IFCHR | 0666, 0);
    return 0;
  case FILE_TYPE_DEVSND: /* C4-audio: char 116:minor, as Linux's ALSA nodes */
    k_stat_fill(st, K_DEV_DEVFS, 16 + (uint32_t)f->snd.minor, K_S_IFCHR | 0660, 0);
    st->st_rdev = (116u << 8) | (uint32_t)f->snd.minor;
    return 0;
  case FILE_TYPE_DRM:
    if (f->drm.kind == NV_DRM_FD_RENDER) {
      k_stat_fill(st, K_DEV_DEVFS, 226, K_S_IFCHR | 0666, 0);
      st->st_rdev = (226u << 8) | 128u;
    } else if (f->drm.kind == NV_DRM_FD_CARD) {
      k_stat_fill(st, K_DEV_DEVFS, 225, K_S_IFCHR | 0666, 0);
      st->st_rdev = (226u << 8) | 0u;
    } else if (f->drm.kind == NV_DRM_FD_PRIME) {
      k_stat_fill(st, K_DEV_DEVFS, (unsigned long)g_fd + 0x200000, K_S_IFREG | 0600,
                  (long)nv_drm_file_size(f));
    } else {
      k_stat_fill(st, K_DEV_DEVFS, (unsigned long)g_fd + 0x200000, 0600,
                  (long)nv_drm_file_size(f));
    }
    return 0;
  case FILE_TYPE_DRIDIR:
    k_stat_fill(st, K_DEV_DEVFS, 224, K_S_IFDIR | 0755, 0);
    return 0;
  case FILE_TYPE_PTSDIR:
    k_stat_fill(st, K_DEV_DEVFS, 400, K_S_IFDIR | 0755, 0);
    return 0;
  case FILE_TYPE_PTY:
    return l_pty_stat_fd(f, st, errp);
  case FILE_TYPE_VPORT:
    k_stat_fill(st, K_DEV_DEVFS, 411u + (unsigned long)f->vport.port_id,
                K_S_IFCHR | 0666, 0);
    st->st_rdev = (241u << 8) | (uint32_t)f->vport.port_id;
    return 0;
  case FILE_TYPE_MEMFD:
    /* cp/sys: Linux reports a memfd as a 0777 regular file of its size. */
    k_stat_fill(st, K_DEV_TMPFS, (unsigned long)g_fd + 0x100000,
                K_S_IFREG | 0777, (long)vm_object_size(f->memfd.obj));
    return 0;
  case FILE_TYPE_EVENTFD:
  case FILE_TYPE_SIGNALFD: /* C1-k6: an anon inode, like eventfd */
  case FILE_TYPE_INOTIFY:  /* Gate C2: anon inode */
  case FILE_TYPE_PIDFD:    /* Gate C1/C2: pidfd anon inode */
  case FILE_TYPE_NTSYNC:   /* C2-ntsync: objects are anon inodes on Linux */
    k_stat_fill(st, K_DEV_DEVFS, (unsigned long)g_fd + 0x200000, 0600, 0);
    return 0;
  case FILE_TYPE_BLKDEV: {
    const struct blkdev_info *bd = blkdev_get(f->blkdev.dev_id);
    if (!bd) { *errp = ENODEV; return -1; }
    k_stat_fill(st, K_DEV_DEVFS, 300u + (unsigned long)bd->id,
                K_S_IFBLK | (bd->ro ? 0444u : 0660u),
                (long)(bd->sectors * BLKDEV_SECTOR_SIZE));
    st->st_rdev = (8u << 8) | (uint32_t)bd->id;
    return 0;
  }
  default:
    *errp = EBADF;
    return -1;
  }
}

/* M6 launch plumbing: the name an open fd was opened under.  This is what
 * readlink("/proc/self/fd/N") prints and what opening that link re-opens. */
int file_path_of(struct process *p, int fd, char *out, int cap) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS || !out || cap <= 0) return -EBADF;
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->type == FILE_TYPE_EMPTY) return -EBADF;
  if (!f->path[0]) return -ENOENT;
  int i = 0;
  for (; f->path[i] && i < cap - 1; i++) out[i] = f->path[i];
  out[i] = '\0';
  return 0;
}

int file_set_mnt_anchor(struct process *p, int fd, uint32_t mnt_id,
                        const char *rel) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->type == FILE_TYPE_EMPTY || f->type == FILE_TYPE_UNINIT) return -EBADF;
  f->linux_mnt_id = mnt_id;
  int i = 0;
  if (rel) {
    for (; rel[i] && i < VFS_PATH_MAX - 1; i++) f->linux_mnt_rel[i] = rel[i];
  }
  f->linux_mnt_rel[i] = '\0';
  return 0;
}

int file_get_mnt_anchor(struct process *p, int fd, uint32_t *mnt_id_out,
                        char *rel_out, int rel_cap) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->type == FILE_TYPE_EMPTY || f->type == FILE_TYPE_UNINIT) return -EBADF;
  if (mnt_id_out) *mnt_id_out = f->linux_mnt_id;
  if (rel_out && rel_cap > 0) {
    int i = 0;
    for (; f->linux_mnt_rel[i] && i < rel_cap - 1; i++)
      rel_out[i] = f->linux_mnt_rel[i];
    rel_out[i] = '\0';
  }
  return 0;
}

/* ---- L76: per-directory getdents64 census ------------------------------
 *
 * Task: "count the entries the game enumerates per round and compare with a
 * direct walk of the same folder".  A repeated folder walk is invisible in a
 * per-call row once the console is 5 MB of loader output, and `[GDT]` is
 * capped at 400 rows for the whole boot.  This table keeps one row per
 * directory for the life of the process and prints a *window* (counters reset
 * after each print) every time the futex rate row fires -- so the end state,
 * not just the first 400 directories, is in the log.
 *
 *   fresh  = getdents64 calls with cursor 0, i.e. the game read the folder
 *            from the start this many times (one per open/rewind)
 *   calls  = every getdents64 call against the folder
 *   ents   = entries returned in the window
 *   total  = entries the directory holds (from the READDIRPLUS cache)
 *   dup    = a name repeated inside one listing (a real enumeration loop)
 */
/* GB-020: getdents64 over an open directory fd. */
int file_getdents64(struct process *p, int fd, void *ubuf, int bufsize) {
  p = process_group(p); /* P1 (D7): the fd table is group state */
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->open_flags & 0x200000 /* L_O_PATH */) return -EBADF;
  if (f->type == FILE_TYPE_DRIDIR) {
    if (f->path[0] == '/' && f->path[1] == 's') {
      int sr = linux_sysfs_drm_getdents64(f->path, &f->dridir.cursor, ubuf, bufsize);
      if (sr >= 0) return sr;
    }
    static const char *const dri_names[4] = { ".", "..", "card0", "renderD128" };
    static const uint8_t dri_types[4] = { 4, 4, 2, 2 }; /* DT_DIR, DT_CHR */
    int used = 0;
    uint32_t from = f->dridir.cursor;
    for (uint32_t q = from; q < 4 && used < bufsize; q++) {
      const char *nm = dri_names[q];
      int nl = 0;
      while (nm[nl]) nl++;
      int reclen = (19 + nl + 1 + 7) & ~7;
      if (used + reclen > bufsize) break;
      uint8_t *pb = (uint8_t *)ubuf + used;
      uint64_t ino = 224u + q;
      uint64_t off = (uint64_t)(q + 1);
      for (int k = 0; k < 8; k++) pb[k] = (uint8_t)(ino >> (k * 8));
      for (int k = 0; k < 8; k++) pb[8 + k] = (uint8_t)(off >> (k * 8));
      pb[16] = (uint8_t)(reclen & 0xFF);
      pb[17] = (uint8_t)((reclen >> 8) & 0xFF);
      pb[18] = dri_types[q];
      for (int n = 0; n < nl; n++) pb[19 + n] = (uint8_t)nm[n];
      pb[19 + nl] = 0;
      used += reclen;
      f->dridir.cursor = q + 1;
    }
    return used;
  }
  if (f->type == FILE_TYPE_PTSDIR) {
    return l_pty_getdents64(&f->ptsdir.cursor, ubuf, bufsize);
  }
  if (f->type == FILE_TYPE_PROCTASK) {
    return linux_procfs_task_getdents64(f, ubuf, bufsize);
  }
  if (f->type == FILE_TYPE_PROCFD) {
    return linux_procfs_procfd_getdents64(p, f, ubuf, bufsize);
  }
  if (!ubuf || bufsize <= 0) return -EINVAL;
  if (f->vfs_mnt && f->vfs_mnt->ops && f->vfs_mnt->ops->getdents64)
    return f->vfs_mnt->ops->getdents64(f->vfs_mnt, f, ubuf, bufsize);
  return -ENOTDIR;
}

/* cp/ext2: 1 when `fd` is an open file/directory on the /EXT volume, 0 when
   it is some other open fd, -1 when it is not an open fd at all. */
int file_fd_is_ext2(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -1;
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -1;
  struct file *f = gfile(g_fd);
  if (f->type == FILE_TYPE_EMPTY) return -1;
  return f->type == FILE_TYPE_EXT2 || f->type == FILE_TYPE_EXT2DIR;
}

/* cp/sys: fchdir(2)'s question.  1 for an open directory on any volume. */
int file_fd_is_dir(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g_fd);
  if (f->type == FILE_TYPE_EMPTY) return -EBADF;
  return f->type == FILE_TYPE_FAT16DIR || f->type == FILE_TYPE_NFSDIR ||
         f->type == FILE_TYPE_EXT2DIR || f->type == FILE_TYPE_TMPFSDIR ||
         f->type == FILE_TYPE_PROCFD || f->type == FILE_TYPE_PROCTASK ||
         f->type == FILE_TYPE_DRIDIR || f->type == FILE_TYPE_PTSDIR;
}

/* cp/ext2b: fchmod/fchown/futimens -- the open-file form of the vfs.h
 * setattr contract.  -EBADF for a closed fd. */
int file_setattr_fd(struct process *p, int fd, const struct vfs_setattr *sa) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g_fd);
  if (f->type == FILE_TYPE_EMPTY || f->type == FILE_TYPE_UNINIT) return -EBADF;
  return vfs_setattr_file(f, sa);
}

/* cp/ext2b: what the compat lock rows need from an fd -- its lock key, its
 * open file description (the OFD/flock owner, slot + 1) and its access mode.
 * 0 or -EBADF. */
int file_lock_target(struct process *p, int fd, struct vfs_lock_key *key,
                     int *desc, uint32_t *open_flags) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g_fd);
  if (f->type == FILE_TYPE_EMPTY || f->type == FILE_TYPE_UNINIT) return -EBADF;
  file_lock_key(f, key);
  *desc = g_fd + 1;
  *open_flags = f->open_flags;
  return 0;
}

/* GB-167: is this fd the /dev/fb0 node?  The Linux-ABI ioctl arm needs it to
   route FBIO* requests to the framebuffer machinery instead of ENOTTY. */
int file_fd_is_devfb(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return 0;
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return 0;
  struct file *f = gfile(g_fd);
  if (f->type == FILE_TYPE_EMPTY) return 0;
  return f->type == FILE_TYPE_DEVFB;
}

int file_stat_path_ex(struct process *p, const char *path, int follow,
                      struct k_stat *st, int *errp) {
  if (!path) { *errp = EINVAL; return -1; }
  if (p && (p->abi_flags & PROC_FLAG_LINUX_ABI)) {
    extern int linux_ns_has_chroot(struct process *p) __attribute__((weak));
    extern int linux_ns_chroot_allows(struct process *p, const char *abs)
        __attribute__((weak));
    if (linux_ns_has_chroot && linux_ns_has_chroot(p)) {
      if (!linux_ns_chroot_allows || !linux_ns_chroot_allows(p, path)) {
        *errp = ENOENT;
        return -1;
      }
    }
  }
  {
    extern int linux_compat_procfs_is_file(struct process *p, const char *path)
        __attribute__((weak));
    extern int linux_compat_procfs_is_dir(struct process *p, const char *path)
        __attribute__((weak));
    if (linux_compat_procfs_is_file && linux_compat_procfs_is_file(p, path)) {
      k_stat_fill(st, K_DEV_PROCFS, 6, K_S_IFREG | 0644, 0);
      return 0;
    }
    {
      extern void linux_cred_get_ids(struct process *p, uint32_t *uid_out,
                                     uint32_t *gid_out) __attribute__((weak));
      if (fs_has_prefix(path, "/proc/self/fd/") ||
          fs_has_prefix(path, "/dev/fd/") ||
          (fs_has_prefix(path, "/proc/") && path[6] >= '1' && path[6] <= '9')) {
        struct process *tg = p ? process_group(p) : 0;
        const char *rest = 0;
        int is_pid_path = 0;
        if (fs_has_prefix(path, "/proc/self/fd/")) {
          rest = path + 10;
        } else if (fs_has_prefix(path, "/dev/fd/")) {
          rest = path + 4;
        } else {
          is_pid_path = 1;
          const char *q = path + 6;
          uint32_t pidv = 0;
          while (*q >= '0' && *q <= '9' && pidv < 100000u) {
            pidv = pidv * 10u + (uint32_t)(*q - '0');
            q++;
          }
          extern int linux_ns_resolve_pid(struct process *caller, int vpid)
              __attribute__((weak));
          int hpid = (linux_ns_resolve_pid && p)
                         ? linux_ns_resolve_pid(p, (int)pidv)
                         : (int)pidv;
          struct process *tp = (hpid > 0 && hpid < MAX_PROCESSES)
                                   ? process_get_pcb(hpid)
                                   : 0;
          if (!tp || tp->state == PROC_STATE_FREE ||
              tp->state == PROC_STATE_EXITED ||
              tp->state == PROC_STATE_THREAD_DONE) {
            *errp = ENOENT;
            return -1;
          }
          tg = process_group(tp);
          rest = q;
        }
        uint32_t tuid = 0, tgid = 0;
        if (tg && linux_cred_get_ids) linux_cred_get_ids(tg, &tuid, &tgid);

        if (tg && fs_has_prefix(rest, "/fd/")) {
          if (is_pid_path && !linux_procfs_can_inspect(p, tg)) {
            *errp = EACCES;
            return -1;
          }
          const char *q = rest + 4;
          if (*q >= '0' && *q <= '9') {
            unsigned fdv = 0;
            int valid = 1;
            while (*q) {
              if (*q < '0' || *q > '9' || fdv > 100000u) { valid = 0; break; }
              fdv = fdv * 10u + (unsigned)(*q - '0');
              q++;
            }
            if (valid) {
              struct k_stat fst;
              int ferr = 0;
              if (fs_fd_stat(tg, (int)fdv, &fst, &ferr) != 0) {
                *errp = ENOENT;
                return -1;
              }
              if (follow) {
                *st = fst;
                if (st->st_uid == 0 && tuid != 0) {
                  st->st_uid = tuid;
                  st->st_gid = tgid;
                }
              } else {
                k_stat_fill(st, K_DEV_PROCFS, 4096u + (uint32_t)fdv,
                            K_S_IFLNK | 0700, 64);
                st->st_uid = tuid;
                st->st_gid = tgid;
              }
              return 0;
            }
          }
        }
        if (is_pid_path && tg) {
          if (*rest == '\0' || (*rest == '/' && rest[1] == '\0')) {
            k_stat_fill(st, K_DEV_PROCFS, 2u + (uint32_t)tg->pid,
                        K_S_IFDIR | 0555, 0);
            st->st_uid = tuid;
            st->st_gid = tgid;
            return 0;
          }
          if (fs_streq(rest, "/fd") || fs_streq(rest, "/fd/") ||
              fs_streq(rest, "/fdinfo") || fs_streq(rest, "/fdinfo/")) {
            uint32_t pm = linux_procfs_can_inspect(p, tg) ? 0555u : 0500u;
            k_stat_fill(st, K_DEV_PROCFS, 2u + (uint32_t)tg->pid,
                        K_S_IFDIR | pm, 0);
            st->st_uid = tuid;
            st->st_gid = tgid;
            return 0;
          }
          if (fs_streq(rest, "/net") || fs_streq(rest, "/net/") ||
              fs_streq(rest, "/attr") || fs_streq(rest, "/attr/")) {
            k_stat_fill(st, K_DEV_PROCFS, 7, K_S_IFDIR | 0555, 0);
            st->st_uid = tuid;
            st->st_gid = tgid;
            return 0;
          }
          if (fs_streq(rest, "/attr/current")) {
            k_stat_fill(st, K_DEV_PROCFS, 4, K_S_IFREG | 0444, 0);
            st->st_uid = tuid;
            st->st_gid = tgid;
            return 0;
          }
          if (fs_has_prefix(rest, "/fdinfo/")) {
            if (!linux_procfs_can_inspect(p, tg)) {
              *errp = EACCES;
              return -1;
            }
            const char *q = rest + 8;
            unsigned fdv = 0;
            int valid = (*q >= '0' && *q <= '9');
            while (*q && valid) {
              if (*q < '0' || *q > '9' || fdv > 100000u) { valid = 0; break; }
              fdv = fdv * 10u + (unsigned)(*q - '0');
              q++;
            }
            if (!valid || fs_fd_info(tg, (int)fdv, 0, 0) != 0) {
              *errp = ENOENT;
              return -1;
            }
            k_stat_fill(st, K_DEV_PROCFS, 8192u + (uint32_t)fdv,
                        K_S_IFREG | 0444, 0);
            st->st_uid = tuid;
            st->st_gid = tgid;
            return 0;
          }
          if (fs_streq(rest, "/exe") || fs_streq(rest, "/cwd") ||
              fs_streq(rest, "/root")) {
            const char *tgt = "/";
            if (fs_streq(rest, "/exe"))
              tgt = (tg->exe_path[0]) ? tg->exe_path : "/";
            else if (fs_streq(rest, "/cwd"))
              tgt = (tg->cwd[0]) ? tg->cwd : "/";
            long n = 0;
            while (tgt[n]) n++;
            k_stat_fill(st, K_DEV_PROCFS, 3, K_S_IFLNK | 0777, n);
            st->st_uid = tuid;
            st->st_gid = tgid;
            return 0;
          }
        }
      }
    }
    if (linux_compat_procfs_is_dir && linux_compat_procfs_is_dir(p, path)) {
      k_stat_fill(st, K_DEV_PROCFS, 7, K_S_IFDIR | 0555, 0);
      return 0;
    }
  }
  /* M6 launch plumbing: the virtual maps file exists for access()/stat()
     (the host trace shows access("/proc/self/maps", F_OK) before the open). */
  if (fs_streq(path, "/proc/self/maps") ||
      linux_procfs_is_pid_maps(p, path)) {
    k_stat_fill(st, K_DEV_PROCFS, 1, K_S_IFREG | 0444, 0);
    return 0;
  }
  {
    uint32_t sm = 0;
    uint64_t sino = 0;
    int64_t ssz = 0;
    if (linux_sysfs_drm_stat(path, follow, &sm, &sino, &ssz)) {
      k_stat_fill(st, K_DEV_PROCFS, sino, sm, (long)ssz);
      return 0;
    }
  }
  if (proc_info_is_file(path) || linux_procfs_is_file(p, path, 0)) {
    extern int linux_procfs_is_writable(struct process *cur, const char *path)
        __attribute__((weak));
    uint32_t sm = (linux_procfs_is_writable && linux_procfs_is_writable(p, path))
                      ? (K_S_IFREG | 0644)
                      : (K_S_IFREG | 0444);
    k_stat_fill(st, K_DEV_PROCFS, 4, sm, 0);
    return 0;
  }
  if (proc_info_is_dir(path) || linux_procfs_is_dir(p, path)) {
    k_stat_fill(st, K_DEV_PROCFS, 5, K_S_IFDIR | 0555, 0);
    int tgrp_pid = 0;
    if (linux_procfs_is_task_dir(p, path, &tgrp_pid)) {
      struct process *tg = (tgrp_pid > 0 && tgrp_pid < MAX_PROCESSES)
                               ? process_get_pcb(tgrp_pid)
                               : 0;
      int nl = (tg && tg->live_threads > 0) ? (2 + tg->live_threads) : 3;
      st->st_nlink = (uint32_t)nl;
    }
    return 0;
  }
  /* Virtual /dev/fd -> /proc/self/fd and /dev/stdin|stdout|stderr symlinks. */
  if (fs_streq(path, "/dev/fd")) {
    if (!follow) {
      k_stat_fill(st, K_DEV_DEVFS, 10, K_S_IFLNK | 0777, 13);
      return 0;
    }
    k_stat_fill(st, K_DEV_PROCFS, 2, K_S_IFDIR | 0555, 0);
    return 0;
  }
  if (fs_streq(path, "/dev/stdin") || fs_streq(path, "/dev/stdout") ||
      fs_streq(path, "/dev/stderr")) {
    int sfd = fs_streq(path, "/dev/stdin") ? 0
              : (fs_streq(path, "/dev/stdout") ? 1 : 2);
    if (!follow) {
      k_stat_fill(st, K_DEV_DEVFS, 11u + (unsigned long)sfd,
                  K_S_IFLNK | 0777, 15);
      return 0;
    }
    int ferr = 0;
    if (file_stat_fd(p, sfd, st, &ferr) == 0) return 0;
    k_stat_fill(st, K_DEV_DEVFS, 1, K_S_IFCHR | 0666, 0);
    st->st_rdev = K_RDEV_CONSOLE;
    return 0;
  }
  if (path[0] == '/' && path[1] == 'd' && path[2] == 'e' && path[3] == 'v' &&
      path[4] == '/' && path[5] == 'f' && path[6] == 'd' && path[7] == '/') {
    const char *np = path + 8;
    if (*np >= '0' && *np <= '9') {
      unsigned v = 0;
      int ok = 1;
      for (; *np; np++) {
        if (*np < '0' || *np > '9') { ok = 0; break; }
        v = v * 10u + (unsigned)(*np - '0');
        if (v > 100000u) { ok = 0; break; }
      }
      if (ok) {
        int ferr = 0;
        if (file_stat_fd(p, (int)v, st, &ferr) == 0) return 0;
        *errp = ENOENT;
        return -1;
      }
    }
  }
  /* M2 stdio: the device nodes exist to stat()/access() too, not only to
     open().  Linux reports /dev/console and /dev/null as char devices. */
  if (fs_streq(path, "/dev/console") || fs_streq(path, "/dev/tty") ||
      fs_streq(path, "/dev/null")) {
    k_stat_fill(st, K_DEV_DEVFS, fs_streq(path, "/dev/null") ? 2 : 1,
                K_S_IFCHR | 0666, 0);
    st->st_rdev = fs_streq(path, "/dev/null") ? K_RDEV_NULL : K_RDEV_CONSOLE;
    return 0;
  }
  if (fs_streq(path, "/dev/zero")) {
    k_stat_fill(st, K_DEV_DEVFS, 6, K_S_IFCHR | 0666, 0);
    st->st_rdev = (1u << 8) | 5u;
    return 0;
  }
  if (fs_streq(path, "/dev/urandom") || fs_streq(path, "/dev/random")) {
    k_stat_fill(st, K_DEV_DEVFS, 3, K_S_IFCHR | 0666, 0);
    st->st_rdev = K_RDEV_URANDOM;
    return 0;
  }
  if (fs_streq(path, "/dev/hbrdp")) {
    k_stat_fill(st, K_DEV_DEVFS, 230, K_S_IFCHR | 0666, 0);
    st->st_rdev = (230u << 8) | 0u;
    return 0;
  }
  if (fs_streq(path, "/dev/ptmx")) {
    k_stat_fill(st, K_DEV_DEVFS, 7, K_S_IFCHR | 0666, 0);
    st->st_rdev = (5u << 8) | 2u;
    return 0;
  }
  if (fs_streq(path, "/dev/pts") || fs_streq(path, "/dev/pts/")) {
    k_stat_fill(st, K_DEV_DEVFS, 400, K_S_IFDIR | 0755, 0);
    return 0;
  }
  if (fs_streq(path, "/dev/virtio-ports") ||
      fs_streq(path, "/dev/virtio-ports/")) {
    k_stat_fill(st, K_DEV_DEVFS, 410, K_S_IFDIR | 0755, 0);
    return 0;
  }
  if (fs_has_prefix(path, "/dev/virtio-ports/")) {
    const char *vn = path + 18;
    if (*vn && virtio_serial_has_port(vn)) {
      k_stat_fill(st, K_DEV_DEVFS, 411, K_S_IFCHR | 0666, 0);
      st->st_rdev = (241u << 8) | 1u;
      return 0;
    }
    *errp = ENOENT;
    return -1;
  }
  if (fs_has_prefix(path, "/dev/pts/")) {
    int pn = fs_parse_pts_num(path + 9);
    if (pn >= 0) return l_pty_stat_path(pn, st, errp);
  }
  if (nv_drm_present()) {
    if (fs_streq(path, "/dev/dri")) {
      k_stat_fill(st, K_DEV_DEVFS, 224, K_S_IFDIR | 0755, 0);
      return 0;
    }
    if (fs_streq(path, "/dev/dri/card0")) {
      k_stat_fill(st, K_DEV_DEVFS, 225, K_S_IFCHR | 0666, 0);
      st->st_rdev = (226u << 8) | 0u;
      return 0;
    }
    if (fs_streq(path, "/dev/dri/renderD128")) {
      k_stat_fill(st, K_DEV_DEVFS, 226, K_S_IFCHR | 0666, 0);
      st->st_rdev = (226u << 8) | 128u;
      return 0;
    }
  }
  /* C4-audio: the ALSA nodes stat() as char 116:minor while the device is up. */
  {
    int sm = linux_snd_path_minor(path);
    if (sm >= 0 && linux_snd_present()) {
      k_stat_fill(st, K_DEV_DEVFS, 16 + (uint32_t)sm, K_S_IFCHR | 0660, 0);
      st->st_rdev = (116u << 8) | (uint32_t)sm;
      return 0;
    }
  }
  {
    int bid = blkdev_find_by_path(path);
    if (bid >= 0) {
      const struct blkdev_info *bd = blkdev_get(bid);
      if (bd) {
        k_stat_fill(st, K_DEV_DEVFS, 300u + (unsigned long)bid,
                    K_S_IFBLK | (bd->ro ? 0444u : 0660u),
                    (long)(bd->sectors * BLKDEV_SECTOR_SIZE));
        st->st_rdev = (8u << 8) | (uint32_t)bid;
        return 0;
      }
    }
  }
  if (fs_streq(path, "/proc") || fs_streq(path, "/proc/self") ||
      fs_streq(path, "/proc/self/fd")) {
    k_stat_fill(st, K_DEV_PROCFS, 2, K_S_IFDIR | 0555, 0);
    return 0;
  }
  /* /proc/self/fd/<N>, /dev/fd/<N>, /proc/<own-vpid>/fd/<N>:
     stat/fstatat(follow=1) follows the fd link (Chrome ProcUtil::HasOpenDirectory
     calls fstatat(dirfd, "<N>", &st, 0) on every entry of /proc/self/fd);
     lstat(follow=0) reports S_IFLNK. */
  {
    const char *fd_num = 0;
    if (fs_has_prefix(path, "/proc/self/fd/")) {
      fd_num = path + 14;
    } else if (fs_has_prefix(path, "/dev/fd/")) {
      fd_num = path + 8;
    } else if (fs_has_prefix(path, "/proc/") && path[6] >= '1' && path[6] <= '9') {
      const char *q = path + 6;
      uint32_t pidv = 0;
      while (*q >= '0' && *q <= '9' && pidv < 100000u) {
        pidv = pidv * 10u + (uint32_t)(*q - '0');
        q++;
      }
      if (fs_has_prefix(q, "/fd/") && p) {
        extern int linux_ns_getpid(struct process *p) __attribute__((weak));
        int own_pid = linux_ns_getpid ? linux_ns_getpid(p)
                                      : (process_group(p) ? process_group(p)->pid : p->pid);
        if ((int)pidv == own_pid) fd_num = q + 4;
      }
    }
    if (fd_num && *fd_num >= '0' && *fd_num <= '9') {
      const char *q = fd_num;
      unsigned fdv = 0;
      int valid = 1;
      while (*q) {
        if (*q < '0' || *q > '9' || fdv > 100000u) { valid = 0; break; }
        fdv = fdv * 10u + (unsigned)(*q - '0');
        q++;
      }
      if (valid) {
        struct k_stat fst;
        int ferr = 0;
        if (file_stat_fd(p, (int)fdv, &fst, &ferr) != 0) {
          *errp = ENOENT;
          return -1;
        }
        if (follow) {
          *st = fst;
        } else {
          k_stat_fill(st, K_DEV_PROCFS, 4096u + (uint32_t)fdv, K_S_IFLNK | 0700, 64);
        }
        return 0;
      }
    }
  }
  if (fs_streq(path, "/proc/self/exe") || fs_streq(path, "/proc/self/cwd") ||
      fs_streq(path, "/proc/self/root")) {
    struct process *g = p ? process_group(p) : 0;
    const char *tgt = "/";
    if (fs_streq(path, "/proc/self/exe"))
      tgt = (g && g->exe_path[0]) ? g->exe_path : "/";
    else if (fs_streq(path, "/proc/self/cwd"))
      tgt = (g && g->cwd[0]) ? g->cwd : "/";
    long n = 0;
    while (tgt[n]) n++;
    k_stat_fill(st, K_DEV_PROCFS, 3, K_S_IFLNK | 0777, n);
    return 0;
  }
  /* /proc/<pid>, /proc/<pid>/fd, /proc/<pid>/{exe,cwd,root}:
     glibc 2.41 realpath("/proc/self/exe") resolves /proc/self -> <pid> via
     readlink() and then lstat()s /proc/<pid> and /proc/<pid>/exe. */
  if (fs_has_prefix(path, "/proc/") && path[6] >= '1' && path[6] <= '9') {
    const char *q = path + 6;
    uint32_t pidv = 0;
    while (*q >= '0' && *q <= '9' && pidv < 100000u) {
      pidv = pidv * 10u + (uint32_t)(*q - '0');
      q++;
    }
    if (*q == '\0' || fs_streq(q, "/fd") || fs_streq(q, "/exe") ||
        fs_streq(q, "/cwd") || fs_streq(q, "/root")) {
      extern int linux_ns_resolve_pid(struct process *caller, int vpid)
          __attribute__((weak));
      int hpid = (linux_ns_resolve_pid && p) ? linux_ns_resolve_pid(p, (int)pidv)
                                             : (int)pidv;
      struct process *tp = (hpid > 0 && hpid < MAX_PROCESSES)
                               ? process_get_pcb(hpid)
                               : 0;
      if (tp && tp->state != PROC_STATE_FREE) {
        if (*q == '\0' || fs_streq(q, "/fd")) {
          k_stat_fill(st, K_DEV_PROCFS, 2, K_S_IFDIR | 0555, 0);
          return 0;
        }
        struct process *tg = process_group(tp);
        const char *tgt = "/";
        if (fs_streq(q, "/exe"))
          tgt = (tg && tg->exe_path[0]) ? tg->exe_path : "/";
        else if (fs_streq(q, "/cwd"))
          tgt = (tg && tg->cwd[0]) ? tg->cwd : "/";
        long n = 0;
        while (tgt[n]) n++;
        k_stat_fill(st, K_DEV_PROCFS, 3, K_S_IFLNK | 0777, n);
        return 0;
      }
    }
  }
  int rc = vfs_stat(path, follow, st);
  if (rc != 0) {
    if (fs_streq(path, "/dev")) {
      k_stat_fill(st, K_DEV_DEVFS, 1, K_S_IFDIR | 0755, 0);
      return 0;
    }
    if (usock_path_stat(path, st)) return 0;
    *errp = -rc;
    return -1;
  }
  return 0;
}

int file_stat_path(struct process *p, const char *path, struct k_stat *st,
                   int *errp) {
  return file_stat_path_ex(p, path, 1, st, errp);
}

/**
 * Closes a local file descriptor and releases its reference to the global file.
 *
 * Parameters:
 *   fd - Local file descriptor index.
 *
 * Returns:
 *   0 on success, -1 if the descriptor is invalid.
 */
int file_close(struct process *cur, int fd) {
  cur = process_group(cur); /* P1 (D7): the fd table is group state */
  if (!cur || fd < 0 || fd >= MAX_OPEN_FDS) return -1;

  /* SEC-9 (security-plan.md #9): claim the fd slot atomically before
   * touching anything.  The old form read open_fds[fd], dropped the ref
   * under f->lock, and only then wrote -1 — so two threads sharing the
   * group (a sibling's close(), a racing teardown in process_kill_group_sig
   * or group_teardown) could both snapshot the same g_fd and both run the
   * whole release: double pipe_close/usock_close, ref_count driven below
   * the true count, slot freed while other fds still referenced it.  The
   * claim IS the "closing" flag the plan suggests: whoever swaps the slot
   * to -1 under proc_lock owns the single release; every later close of
   * that fd is a plain EBADF no-op (idempotent by construction). */
  int g_fd;
  {
    uint64_t cflags = spinlock_acquire_irqsave(&proc_lock);
    g_fd = cur->open_fds[fd];
    if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) {
      spinlock_release_irqrestore(&proc_lock, cflags);
      return -1;
    }
    cur->open_fds[fd] = -1;
    fd_cloexec_clear(cur->fd_cloexec, fd); /* P5 (D3.2): closing discards fd flags */
    if (cur->num_open_fds > 0)
      cur->num_open_fds--;
    spinlock_release_irqrestore(&proc_lock, cflags);
  }

  /* Gate C2 (epoll(7) Q6): auto-remove the closed (fd, g_fd) pair from this
   * process's epoll interest lists BEFORE g_fd's refcount drops and can be
   * recycled, so reusing `fd` immediately never returns a stale -EEXIST. */
  {
    extern void lt_epoll_on_fd_close(struct process *p, int fd, int g_fd);
    lt_epoll_on_fd_close(cur, fd, g_fd);
  }

  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  /* L57: who closed which fd, and which file description it named. */
  fd_ev_note(FDEV_CLOSE, cur, fd, g_fd, f->path);

  /* P6.1 / cp/ext2b: capture the lock key before the type may be cleared;
   * closing ANY fd of a file drops this process's POSIX locks on it (tmpfs
   * included: file_lock_key gives it cp-sys's identity), and the last close
   * of the open file description drops its OFD and flock locks. */
  struct vfs_lock_key lock_key;
  file_lock_key(f, &lock_key);
  int desc_last = 0;
  int isgpu = (f->type == FILE_TYPE_DEVGPU); /* M1: released after f->lock */
  int isdrm_dev = (f->type == FILE_TYPE_DRM &&
                   (f->drm.kind == NV_DRM_FD_RENDER || f->drm.kind == NV_DRM_FD_CARD));
  int drm_kind = NV_DRM_FD_NONE;
  void *drm_priv = 0;
  void *hbrdp_priv = 0;
  int snd_last = -1; /* C4-audio: ALSA minor whose last reference went away */
  int inotify_last = -1; /* Gate C2: inotify slot released outside f->lock */
  int pty_last = -1;     /* Linux PTY slot released outside f->lock */
  int pty_master = 0;
  int vport_last = -1;   /* virtio-serial port released outside f->lock */
  int fifo_slot = -1;
  uint32_t fifo_acc = 0;
  char close_write_path[384];
  close_write_path[0] = '\0';

  /* SEC-OBS-B (security-plan.md observation B): pipe/usock close wakes
   * blocked peers, which takes proc_lock — and the documented order is
   * proc -> file, so those calls must NOT run under f->lock.  Capture the
   * backend handles here, release them below once the slot lock is gone.
   * (Both backends are statically pooled with their own locks and per-ref
   * accounting, so dropping a reference just after unlock is safe.) */
  struct pipe *pp = 0;
  struct usock *uu = 0;
  int bend = 0;

  ylock_acquire(&f->lock);

  if (f->type == FILE_TYPE_PIPE) {
    pp = f->pipe.ptr;
    bend = f->pipe.end;
  } else if (f->type == FILE_TYPE_UNIXSOCK) {
    uu = f->usock.ptr; /* P4: release this end's ref */
    bend = f->usock.end;
  }

  f->ref_count--;
  if (f->type == FILE_TYPE_MEMFD)
    vm_object_unref(f->memfd.obj); /* one instance ref goes away (S4) */
  if (f->ref_count == 0) {
    desc_last = 1;
    if ((f->type == FILE_TYPE_EXT2 || f->type == FILE_TYPE_TMPFS ||
         f->type == FILE_TYPE_FAT16 || f->type == FILE_TYPE_NFS) &&
        ((f->open_flags & 3u) == 1u || (f->open_flags & 3u) == 2u) &&
        f->path[0] == '/') {
      int ci = 0;
      for (; f->path[ci] && ci < (int)sizeof(close_write_path) - 1; ci++)
        close_write_path[ci] = f->path[ci];
      close_write_path[ci] = '\0';
    }
    if (f->type == FILE_TYPE_TIMERFD) {
      extern void lt_timerfd_release(int slot);
      lt_timerfd_release(f->timerfd.slot);
    } else if (f->type == FILE_TYPE_EPOLL) {
      extern void lt_epoll_release(int slot);
      lt_epoll_release(f->epollfd.slot);
    } else if (f->vfs_mnt) {
      if (f->vfs_mnt->ops && f->vfs_mnt->ops->close) {
        (void)f->vfs_mnt->ops->close(f->vfs_mnt, f);
      }
      f->vfs_mnt = 0;
    } else if (f->type == FILE_TYPE_EVENTFD) {
      extern void l_eventfd_release(int slot);
      l_eventfd_release(f->eventfd.slot);
    } else if (f->type == FILE_TYPE_SIGNALFD) {
      extern void l_signalfd_count(int delta);
      l_signalfd_count(-1); /* C1-k6 */
    } else if (f->type == FILE_TYPE_INOTIFY) {
      inotify_last = f->inotify.slot;
    } else if (f->type == FILE_TYPE_PIDFD) {
      __atomic_fetch_sub(&g_pidfd_live, 1, __ATOMIC_ACQ_REL);
    } else if (f->type == FILE_TYPE_NTSYNC) {
      ntsync_file_release(f); /* C2-ntsync: takes only the driver's lock */
    } else if (f->type == FILE_TYPE_SOCKET) {
      net_socket_close(f->socket.pcb);
    } else if (f->type == FILE_TYPE_DEVSND) {
      snd_last = f->snd.minor;
    } else if (f->type == FILE_TYPE_DRM) {
      drm_kind = f->drm.kind;
      drm_priv = f->drm.priv;
      f->drm.kind = NV_DRM_FD_NONE;
      f->drm.priv = 0;
    } else if (f->type == FILE_TYPE_HBRDP) {
      hbrdp_priv = f->drm.priv;
      f->drm.priv = 0;
    } else if (f->type == FILE_TYPE_PTY) {
      pty_last = f->pty.slot;
      pty_master = f->pty.is_master;
    } else if (f->type == FILE_TYPE_VPORT) {
      vport_last = f->vport.port_id;
      f->vport.port_id = -1;
    } else if (f->type == FILE_TYPE_FIFO) {
      fifo_slot = f->fifo.slot;
      fifo_acc = f->fifo.acc;
    }
    /* FILE_TYPE_NFS keeps no backend state: nothing to release. */
    f->type = FILE_TYPE_EMPTY;
  }
  ylock_release(&f->lock);

  if (inotify_last >= 0) {
    extern void l_inotify_release(int slot);
    l_inotify_release(inotify_last);
  }
  if (pty_last >= 0) {
    l_pty_release(pty_last, pty_master);
  }
  if (vport_last >= 0) {
    (void)virtio_serial_port_release(vport_last);
  }
  if (close_write_path[0] == '/')
    vfs_notify_event(close_write_path, VFS_EV_CLOSE_WRITE, 0);

  if (pp) pipe_close(pp, bend);
  else if (uu) usock_close(uu, bend);
  if (fifo_slot >= 0 && linux_fifo_close)
    linux_fifo_close(fifo_slot, fifo_acc);

  /* M1 /dev/gpu: dropping the fd drops the client's context and resources.
   * Outside f->lock (the release path sends control commands). */
  if (isgpu) gpu_abi_release_fd(cur, fd);
#ifdef __x86_64__
  if (isdrm_dev) {
    extern void virtio_gpu_x64_nv_present_release(int pid, int fd, uint32_t handle);
    virtio_gpu_x64_nv_present_release(cur->pid, fd, 0);
  }
#else
  (void)isdrm_dev;
#endif
  if (drm_priv) nv_drm_release_priv(drm_kind, drm_priv);
  if (hbrdp_priv) hbrdp_file_release(hbrdp_priv);
  /* C4-audio: the device teardown sends control commands: outside f->lock. */
  if (snd_last >= 0) linux_snd_release(snd_last);

  vfs_lock_release_posix(cur->pid, &lock_key);
  if (desc_last) vfs_lock_release_desc(g_fd + 1);

  return 0;
}

/* dup(fd): the lowest unused user fd now refers to the same open file. */
int file_dup(struct process *cur, int fd) {
  cur = process_group(cur);
  return file_dup_min(cur, fd, fd_alloc_floor(cur));
}

/* Re-open an existing open fd via /proc/self/fd/<fd> with a fresh file
 * description and independent open_flags (O_RDONLY / O_RDWR) & cursor.
 * Critical for Chrome PlatformSharedMemoryRegion::CreateWritable(), which
 * creates an O_TMPFILE/unlinked /dev/shm or memfd handle O_RDWR and then calls
 * open("/proc/self/fd/<fd>", O_RDONLY|O_CLOEXEC) to obtain a read-only fd
 * verified by fcntl(F_GETFL) & O_ACCMODE == O_RDONLY. */
int file_reopen_fd(struct process *cur, int fd, int kflags, int cloexec) {
  cur = process_group(cur);
  if (!cur || fd < 0 || fd >= MAX_OPEN_FDS) return -ENOENT;
  int g_fd = cur->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -ENOENT;
  struct file *orig = gfile(g_fd);
  FS_SLOT_CHECK(orig);
  if (orig->type == FILE_TYPE_EMPTY || orig->type == FILE_TYPE_UNINIT)
    return -ENOENT;
  if (orig->type == FILE_TYPE_MEMFD) {
    struct file *nf = file_alloc();
    if (!nf) return -ENFILE;
    ylock_acquire(&orig->lock);
    struct vm_object *o = orig->memfd.obj;
    if (o) vm_object_ref(o);
    int mfl = orig->memfd.mfd_flags;
    ylock_release(&orig->lock);
    if (!o) {
      nf->type = FILE_TYPE_EMPTY;
      nf->ref_count = 0;
      return -ENOENT;
    }
    nf->type = FILE_TYPE_MEMFD;
    nf->memfd.obj = o;
    nf->memfd.mfd_flags = mfl;
    nf->memfd.cursor = 0;
    nf->open_flags = (uint32_t)kflags;
    int ufd = fd_install_cloexec(cur, nf, cloexec);
    if (ufd < 0) {
      nf->type = FILE_TYPE_EMPTY;
      nf->ref_count = 0;
      vm_object_unref(o);
      return -EMFILE;
    }
    return ufd;
  }
  if (orig->type == FILE_TYPE_FIFO && linux_fifo_reopen_desc) {
    if (kflags & O_DIRECTORY) return -ENOTDIR;
    if ((cur->abi_flags & PROC_FLAG_LINUX_ABI) &&
        !(kflags & 0x200000 /* L_O_PATH */)) {
      extern int linux_cred_check_perm(struct process *p,
                                       const struct k_stat *st, int want_rwx,
                                       int use_real_ids) __attribute__((weak));
      if (linux_cred_check_perm && linux_fifo_fstat) {
        int want = 0;
        int acc = kflags & 3;
        if (acc == 0) want = 4;
        else if (acc == 1) want = 2;
        else if (acc == 2) want = 6;
        if (want != 0) {
          struct k_stat fst;
          if (linux_fifo_fstat(orig, fd, &fst) == 0) {
            int prc = linux_cred_check_perm(current_process(), &fst, want, 0);
            if (prc != 0) return prc;
          }
        }
      }
    }
    struct file *nf = file_alloc();
    if (!nf) return -ENFILE;
    struct process *ftask =
        (current_process() && process_group(current_process()) == cur)
            ? current_process()
            : cur;
    int rc = linux_fifo_reopen_desc(ftask, orig, kflags, nf);
    if (rc != 0) {
      nf->type = FILE_TYPE_EMPTY;
      nf->ref_count = 0;
      return rc;
    }
    nf->linux_mnt_id = orig->linux_mnt_id;
    for (int i = 0; i < VFS_PATH_MAX; i++) {
      nf->linux_mnt_rel[i] = orig->linux_mnt_rel[i];
      if (!orig->linux_mnt_rel[i]) break;
    }
    int ufd = fd_install_cloexec(cur, nf, cloexec);
    if (ufd < 0) {
      if (linux_fifo_close) linux_fifo_close(nf->fifo.slot, nf->fifo.acc);
      nf->type = FILE_TYPE_EMPTY;
      nf->ref_count = 0;
      return -EMFILE;
    }
    return ufd;
  }
  if (orig->type == FILE_TYPE_TMPFS || orig->type == FILE_TYPE_TMPFSDIR) {
    /* Enforce inode DAC permissions before reopening (prevents RO->RW /
     * O_TRUNC escalation on e.g. fchmod(0400) /dev/shm O_TMPFILE or
     * root-owned /tmp files).  tmpfs_fstat() takes & drops t_lock cleanly. */
    if (cur->abi_flags & PROC_FLAG_LINUX_ABI) {
      extern int linux_cred_check_perm(struct process *p,
                                       const struct k_stat *st, int want_rwx,
                                       int use_real_ids) __attribute__((weak));
      if (linux_cred_check_perm) {
        int want = 0;
        if (!(kflags & 0x200000 /* L_O_PATH */)) {
          int acc = kflags & 3;
          if (acc == 0) want = 4 /* L_CRED_R_OK */;
          else if (acc == 1) want = 2 /* L_CRED_W_OK */;
          else if (acc == 2) want = 6 /* L_CRED_R_OK | L_CRED_W_OK */;
          if (kflags & 01000 /* O_TRUNC */) want |= 2;
        }
        if (want != 0) {
          struct k_stat st;
          int sr = tmpfs_fstat(orig, &st);
          if (sr != 0) return sr;
          int prc = linux_cred_check_perm(current_process(), &st, want, 0);
          if (prc != 0) return prc;
        }
      }
    }
    struct file *nf = file_alloc();
    if (!nf) return -ENFILE;
    {
      struct k_stat tst;
      if (!(kflags & 0x200000 /* L_O_PATH */) && linux_fifo_open &&
          tmpfs_fstat(orig, &tst) == 0 &&
          (tst.st_mode & K_S_IFMT) == K_S_IFIFO) {
        if (kflags & O_DIRECTORY) {
          nf->type = FILE_TYPE_EMPTY;
          nf->ref_count = 0;
          return -ENOTDIR;
        }
        struct process *ftask =
            (current_process() && process_group(current_process()) == cur)
                ? current_process()
                : cur;
        int frc = linux_fifo_open(ftask, nf, &tst, kflags);
        if (frc != 0) {
          nf->type = FILE_TYPE_EMPTY;
          nf->ref_count = 0;
          return frc;
        }
        for (int i = 0; i < VFS_PATH_MAX; i++) {
          nf->path[i] = orig->path[i];
          if (!orig->path[i]) break;
        }
        nf->linux_mnt_id = orig->linux_mnt_id;
        for (int i = 0; i < VFS_PATH_MAX; i++) {
          nf->linux_mnt_rel[i] = orig->linux_mnt_rel[i];
          if (!orig->linux_mnt_rel[i]) break;
        }
        int ufd = fd_install_cloexec(cur, nf, cloexec);
        if (ufd < 0) {
          if (linux_fifo_close) linux_fifo_close(nf->fifo.slot, nf->fifo.acc);
          nf->type = FILE_TYPE_EMPTY;
          nf->ref_count = 0;
          return -EMFILE;
        }
        return ufd;
      }
    }
    int rc = tmpfs_reopen(orig, kflags, nf);
    if (rc != 0) {
      nf->type = FILE_TYPE_EMPTY;
      nf->ref_count = 0;
      return rc;
    }
    nf->linux_mnt_id = orig->linux_mnt_id;
    for (int i = 0; i < VFS_PATH_MAX; i++) {
      nf->linux_mnt_rel[i] = orig->linux_mnt_rel[i];
      if (!orig->linux_mnt_rel[i]) break;
    }
    int ufd = fd_install_cloexec(cur, nf, cloexec);
    if (ufd < 0) {
      tmpfs_close(nf);
      nf->type = FILE_TYPE_EMPTY;
      nf->ref_count = 0;
      return -EMFILE;
    }
    return ufd;
  }
  char target[VFS_PATH_MAX];
  int rr = file_path_of(cur, fd, target, sizeof target);
  int nfd;
  if (rr == 0 && target[0] == '/') {
    nfd = file_open(cur, target, kflags);
    if (nfd >= 0 && orig->linux_mnt_id != 0) {
      (void)file_set_mnt_anchor(cur, nfd, orig->linux_mnt_id,
                                orig->linux_mnt_rel);
    }
  } else {
    nfd = file_dup(cur, fd);
    if (nfd < 0) nfd = -ENOENT;
  }
  if (nfd >= 0 && cloexec)
    (void)file_fcntl(cur, nfd, K_F_SETFD, K_FD_CLOEXEC);
  return nfd;
}

/* C1-k5: F_DUPFD semantics -- the lowest unused fd >= minfd (never below
 * fd_alloc_floor(cur)) and below the soft RLIMIT_NOFILE.  minfd at or
 * past the limit is -EINVAL (Linux f_dupfd); no free slot is -EMFILE. */
int file_dup_min(struct process *cur, int fd, int minfd) {
  cur = process_group(cur); /* P1 (D7): the fd table is group state */
  if (cur && minfd >= process_fd_limit(cur)) return -EINVAL;
  int floor = fd_alloc_floor(cur);
  if (minfd < floor) minfd = floor;
  if (!cur || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g_fd = cur->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->type == FILE_TYPE_EMPTY) return -EBADF;
  if (cur->num_open_fds >= MAX_OPEN_FDS) return -EMFILE;
  ylock_acquire(&f->lock);
  f->ref_count++;
  if (f->type == FILE_TYPE_MEMFD)
    vm_object_ref(f->memfd.obj); /* one more instance ref (S4) */
  if (f->type == FILE_TYPE_PIPE)
    pipe_reopen(f->pipe.ptr, f->pipe.end); /* keep the pipe end's fd count
        in sync: file_close calls pipe_close per fd, so every dup must too,
        or closing the duplicate makes readers see EOF while refs remain */
  else if (f->type == FILE_TYPE_UNIXSOCK)
    usock_reopen(f->usock.ptr, f->usock.end); /* P4: same ref discipline */
  ylock_release(&f->lock);
  /* C1-k5: the reference is taken first; the slot is found and filled under
     fdtab_lock (two threads dup'ing at once used to pick the same fd), and
     a full table gives the reference back the way a close would. */
  uint64_t tfl = spinlock_acquire_irqsave(&fdtab_lock);
  int newfd = -1;
  for (int i = minfd; i < process_fd_limit(cur); i++) {
    if (cur->open_fds[i] == -1) {
      newfd = i;
      break;
    }
  }
  if (newfd >= 0) {
    cur->open_fds[newfd] = g_fd;
    cur->num_open_fds++;
  }
  spinlock_release_irqrestore(&fdtab_lock, tfl);
  if (newfd < 0) {
    fs_close_global(g_fd);
    return -EMFILE;
  }
  fd_cloexec_clear(cur->fd_cloexec, newfd); /* P5 (D3.2): dup clears CLOEXEC */
  fd_ev_note(FDEV_DUP, cur, newfd, g_fd, f->path);
  return newfd;
}

/* dup2(oldfd, newfd): newfd refers to the same open file (closing whatever
 * is there now, per POSIX).  oldfd == newfd is a no-op success. */
int file_dup2(struct process *cur, int oldfd, int newfd) {
  cur = process_group(cur); /* P1 (D7): the fd table is group state */
  if (!cur || oldfd < 0 || oldfd >= MAX_OPEN_FDS) return -EBADF;
  int g_fd = cur->open_fds[oldfd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->type == FILE_TYPE_EMPTY) return -EBADF;
  if (oldfd == newfd) return newfd;
  /* C1-k5: the soft RLIMIT_NOFILE bounds newfd (Linux dup2: EBADF, which
     the compat layer maps this -EINVAL to). */
  if (newfd < 0 || newfd >= process_fd_limit(cur)) return -EINVAL;
  if (cur->open_fds[newfd] != -1) {
    int r = file_close(cur, newfd);
    if (r != 0) return -EBADF;
  }
  ylock_acquire(&f->lock);
  f->ref_count++;
  if (f->type == FILE_TYPE_MEMFD)
    vm_object_ref(f->memfd.obj); /* one more instance ref (S4) */
  if (f->type == FILE_TYPE_PIPE)
    pipe_reopen(f->pipe.ptr, f->pipe.end); /* see file_dup: keep the pipe
        end's per-fd count aligned with ref_count */
  else if (f->type == FILE_TYPE_UNIXSOCK)
    usock_reopen(f->usock.ptr, f->usock.end); /* P4 */
  ylock_release(&f->lock);
  cur->open_fds[newfd] = g_fd;
  fd_cloexec_clear(cur->fd_cloexec, newfd); /* P5 (D3.2): dup2 clears CLOEXEC */
  fd_ev_note(FDEV_DUP2, cur, newfd, g_fd, f->path);
  cur->num_open_fds++;
  return newfd;
}

void fs_close_global(int g_fd) {
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return;

  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);

  /* SEC-OBS-B: see file_close — backend close wakes peers (proc_lock), so
   * it runs after f->lock drops, never under it. */
  struct pipe *pp = 0;
  struct usock *uu = 0;
  int bend = 0;
  int snd_last = -1; /* C4-audio */
  int drm_kind = NV_DRM_FD_NONE;
  void *drm_priv = 0;
  void *hbrdp_priv = 0;
  int inotify_last = -1;
  int pty_last = -1;
  int pty_master = 0;
  int vport_last = -1;
  int fifo_slot = -1;
  uint32_t fifo_acc = 0;
  char close_write_path[384];
  close_write_path[0] = '\0';

  ylock_acquire(&f->lock);
  if (f->type == FILE_TYPE_EMPTY) {
    ylock_release(&f->lock);
    return;
  }

  if (f->type == FILE_TYPE_PIPE) {
    pp = f->pipe.ptr;
    bend = f->pipe.end;
  } else if (f->type == FILE_TYPE_UNIXSOCK) {
    uu = f->usock.ptr; /* P4 */
    bend = f->usock.end;
  }

  f->ref_count--;
  if (f->type == FILE_TYPE_MEMFD)
    vm_object_unref(f->memfd.obj); /* one instance ref goes away (S4) */
  int desc_last = 0;
  if (f->ref_count == 0) {
    desc_last = 1;
    if ((f->type == FILE_TYPE_EXT2 || f->type == FILE_TYPE_TMPFS ||
         f->type == FILE_TYPE_FAT16 || f->type == FILE_TYPE_NFS) &&
        ((f->open_flags & 3u) == 1u || (f->open_flags & 3u) == 2u) &&
        f->path[0] == '/') {
      int ci = 0;
      for (; f->path[ci] && ci < (int)sizeof(close_write_path) - 1; ci++)
        close_write_path[ci] = f->path[ci];
      close_write_path[ci] = '\0';
    }
    if (f->type == FILE_TYPE_TIMERFD) {
      extern void lt_timerfd_release(int slot);
      lt_timerfd_release(f->timerfd.slot);
    } else if (f->type == FILE_TYPE_EPOLL) {
      extern void lt_epoll_release(int slot);
      lt_epoll_release(f->epollfd.slot);
    } else if (f->vfs_mnt) {
      if (f->vfs_mnt->ops && f->vfs_mnt->ops->close) {
        (void)f->vfs_mnt->ops->close(f->vfs_mnt, f);
      }
      f->vfs_mnt = 0;
    } else if (f->type == FILE_TYPE_EVENTFD) {
      extern void l_eventfd_release(int slot);
      l_eventfd_release(f->eventfd.slot);
    } else if (f->type == FILE_TYPE_SIGNALFD) {
      extern void l_signalfd_count(int delta);
      l_signalfd_count(-1); /* C1-k6 */
    } else if (f->type == FILE_TYPE_INOTIFY) {
      inotify_last = f->inotify.slot;
    } else if (f->type == FILE_TYPE_PIDFD) {
      __atomic_fetch_sub(&g_pidfd_live, 1, __ATOMIC_ACQ_REL);
    } else if (f->type == FILE_TYPE_NTSYNC) {
      ntsync_file_release(f); /* C2-ntsync: takes only the driver's lock */
    } else if (f->type == FILE_TYPE_SOCKET) {
      net_socket_close(f->socket.pcb);
    } else if (f->type == FILE_TYPE_DEVSND) {
      snd_last = f->snd.minor; /* C4-audio */
    } else if (f->type == FILE_TYPE_DRM) {
      drm_kind = f->drm.kind;
      drm_priv = f->drm.priv;
      f->drm.kind = NV_DRM_FD_NONE;
      f->drm.priv = 0;
    } else if (f->type == FILE_TYPE_HBRDP) {
      hbrdp_priv = f->drm.priv;
      f->drm.priv = 0;
    } else if (f->type == FILE_TYPE_PTY) {
      pty_last = f->pty.slot;
      pty_master = f->pty.is_master;
    } else if (f->type == FILE_TYPE_VPORT) {
      vport_last = f->vport.port_id;
      f->vport.port_id = -1;
    } else if (f->type == FILE_TYPE_FIFO) {
      fifo_slot = f->fifo.slot;
      fifo_acc = f->fifo.acc;
    }
    f->type = FILE_TYPE_EMPTY;
  }
  ylock_release(&f->lock);
  if (inotify_last >= 0) {
    extern void l_inotify_release(int slot);
    l_inotify_release(inotify_last);
  }
  if (pty_last >= 0) {
    l_pty_release(pty_last, pty_master);
  }
  if (vport_last >= 0) {
    (void)virtio_serial_port_release(vport_last);
  }
  if (close_write_path[0] == '/')
    vfs_notify_event(close_write_path, VFS_EV_CLOSE_WRITE, 0);
  /* cp/ext2b: the description's OFD / flock locks die with it. */
  if (desc_last) vfs_lock_release_desc(g_fd + 1);

  if (pp) pipe_close(pp, bend);
  else if (uu) usock_close(uu, bend);
  if (fifo_slot >= 0 && linux_fifo_close)
    linux_fifo_close(fifo_slot, fifo_acc);
  if (snd_last >= 0) linux_snd_release(snd_last);
  if (drm_priv) nv_drm_release_priv(drm_kind, drm_priv);
  if (hbrdp_priv) hbrdp_file_release(hbrdp_priv);
}

/**
 * Reads data from a file descriptor into a buffer.
 * Supports FAT16 files and Pipes.
 *
 * Parameters:
 *   fd   - Local file descriptor index.
 *   buf  - Destination buffer in memory.
 *   size - Number of bytes to read.
 *   tf   - Trap frame (used for blocking reads in pipes).
 *
 * Returns:
 *   Number of bytes read, or -1 on failure.
 */
/* ---- L76: per-file NFS read census ------------------------------------
 *
 * The plateau's shape (L76 §1) is one 4 KiB read per handshake round, and the
 * only way to say WHICH file is to count reads per path.  A per-read row
 * would be 36 rows/s for 20 minutes; a windowed table is a handful of rows.
 */
/* ---- reads into a USER buffer -------------------------------------------
 *
 * file_read() writes its bytes straight into the pointer it is handed, and
 * every syscall hands it a user VA (sys_read's own comment says so: "buf is
 * the caller's user pointer, already range-checked").  Range-checked is not
 * backed: a destination page that is not materialized yet faults with the
 * kernel's own CS, and the x64 trap path then dies on a frame it cannot
 * account for.  Measured on a 4 MiB pread64 into a fresh malloc'd buffer:
 *
 *     [BADVEC] fatal frame=0x0000000075C61030 not-a-frame
 *
 * one CPU halted, the wave never ended.  The same 140 MiB read into a
 * pre-touched buffer ran at a flat 12.6 MiB/s with per-block latency flat out
 * to the last block, so neither FAT's cluster walk nor the device was at
 * fault; only the unbacked destination was.
 *
 * cp-sync (merge of main): main fixed this with a 32 KiB per-CPU bounce buffer
 * and vm_kwrite(); cyberpunk's P1 had fixed the same fault by materializing
 * the destination first (l_user_ok / vm_range_ok, which demand-commits every
 * covered page, vm.h).  The merged helper keeps main's entry points and
 * contract (-EFAULT for a hole, -2 park, short reads) with P1's mechanism:
 * the destination is materialized writable, then file_read() fills it
 * directly.  Why not the bounce: it split every read into 32 KiB file_read()
 * calls, so a 64 KiB NFS read() became two 32 KiB pipelined READs -- the
 * NFS READ-size boot guard (tools/cp/nfs/rsize_guard.sh G4, every sampled
 * "[NFSPIPE] len=65536" row) has no 64 KiB rows left to judge -- and it
 * added a copy to every Wine DLL page read over NFS.  The kernel does not
 * preempt kernel mode (only user contexts are preempted, trap.c), so a
 * materialized page stays mapped for the read unless a peer thread unmaps it,
 * which is the pre-existing rule for every direct user copy here.
 *
 * Returns what file_read() returns, including -2 ("would block, park") when
 * nothing was transferred; a partial transfer that then blocks reports the
 * bytes already delivered, the same contract a short read has.
 */
#define FS_RD_CHUNK 0x10000000LL /* file_read() takes an int size */

int file_read_user(struct process *cur, int fd, uint64_t ubuf, int64_t size,
                   struct trap_frame *tf) {
  if (size <= 0) return 0;
  if (!cur) return -EINVAL;
  int64_t done = 0;
  while (done < size) {
    int chunk = (size - done) > FS_RD_CHUNK ? (int)FS_RD_CHUNK : (int)(size - done);
    if (cur->as && vm_range_ok(cur, ubuf + (uint64_t)done, (uint64_t)chunk, 1) != 0)
      return done > 0 ? (int)done : -EFAULT;
    int r = file_read(cur, fd, (void *)(uintptr_t)(ubuf + (uint64_t)done), chunk, tf);
    if (r == -2) {
      if (done > 0) {
        process_cancel_park(cur); /* C1-k4: short read, not a park */
        return (int)done;
      }
      return -2;
    }
    if (r < 0) return done > 0 ? (int)done : r;
    if (r == 0) break;
    done += r;
    if (r < chunk) break;
  }
  return (int)done;
}


/* Positioned read into a USER range: atomic w.r.t. every other positioned op,
 * and it leaves the fd cursor exactly where it found it. */
int file_pread_user(struct process *p, int fd, uint64_t ubuf, int64_t n,
                    int64_t off, struct trap_frame *tf) {
  if (n < 0) return -EINVAL;
  if (off < 0) return -EINVAL;
  struct process *pg = process_group(p);
  int err = 0;
  int r = 0;
  int li = f1_pos_index(pg, fd);
  if (li >= 0 && (gfile(li)->open_flags & 0x200000 /* L_O_PATH */))
    return -EBADF;
  if (li >= 0 && gfile(li)->vfs_mnt && gfile(li)->vfs_mnt->ops &&
      gfile(li)->vfs_mnt->ops->pread) {
    if (n > 0x7FFFFFFF) n = 0x7FFFFFFF;
    /* the destination materialized writable first, as file_read_user does
       (-EFAULT for a hole instead of a kernel-mode fault in the copy) */
    if (n > 0 && p->as && vm_range_ok(p, ubuf, (uint64_t)n, 1) != 0) return -EFAULT;
    return gfile(li)->vfs_mnt->ops->pread(gfile(li)->vfs_mnt, gfile(li),
                                          (void *)(uintptr_t)ubuf, (int)n, off);
  }
  ylock_t *plk = (li >= 0) ? &gfile(li)->pos_lock : 0;
  if (plk) ylock_acquire(plk);
  int64_t saved = file_seek(pg, fd, 0, 1 /* SEEK_CUR */, &err);
  if (saved < 0) {
    r = -err;
  } else if (file_seek(pg, fd, off, 0 /* SEEK_SET */, &err) < 0) {
    r = -err;
  } else {
    r = file_read_user(p, fd, ubuf, n, tf); /* cp-sync: the caller thread (park) */
  }
  if (saved >= 0) file_seek(pg, fd, saved, 0, &err);
  if (plk) ylock_release(plk);
  return r;
}

/* Positioned write: same contract, cursor-restoring. */
int file_pwrite_user(struct process *p, int fd, uint64_t ubuf, int64_t n,
                     int64_t off, struct trap_frame *tf) {
  if (n < 0) return -EINVAL;
  if (off < 0) return -EINVAL;
  struct process *pg = process_group(p);
  int err = 0;
  int r = 0;
  int li = f1_pos_index(pg, fd);
  if (li >= 0 && (gfile(li)->open_flags & 0x200000 /* L_O_PATH */))
    return -EBADF;
  if (li >= 0 && gfile(li)->vfs_mnt && gfile(li)->vfs_mnt->ops &&
      gfile(li)->vfs_mnt->ops->pwrite) {
    if (n > 0x7FFFFFFF) n = 0x7FFFFFFF;
    if (n > 0 && p->as && vm_range_ok(p, ubuf, (uint64_t)n, 0) != 0) return -EFAULT;
    int wr = gfile(li)->vfs_mnt->ops->pwrite(gfile(li)->vfs_mnt, gfile(li),
                                             (const void *)(uintptr_t)ubuf,
                                             (int)n, off);
    if (wr > 0) vfs_dcache_invalidate_file(gfile(li)->vfs_mnt, gfile(li)->path);
    return wr;
  }
  ylock_t *plk = (li >= 0) ? &gfile(li)->pos_lock : 0;
  if (plk) ylock_acquire(plk);
  int64_t saved = file_seek(pg, fd, 0, 1, &err);
  if (saved < 0) {
    r = -err;
  } else if (file_seek(pg, fd, off, 0, &err) < 0) {
    r = -err;
  } else {
    /* cp-sync: P1's source check (materialize readable) kept from cyberpunk's
       l_misc_pwrite64; -EFAULT for a hole instead of a kernel-mode fault. */
    if (n > 0 && p->as && vm_range_ok(p, ubuf, (uint64_t)n, 0) != 0)
      r = -EFAULT;
    else
      r = file_write(pg, fd, (const void *)(uintptr_t)ubuf, (int)n, tf);
  }
  if (saved >= 0) file_seek(pg, fd, saved, 0, &err);
  if (plk) ylock_release(plk);
  return r;
}

int file_read(struct process *cur, int fd, void *buf, int size, struct trap_frame *tf) {
  cur = process_group(cur); /* P1 (D7): the fd table is group state */
  if (!cur || fd < 0 || fd >= MAX_OPEN_FDS) {
    fd_ev_dump(cur, fd, "nofd");
    return -1;
  }

  int g_fd = cur->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) {
    /* L57: the slot was empty/invalid at read time -- this IS a closed fd. */
    fd_ev_dump(cur, fd, "slot-empty");
    return -1;
  }

  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->open_flags & 0x200000 /* L_O_PATH */) return -EBADF;
  if (f->type == FILE_TYPE_EMPTY) {
    fd_ev_dump(cur, fd, "type-empty");
    return -1;
  }
  if (f->type == FILE_TYPE_DEVNULL) {
    return 0; /* /dev/null reads always yield EOF (0 bytes) */
  } else if (f->type == FILE_TYPE_DEVINPUT) {
    /* GB-171: drain the virtio-input ring into Linux 24-byte `input_event`
       records.  Non-blocking (0 when idle) — the model SYS_INPUT_READ already
       uses for the native path, and what a polling client like DOOM's
       DG_GetKey expects.  A partial trailing record is not returned. */
    int max = size / (int)sizeof(struct hb_input_event);
    if (max <= 0) return 0;
    /* GB-173: the owner is in its input loop — keys may be delivered now. */
    if (cur == evdev_owner) cur->evdev_read_once = 1;
    /* GB-173: keys the desktop forwarded to this process come first.  Without
       this the desktop's own get_events() has already emptied the global ring
       and the game sees nothing. */
    if (cur == evdev_owner) {
      int n = 0;
      while (n < max && cur->evdev_qtail != cur->evdev_qhead) {
        unsigned short code = cur->evdev_q[cur->evdev_qtail].code;
        int value = cur->evdev_q[cur->evdev_qtail].value;
        cur->evdev_qtail = (cur->evdev_qtail + 1) % 64;
        extern uint64_t timer_get_ms(void);
        uint64_t t = timer_get_ms();
        hb_input_fill_event((struct hb_input_event *)buf + n, 1, code, value,
                            t / 1000u, (t % 1000u) * 1000u);
        n++;
      }
      if (n > 0) return n * (int)sizeof(struct hb_input_event);
    }
    struct virtio_input_event raw[32];
    int want = max > 32 ? 32 : max;
    int got = virtio_input_get_events(raw, want);
    if (got < 0) return -EIO;
    extern uint64_t timer_get_ms(void);
    uint64_t t = timer_get_ms();
    for (int i = 0; i < got; i++)
      hb_input_fill_event((struct hb_input_event *)buf + i, raw[i].type,
                          raw[i].code, raw[i].value,
                          t / 1000u, (t % 1000u) * 1000u);
    return got * (int)sizeof(struct hb_input_event);
  } else if (f->type == FILE_TYPE_DEVFB) {
    return 0; /* GB-167: no readback of the framebuffer (Linux EINVAL; EOF here) */
  } else if (f->type == FILE_TYPE_HBRDP) {
    return -EINVAL; /* /dev/hbrdp uses ioctl + mmap */
  } else if (f->type == FILE_TYPE_CONSOLE) {
    return 0; /* /dev/console has no input source: EOF, like `< /dev/null` */
  } else if (f->type == FILE_TYPE_TIMERFD) {
    /* L49: an 8-byte u64 of accumulated expirations, drained by the read.
       With none pending the read parks until the timer's next expiry (the
       same timed-block contract pipe reads use) or fails EAGAIN when the fd
       was created/opened non-blocking. */
    extern int lt_timerfd_take(int slot, uint64_t *out);
    extern uint64_t lt_timerfd_next(int slot);
    if (size < 8) return -EINVAL;
    uint64_t n = 0;
    int r = lt_timerfd_take(f->timerfd.slot, &n);
    if (r == -EAGAIN) {
      if (f->open_flags & 0x800 /* O_NONBLOCK */) return -EAGAIN;
      extern uint64_t timer_get_us(void);
      uint64_t next = lt_timerfd_next(f->timerfd.slot);
      uint64_t now = timer_get_us();
      uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
      if (process_park_ok_locked(cur)) { /* C1-k4: never re-park the dead */
        /* C1-k6: microseconds -- woken by the one-shot at the expiry */
        proc_set_deadline_us(cur, next && next > now ? next : now + 50000);
        cur->state = PROC_STATE_BLOCKED;
      }
      spinlock_release_irqrestore(&proc_lock, flags);
      return -2;
    }
    if (r != 0) return r;
    /* buf is the caller's user pointer, already range-checked by sys_read. */
    {
      unsigned char *pb = (unsigned char *)buf;
      for (int k = 0; k < 8; k++) pb[k] = (unsigned char)((n >> (k * 8)) & 0xFF);
    }
    return 8;
  } else if (f->type == FILE_TYPE_PROCMAPS) {
    return file_read_maps(cur, f, (char *)buf, size);
  } else if (f->type == FILE_TYPE_PROCINFO) {
    return file_read_procinfo(cur, f, (char *)buf, size);
  } else if (f->type == FILE_TYPE_PROCFD || f->type == FILE_TYPE_PROCTASK) {
    return -EISDIR;
  } else if (f->type == FILE_TYPE_DEVZERO) {
    if (size <= 0) return 0;
    volatile uint8_t *z = (volatile uint8_t *)buf;
    for (int i = 0; i < size; i++) z[i] = 0;
    return size;
  } else if (f->type == FILE_TYPE_DEVURANDO) {
    if (size <= 0) return 0;
    return net_get_random_bytes(buf, (uint32_t)size); /* never short */
  } else if (f->type == FILE_TYPE_MEMFD) {
    /* cp/sys: a memfd reads its object exactly as a tmpfs file does. */
    ylock_acquire(&f->lock);
    int mr = tmpfs_obj_read(f->memfd.obj, f->memfd.cursor, buf, size);
    if (mr > 0) f->memfd.cursor += (uint64_t)mr;
    ylock_release(&f->lock);
    return mr;
  } else if (f->type == FILE_TYPE_EVENTFD) {
    extern int l_eventfd_read(struct file *f, void *buf, int size);
    return l_eventfd_read(f, buf, size);
  } else if (f->type == FILE_TYPE_SIGNALFD) {
    extern int l_signalfd_read(struct file *f, void *buf, int size);
    return l_signalfd_read(f, buf, size); /* C1-k6 */
  } else if (f->type == FILE_TYPE_INOTIFY) {
    extern int l_inotify_read(struct file *f, void *buf, int size);
    return l_inotify_read(f, buf, size); /* Gate C2 */
  } else if (f->type == FILE_TYPE_PIDFD) {
    return -EINVAL;
  } else if (f->type == FILE_TYPE_PTY) {
    return l_pty_read(f, buf, size);
  } else if (f->type == FILE_TYPE_VPORT) {
    if ((f->open_flags & 3u) == 1u) return -EBADF;
    int vr = virtio_serial_port_read(f->vport.port_id, buf, size);
    if (vr == -EAGAIN && !(f->open_flags & 0x800u /* O_NONBLOCK */)) {
      uint64_t fl = spinlock_acquire_irqsave(&proc_lock);
      if (process_park_ok_locked(cur)) {
        proc_set_deadline_us(cur, timer_get_us() + 10000ull);
        cur->state = PROC_STATE_BLOCKED;
      }
      spinlock_release_irqrestore(&proc_lock, fl);
      return -2;
    }
    return vr;
  } else if (f->type == FILE_TYPE_BLKDEV) {
    if ((f->open_flags & 3u) == 1u) return -EBADF;
    const struct blkdev_info *bd = blkdev_get(f->blkdev.dev_id);
    if (!bd) return -ENODEV;
    if (size < 0) return -EINVAL;
    if (size == 0) return 0;
    uint64_t disk_bytes = bd->sectors * BLKDEV_SECTOR_SIZE;
    ylock_acquire(&f->lock);
    uint64_t pos = f->blkdev.cursor;
    if (pos >= disk_bytes) {
      ylock_release(&f->lock);
      return 0;
    }
    uint64_t rem = disk_bytes - pos;
    int want = ((uint64_t)size > rem) ? (int)rem : size;
    uint64_t kpa = frame_alloc();
    uint8_t sbuf[BLKDEV_SECTOR_SIZE];
    uint8_t *kbuf = kpa ? (uint8_t *)phys_to_virt(kpa) : sbuf;
    uint32_t max_burst = kpa ? 8u : 1u;
    int done = 0;
    int err = 0;
    while (done < want) {
      uint64_t cpos = pos + (uint64_t)done;
      uint64_t sec = cpos / BLKDEV_SECTOR_SIZE;
      uint32_t off = (uint32_t)(cpos % BLKDEV_SECTOR_SIZE);
      uint32_t left = (uint32_t)(want - done);
      if (off == 0 && left >= BLKDEV_SECTOR_SIZE) {
        uint32_t nsecs = left / BLKDEV_SECTOR_SIZE;
        if (nsecs > max_burst) nsecs = max_burst;
        int rc = blkdev_read(bd->id, sec, kbuf, nsecs);
        if (rc != 0) { err = rc; break; }
        uint32_t bytes = nsecs * BLKDEV_SECTOR_SIZE;
        if (cur->as) {
          if (vm_kwrite(cur, (uint64_t)(uintptr_t)buf + (uint64_t)done,
                        kbuf, (int)bytes) != 0) {
            err = -EFAULT;
            break;
          }
        } else {
          uint8_t *dst = (uint8_t *)buf + done;
          for (uint32_t i = 0; i < bytes; i++) dst[i] = kbuf[i];
        }
        done += (int)bytes;
      } else {
        int rc = blkdev_read(bd->id, sec, kbuf, 1);
        if (rc != 0) { err = rc; break; }
        uint32_t take = BLKDEV_SECTOR_SIZE - off;
        if (take > left) take = left;
        if (cur->as) {
          if (vm_kwrite(cur, (uint64_t)(uintptr_t)buf + (uint64_t)done,
                        kbuf + off, (int)take) != 0) {
            err = -EFAULT;
            break;
          }
        } else {
          uint8_t *dst = (uint8_t *)buf + done;
          for (uint32_t i = 0; i < take; i++) dst[i] = kbuf[off + i];
        }
        done += (int)take;
      }
    }
    f->blkdev.cursor = pos + (uint64_t)done;
    ylock_release(&f->lock);
    if (kpa) frame_free(kpa);
    return (done > 0) ? done : err;
  } else if (f->vfs_mnt && f->vfs_mnt->ops && f->vfs_mnt->ops->read) {
    int rr = f->vfs_mnt->ops->read(f->vfs_mnt, f, buf, size);
    if (f->type == FILE_TYPE_NFS && rr == -EIO) {
      fd_ev_note(FDEV_FAIL, cur, fd, g_fd, f->path);
      fd_ev_dump(cur, fd, "nfs-read");
    }
    return rr;
  } else if (f->type == FILE_TYPE_PIPE) {
    if (f->pipe.end != 0) return -1; // Read end only
    (void)tf;
    /* C1-k4: O_NONBLOCK is honoured (it used to park the caller). */
    return pipe_read_ex(f->pipe.ptr, buf, size,
                        ((f->open_flags & K_O_NONBLOCK) ? PIPE_RW_NONBLOCK : 0) |
                        ((f->open_flags & K_O_DIRECT) ? PIPE_RW_DIRECT : 0));
  } else if (f->type == FILE_TYPE_FIFO) {
    return linux_fifo_read ? linux_fifo_read(f, buf, size) : -EBADF;
  } else if (f->type == FILE_TYPE_UNIXSOCK) {
    if (!f->usock.ptr) return -1;
    /* Both ends are readable; -2 (park) rides the same restart convention
     * as pipes.  EOF (0) and -ECONNRESET/-ENOTCONN pass through for the
     * trap carve-out (§6.5: ret < -1 is a real errno). */
    return usock_recv(f->usock.ptr, f->usock.end, buf, size, 0);
  } else if (f->type == FILE_TYPE_SOCKET) {
    return net_socket_recv(f->socket.pcb, buf, size);
  }
  fd_ev_dump(cur, fd, "type-unsupported");
  return -1;
}

/**
 * Checks how many bytes are available to read from a file descriptor.
 *
 * Returns:
 *   Number of bytes available, or -1 if closed/EOF.
 */
int file_available(struct process *cur, int fd) {
  cur = process_group(cur); /* P1 (D7): the fd table is group state */
  if (!cur || fd < 0 || fd >= MAX_OPEN_FDS) return -1;

  int g_fd = cur->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -1;

  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->type == FILE_TYPE_FAT16) {
    // FAT16 files just return size minus cursor
    return f->fat16.entry.file_size - f->fat16.cursor;
  } else if (f->type == FILE_TYPE_NFS) {
    if (f->nfs.is_dir) return -1;
    if (f->nfs.size <= f->nfs.cursor) return 0;
    uint64_t left = f->nfs.size - f->nfs.cursor;
    return left > 0x7FFFFFFF ? 0x7FFFFFFF : (int)left;
  } else if (f->type == FILE_TYPE_PIPE) {
    if (f->pipe.end != 0) return -1; // Read end only
    return pipe_available(f->pipe.ptr);
  } else if (f->type == FILE_TYPE_FIFO) {
    return linux_fifo_avail ? linux_fifo_avail(f) : -1;
  } else if (f->type == FILE_TYPE_SOCKET) {
    uint32_t avail = f->socket.pcb->rx_tail - f->socket.pcb->rx_head;
    return avail;
  } else if (f->type == FILE_TYPE_UNIXSOCK) {
    /* IceWM M1: FIONREAD on a unix socket (Xtrans BytesReadable). */
    int a = usock_available(f->usock.ptr, f->usock.end);
    return a < 0 ? 0 : a;
  } else if (f->type == FILE_TYPE_INOTIFY) {
    extern int l_inotify_avail(int slot);
    return l_inotify_avail(f->inotify.slot);
  } else if (f->type == FILE_TYPE_PTY) {
    return l_pty_avail(f);
  } else if (f->type == FILE_TYPE_VPORT) {
    return virtio_serial_port_readable(f->vport.port_id) ? 1 : 0;
  } else if (f->type == FILE_TYPE_CONSOLE || f->type == FILE_TYPE_DEVNULL) {
    return 0; /* no input source: always at EOF */
  }
  return -1;
}

/**
 * Writes data from a buffer to a file descriptor.
 * Supports FAT16 files and Pipes.
 *
 * Parameters:
 *   fd   - Local file descriptor index.
 *   buf  - Source buffer in memory.
 *   size - Number of bytes to write.
 *   tf   - Trap frame (used for blocking writes in pipes).
 *
 * Returns:
 *   Number of bytes written, or -1 on failure.
 */
/* WK-1 M3: length-bounded console write from user space.
 * SYS_WRITE_CONSOLE historically NUL-terminated its output (uart_puts) and
 * returned 0 — unsafe for size-bounded stdio/libc++ writes (an overrun past
 * a short buffer into an unmapped page faults the kernel) and broken for the
 * write-count contract (fwrite stops after one chunk).  This emits exactly
 * `size` bytes and returns the count; -EFAULT when the user range is
 * invalid.  Byte-at-a-time uart_putc (not uart_puts) so no NUL assumption is
 * made about the buffer. */
int console_write_user(struct process *p, const void *buf, int size) {
  extern void uart_putc(char c);
  if (size <= 0)
    return 0;
  /* SEC-2: validate+read atomically per page via vm_user_read.  The old
     code validated the whole range once with vm_range_ok and then read it
     byte-by-byte in kernel mode — a peer unmapping mid-copy turned that
     into a fault on a freed frame (and vm_range_ok rejected every v1
     caller outright). */
  const char *s = (const char *)buf;
  /* GB-082 (2026-10-24): whole-write atomicity.  The previous code read the
     user buffer in fixed 64-byte chunks and took uart_lock PER CHUNK, so a
     single write(1)/printf line longer than 64 bytes was split into several
     lock holds and another program's console bytes interleaved between them —
     the measured glued line `[NLTEST] PASS UNEXPAND.BINmulti-file ...
     CMPTEST.BIN` is two programs' records fused on one serial line because the
     first writer's line was chunked mid-record.  Fix: stage the whole user
     buffer into a kernel buffer FIRST (no lock held across the user copy),
     then emit it under ONE uart_lock hold, splitting oversized writes only at
     a newline so complete lines are never broken by another writer. */
  enum { STAGE_CAP = 8192 };
  char stage[STAGE_CAP];
  int done = 0;
  while (done < size) {
    int n = size - done;
    if (n > STAGE_CAP)
      n = STAGE_CAP;
    if (vm_user_read(p, (uint64_t)(s + done), stage, n) != 0)
      return -EFAULT;
    /* Emit this window under one lock hold.  Avoid splitting a record: if the
       window does not end exactly at the user buffer's end, only emit up to
       the last newline in the window so a partial line is carried to the next
       window (which will then be contiguous under its own single lock hold). */
    int emit = n;
    if (done + n < size) {
      int lastnl = -1;
      for (int i = 0; i < n; i++)
        if (stage[i] == '\n')
          lastnl = i;
      if (lastnl >= 0)
        emit = lastnl + 1;
      else
        emit = n; /* one record spans the whole window (a >8KB line with no
                     newline): emit it whole under the lock rather than drop
                     or re-stage it — a console line longer than STAGE_CAP is
                     pathological, but dropping bytes is never acceptable */
    }
    {
      /* C0-console: the window goes out under ONE console lock hold; a
         trailing partial line is held for this thread until its newline
         (or ~30 ms), so a line written in pieces stays one line
         (src/kernel/kconsole.c, docs/cp-console.md). */
      extern void cons_user_write(uint64_t who, const char *s, int n);
      /* keyed by the calling THREAD: file_write passes the group leader */
      struct process *me = current_process();
      if (!me)
        me = p;
      cons_user_write(me ? (uint64_t)(uint32_t)me->pid + 1 : 0, stage, emit);
    }
    /* Advance by the completed (emitted) bytes of this window.  A partial
       trailing line (emit stopped at the last newline, before the window's
       end) is left in the user buffer and re-staged by the next iteration,
       where it is emitted contiguously under its own single lock hold. */
    done += emit;
  }
  return size;
}

int file_write(struct process *cur, int fd, const void *buf, int size, struct trap_frame *tf) {
  cur = process_group(cur); /* P1 (D7): the fd table is group state */
  if (!cur || fd < 0 || fd >= MAX_OPEN_FDS) return -1;

  int g_fd = cur->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) {
    /* WK-1 M3: a program launched by the boot wave (e.g. the
       statically linked WebKit jsc shell) has no console fd assigned —
       open_fds[1]/[2] are -1 — so write(1)/write(2) returned EBADF and
       printf/fwrite output vanished silently.  Route fd 1/2 to the
       length-bounded console writer, mirroring user/libc.c print()'s
       SYS_WRITE_CONSOLE fallback at the syscall layer so every stdio
       path (printf/puts/fwrite/std::cout) works.  Console writes are
       synchronous; other fds keep the historical EBADF. */
    if (fd == 1 || fd == 2)
      return console_write_user(cur, buf, size);
    return -1;
  }

  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->open_flags & 0x200000 /* L_O_PATH */) return -EBADF;
  if (f->type == FILE_TYPE_DEVNULL || f->type == FILE_TYPE_DEVZERO) {
    return size; /* /dev/null and /dev/zero swallow any write, accept fully */
  } else if (f->type == FILE_TYPE_DEVFB) {
    /* GB-167: pixel writes are accepted and counted; compositing them onto a
       window is the next child (the node has no surface to own yet). */
    return size;
  } else if (f->type == FILE_TYPE_CONSOLE) {
    /* The same sink file_write's unassigned-fd 1/2 fallback uses, now behind
       a real file object so fstat/dup/lseek on the fd behave like a device. */
    return console_write_user(cur, buf, size);
  } else if (f->type == FILE_TYPE_DEVURANDO) {
    return -EINVAL; /* writes to /dev/urandom are not supported (Linux EINVAL) */
  } else if (f->type == FILE_TYPE_HBRDP) {
    return -EINVAL; /* /dev/hbrdp uses ioctl + mmap */
  } else if (f->type == FILE_TYPE_PROCINFO) {
    extern int linux_procfs_write(struct process *p, const char *path,
                                  const void *buf, int size)
        __attribute__((weak));
    extern int linux_compat_procfs_write(struct process *p, const char *path,
                                         const void *buf, int size)
        __attribute__((weak));
    if (!linux_procfs_write && !linux_compat_procfs_write) return -EACCES;
    if (size < 0) return -EINVAL;
    if (size == 0) return 0;
    char pstage[512];
    int pn = size < (int)sizeof(pstage) ? size : (int)sizeof(pstage);
    if (cur->as) {
      if (vm_user_read(cur, (uint64_t)(uintptr_t)buf, pstage, (uint64_t)pn) != 0)
        return -EFAULT;
    } else {
      const uint8_t *ub = (const uint8_t *)buf;
      for (int i = 0; i < pn; i++) pstage[i] = (char)ub[i];
    }
    struct process *caller = current_process();
    if (!caller) caller = cur;
    if (linux_procfs_write) {
      int lr = linux_procfs_write(caller, f->path, pstage, pn);
      if (lr != -ENOSYS) return lr < 0 ? lr : size;
    }
    if (!linux_compat_procfs_write) return -EACCES;
    int pr = linux_compat_procfs_write(caller, f->path, pstage, pn);
    return pr < 0 ? pr : size;
  } else if (f->type == FILE_TYPE_MEMFD) {
    if ((f->open_flags & 3u) == 0u) return -EBADF;
    ylock_acquire(&f->lock); /* cp/sys: memfd write grows its object */
    int mw = tmpfs_obj_write(f->memfd.obj, f->memfd.cursor, buf, size);
    if (mw > 0) f->memfd.cursor += (uint64_t)mw;
    ylock_release(&f->lock);
    return mw;
  } else if (f->type == FILE_TYPE_EVENTFD) {
    extern int l_eventfd_write(struct file *f, const void *buf, int size);
    return l_eventfd_write(f, buf, size);
  } else if (f->type == FILE_TYPE_INOTIFY || f->type == FILE_TYPE_PIDFD) {
    return -EINVAL;
  } else if (f->type == FILE_TYPE_PTY) {
    return l_pty_write(f, buf, size);
  } else if (f->type == FILE_TYPE_VPORT) {
    if ((f->open_flags & 3u) == 0u) return -EBADF;
    return virtio_serial_port_write(f->vport.port_id, buf, size);
  } else if (f->type == FILE_TYPE_BLKDEV) {
    if ((f->open_flags & 3u) == 0u) return -EBADF;
    const struct blkdev_info *bd = blkdev_get(f->blkdev.dev_id);
    if (!bd) return -ENODEV;
    if (bd->ro) return -EROFS;
    if (bd->boot) return -EPERM;
    if (size < 0) return -EINVAL;
    if (size == 0) return 0;
    uint64_t disk_bytes = bd->sectors * BLKDEV_SECTOR_SIZE;
    ylock_acquire(&f->lock);
    uint64_t pos = f->blkdev.cursor;
    if (pos >= disk_bytes) {
      ylock_release(&f->lock);
      return -ENOSPC;
    }
    uint64_t rem = disk_bytes - pos;
    int want = ((uint64_t)size > rem) ? (int)rem : size;
    uint64_t kpa = frame_alloc();
    uint8_t sbuf[BLKDEV_SECTOR_SIZE];
    uint8_t *kbuf = kpa ? (uint8_t *)phys_to_virt(kpa) : sbuf;
    uint32_t max_burst = kpa ? 8u : 1u;
    int done = 0;
    int err = 0;
    while (done < want) {
      uint64_t cpos = pos + (uint64_t)done;
      uint64_t sec = cpos / BLKDEV_SECTOR_SIZE;
      uint32_t off = (uint32_t)(cpos % BLKDEV_SECTOR_SIZE);
      uint32_t left = (uint32_t)(want - done);
      if (off == 0 && left >= BLKDEV_SECTOR_SIZE) {
        uint32_t nsecs = left / BLKDEV_SECTOR_SIZE;
        if (nsecs > max_burst) nsecs = max_burst;
        uint32_t bytes = nsecs * BLKDEV_SECTOR_SIZE;
        if (cur->as) {
          if (vm_user_read(cur, (uint64_t)(uintptr_t)buf + (uint64_t)done,
                           kbuf, (int)bytes) != 0) {
            err = -EFAULT;
            break;
          }
        } else {
          const uint8_t *src = (const uint8_t *)buf + done;
          for (uint32_t i = 0; i < bytes; i++) kbuf[i] = src[i];
        }
        int rc = blkdev_write(bd->id, sec, kbuf, nsecs);
        if (rc != 0) { err = rc; break; }
        if (bd->id == blkdev_get_boot_id())
          blk_cache_invalidate_dev(BLK_CACHE_DEV_BOOT, sec, nsecs);
        if (blk_data_present())
          blk_cache_invalidate_dev(BLK_CACHE_DEV_DATA, sec, nsecs);
        done += (int)bytes;
      } else {
        uint32_t take = BLKDEV_SECTOR_SIZE - off;
        if (take > left) take = left;
        int rc = blkdev_read(bd->id, sec, kbuf, 1);
        if (rc != 0) { err = rc; break; }
        if (cur->as) {
          if (vm_user_read(cur, (uint64_t)(uintptr_t)buf + (uint64_t)done,
                           kbuf + off, (int)take) != 0) {
            err = -EFAULT;
            break;
          }
        } else {
          const uint8_t *src = (const uint8_t *)buf + done;
          for (uint32_t i = 0; i < take; i++) kbuf[off + i] = src[i];
        }
        rc = blkdev_write(bd->id, sec, kbuf, 1);
        if (rc != 0) { err = rc; break; }
        if (bd->id == blkdev_get_boot_id())
          blk_cache_invalidate_dev(BLK_CACHE_DEV_BOOT, sec, 1);
        if (blk_data_present())
          blk_cache_invalidate_dev(BLK_CACHE_DEV_DATA, sec, 1);
        done += (int)take;
      }
    }
    f->blkdev.cursor = pos + (uint64_t)done;
    ylock_release(&f->lock);
    if (kpa) frame_free(kpa);
    return (done > 0) ? done : err;
  } else if (f->vfs_mnt && f->vfs_mnt->ops && f->vfs_mnt->ops->write) {
    int wr = f->vfs_mnt->ops->write(f->vfs_mnt, f, buf, size);
    if (wr > 0) {
      vfs_dcache_invalidate_file(f->vfs_mnt, f->path);
      if (f->type == FILE_TYPE_FAT16 && f->path[0] == '/')
        vfs_notify_event(f->path, VFS_EV_MODIFY, 0);
    }
    return wr;
  } else if (f->type == FILE_TYPE_PIPE) {
    if (f->pipe.end != 1) {
      uart_puts("file_write: wrong pipe end: ");
      print_int(f->pipe.end);
      uart_puts("\n");
      return -1;
    }
    {
      /* C1-k4: O_NONBLOCK honoured; blocking writes complete in full. */
      struct pipe_seg sg = {(const uint8_t *)buf, size > 0 ? (uint32_t)size : 0};
      return pipe_writev_ex(f->pipe.ptr, &sg, 1,
                            ((f->open_flags & K_O_NONBLOCK) ? PIPE_RW_NONBLOCK : 0) |
                            ((f->open_flags & K_O_DIRECT) ? PIPE_RW_DIRECT : 0),
                            (uint64_t)(uintptr_t)buf, tf);
    }
  } else if (f->type == FILE_TYPE_FIFO) {
    struct pipe_seg sg = {(const uint8_t *)buf, size > 0 ? (uint32_t)size : 0};
    return linux_fifo_writev ? linux_fifo_writev(f, &sg, 1,
                                                 (uint64_t)(uintptr_t)buf, tf)
                             : -EBADF;
  } else if (f->type == FILE_TYPE_UNIXSOCK) {
    if (!f->usock.ptr) return -1;
    /* §2.2/D3: peer gone -> -EPIPE (no signal in P4); message types frame one
     * write as one message (-EMSGSIZE past the cap).  -2 parks, exactly like
     * the pipe path; other negatives pass through to the trap carve-out. */
    return usock_send(f->usock.ptr, f->usock.end, buf, size, 0);
  } else if (f->type == FILE_TYPE_SOCKET) {
    return net_socket_send(f->socket.pcb, buf, size);
  }
  return -1;
}

/**
 * Returns 1 if the global file slot holds a pipe, 0 otherwise (or if the
 * index is out of range).  Used by fd inheritance: a pipe end must not be
 * handed to a child by *default* (stderr), since a duplicated end keeps
 * the pipe's reader/writer counts alive and can self-deadlock a full
 * pipe whose only remaining drainer is the child's own inherited fd.
 */
int file_gfd_is_pipe(int gfd) {
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES) return 0;
  return gfile(gfd)->type == FILE_TYPE_PIPE;
}

/* C1-k4: writev(2) on a pipe write end as ONE pipe write (Linux: a gather of
 * <= PIPE_BUF bytes is atomic, and a blocking one completes in full).
 * Returns -ENOTTY (caller: not a pipe, use the per-segment loop), bytes
 * written, -2 (parked: restart), or -errno.  The segments are user ranges the
 * caller has validated; `key` identifies the call for a part-way restart. */
int file_writev_pipe(struct process *cur, int fd, const struct pipe_seg *seg,
                     int nseg, uint64_t key, struct trap_frame *tf) {
  cur = process_group(cur);
  if (!cur || fd < 0 || fd >= MAX_OPEN_FDS) return -ENOTTY;
  int g_fd = cur->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return -ENOTTY;
  struct file *f = gfile(g_fd);
  if (f->type == FILE_TYPE_FIFO && linux_fifo_writev) {
    if (f->fifo.acc != 1u && f->fifo.acc != 2u) return -ENOTTY;
    return linux_fifo_writev(f, seg, nseg, key, tf);
  }
  if (f->type != FILE_TYPE_PIPE || f->pipe.end != 1) return -ENOTTY;
  return pipe_writev_ex(f->pipe.ptr, seg, nseg,
                        ((f->open_flags & K_O_NONBLOCK) ? PIPE_RW_NONBLOCK : 0) |
                        ((f->open_flags & K_O_DIRECT) ? PIPE_RW_DIRECT : 0),
                        key, tf);
}

int file_fd_is_pipe_or_fifo(struct process *cur, int fd) {
  cur = process_group(cur);
  if (!cur || fd < 0 || fd >= MAX_OPEN_FDS) return 0;
  int g_fd = cur->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return 0;
  struct file *f = gfile(g_fd);
  return f->type == FILE_TYPE_PIPE || f->type == FILE_TYPE_FIFO;
}

int file_fd_pipe_wend(struct process *cur, int fd) {
  cur = process_group(cur);
  if (!cur || fd < 0 || fd >= MAX_OPEN_FDS) return 0;
  int g_fd = cur->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return 0;
  struct file *f = gfile(g_fd);
  if (f->type == FILE_TYPE_FIFO)
    return f->fifo.acc == 1u || f->fifo.acc == 2u;
  return f->type == FILE_TYPE_PIPE && f->pipe.end == 1;
}

/* C1-k4: one fd's poll answer (revents for `events`) for epoll_wait, which
 * walks its own interest list instead of building a pollfd array. */
int file_poll_fd_ex(struct process *p, int fd, short events,
                    uint32_t *rx_gen, uint32_t *tx_gen) {
  int r = 0, w = 0, e = 0, hup = 0, rdhup = 0;
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS ||
      f1_probe_fd_ex(p, fd, &r, &w, &e, &hup, &rdhup, rx_gen, tx_gen) != 0)
    return K_POLLNVAL;
  int rv = ipc_poll_map(r, w, e, hup, events);
  if (rdhup && (events & K_POLLRDHUP)) rv |= K_POLLRDHUP;
  return rv;
}

int file_poll_fd(struct process *p, int fd, short events) {
  return file_poll_fd_ex(p, fd, events, 0, 0);
}

/* C1-k4: does `fd` notify poll_notify() on every readiness change?  A poll
 * set made only of these parks without a re-scan slice. */
int file_fd_notifies(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return 1; /* POLLNVAL: static */
  int g_fd = p->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) return 1;
  struct file *f = gfile(g_fd);
  int t = f->type;
  if (t == FILE_TYPE_SOCKET)
    return f->socket.pcb && f->socket.pcb->state != SOCKET_SYN_SENT;
  return t == FILE_TYPE_PIPE || t == FILE_TYPE_FIFO || t == FILE_TYPE_UNIXSOCK ||
         t == FILE_TYPE_EVENTFD || t == FILE_TYPE_DEVNULL ||
         t == FILE_TYPE_DEVZERO || t == FILE_TYPE_SIGNALFD ||
         t == FILE_TYPE_INOTIFY || t == FILE_TYPE_PIDFD ||
         t == FILE_TYPE_TIMERFD || t == FILE_TYPE_HBRDP ||
         t == FILE_TYPE_DEVINPUT || t == FILE_TYPE_PTY;
}

int file_pty_ioctl(struct process *p, int fd, uint32_t req, uint64_t arg,
                   int *handled) {
  *handled = 0;
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(gfd);
  if (f->type != FILE_TYPE_PTY) return -ENOTTY;
  return l_pty_ioctl_file(p, f, req, arg, handled);
}

int file_pty_chown(struct process *p, int fd, uint32_t uid, uint32_t gid) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(gfd);
  if (f->type != FILE_TYPE_PTY) return -ENOTTY;
  return l_pty_chown_file(p, f, uid, gid);
}

void file_pty_probe(struct process *p, int fd, int *r, int *w, int *e,
                    int *hup) {
  *r = *w = *e = *hup = 0;
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES) return;
  struct file *f = gfile(gfd);
  if (f->type == FILE_TYPE_PTY)
    l_pty_poll_probe(f, r, w, e, hup, 0, 0);
}

/**
 * Creates an anonymous pipe and assigns two file descriptors (read and write).
 *
 * Parameters:
 *   fds - Array to store the two local file descriptors (fds[0]=read, fds[1]=write).
 *
 * Returns:
 *   0 on success, -1 on failure.
 */
int file_pipe(struct process *cur, int fds[2]) {
  cur = process_group(cur); /* P1 (D7): the fd table is group state */
  if (!cur || cur->num_open_fds + 2 > MAX_OPEN_FDS) return -EMFILE;

  /* C1-k5: a full fd table is -EMFILE, a full file table or pipe pool
     -ENFILE (Linux); callers that only test != 0 are unaffected.  The two
     fds are installed atomically by fd_install2 (fdtab_lock). */
  struct file *f0 = file_alloc();
  struct file *f1 = file_alloc();
  if (!f0 || !f1) {
    if (f0) { f0->type = FILE_TYPE_EMPTY; f0->ref_count = 0; }
    if (f1) { f1->type = FILE_TYPE_EMPTY; f1->ref_count = 0; }
    return -ENFILE;
  }

  /* C1-k4: a Linux-ABI creator gets Linux's 64 KiB ring. */
  if (pipe_alloc_ex(&f0, &f1, (cur->abi_flags & PROC_FLAG_LINUX_ABI) != 0) != 0) {
    f0->type = FILE_TYPE_EMPTY;
    f0->ref_count = 0;
    f1->type = FILE_TYPE_EMPTY;
    f1->ref_count = 0;
    return -ENFILE;
  }
  f0->open_flags = 0; /* O_RDONLY (Linux F_GETFL of a pipe read end) */
  f1->open_flags = 1; /* O_WRONLY */

  if (fd_install2(cur, f0, f1, fds) != 0) {
    /* Full table: give both ends back the way a close would (the pipe's
       reader/writer counts and its frames included). */
    fs_close_global(get_global_fd(f0));
    fs_close_global(get_global_fd(f1));
    return -EMFILE;
  }
  return 0;
}

/* ---------------------------------------------------------------------
 * P2.4 (S4, design section 4.3): memfd objects.
 *
 * A memfd's backing object lives in the global file table slot
 * (FILE_TYPE_MEMFD / f->memfd.obj).  Object references mirror the fd's
 * lifetime: every fd instance holds one reference (the ref_count
 * increment/decrement sites below) and every region record holds one
 * more (vm.c), so the object is freed only at the last unref.
 * ------------------------------------------------------------------- */

/* L49: a timerfd.  The fd table, its allocation and the global-file slot are
   private to this file, so the create lives here and the timer state lives in
   linux_compat_timers.c (which returns the slot). */
int file_timerfd_create(struct process *cur, int clockid, int flags) {
  extern int lt_timerfd_new(int clockid, int flags);
  extern void lt_timerfd_release(int slot);
  cur = process_group(cur);
  if (!cur || cur->num_open_fds >= MAX_OPEN_FDS) return -EMFILE;
  int slot = lt_timerfd_new(clockid, flags);
  if (slot < 0) return slot;
  struct file *f = file_alloc();
  if (!f) { lt_timerfd_release(slot); return -ENFILE; }
  f->type = FILE_TYPE_TIMERFD;
  f->timerfd.slot = slot;
  f->open_flags = (uint32_t)flags;
  int ufd = fd_install_cloexec(cur, f, (flags & 0x80000) != 0); /* C1-k6 */
  if (ufd < 0) {
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
    lt_timerfd_release(slot);
    return -EMFILE;
  }
  return ufd;
}

/* cp/sys: an eventfd.  The counter state lives in linux_compat_fd.c (slot
   table, read/write/poll semantics); the fd and the global slot are here. */
int file_eventfd_create(struct process *cur, unsigned int initval, int flags) {
  extern int l_eventfd_new(unsigned int initval, int flags);
  extern void l_eventfd_release(int slot);
  cur = process_group(cur);
  if (!cur || cur->num_open_fds >= MAX_OPEN_FDS) return -EMFILE;
  int slot = l_eventfd_new(initval, flags);
  if (slot < 0) return slot;
  struct file *f = file_alloc();
  if (!f) { l_eventfd_release(slot); return -ENFILE; }
  f->type = FILE_TYPE_EVENTFD;
  f->eventfd.slot = slot;
  f->open_flags = 0x2 | ((uint32_t)flags & 0x800); /* O_RDWR [| O_NONBLOCK] */
  f->path[0] = '\0';
  int ufd = fd_install_cloexec(cur, f, (flags & 0x80000) != 0); /* C1-k6 */
  if (ufd < 0) {
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
    l_eventfd_release(slot);
    return -EMFILE;
  }
  return ufd;
}

/* C1-k6 (docs/cp-k6.md §4): a signalfd.  Its only state is the mask; the
   signals stay in the reader's pending sets until a read dequeues them
   (linux_compat_fd.c l_signalfd_read). */
int file_signalfd_create(struct process *cur, uint64_t mask, int flags) {
  extern void l_signalfd_count(int delta);
  cur = process_group(cur);
  if (!cur || cur->num_open_fds >= MAX_OPEN_FDS) return -EMFILE;
  struct file *f = file_alloc();
  if (!f) return -ENFILE;
  f->type = FILE_TYPE_SIGNALFD;
  f->sigfd.mask = mask;
  f->open_flags = 0x0 | ((uint32_t)flags & 0x800); /* O_RDONLY [| O_NONBLOCK] */
  f->path[0] = '\0';
  int ufd = fd_install_cloexec(cur, f, (flags & 0x80000) != 0);
  if (ufd < 0) {
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
    return -EMFILE;
  }
  l_signalfd_count(1);
  return ufd;
}

int file_signalfd_set_mask(struct process *p, int fd, uint64_t mask) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g = p->open_fds[fd];
  if (g < 0 || g >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g);
  if (f->type != FILE_TYPE_SIGNALFD) return -EINVAL;
  __atomic_store_n(&f->sigfd.mask, mask, __ATOMIC_SEQ_CST);
  return fd;
}

/* Gate C2: an inotify(7) instance fd.  Instance/watch state lives in
 * linux_compat_inotify.c; the fd and global file slot live here. */
int file_inotify_create(struct process *cur, int flags) {
  extern int l_inotify_new(int flags);
  extern void l_inotify_release(int slot);
  cur = process_group(cur);
  if (!cur || cur->num_open_fds >= MAX_OPEN_FDS) return -EMFILE;
  int slot = l_inotify_new(flags);
  if (slot < 0) return slot;
  struct file *f = file_alloc();
  if (!f) { l_inotify_release(slot); return -ENFILE; }
  f->type = FILE_TYPE_INOTIFY;
  f->inotify.slot = slot;
  f->open_flags = 0x0 | ((uint32_t)flags & 0x800); /* O_RDONLY [| O_NONBLOCK] */
  f->path[0] = '\0';
  int ufd = fd_install_cloexec(cur, f, (flags & 0x80000) != 0);
  if (ufd < 0) {
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
    l_inotify_release(slot);
    return -EMFILE;
  }
  return ufd;
}

int file_inotify_slot(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g = p->open_fds[fd];
  if (g < 0 || g >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g);
  if (f->type == FILE_TYPE_EMPTY || f->type == FILE_TYPE_UNINIT) return -EBADF;
  if (f->type != FILE_TYPE_INOTIFY) return -EINVAL;
  return f->inotify.slot;
}

/* Gate C1/C2: pidfd(2) creation and lookup.  Always O_CLOEXEC per Linux ABI. */
int file_pidfd_create(struct process *cur, int target_pid, int flags) {
  cur = process_group(cur);
  if (!cur || cur->num_open_fds >= MAX_OPEN_FDS) return -EMFILE;
  if (target_pid <= 0 || target_pid >= MAX_PROCESSES) return -EINVAL;
  struct file *f = file_alloc();
  if (!f) return -ENFILE;
  f->type = FILE_TYPE_PIDFD;
  f->pidfd.pid = target_pid;
  f->pidfd.seq = process_slot_seq(target_pid);
  f->open_flags = (uint32_t)(flags & 0x800); /* PIDFD_NONBLOCK == O_NONBLOCK */
  f->path[0] = '\0';
  int ufd = fd_install_cloexec(cur, f, 1);
  if (ufd < 0) {
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
    return -EMFILE;
  }
  __atomic_fetch_add(&g_pidfd_live, 1, __ATOMIC_ACQ_REL);
  return ufd;
}

int file_pidfd_pid(struct process *p, int fd, uint32_t *seq_out) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g = p->open_fds[fd];
  if (g < 0 || g >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g);
  if (f->type == FILE_TYPE_EMPTY || f->type == FILE_TYPE_UNINIT) return -EBADF;
  if (f->type != FILE_TYPE_PIDFD) return -EINVAL;
  if (seq_out) *seq_out = f->pidfd.seq;
  return f->pidfd.pid;
}

int file_fd_type(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g = p->open_fds[fd];
  if (g < 0 || g >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g);
  if (f->type == FILE_TYPE_EMPTY || f->type == FILE_TYPE_UNINIT) return -EBADF;
  return (int)f->type;
}

int file_fd_gfd(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -1;
  int g = p->open_fds[fd];
  if (g < 0 || g >= MAX_GLOBAL_FILES) return -1;
  struct file *f = gfile(g);
  if (f->type == FILE_TYPE_EMPTY || f->type == FILE_TYPE_UNINIT) return -1;
  return g;
}

int file_read_kbuf(struct process *p, int fd, void *kbuf, int len,
                   int64_t *off, struct trap_frame *tf) {
  if (len <= 0) return 0;
  if (off && *off < 0) return -EINVAL;
  struct process *pg = process_group(p);
  if (!pg || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g = pg->open_fds[fd];
  if (g < 0 || g >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(g);
  if (f->type == FILE_TYPE_EMPTY || f->type == FILE_TYPE_UNINIT) return -EBADF;
  if (f->type == FILE_TYPE_TMPFS)
    return tmpfs_read_kbuf(f, kbuf, len, off);
  if (f->type == FILE_TYPE_MEMFD) {
    ylock_acquire(&f->lock);
    uint64_t at = off ? (uint64_t)*off : f->memfd.cursor;
    int r = tmpfs_obj_read_kbuf(f->memfd.obj, at, kbuf, len);
    if (r > 0) {
      if (off) *off = (int64_t)(at + (uint64_t)r);
      else f->memfd.cursor = at + (uint64_t)r;
    }
    ylock_release(&f->lock);
    return r;
  }
  if (off) {
    if (f->vfs_mnt && f->vfs_mnt->ops && f->vfs_mnt->ops->pread) {
      int r = f->vfs_mnt->ops->pread(f->vfs_mnt, f, kbuf, len, *off);
      if (r > 0) *off += r;
      return r;
    }
    int err = 0, r = 0;
    ylock_acquire(&f->pos_lock);
    int64_t saved = file_seek(pg, fd, 0, 1, &err);
    if (saved < 0) r = -err;
    else if (file_seek(pg, fd, *off, 0, &err) < 0) r = -err;
    else {
      r = file_read(p, fd, kbuf, len, tf);
      if (r > 0) *off += r;
    }
    if (saved >= 0) file_seek(pg, fd, saved, 0, &err);
    ylock_release(&f->pos_lock);
    return r;
  }
  return file_read(p, fd, kbuf, len, tf);
}

int file_write_kbuf(struct process *p, int fd, const void *kbuf, int len,
                    int64_t *off, struct trap_frame *tf) {
  if (len <= 0) return 0;
  if (off && *off < 0) return -EINVAL;
  struct process *pg = process_group(p);
  if (!pg || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int g = pg->open_fds[fd];
  if (g < 0 || g >= MAX_GLOBAL_FILES) {
    if (!off && (fd == 1 || fd == 2)) {
      extern void cons_user_write(uint64_t who, const char *s, int n);
      struct process *me = current_process();
      if (!me) me = p;
      cons_user_write(me ? (uint64_t)(uint32_t)me->pid + 1 : 0,
                      (const char *)kbuf, len);
      return len;
    }
    return -EBADF;
  }
  struct file *f = gfile(g);
  if (f->type == FILE_TYPE_EMPTY || f->type == FILE_TYPE_UNINIT) return -EBADF;
  if (f->type == FILE_TYPE_TMPFS)
    return tmpfs_write_kbuf(f, kbuf, len, off);
  if (f->type == FILE_TYPE_MEMFD) {
    ylock_acquire(&f->lock);
    uint64_t at = off ? (uint64_t)*off : f->memfd.cursor;
    int r = tmpfs_obj_write_kbuf(f->memfd.obj, at, kbuf, len);
    if (r > 0) {
      if (off) *off = (int64_t)(at + (uint64_t)r);
      else f->memfd.cursor = at + (uint64_t)r;
    }
    ylock_release(&f->lock);
    return r;
  }
  if (f->type == FILE_TYPE_CONSOLE) {
    if (off) return -ESPIPE;
    extern void cons_user_write(uint64_t who, const char *s, int n);
    struct process *me = current_process();
    if (!me) me = p;
    cons_user_write(me ? (uint64_t)(uint32_t)me->pid + 1 : 0,
                    (const char *)kbuf, len);
    return len;
  }
  if (off) {
    if (f->vfs_mnt && f->vfs_mnt->ops && f->vfs_mnt->ops->pwrite) {
      int r = f->vfs_mnt->ops->pwrite(f->vfs_mnt, f, kbuf, len, *off);
      if (r > 0) {
        vfs_dcache_invalidate_file(f->vfs_mnt, f->path);
        *off += r;
      }
      return r;
    }
    int err = 0, r = 0;
    ylock_acquire(&f->pos_lock);
    int64_t saved = file_seek(pg, fd, 0, 1, &err);
    if (saved < 0) r = -err;
    else if (file_seek(pg, fd, *off, 0, &err) < 0) r = -err;
    else {
      r = file_write(p, fd, kbuf, len, tf);
      if (r > 0) *off += r;
    }
    if (saved >= 0) file_seek(pg, fd, saved, 0, &err);
    ylock_release(&f->pos_lock);
    return r;
  }
  return file_write(p, fd, kbuf, len, tf);
}

/* L49: an epoll instance's fd. */
int file_epoll_create(struct process *cur, int flags) {
  extern int lt_epoll_new(void);
  extern void lt_epoll_release(int slot);
  cur = process_group(cur);
  if (!cur || cur->num_open_fds >= MAX_OPEN_FDS) return -EMFILE;
  int slot = lt_epoll_new();
  if (slot < 0) return slot;
  struct file *f = file_alloc();
  if (!f) { lt_epoll_release(slot); return -ENFILE; }
  f->type = FILE_TYPE_EPOLL;
  f->epollfd.slot = slot;
  f->open_flags = (uint32_t)flags;
  /* C1-k6: EPOLL_CLOEXEC (02000000 octal = O_CLOEXEC) is now honoured too. */
  int ufd = fd_install_cloexec(cur, f, (flags & 0x80000) != 0);
  if (ufd < 0) {
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
    lt_epoll_release(slot);
    return -EMFILE;
  }
  return ufd;
}

int file_epoll_slot(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -1;
  int g = p->open_fds[fd];
  if (g < 0 || g >= MAX_GLOBAL_FILES) return -1;
  struct file *f = gfile(g);
  if (f->type != FILE_TYPE_EPOLL) return -1;
  return f->epollfd.slot;
}

/* L49: the timer slot behind a timerfd, for the timer syscalls. */
int file_timerfd_slot(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -1;
  int g = p->open_fds[fd];
  if (g < 0 || g >= MAX_GLOBAL_FILES) return -1;
  struct file *f = gfile(g);
  if (f->type != FILE_TYPE_TIMERFD) return -1;
  return f->timerfd.slot;
}

/* Resolve an fd to its FILE_TYPE_MEMFD global file; *err carries the
 * failure (-EBADF for a closed/absent fd, -EINVAL for another type). */
static struct file *f1_memfd(struct process *p, int fd, int *err) {
  p = process_group(p); /* P1 (D7): the fd table is group state */
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) {
    *err = EBADF;
    return 0;
  }
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES) {
    *err = EBADF;
    return 0;
  }
  struct file *f = gfile(gfd);
  if (f->type != FILE_TYPE_MEMFD) {
    *err = EINVAL;
    return 0;
  }
  *err = 0;
  return f;
}

int file_memfd_create(struct process *cur, const char *name, int flags) {
  (void)name; /* accepted for compat; not visible in the FAT namespace and
                 not retained (design 4.3) */
  if (flags & ~(K_MFD_CLOEXEC | K_MFD_ALLOW_SEALING))
    return -EINVAL;
  cur = process_group(cur); /* P1 (D7): the fd table is group state */
  if (!cur || cur->num_open_fds >= MAX_OPEN_FDS)
    return -EMFILE;

  struct vm_object *o = vm_object_create(VM_OBJ_MEMFD, 0);
  if (!o)
    return -ENOMEM;
  struct file *f = file_alloc();
  if (!f) {
    vm_object_unref(o);
    return -ENFILE;
  }
  f->type = FILE_TYPE_MEMFD;
  f->memfd.obj = o; /* this fd instance's object reference */
  f->memfd.mfd_flags = flags & (K_MFD_CLOEXEC | K_MFD_ALLOW_SEALING);
  f->memfd.cursor = 0; /* cp/sys: memfds read/write/seek like files */
  f->open_flags = 0x2; /* O_RDWR: Linux memfds are opened read-write */

  /* C1-k6: scan + install under fdtab_lock (the CLOEXEC bit with it; P5's
     exec sweep consumes it). */
  int ufd = fd_install_cloexec(cur, f, (flags & K_MFD_CLOEXEC) != 0);
  if (ufd < 0) {
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
    vm_object_unref(o);
    return -EMFILE;
  }
  return ufd;
}

/* Read a whole program image into a contiguous frame range, choosing the
 * filesystem the same way open() does (M5 exec-from-NFS).  The exec path has
 * always gone through fat16_open(), which knows only FAT16 and CREATES a
 * zero-length root entry on a miss — so an image under an NFS mount was
 * reported as "Failed to open file" and left a ghost behind.
 *
 * Returns
 *   1  the path routed to NFS; buf/size/pages are filled and the caller
 *      owns the frames (frame_free each page when done),
 *   0  the path is a FAT16 path; the caller keeps the legacy cluster loader,
 *  <0  a real failure (empty/oversized image, NFS read error, no memory).
 */
int fs_read_image(const char *path, uint8_t **buf_out, uint32_t *size_out,
                  uint32_t *pages_out) {
  if (!path || !buf_out || !size_out || !pages_out) return -1;

  char abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, abs, sizeof abs) != 0) return -1;
  struct vfs_mount *mnt = vfs_resolve_mount(abs, 0);
  if (mnt && mnt->type == VFS_FS_FAT16) return 0; /* FAT16 keeps legacy cluster loader */

  int rc = vfs_read_image(abs, buf_out, size_out, pages_out,
                          (uint32_t)USER_IMG_SIZE);
  return rc == 0 ? 1 : (rc < 0 ? rc : -1);
}

/* cp/ext2b: an ELF interpreter (PT_INTERP) stored on /EXT.  1 = read (the
 * caller frees `pages` frames), 0 = the path is not an ext2 file (the caller
 * keeps its FAT16 resolver), < 0 = it is on /EXT but cannot be used. */
int fs_read_ext2_file(const char *path, uint8_t **buf_out, uint32_t *size_out,
                      uint32_t *pages_out, uint32_t max) {
  if (!path || path[0] != '/') return 0;
  char abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, abs, sizeof abs) != 0) return 0;
  if (!ext2v_owns(abs)) return 0;
  int er = ext2v_read_image(abs, buf_out, size_out, pages_out, max);
  if (er == 0) return 1;
  if (er == EXT2_EXTERNAL) return 0;
  return er < 0 ? er : -1;
}

struct vm_object *file_memfd_obj(struct process *p, int fd) {
  int err = 0;
  struct file *f = f1_memfd(p, fd, &err);
  if (!f) {
    /* cp/sys: a tmpfs regular file maps its data object, the same frames
       read()/write() use -- MAP_SHARED pages are coherent across every
       process that maps the file (KUSER_SHARED_DATA, Wine's sections). */
    struct process *g = process_group(p);
    if (!g || fd < 0 || fd >= MAX_OPEN_FDS) return 0;
    int gfd = g->open_fds[fd];
    if (gfd < 0 || gfd >= MAX_GLOBAL_FILES) return 0;
    struct file *tf = gfile(gfd);
    if (tf->type == FILE_TYPE_HBRDP)
      return hbrdp_file_vm_object(tf->drm.priv);
    if (tf->type != FILE_TYPE_TMPFS) return 0;
    return tmpfs_file_obj(tf);
  }
  if (!f->memfd.obj)
    return 0;
  return f->memfd.obj;
}

/* so-vm lane A (CROSS-LANE, additive; flagged in the lane report):
 * resolve an fd to a REGULAR FAT16 file's on-disk identity so SYS_MMAP can
 * key the VM_OBJ_FILE page cache by (start_cluster, file_size) — the same
 * identity the lazy v2 IMAGE loader uses.  Declared in file_obj.h because
 * fs.h is frozen for this lane.  Returns 0 and fills the out-params (either
 * may be NULL), -EBADF for an absent fd, -ENOTSUP for every other fd type
 * (memfd/pipe/socket/NFS/dir), which is what keeps their mmap answers
 * unchanged. */
int file_fat16_ident(struct process *p, int fd, uint16_t *cluster,
                     uint32_t *size) {
  p = process_group(p); /* P1 (D7): the fd table is group state */
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS)
    return -EBADF;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES)
    return -EBADF;
  struct file *f = gfile(gfd);
  if (f->type != FILE_TYPE_FAT16)
    return -ENOTSUP;
  if (cluster)
    *cluster = f->fat16.entry.start_cluster;
  if (size)
    *size = f->fat16.entry.file_size;
  return 0;
}

/* GB-308: the open flags of an fd, for the mmap access check.  Returns 0 and
 * fills *out, or -EBADF.  The access mode is the low two bits (O_ACCMODE). */
int file_open_flags(struct process *p, int fd, uint32_t *out) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES) return -EBADF;
  if (out) *out = gfile(gfd)->open_flags;
  return 0;
}

/* GB-308 MAP_SHARED write-back.  Write `len` bytes at file offset `off` into
 * the FAT16 file identified by (start_cluster, file_size), through an fd this
 * process already holds on it.  Why an fd and not the object: there is no
 * kmalloc in this kernel, so the page-cache object cannot carry the file's
 * path, and a mapping outlives the fd that created it.  The fd is the only
 * handle available at msync time; when the process has none (channel closed
 * before force()), the caller gets -EBADF and must not report durability.
 *
 * The cursor is saved and restored: the JDK preads its jimage from several
 * class-loader threads, and a moved cursor is what produced "ClassFormatError:
 * Unknown constant tag 47" earlier in this port. */
int file_writeback_fat16(struct process *p, uint16_t cluster, uint32_t size,
                         uint32_t off, const void *kbuf, uint32_t len,
                         struct trap_frame *tf) {
  if (pcache_is_ready() && cluster != 0) {
    struct vm_object *po = pcache_lookup(PCACHE_DOM_FAT16, (uint64_t)cluster);
    if (po) {
      int dirty = pcache_page_is_dirty(po, off / FRAME_SIZE);
      if (!dirty) {
        vm_object_unref(po);
        return 0; /* clean page: skip unnecessary writeback */
      }
      int r = pcache_sync_range(po, off, FRAME_SIZE);
      vm_object_unref(po);
      return r;
    }
  }
  p = process_group(p);
  if (!p) return -EBADF;
  for (int fd = 0; fd < MAX_OPEN_FDS; fd++) {
    int gfd = p->open_fds[fd];
    if (gfd < 0 || gfd >= MAX_GLOBAL_FILES) continue;
    struct file *f = gfile(gfd);
    if (f->type != FILE_TYPE_FAT16) continue;
    if (f->fat16.entry.start_cluster != cluster) continue;
    if (f->fat16.entry.file_size != size) continue;
    int err = 0;
    int64_t cur = file_seek(p, fd, 0, 1 /*SEEK_CUR*/, &err);
    if (cur < 0) return (int)cur;
    int64_t at = file_seek(p, fd, off, 0 /*SEEK_SET*/, &err);
    if (at < 0) return (int)at;
    int w = file_write(p, fd, kbuf, (int)len, tf);
    file_seek(p, fd, cur, 0 /*SEEK_SET*/, &err); /* restore, ignore failure */
    return w == (int)len ? 0 : (w < 0 ? w : -EIO);
  }
  return -EBADF;
}

/* L54: the NFS sibling of file_fat16_ident.  A regular file on a mounted
 * export is identified by (mount index, NFSv3 file handle); nfs_obj_get()
 * keys the page cache on that pair, so every mapping of one file shares its
 * frames.  Directories are refused (they have their own getdents path). */
int file_nfs_ident(struct process *p, int fd, int *mount_idx,
                   struct nfs_fh *fh, uint32_t *size) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS)
    return -EBADF;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES)
    return -EBADF;
  struct file *f = gfile(gfd);
  if (f->type != FILE_TYPE_NFS || f->nfs.is_dir)
    return -ENOTSUP;
  if (mount_idx)
    *mount_idx = f->nfs.mount_idx;
  if (fh)
    *fh = f->nfs.fh;
  if (size)
    /* cp/nfs2: a file > 4 GiB must not map as its size mod 2^32; saturate so
       the page cache's size cap refuses it. */
    *size = f->nfs.size > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)f->nfs.size;
  return 0;
}

/* cp/ext2b: the ext2 sibling of file_nfs_ident -- a REGULAR file on /EXT is
 * identified by its inode; ext2_obj_get() keys the VM_OBJ_EXT2 page cache on
 * it.  `oflags` carries the access mode for mmap's EACCES rules. */
int file_ext2_ident_mnt(struct process *p, int fd, struct vfs_mount **mnt_out,
                        uint32_t *ino, uint64_t *size, uint32_t *oflags) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS)
    return -EBADF;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES)
    return -EBADF;
  struct file *f = gfile(gfd);
  if (f->type != FILE_TYPE_EXT2)
    return -ENOTSUP; /* a directory (EXT2DIR) has no data to map */
  int64_t sz = ext2v_size(f);
  if (sz < 0)
    return (int)sz;
  if (mnt_out)
    *mnt_out = f->vfs_mnt;
  if (ino)
    *ino = f->ext2.ino;
  if (size)
    *size = (uint64_t)sz;
  if (oflags)
    *oflags = f->open_flags;
  return 0;
}

int file_ext2_ident(struct process *p, int fd, uint32_t *ino, uint64_t *size,
                    uint32_t *oflags) {
  return file_ext2_ident_mnt(p, fd, 0, ino, size, oflags);
}

/* GB-025 / M3: is `fd` the /dev/fb0 node?  The mmap half (vm_mmap) needs to
 * recognise the fd before it reaches the memfd/FAT16 object paths, and the
 * compat ioctl route needs the same test.  One predicate, so the two halves
 * cannot disagree about what /dev/fb0 is. */
int file_is_devfb(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS)
    return 0;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES)
    return 0;
  return gfile(gfd)->type == FILE_TYPE_DEVFB;
}

/* M1 (docs/gpu-abi.md): is `fd` the /dev/gpu node?  The compat ioctl route
 * and the close hook share this predicate. */
int file_is_devgpu(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS)
    return 0;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES)
    return 0;
  return gfile(gfd)->type == FILE_TYPE_DEVGPU;
}

static int fs_blkdev_part_read(void *ctx, uint64_t sector, void *buf, uint32_t count) {
  int id = *(const int *)ctx;
  return blkdev_read(id, sector, buf, count) == 0 ? 0 : -1;
}

int file_is_blkdev(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS)
    return 0;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES)
    return 0;
  return gfile(gfd)->type == FILE_TYPE_BLKDEV;
}

int file_blkdev_ioctl(struct process *p, int fd, unsigned long req, uint64_t arg) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -EBADF;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(gfd);
  if (f->type != FILE_TYPE_BLKDEV) return -ENOTTY;
  const struct blkdev_info *bd = blkdev_get(f->blkdev.dev_id);
  if (!bd) return -ENODEV;

  uint32_t cmd = (uint32_t)req;
  if (cmd == (uint32_t)BLKSSZGET) {
    if (!arg) return -EFAULT;
    int ssz = (int)bd->sector_size;
    if (p->as) {
      if (vm_kwrite(p, arg, &ssz, sizeof(ssz)) != 0) return -EFAULT;
    } else if (p->user_phys_base) {
      if (arg < USER_VIRT_BASE || arg + sizeof(ssz) > USER_VIRT_BASE + USER_REGION_SIZE)
        return -EFAULT;
      int *dst = (int *)(uintptr_t)arg;
      *dst = ssz;
    } else {
      *(int *)(uintptr_t)arg = ssz;
    }
    return 0;
  }
  if (cmd == (uint32_t)BLKGETSIZE64) {
    if (!arg) return -EFAULT;
    uint64_t total_bytes = bd->sectors * (uint64_t)bd->sector_size;
    if (p->as) {
      if (vm_kwrite(p, arg, &total_bytes, sizeof(total_bytes)) != 0) return -EFAULT;
    } else if (p->user_phys_base) {
      if (arg < USER_VIRT_BASE || arg + sizeof(total_bytes) > USER_VIRT_BASE + USER_REGION_SIZE)
        return -EFAULT;
      uint64_t *dst = (uint64_t *)(uintptr_t)arg;
      *dst = total_bytes;
    } else {
      *(uint64_t *)(uintptr_t)arg = total_bytes;
    }
    return 0;
  }
  if (cmd == (uint32_t)BLKRRPART) {
    int bid = bd->id;
    uint32_t head = bd->sectors < 64u ? (uint32_t)bd->sectors : 64u;
    if (bid == blkdev_get_boot_id()) {
      blk_cache_invalidate_dev(BLK_CACHE_DEV_BOOT, 0, head);
      if (bd->sectors > 64u)
        blk_cache_invalidate_dev(BLK_CACHE_DEV_BOOT, bd->sectors - 64u, 64u);
    }
    if (blk_data_present()) {
      blk_cache_invalidate_dev(BLK_CACHE_DEV_DATA, 0, head);
      if (bd->sectors > 64u)
        blk_cache_invalidate_dev(BLK_CACHE_DEV_DATA, bd->sectors - 64u, 64u);
    }
    struct part_table pt;
    if (part_probe(fs_blkdev_part_read, &bid, bd->sectors, &pt) != 0)
      return -EIO;
    return 0;
  }
  return -ENOTTY;
}

/* ---- C2-ntsync (docs/cp-ntsync.md): the driver's view of its fds ------- */
int file_is_ntsync(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS)
    return 0;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES)
    return 0;
  return gfile(gfd)->type == FILE_TYPE_NTSYNC;
}

/* Lock-free on purpose: the driver calls this under its own lock, and
   ntsync_file_release() clears f->ntsync.obj under that same lock before the
   object can go, so a non-zero answer is a live, referenced object. */
void *file_ntsync_obj(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS)
    return 0;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES)
    return 0;
  struct file *f = gfile(gfd);
  if (__atomic_load_n(&f->type, __ATOMIC_ACQUIRE) != FILE_TYPE_NTSYNC)
    return 0;
  return __atomic_load_n(&f->ntsync.obj, __ATOMIC_ACQUIRE);
}

/* Linux: anon_inode_getfile(.., O_RDWR) + get_unused_fd_flags(O_CLOEXEC). */
int file_ntsync_install(struct process *cur, void *obj) {
  cur = process_group(cur);
  if (!cur || cur->num_open_fds >= MAX_OPEN_FDS) return -EMFILE;
  struct file *f = file_alloc();
  if (!f) return -ENFILE;
  f->ntsync.obj = obj;
  f->open_flags = 0x2; /* O_RDWR */
  f->path[0] = '\0';
  __atomic_store_n(&f->type, FILE_TYPE_NTSYNC, __ATOMIC_RELEASE);
  int ufd = fd_install_cloexec(cur, f, 1);
  if (ufd < 0) {
    f->ntsync.obj = 0;
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
    return -EMFILE;
  }
  return ufd;
}

/* C4-audio: the ALSA minor behind `fd`, or -1 (the compat ioctl route). */
int file_devsnd_minor(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS)
    return -1;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES)
    return -1;
  struct file *f = gfile(gfd);
  return f->type == FILE_TYPE_DEVSND ? f->snd.minor : -1;
}

int file_is_drm(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS)
    return 0;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES)
    return 0;
  return gfile(gfd)->type == FILE_TYPE_DRM;
}

int file_is_hbrdp(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS)
    return 0;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES)
    return 0;
  return gfile(gfd)->type == FILE_TYPE_HBRDP;
}

void *file_hbrdp_priv(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS)
    return 0;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES)
    return 0;
  struct file *f = gfile(gfd);
  return f->type == FILE_TYPE_HBRDP ? f->drm.priv : 0;
}

int file_drm_install_flags(struct process *cur, int kind, void *priv,
                           int cloexec) {
  cur = process_group(cur);
  if (!cur || cur->num_open_fds >= MAX_OPEN_FDS) return -EMFILE;
  struct file *f = file_alloc();
  if (!f) return -ENFILE;
  f->drm.kind = kind;
  f->drm.priv = priv;
  f->open_flags = 0x2; /* O_RDWR */
  f->path[0] = '\0';
  __atomic_store_n(&f->type, FILE_TYPE_DRM, __ATOMIC_RELEASE);
  int ufd = fd_install_cloexec(cur, f, cloexec ? 1 : 0);
  if (ufd < 0) {
    f->drm.priv = 0;
    f->drm.kind = 0;
    f->type = FILE_TYPE_EMPTY;
    f->ref_count = 0;
    return -EMFILE;
  }
  return ufd;
}

int file_drm_install(struct process *cur, int kind, void *priv) {
  return file_drm_install_flags(cur, kind, priv, 1);
}

void *file_drm_priv(struct process *p, int fd, int *kind_out) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return 0;
  int gfd = p->open_fds[fd];
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES) return 0;
  struct file *f = gfile(gfd);
  if (__atomic_load_n(&f->type, __ATOMIC_ACQUIRE) != FILE_TYPE_DRM) return 0;
  if (kind_out) *kind_out = f->drm.kind;
  return f->drm.priv;
}

/* fcntl(F_ADD_SEALS/F_GET_SEALS) for memfd (design 4.3, OQ7 minimal set:
 * SHRINK/GROW enforced at ftruncate, WRITE recorded advisory). */
int file_memfd_seals(struct process *p, int fd, int cmd, int arg) {
  int err = 0;
  struct file *f = f1_memfd(p, fd, &err);
  if (!f)
    return -err;
  if (cmd == K_F_GET_SEALS)
    return (int)vm_object_get_seals(f->memfd.obj);
  if (arg & ~(K_F_SEAL_SEAL | K_F_SEAL_SHRINK | K_F_SEAL_GROW | K_F_SEAL_WRITE))
    return -EINVAL;
  return vm_object_add_seals(f->memfd.obj, (uint64_t)arg);
}

/**
 * Increments the reference count of a global file descriptor.
 * Used during process fork to share open file descriptors with the child.
 *
 * Parameters:
 *   global_fd - Index in the global_file_table.
 */
void fs_reopen(int global_fd) {
  if (global_fd < 0 || global_fd >= MAX_GLOBAL_FILES) return;
  struct file *f = gfile(global_fd);
  ylock_acquire(&f->lock);
  if (f->type != FILE_TYPE_EMPTY) {
    f->ref_count++;
    if (f->type == FILE_TYPE_MEMFD)
      vm_object_ref(f->memfd.obj); /* one more instance ref (S4) */
    if (f->type == FILE_TYPE_PIPE) {
      pipe_reopen(f->pipe.ptr, f->pipe.end);
    } else if (f->type == FILE_TYPE_UNIXSOCK) {
      usock_reopen(f->usock.ptr, f->usock.end); /* P4: fork's fd copies */
    }
  }
  ylock_release(&f->lock);
}

int file_mkdir(struct process *cur, const char *path) {
  cur = process_group(cur); /* P1 (D7): cwd is group state */
  if (!cur || !path) return -1;
  return vfs_mkdir(path);
}

/* mkdir with POSIX errnos.  vfs_mkdir()/fat16_mkdir() answer -1 for every
 * failure -- "already exists", "no parent", "disk full" -- and the native
 * SYS_MKDIR callers only ever ask "did it work".  The Linux ABI cannot: Java's
 * Files.createDirectories("/JDKTMP") on an EXISTING directory must see EEXIST
 * (it catches FileAlreadyExistsException and then checks it is a directory),
 * and -1 turns into EPERM, which is what made a passing check fail the moment
 * mkdir existed at all:
 *   java.nio.file.FileSystemException: /JDKTMP: Operation not permitted */
int file_mkdir_errno(struct process *p, const char *path) {
  if (!path) return -EINVAL;
  if (vfs_mkdir(path) == 0) return 0;
  char nm[16];
  uint8_t attr = 0;
  uint32_t size = 0;
  if (vfs_read_dir(path, 0, nm, (int)sizeof nm, &attr, &size) >= 0)
    return -EEXIST;          /* the path exists and is a directory */
  struct k_stat st;
  int err = 0;
  if (file_stat_path(p, path, &st, &err) == 0)
    return -EEXIST;          /* it exists, just not as a directory */
  return -ENOENT;            /* nothing there: the create itself failed */
}

/* --- P4 (docs/browser/p4-ipc-design.md §3-§4): AF_UNIX + SCM_RIGHTS ------ */

/* Byte-wise copies over a single user range: the range has already been
 * checked; the loop keeps the kernel free of unaligned wide accesses even
 * if a caller hands us an odd address. */
static int fs_copy_in(void *dst, uint64_t src, uint64_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint8_t *s = (const uint8_t *)src;
  if (n == 0) return 1;
  if (!sys_user_range_ok(src, n)) return 0;
  for (uint64_t i = 0; i < n; i++) d[i] = s[i];
  return 1;
}

static int fs_copy_out(uint64_t dst, const void *src, uint64_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint8_t *s = (const uint8_t *)src;
  if (n == 0) return 1;
  if (!sys_user_range_ok(dst, n)) return 0;
  for (uint64_t i = 0; i < n; i++) d[i] = s[i];
  return 1;
}

/* SYS_SOCKETPAIR (77): AF_UNIX only; the two ends get the lowest free user
 * fds.  Validated before any allocation (§3). */
int file_socketpair(struct process *p, int domain, int type, int proto,
                    int *ufds) {
  p = process_group(p); /* P1 (D7): fd table is group state */
  if (!p || !ufds) return -EINVAL;
  if (domain != K_AF_UNIX) return -EAFNOSUPPORT;
  if (proto != 0) return -EPROTONOSUPPORT;
  int utype = unix_type_of(type);
  if (utype < 0) return utype;
  if (p->num_open_fds + 2 > MAX_OPEN_FDS) return -EMFILE;

  struct file *f0 = file_alloc();
  struct file *f1 = file_alloc();
  if (!f0 || !f1) {
    if (f0) { f0->type = FILE_TYPE_EMPTY; f0->ref_count = 0; }
    if (f1) { f1->type = FILE_TYPE_EMPTY; f1->ref_count = 0; }
    return -ENFILE; /* C1-k5: the system table */
  }
  struct usock *u = usock_alloc_pair(utype);
  if (!u) {
    f0->type = FILE_TYPE_EMPTY;
    f0->ref_count = 0;
    f1->type = FILE_TYPE_EMPTY;
    f1->ref_count = 0;
    return -EMFILE;
  }
  f0->type = FILE_TYPE_UNIXSOCK;
  f0->usock.ptr = u;
  f0->usock.end = 0;
  f1->type = FILE_TYPE_UNIXSOCK;
  f1->usock.ptr = u;
  f1->usock.end = 1;

  int two[2];
  if (fd_install2(p, f0, f1, two) != 0) { /* C1-k5: locked scan+install */
    usock_close(u, 0);
    usock_close(u, 1);
    f0->type = FILE_TYPE_EMPTY;
    f0->ref_count = 0;
    f1->type = FILE_TYPE_EMPTY;
    f1->ref_count = 0;
    return -EMFILE;
  }
  int fd0 = two[0], fd1 = two[1];
  if (type & K_SOCK_CLOEXEC) { fd_cloexec_set(p->fd_cloexec, fd0); fd_cloexec_set(p->fd_cloexec, fd1); }
  if (type & K_SOCK_NONBLOCK) {
    usock_set_nonblock(u, 0, 1);
    usock_set_nonblock(u, 1, 1);
  }
  ufds[0] = fd0;
  ufds[1] = fd1;
  return 0;
}

/* 1 when the global slot holds an fd-table IPC endpoint end (pipe or AF_UNIX
 * socket end): the spawn default-stderr exclusion class (F1 extension of
 * file_gfd_is_pipe). */
int file_gfd_is_ipc_endpoint(int gfd) {
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES) return 0;
  return gfile(gfd)->type == FILE_TYPE_PIPE ||
         gfile(gfd)->type == FILE_TYPE_UNIXSOCK;
}

/* §4.2 step 1: validate a sender fd and take a message-owned reference to
 * its global slot (same ref discipline as dup: pipe/unix per-fd counts stay
 * aligned so the later release actually drops the backend ref). */
int fs_msg_ref_gfd(int gfd) {
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES) return -EBADF;
  struct file *f = gfile(gfd);
  ylock_acquire(&f->lock);
  if (f->type == FILE_TYPE_EMPTY) {
    ylock_release(&f->lock);
    return -EBADF;
  }
  f->ref_count++;
  if (f->type == FILE_TYPE_MEMFD) {
    vm_object_ref(f->memfd.obj); /* Gate C2/C7: match file_close/fs_close_global unref */
  } else if (f->type == FILE_TYPE_PIPE) {
    pipe_reopen(f->pipe.ptr, f->pipe.end);
  } else if (f->type == FILE_TYPE_UNIXSOCK) {
    usock_reopen(f->usock.ptr, f->usock.end);
  }
  ylock_release(&f->lock);
  return 0;
}

/* §4.2 step 2: install a message-owned reference into the receiver group as
 * the lowest free user fd.  The reference transfers: no ref bump here (the
 * message's ref is the one being handed over).  Capacity is pre-checked by
 * the caller with the message still queued (EMFILE means not consumed). */
int fs_msg_install_gfd(struct process *p, int gfd) {
  p = process_group(p);
  if (!p) return -EBADF;
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES) return -EBADF;
  if (gfile(gfd)->type == FILE_TYPE_EMPTY) return -EBADF;
  if (p->num_open_fds >= MAX_OPEN_FDS) return -EMFILE;
  /* C1-k5: scan+install under fdtab_lock -- Wine's client threads receive
     fds from the server concurrently (ntdll's fd cache). */
  uint64_t fl = spinlock_acquire_irqsave(&fdtab_lock);
  int fd = -1;
  for (int i = fd_alloc_floor(p); i < process_fd_limit(p); i++) {
    if (p->open_fds[i] == -1) { fd = i; break; }
  }
  if (fd >= 0) {
    p->open_fds[fd] = gfd;
    p->num_open_fds++;
  }
  spinlock_release_irqrestore(&fdtab_lock, fl);
  if (fd < 0) return -EMFILE;
  return fd; /* FD_CLOEXEC is the caller's (MSG_CMSG_CLOEXEC) business */
}

/* Resolve the target fd of sendmsg/recvmsg.  Returns the struct file or a
 * negative errno: EBADF bad fd, ENOTSOCK non-socket, EOPNOTSUPP for AF_INET
 * sockets (UDP append territory; v1 has no sendmsg on them). */
static struct file *f1_msg_socket(struct process *pg, int fd, int *errp) {
  if (!pg || fd < 0 || fd >= MAX_OPEN_FDS) { *errp = -EBADF; return 0; }
  int g_fd = pg->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) { *errp = -EBADF; return 0; }
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->type == FILE_TYPE_SOCKET) { *errp = -EOPNOTSUPP; return 0; }
  if (f->type != FILE_TYPE_UNIXSOCK || !f->usock.ptr) {
    *errp = -ENOTSOCK;
    return 0;
  }
  return f;
}

/* Copy the caller's iovec array in and range-check every member. */
static int f1_copy_iovs(const struct k_msghdr *msg, struct k_iovec *iov,
                        int *totalp) {
  if (msg->iovlen < 1 || msg->iovlen > K_IPC_MAX_IOV) return -EINVAL;
  if (!fs_copy_in(iov, msg->iov, msg->iovlen * sizeof(struct k_iovec)))
    return -EFAULT;
  uint64_t total = 0;
  for (int i = 0; i < (int)msg->iovlen; i++) {
    if (iov[i].len > 0 && !sys_user_range_ok(iov[i].base, iov[i].len))
      return -EFAULT;
    total += iov[i].len;
    if (total > 0x7FFFFFFF) return -EMSGSIZE;
  }
  *totalp = (int)total;
  return 0;
}

/* IA-32 AF_UNIX sendmsg/recvmsg bridge: the i386 msghdr uses a 12-byte
 * cmsghdr (32-bit cmsg_len/level/type) and 4-byte alignment, while the
 * 64-bit fs code uses 16-byte LP64 cmsghdr helpers.  Keep the 32-bit codec
 * local so LP64 paths stay untouched. */
static uint32_t ipc32_rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}
static void ipc32_wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xff); p[1] = (uint8_t)((v >> 8) & 0xff);
  p[2] = (uint8_t)((v >> 16) & 0xff); p[3] = (uint8_t)((v >> 24) & 0xff);
}
static uint32_t ipc32_align(uint32_t len) { return (len + 3u) & ~3u; }
static uint32_t ipc32_space(uint32_t nfds) { return ipc32_align(12u + 4u * nfds); }
static int ipc32_parse(const uint8_t *ctrl, uint32_t len, struct ipc_cmsg_fds *out) {
  out->nfds = 0; out->has_cred = 0; out->cred.pid = 0; out->cred.uid = 0; out->cred.gid = 0;
  if (!ctrl || len == 0) return -EINVAL;
  uint32_t off = 0;
  while (len - off >= 12) {
    uint32_t clen = ipc32_rd32(ctrl + off);
    int32_t level = (int32_t)ipc32_rd32(ctrl + off + 4);
    int32_t type = (int32_t)ipc32_rd32(ctrl + off + 8);
    if (clen < 12u || clen > len - off) return -EINVAL;
    if ((clen & 3u) != 0 || ((clen - 12u) & 3u) != 0) return -EINVAL;
    if (level != K_SOL_SOCKET) return -EINVAL;
    if (type == K_SCM_RIGHTS) {
      uint32_t n = (clen - 12u) / 4u;
      if (n == 0) return -EINVAL;
      if (out->nfds + (int)n > K_IPC_MAX_FDS) return -EMSGSIZE;
      for (uint32_t i = 0; i < n; i++)
        out->fds[out->nfds++] = (int)ipc32_rd32(ctrl + off + 12 + i * 4);
    } else if (type == K_SCM_CREDENTIALS) {
      if (clen != 24u) return -EINVAL;
      out->cred.pid = (int32_t)ipc32_rd32(ctrl + off + 12);
      out->cred.uid = ipc32_rd32(ctrl + off + 16);
      out->cred.gid = ipc32_rd32(ctrl + off + 20);
      out->has_cred = 1;
    } else {
      return -EINVAL;
    }
    off += clen;
    uint32_t nxt = ipc32_align(off);
    if (nxt <= len) off = nxt; else break;
  }
  if (out->nfds == 0 && !out->has_cred) return -EINVAL;
  return 0;
}
static uint32_t ipc32_emit_fds(uint8_t *buf, const int *fds, int nfds) {
  uint32_t clen = 12u + 4u * (uint32_t)nfds;
  ipc32_wr32(buf + 0, clen);
  ipc32_wr32(buf + 4, (uint32_t)K_SOL_SOCKET);
  ipc32_wr32(buf + 8, (uint32_t)K_SCM_RIGHTS);
  for (int i = 0; i < nfds; i++) ipc32_wr32(buf + 12 + i * 4, (uint32_t)fds[i]);
  return clen;
}
static uint32_t ipc32_emit_cred(uint8_t *buf, const struct k_ucred *cred) {
  ipc32_wr32(buf + 0, 24u);
  ipc32_wr32(buf + 4, (uint32_t)K_SOL_SOCKET);
  ipc32_wr32(buf + 8, (uint32_t)K_SCM_CREDENTIALS);
  ipc32_wr32(buf + 12, cred ? (uint32_t)cred->pid : 0u);
  ipc32_wr32(buf + 16, cred ? cred->uid : 0u);
  ipc32_wr32(buf + 20, cred ? cred->gid : 0u);
  return 24u;
}

int file_is_unix_socket(struct process *p, int fd) {
  int err = 0;
  struct file *f = f1_msg_socket(process_group(p), fd, &err);
  return f != 0;
}

int file_sendmsg32_unix(struct process *p, int fd, const struct k_iovec *iov,
                        int iovlen, const uint8_t *ctrl, uint32_t ctrllen,
                        int flags) {
  struct process *pg = process_group(p);
  int err = 0;
  struct file *f = f1_msg_socket(pg, fd, &err);
  if (!f) return err;
  int ferr = ipc_msg_flags_ok(flags, 0);
  if (ferr != 0) return ferr;
  if (iovlen < 1 || iovlen > K_IPC_MAX_IOV) return -EINVAL;
  uint64_t total = 0;
  for (int i = 0; i < iovlen; i++) {
    if (iov[i].len > 0 && !sys_user_range_ok(iov[i].base, iov[i].len)) return -EFAULT;
    total += iov[i].len;
    if (total > 0x7fffffffULL) return -EMSGSIZE;
  }
  int is_stream = usock_type(f->usock.ptr) == K_UNIX_STREAM;
  int nfds = 0, fds_user[K_IPC_MAX_FDS];
  int has_cred = 0;
  struct k_ucred send_cred = {0, 0, 0};
  if (ctrllen > 0) {
    if (!ctrl) return -EINVAL;
    if (ctrllen > K_IPC_CTRL_MAX) return -EINVAL;
    struct ipc_cmsg_fds parsed;
    int cr = ipc32_parse(ctrl, ctrllen, &parsed);
    if (cr != 0) return cr;
    nfds = parsed.nfds;
    for (int i = 0; i < nfds; i++) fds_user[i] = parsed.fds[i];
    if (parsed.has_cred) {
      extern int linux_ns_getpid(struct process *p) __attribute__((weak));
      extern int linux_ns_resolve_pid(struct process *caller, int vpid) __attribute__((weak));
      extern int linux_ns_to_kuid(struct process *p, uint32_t uid, uint32_t *kuid_out) __attribute__((weak));
      extern int linux_ns_to_kgid(struct process *p, uint32_t gid, uint32_t *kgid_out) __attribute__((weak));
      extern int linux_ns_in_init_userns(struct process *p) __attribute__((weak));
      extern int linux_cred_capable(struct process *p, int cap) __attribute__((weak));
      struct k_ucred real;
      usock_capture_current_cred(&real);
      if (parsed.cred.pid < 0) return -EINVAL;
      int in_init_u = !linux_ns_in_init_userns || linux_ns_in_init_userns(p);
      int cap_admin = in_init_u && linux_cred_capable && linux_cred_capable(p, 21);
      int cap_setuid = in_init_u && linux_cred_capable && linux_cred_capable(p, 7);
      int cap_setgid = in_init_u && linux_cred_capable && linux_cred_capable(p, 6);
      int my_vpid = linux_ns_getpid ? linux_ns_getpid(p) : real.pid;
      int32_t host_pid = real.pid;
      if (parsed.cred.pid != my_vpid) {
        if (!cap_admin) return -EPERM;
        if (linux_ns_resolve_pid) {
          int rp = linux_ns_resolve_pid(p, parsed.cred.pid);
          host_pid = (rp > 0) ? (int32_t)rp : parsed.cred.pid;
        } else host_pid = parsed.cred.pid;
      }
      uint32_t host_uid = parsed.cred.uid;
      if (linux_ns_to_kuid && linux_ns_to_kuid(p, parsed.cred.uid, &host_uid) != 0) return -EPERM;
      if (host_uid != real.uid && !cap_setuid && !cap_admin) return -EPERM;
      uint32_t host_gid = parsed.cred.gid;
      if (linux_ns_to_kgid && linux_ns_to_kgid(p, parsed.cred.gid, &host_gid) != 0) return -EPERM;
      if (host_gid != real.gid && !cap_setgid && !cap_admin) return -EPERM;
      send_cred.pid = host_pid; send_cred.uid = host_uid; send_cred.gid = host_gid;
      has_cred = 1;
    }
  }
  if (!is_stream && total > K_UNIX_MSG_MAX) return -EMSGSIZE;
  if (is_stream && total == 0) return 0;
  int gfds[K_IPC_MAX_FDS];
  int taken = 0;
  for (int i = 0; i < nfds; i++) {
    int ufd = fds_user[i], g2 = -1;
    if (ufd >= 0 && ufd < MAX_OPEN_FDS) g2 = pg->open_fds[ufd];
    if (g2 < 0 || g2 >= MAX_GLOBAL_FILES || fs_msg_ref_gfd(g2) != 0) {
      err = -EBADF;
      goto release32;
    }
    gfds[taken++] = g2;
  }
  {
    int nonblock = (flags & K_MSG_DONTWAIT) != 0;
    int r = usock_send_msg_ex(f->usock.ptr, f->usock.end, iov, iovlen,
                              (int)total, gfds, nfds, has_cred ? &send_cred : 0,
                              has_cred, nonblock);
    if (r < 0) { err = r; goto release32; }
    return r;
  }
release32:
  for (int i = 0; i < taken; i++) fs_close_global(gfds[i]);
  return err;
}

int file_recvmsg32_unix(struct process *p, int fd, const struct k_iovec *iov,
                        int iovlen, uint8_t *out_ctrl, uint32_t *out_ctrllen,
                        uint32_t ctrl_cap, int32_t *out_flags, int flags) {
  struct process *pg = process_group(p);
  int err = 0;
  struct file *f = f1_msg_socket(pg, fd, &err);
  if (!f) return err;
  int ferr = ipc_msg_flags_ok(flags, 1);
  if (ferr != 0) return ferr;
  if (iovlen < 0 || iovlen > K_IPC_MAX_IOV) return -EINVAL;
  int cap = 0;
  for (int i = 0; i < iovlen; i++) {
    if (iov[i].len > 0 && !sys_user_range_ok(iov[i].base, iov[i].len)) return -EFAULT;
    if (iov[i].len > 0x7fffffffULL || (uint64_t)cap + iov[i].len > 0x7fffffffULL) return -EMSGSIZE;
    cap += (int)iov[i].len;
  }
  int peek = (flags & K_MSG_PEEK) != 0;
  int rpeek_flags = (peek ? 1 : 0) | ((flags & K_MSG_TRUNC) ? 2 : 0);
  int want_cred = usock_get_passcred(f->usock.ptr, f->usock.end);
  uint32_t maxfds = 0;
  if (out_ctrl && ctrl_cap > 0) {
    uint32_t avail = ctrl_cap > K_IPC_CTRL_MAX ? K_IPC_CTRL_MAX : ctrl_cap;
    if (want_cred) avail = avail >= 24u ? avail - 24u : 0u;
    while (maxfds < K_IPC_MAX_FDS && ipc32_space(maxfds + 1) <= avail) maxfds++;
  }
  int nonblock = (flags & K_MSG_DONTWAIT) != 0;
  int cmsg_cloexec = (flags & K_MSG_CMSG_CLOEXEC) != 0;
  int got = 0, trunc = 0, nfds = 0, ctrunc = 0, got_cred = 0;
  int fds_user[K_IPC_MAX_FDS];
  struct k_ucred recv_cred = {0, 0, 0};
  int r = usock_recv_msg_ex(f->usock.ptr, f->usock.end, iov, iovlen, cap,
                            &got, &trunc, fds_user, (int)maxfds, &nfds,
                            &recv_cred, &got_cred, &ctrunc, nonblock,
                            cmsg_cloexec, rpeek_flags);
  if (r < 0) return r;
  uint32_t out_len = 0;
  uint8_t cbuf[K_IPC_CTRL_MAX];
  if (want_cred && got_cred) {
    fs_translate_ucred_for_receiver(p, &recv_cred);
    if (out_ctrl && ctrl_cap >= 24u) {
      ipc32_emit_cred(cbuf, &recv_cred);
      out_len = 24u;
    } else ctrunc = 1;
  }
  if (nfds > 0) {
    uint32_t flen = ipc32_emit_fds(cbuf + out_len, fds_user, nfds);
    uint32_t fspace = ipc32_space((uint32_t)nfds);
    if (ctrl_cap >= out_len + fspace) {
      for (uint32_t z = flen; z < fspace; z++) cbuf[out_len + z] = 0;
      out_len += fspace;
    } else {
      out_len += flen;
    }
  }
  if (out_ctrl && out_len > 0) {
    if (out_len > ctrl_cap) out_len = ctrl_cap;
    for (uint32_t i = 0; i < out_len; i++) out_ctrl[i] = cbuf[i];
  }
  if (out_ctrllen) *out_ctrllen = out_len;
  if (out_flags) *out_flags = (int32_t)((trunc ? K_MSG_TRUNC : 0) | (ctrunc ? K_MSG_CTRUNC : 0));
  return got;
}

/* SYS_SENDMSG (78).  One-shot: nothing is enqueued unless every fd validates
 * and the queue accepts the whole message (streams may write partially). */
int file_sendmsg(struct process *p, int fd, uint64_t umsg, int flags) {
  struct process *pg = process_group(p);
  int err = 0;
  struct file *f = f1_msg_socket(pg, fd, &err);
  if (!f) return err;

  int ferr = ipc_msg_flags_ok(flags, 0);
  if (ferr != 0) return ferr;

  struct k_msghdr msg;
  if (!fs_copy_in(&msg, umsg, sizeof msg)) return -EFAULT;
  if (msg.name != 0 || msg.namelen != 0) return -EINVAL;

  struct k_iovec iov[K_IPC_MAX_IOV];
  int total = 0;
  int ir = f1_copy_iovs(&msg, iov, &total);
  if (ir != 0) return ir;

  int is_stream = usock_type(f->usock.ptr) == K_UNIX_STREAM;
  int nfds = 0;
  int fds_user[K_IPC_MAX_FDS];
  int has_cred = 0;
  struct k_ucred send_cred = {0, 0, 0};
  if (msg.controllen > 0) {
    if (msg.control == 0) return -EINVAL;
    if (msg.controllen > K_IPC_CTRL_MAX) return -EINVAL;
    /* cp/sys + Gate C2: STREAM/DGRAM/SEQPACKET carry SCM_RIGHTS and/or
       SCM_CREDENTIALS. */
    uint8_t ctrl[K_IPC_CTRL_MAX];
    if (!fs_copy_in(ctrl, msg.control, msg.controllen)) return -EFAULT;
    struct ipc_cmsg_fds parsed;
    int cr = ipc_cmsg_parse(ctrl, (uint32_t)msg.controllen, &parsed);
    if (cr != 0) return cr;
    nfds = parsed.nfds;
    for (int i = 0; i < nfds; i++) fds_user[i] = parsed.fds[i];
    if (parsed.has_cred) {
      extern int linux_ns_getpid(struct process *p) __attribute__((weak));
      extern int linux_ns_resolve_pid(struct process *caller, int vpid)
          __attribute__((weak));
      extern int linux_ns_to_kuid(struct process *p, uint32_t uid,
                                  uint32_t *kuid_out) __attribute__((weak));
      extern int linux_ns_to_kgid(struct process *p, uint32_t gid,
                                  uint32_t *kgid_out) __attribute__((weak));
      extern int linux_ns_in_init_userns(struct process *p)
          __attribute__((weak));
      extern int linux_cred_capable(struct process *p, int cap)
          __attribute__((weak));
      struct k_ucred real;
      usock_capture_current_cred(&real);
      if (parsed.cred.pid < 0) return -EINVAL;
      int in_init_u = !linux_ns_in_init_userns || linux_ns_in_init_userns(p);
      int cap_admin = in_init_u && linux_cred_capable &&
                      linux_cred_capable(p, 21 /* CAP_SYS_ADMIN */);
      int cap_setuid = in_init_u && linux_cred_capable &&
                       linux_cred_capable(p, 7 /* CAP_SETUID */);
      int cap_setgid = in_init_u && linux_cred_capable &&
                       linux_cred_capable(p, 6 /* CAP_SETGID */);
      int my_vpid = linux_ns_getpid ? linux_ns_getpid(p) : real.pid;
      int32_t host_pid = real.pid;
      if (parsed.cred.pid != my_vpid) {
        if (!cap_admin) return -EPERM;
        if (linux_ns_resolve_pid) {
          int rp = linux_ns_resolve_pid(p, parsed.cred.pid);
          host_pid = (rp > 0) ? (int32_t)rp : parsed.cred.pid;
        } else {
          host_pid = parsed.cred.pid;
        }
      }
      uint32_t host_uid = parsed.cred.uid;
      if (linux_ns_to_kuid && linux_ns_to_kuid(p, parsed.cred.uid, &host_uid) != 0)
        return -EPERM;
      if (host_uid != real.uid && !cap_setuid && !cap_admin) return -EPERM;
      uint32_t host_gid = parsed.cred.gid;
      if (linux_ns_to_kgid && linux_ns_to_kgid(p, parsed.cred.gid, &host_gid) != 0)
        return -EPERM;
      if (host_gid != real.gid && !cap_setgid && !cap_admin) return -EPERM;
      send_cred.pid = host_pid;
      send_cred.uid = host_uid;
      send_cred.gid = host_gid;
      has_cred = 1;
    }
  }
  if (!is_stream && total > K_UNIX_MSG_MAX) return -EMSGSIZE;
  /* cp/sys: Linux sends nothing for a zero-length STREAM sendmsg, fds
     included; answer 0 before any reference is taken. */
  if (is_stream && total == 0) return 0;

  /* §4.2 step 1: validate every sender fd, then take message-owned refs.
   * Any failure releases what was already taken and enqueues nothing. */
  int gfds[K_IPC_MAX_FDS];
  int taken = 0;
  for (int i = 0; i < nfds; i++) {
    int ufd = fds_user[i];
    int g2 = -1;
    if (ufd >= 0 && ufd < MAX_OPEN_FDS) g2 = pg->open_fds[ufd];
    if (g2 < 0 || g2 >= MAX_GLOBAL_FILES ||
        fs_msg_ref_gfd(g2) != 0) {
      err = -EBADF;
      goto release;
    }
    gfds[taken++] = g2;
  }

  {
    int nonblock = (flags & K_MSG_DONTWAIT) != 0;
    int r = usock_send_msg_ex(f->usock.ptr, f->usock.end, iov,
                              (int)msg.iovlen, total, gfds, nfds,
                              has_cred ? &send_cred : 0, has_cred, nonblock);
    if (r < 0) {
      err = r;
      goto release; /* not enqueued: refs never transferred */
    }
    return r; /* success: the queued message owns the refs */
  }

release:
  for (int i = 0; i < taken; i++) fs_close_global(gfds[i]);
  return err;
}

/* SYS_RECVMSG (79). */
int file_recvmsg(struct process *p, int fd, uint64_t umsg, int flags) {
  struct process *pg = process_group(p);
  int err = 0;
  struct file *f = f1_msg_socket(pg, fd, &err);
  if (!f) return err;

  int ferr = ipc_msg_flags_ok(flags, 1);
  if (ferr != 0) return ferr;

  struct k_msghdr msg;
  if (!fs_copy_in(&msg, umsg, sizeof msg)) return -EFAULT;
  if (msg.name != 0 || msg.namelen != 0) return -EINVAL;

  struct k_iovec iov[K_IPC_MAX_IOV];
  int cap = 0;
  if (msg.iovlen > 0) {
    int ir = f1_copy_iovs(&msg, iov, &cap);
    if (ir != 0) return ir;
  }

  int peek = (flags & K_MSG_PEEK) != 0;
  int rpeek_flags = (peek ? 1 : 0) | ((flags & K_MSG_TRUNC) ? 2 : 0);
  int want_cred = usock_get_passcred(f->usock.ptr, f->usock.end);

  /* Control buffer: reserve CMSG_SPACE(12) = 32 bytes for SCM_CREDENTIALS
   * first when SO_PASSCRED is enabled, then compute how many whole fds fit in
   * the remaining buffer.  Clamp large caller-provided buffers (e.g. Chrome
   * Mojo ChannelPosix CMSG_SPACE(128*sizeof(int)) = 528 B) to K_IPC_CTRL_MAX
   * rather than rejecting with -EINVAL: Linux treats msg_controllen as a max
   * capacity and writes back the actual emitted cmsg bytes. */
  uint32_t maxfds = 0;
  if (msg.control != 0 && msg.controllen > 0) {
    uint32_t avail_for_fds = (msg.controllen > K_IPC_CTRL_MAX)
                                 ? K_IPC_CTRL_MAX
                                 : (uint32_t)msg.controllen;
    if (want_cred) {
      uint32_t cspace = ipc_cmsg_cred_space();
      avail_for_fds = (avail_for_fds >= cspace) ? (avail_for_fds - cspace) : 0;
    }
    maxfds = ipc_cmsg_fit(avail_for_fds, K_IPC_MAX_FDS);
  }

  int nonblock = (flags & K_MSG_DONTWAIT) != 0;
  int cmsg_cloexec = (flags & K_MSG_CMSG_CLOEXEC) != 0;
  int got = 0, trunc = 0, nfds = 0, ctrunc = 0, got_cred = 0;
  int fds_user[K_IPC_MAX_FDS];
  struct k_ucred recv_cred = {0, 0, 0};
  int r = usock_recv_msg_ex(f->usock.ptr, f->usock.end, iov,
                            (int)msg.iovlen, cap, &got, &trunc, fds_user,
                            (int)maxfds, &nfds, &recv_cred, &got_cred,
                            &ctrunc, nonblock, cmsg_cloexec, rpeek_flags);
  if (r < 0) return r;

  uint32_t out_controllen = 0;
  uint8_t cbuf[K_IPC_CTRL_MAX];
  if (want_cred && got_cred) {
    fs_translate_ucred_for_receiver(p, &recv_cred);
    uint32_t clen = ipc_cmsg_cred_len();
    uint32_t cspace = ipc_cmsg_cred_space();
    if (msg.control != 0 && msg.controllen >= clen) {
      ipc_cmsg_emit_cred(cbuf, &recv_cred);
      if (nfds > 0 || msg.controllen >= cspace) {
        for (uint32_t z = clen; z < cspace; z++) cbuf[z] = 0;
        out_controllen = cspace;
      } else {
        out_controllen = clen;
      }
    } else {
      ctrunc = 1;
    }
  }
  if (nfds > 0) {
    uint32_t flen = ipc_cmsg_emit(cbuf + out_controllen, fds_user, nfds);
    uint32_t fspace = ipc_cmsg_space((uint32_t)nfds);
    if (msg.controllen >= out_controllen + fspace) {
      for (uint32_t z = flen; z < fspace; z++) cbuf[out_controllen + z] = 0;
      out_controllen += fspace;
    } else {
      out_controllen += flen;
    }
  }
  if (out_controllen > 0) {
    if (!fs_copy_out(msg.control, cbuf, out_controllen)) return -EFAULT;
  }

  int32_t mflags = (int32_t)((trunc ? K_MSG_TRUNC : 0) |
                             (ctrunc ? K_MSG_CTRUNC : 0));
  if (!fs_copy_out(umsg + offsetof(struct k_msghdr, flags), &mflags,
                   sizeof mflags))
    return -EFAULT;
  uint64_t ctl64 = (uint64_t)out_controllen;
  if (!fs_copy_out(umsg + offsetof(struct k_msghdr, controllen), &ctl64,
                   sizeof ctl64))
    return -EFAULT;
  return r; /* bytes copied (Linux AF_UNIX returns the copied count) */
}

/* Gate C2: MSG_PEEK on AF_UNIX for recv/recvfrom.  Materializes destination
 * pages before taking usock->lock (matching file_read_user). */
int file_unix_recv_peek(struct process *p, int fd, uint64_t ubuf, int len,
                        int nonblock) {
  if (len < 0) return -EINVAL;
  struct process *pg = process_group(p);
  int err = 0;
  struct file *f = f1_msg_socket(pg, fd, &err);
  if (!f) return err;
  if (len == 0) return 0;
  if (p && p->as && vm_range_ok(p, ubuf, (uint64_t)len, 1) != 0)
    return -EFAULT;
  return usock_recv_peek(f->usock.ptr, f->usock.end, (void *)(uintptr_t)ubuf,
                         len, nonblock);
}

#ifdef KERNEL_MODE_UNIT_TEST
struct usock *file_test_unix_get(struct process *p, int fd, int *end_out) {
  struct process *pg = process_group(p);
  int err = 0;
  struct file *f = f1_msg_socket(pg, fd, &err);
  if (!f) return 0;
  if (end_out) *end_out = f->usock.end;
  return f->usock.ptr;
}
#endif

/* --- IceWM M1 (icewm.md section 4.1): named AF_UNIX stream sockets ------
 * bind/listen/accept4/connect/getsockname/getpeername/shutdown over the
 * unix.c name table.  Kernel-buffer forms first (unit-testable), then the
 * user-pointer wrappers the trap layer calls. */

/* Resolve a socket fd: the unix file, or NULL with *errp = -EBADF (not
 * open), -EOPNOTSUPP (INET socket: these ops are unix-only in 4.1), or
 * -ENOTSOCK (anything else). */
static struct file *f1_unix_file(struct process *pg, int fd, int *errp) {
  if (!pg || fd < 0 || fd >= MAX_OPEN_FDS) { *errp = -EBADF; return 0; }
  int g_fd = pg->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) { *errp = -EBADF; return 0; }
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->type == FILE_TYPE_SOCKET) { *errp = -EOPNOTSUPP; return 0; }
  if (f->type != FILE_TYPE_UNIXSOCK || !f->usock.ptr) {
    *errp = -ENOTSOCK;
    return 0;
  }
  return f;
}

/* GB-308: bind/listen/accept/getsockname must also serve an AF_INET fd.
 * f1_unix_file() rejects FILE_TYPE_SOCKET because its other callers
 * dereference f->usock; this hands back either kind and lets the caller
 * branch on f->type. */
static struct file *f1_any_sock_file(struct process *pg, int fd, int *errp) {
  if (!pg || fd < 0 || fd >= MAX_OPEN_FDS) { *errp = -EBADF; return 0; }
  int g_fd = pg->open_fds[fd];
  if (g_fd < 0 || g_fd >= MAX_GLOBAL_FILES) { *errp = -EBADF; return 0; }
  struct file *f = gfile(g_fd);
  FS_SLOT_CHECK(f);
  if (f->type == FILE_TYPE_SOCKET && f->socket.pcb) return f;
  if (f->type != FILE_TYPE_UNIXSOCK || !f->usock.ptr) {
    *errp = -ENOTSOCK;
    return 0;
  }
  return f;
}

/* Format a sockaddr_in (16 bytes, network order) into the caller's scratch. */
static void f1_inet_format(uint8_t *sa_out, uint32_t ip_host, uint16_t port_host) {
  sa_out[0] = K_AF_INET;
  sa_out[1] = 0;
  sa_out[2] = (uint8_t)((port_host >> 8) & 0xFF);
  sa_out[3] = (uint8_t)(port_host & 0xFF);
  sa_out[4] = (uint8_t)((ip_host >> 24) & 0xFF);
  sa_out[5] = (uint8_t)((ip_host >> 16) & 0xFF);
  sa_out[6] = (uint8_t)((ip_host >> 8) & 0xFF);
  sa_out[7] = (uint8_t)(ip_host & 0xFF);
  for (int i = 8; i < 16; i++) sa_out[i] = 0;
}

int file_bind(struct process *p, int fd, const uint8_t *sa, int salen) {
  struct process *pg = process_group(p);
  int err = 0;
  struct file *f = f1_any_sock_file(pg, fd, &err);
  if (!f) return err;
  if (f->type == FILE_TYPE_SOCKET) {
    /* AF_INET: loopback only.  A bind to any other address is refused rather
     * than silently accepted, because this stack has no NIC-bound listener
     * to back it. */
    if (!sa || salen < 8 || sa[0] != K_AF_INET || sa[1] != 0) return -EINVAL;
    uint32_t ip = ((uint32_t)sa[4] << 24) | ((uint32_t)sa[5] << 16) |
                  ((uint32_t)sa[6] << 8) | (uint32_t)sa[7];
    if (ip != 0u && ip != 0x7F000001u) return -EINVAL;
    return net_socket_bind_lo(f->socket.pcb,
                              (uint16_t)(((int)sa[2] << 8) | sa[3]));
  }
  struct usock_name n;
  int r = usock_name_parse(sa, salen, &n);
  if (r == -EAFNOSUPPORT) return -EINVAL; /* Linux unix_mkname */
  if (r != 0) return r;
  return usock_bind(f->usock.ptr, f->usock.end, &n);
}

void file_usock_set_path_mode(struct process *p, int fd, uint32_t mode) {
  struct process *pg = process_group(p);
  int err = 0;
  struct file *f = f1_any_sock_file(pg, fd, &err);
  if (f && f->type == FILE_TYPE_UNIXSOCK && f->usock.ptr)
    usock_set_path_mode(f->usock.ptr, mode);
}

int file_listen(struct process *p, int fd, int backlog) {
  struct process *pg = process_group(p);
  int err = 0;
  struct file *f = f1_any_sock_file(pg, fd, &err);
  if (!f) return err;
  if (f->type == FILE_TYPE_SOCKET)
    return net_socket_listen_lo(f->socket.pcb, backlog);
  return usock_listen(f->usock.ptr, f->usock.end, backlog);
}

int file_accept(struct process *p, int fd, int flags, uint8_t *sa_out,
                int *salen_out) {
  struct process *pg = process_group(p);
  int err = 0;
  struct file *lf = f1_any_sock_file(pg, fd, &err);
  if (!lf) return err;
  if (flags & ~(K_SOCK_CLOEXEC | K_SOCK_NONBLOCK)) return -EINVAL;

  if (lf->type == FILE_TYPE_SOCKET) {
    /* GB-308: dequeue a loopback connection.  The slot is reserved BEFORE the
     * dequeue, exactly like the AF_UNIX path, so a popped connection can
     * always be installed instead of being lost on ENFILE. */
    struct socket_pcb *sp = 0;
    int r = net_socket_accept_lo(lf->socket.pcb, &sp);
    if (r < 0) return r;                     /* -EAGAIN, or -2 = park */
    if (pg->num_open_fds >= MAX_OPEN_FDS) {
      net_socket_close(sp);
      return -EMFILE;
    }
    struct file *nf = file_alloc();
    if (!nf) {
      net_socket_close(sp);
      return -ENFILE;
    }
    nf->type = FILE_TYPE_SOCKET;
    nf->socket.pcb = sp;
    if (flags & K_SOCK_NONBLOCK) sp->nonblock = 1;
    /* C1-k6: scan + install (+ CLOEXEC) under fdtab_lock */
    int nfd = fd_install_cloexec(pg, nf, (flags & K_SOCK_CLOEXEC) != 0);
    if (nfd < 0) {
      net_socket_close(sp);
      nf->type = FILE_TYPE_EMPTY;
      nf->ref_count = 0;
      return -EMFILE;
    }
    if (sa_out && salen_out) {
      /* The accepted peer is the client that connected to this listener. */
      f1_inet_format(sa_out, 0x7F000001u,
                     sp->remote_port ? sp->remote_port : sp->local_port);
      *salen_out = 16;
    }
    return nfd;
  }
  struct usock *l = lf->usock.ptr;
  if (!usock_is_listening(l)) return -EINVAL;
  if (pg->num_open_fds >= MAX_OPEN_FDS) return -EMFILE;

  /* Reserve the file slot BEFORE dequeuing so a popped connection can
   * always be installed (nothing is lost on ENFILE). */
  struct file *nf = file_alloc();
  if (!nf) return -ENFILE;
  struct usock *c = 0;
  int r = usock_accept(l, lf->usock.end, 0, &c);
  if (r < 0) {
    nf->type = FILE_TYPE_EMPTY;
    nf->ref_count = 0;
    return r; /* -EAGAIN / -EINVAL / -2 (parked) */
  }
  nf->usock.ptr = c;
  nf->usock.end = 1; /* the queue's end-1 reference transfers to this fd */
  nf->type = FILE_TYPE_UNIXSOCK;
  if (flags & K_SOCK_NONBLOCK) usock_set_nonblock(c, 1, 1);
  /* C1-k6: scan + install (+ CLOEXEC) under fdtab_lock */
  int nfd = fd_install_cloexec(pg, nf, (flags & K_SOCK_CLOEXEC) != 0);
  if (nfd < 0) { /* a sibling thread filled the table */
    nf->type = FILE_TYPE_EMPTY;
    nf->ref_count = 0;
    usock_close(c, 1);
    return -EMFILE;
  }

  if (sa_out && salen_out) {
    struct usock_name pn;
    usock_getname(c, 1, 1, &pn); /* the client's bound name, if any */
    *salen_out = usock_name_format(&pn, sa_out);
  }
  return nfd;
}

int file_connect_sa(struct process *p, int fd, const uint8_t *sa, int salen) {
  struct process *pg = process_group(p);
  if (!sa || salen < 2) return -EINVAL;
  uint16_t fam = (uint16_t)(sa[0] | ((uint16_t)sa[1] << 8));
  int err = 0;
  struct file *f = f1_unix_file(pg, fd, &err);
  if (!f) {
    if (err != -EOPNOTSUPP) return err;
    /* INET fd: the POSIX shape over the frozen connect_fd path.  The
     * sockaddr_in fields are already in network order in memory. */
    if (fam != K_AF_INET) return -EAFNOSUPPORT;
    if (salen < 8) return -EINVAL;
    uint16_t port_be = (uint16_t)(sa[2] | ((uint16_t)sa[3] << 8));
    uint32_t ip_be = (uint32_t)sa[4] | ((uint32_t)sa[5] << 8) |
                     ((uint32_t)sa[6] << 16) | ((uint32_t)sa[7] << 24);
    return file_socket_connect(p, fd, ip_be, port_be);
  }
  struct usock_name n;
  int r = usock_name_parse(sa, salen, &n);
  if (r == -EAFNOSUPPORT) return -EINVAL;
  if (r != 0) return r;
  if (n.len == 0) return -EINVAL;
  return usock_connect(f->usock.ptr, f->usock.end, &n, 0);
}

int file_sockname(struct process *p, int fd, int peer, uint8_t *sa_out,
                  int *salen_out) {
  struct process *pg = process_group(p);
  int err = 0;
  struct file *f = f1_any_sock_file(pg, fd, &err);
  if (!f) return err;
  if (f->type == FILE_TYPE_SOCKET) {
    /* Java's ServerSocket.getLocalPort() lands here after bind(port 0).
     *
     * GB-… (TcpProbe): this used to answer 127.0.0.1 as BOTH the local and the
     * peer address of every AF_INET socket.  That was true while the stack was
     * loopback-only; once connect() leaves through the NIC it is a lie, and a
     * load-bearing one: Socket.getInetAddress()/getLocalAddress() feed exactly
     * the code that identifies a peer (TLS hostname verification among it).
     * Answer the pcb's real endpoints -- they are network byte order -- and keep
     * 127.0.0.1 for the in-kernel loopback pair (pcb->peer) and for a socket
     * that is not connected yet (remote_ip 0), which is what callers saw before. */
    struct socket_pcb *pcb = f->socket.pcb;
    int lo = pcb->peer != 0 || pcb->remote_ip == 0 || pcb->remote_ip == 0x7F000001u;
    uint32_t lip, rip;
    if (lo) {
      lip = 0x7F000001u;
      rip = 0x7F000001u;
    } else {
      lip = ntohl(pcb->local_ip ? pcb->local_ip : net_get_ip());
      rip = ntohl(pcb->remote_ip);
    }
    if (peer)
      f1_inet_format(sa_out, rip, pcb->remote_port);
    else
      f1_inet_format(sa_out, lip,
                     pcb->bound_port ? pcb->bound_port : pcb->local_port);
    *salen_out = 16;
    return 0;
  }
  struct usock_name n;
  int r = usock_getname(f->usock.ptr, f->usock.end, peer ? 1 : 0, &n);
  if (r != 0) return r;
  *salen_out = usock_name_format(&n, sa_out);
  return 0;
}

int file_shutdown(struct process *p, int fd, int how) {
  struct process *pg = process_group(p);
  int err = 0;
  struct file *f = f1_unix_file(pg, fd, &err);
  if (!f) return err;
  return usock_shutdown(f->usock.ptr, f->usock.end, how);
}

/* --- user-pointer wrappers ------------------------------------------- */

/* Copy a user sockaddr of salen bytes into a K_UNIX_SUN_LEN scratch. */
static int f1_sa_copy_in(uint8_t *dst, uint64_t usa, int salen) {
  if (salen < 0 || salen > K_UNIX_SUN_LEN) return -EINVAL;
  if (salen > 0 && (!usa || !fs_copy_in(dst, usa, (uint64_t)salen)))
    return -EFAULT;
  return 0;
}

int file_bind_user(struct process *p, int fd, uint64_t usa, int salen) {
  uint8_t sa[K_UNIX_SUN_LEN];
  int r = f1_sa_copy_in(sa, usa, salen);
  if (r != 0) return r;
  return file_bind(p, fd, sa, salen);
}

int file_connect_user(struct process *p, int fd, uint64_t usa, int salen) {
  uint8_t sa[K_UNIX_SUN_LEN];
  /* sockaddr_in callers may pass sizeof(struct sockaddr_storage) (128). */
  if (salen > K_UNIX_SUN_LEN && salen <= 128) {
    uint8_t fam[2];
    if (!usa || !fs_copy_in(fam, usa, 2)) return -EFAULT;
    if (fam[0] == K_AF_INET && fam[1] == 0) salen = 16;
  }
  int r = f1_sa_copy_in(sa, usa, salen);
  if (r != 0) return r;
  return file_connect_sa(p, fd, sa, salen);
}

/* Value-result address out: write min(actual, *ulenp) bytes and the
 * actual length (Linux truncation semantics). */
static int f1_sa_copy_out(uint64_t usa, uint64_t ulenp, const uint8_t *sa,
                          int len) {
  uint32_t cap;
  if (!fs_copy_in(&cap, ulenp, sizeof cap)) return -EFAULT;
  uint32_t n = (uint32_t)len < cap ? (uint32_t)len : cap;
  if (n > 0 && !fs_copy_out(usa, sa, n)) return -EFAULT;
  uint32_t out = (uint32_t)len;
  if (!fs_copy_out(ulenp, &out, sizeof out)) return -EFAULT;
  return 0;
}

/* Validate the value-result pair up front (before any state change). */
static int f1_sa_out_ok(uint64_t usa, uint64_t ulenp) {
  if (!usa) return 0;
  uint32_t cap;
  if (!ulenp || !fs_copy_in(&cap, ulenp, sizeof cap)) return -EFAULT;
  if ((int32_t)cap < 0) return -EINVAL;
  if (cap > 0 && !sys_user_range_ok(usa, cap > K_UNIX_SUN_LEN
                                              ? K_UNIX_SUN_LEN : cap))
    return -EFAULT;
  return 0;
}

int file_accept_user(struct process *p, int fd, uint64_t usa, uint64_t ulenp,
                     int flags) {
  int v = f1_sa_out_ok(usa, ulenp);
  if (v != 0) return v;
  uint8_t sa[K_UNIX_SUN_LEN];
  int salen = 0;
  int r = file_accept(p, fd, flags, usa ? sa : 0, usa ? &salen : 0);
  if (r >= 0 && usa) f1_sa_copy_out(usa, ulenp, sa, salen); /* pre-checked */
  return r;
}

/* C1-k4 (linux_compat_netlink.c): the global file index behind `fd`. */
int fs_fd_gfd(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -1;
  int g = p->open_fds[fd];
  return (g >= 0 && g < MAX_GLOBAL_FILES) ? g : -1;
}

/* C1-k4: the AF_UNIX endpoint a global file holds (NULL otherwise). */
struct usock *fs_gfd_usock(int gfd, int *end) {
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES) return 0;
  struct file *f = gfile(gfd);
  if (f->type != FILE_TYPE_UNIXSOCK) return 0;
  if (end) *end = f->usock.end;
  return f->usock.ptr;
}

/* C1-k4: take `fd` out of the group's table WITHOUT closing its file (the
 * caller now owns that reference and closes it with fs_close_global). */
int fs_detach_fd(struct process *p, int fd) {
  p = process_group(p);
  if (!p || fd < 0 || fd >= MAX_OPEN_FDS) return -1;
  uint64_t fl = spinlock_acquire_irqsave(&proc_lock);
  int g = p->open_fds[fd];
  p->open_fds[fd] = -1;
  fd_cloexec_clear(p->fd_cloexec, fd);
  if (g >= 0 && p->num_open_fds > 0) p->num_open_fds--;
  spinlock_release_irqrestore(&proc_lock, fl);
  return g;
}

int file_sockname_user(struct process *p, int fd, int peer, uint64_t usa,
                       uint64_t ulenp) {
  if (!usa || !ulenp) return -EFAULT;
  int v = f1_sa_out_ok(usa, ulenp);
  if (v != 0) return v;
  uint8_t sa[K_UNIX_SUN_LEN];
  int salen = 0;
  int r = file_sockname(p, fd, peer, sa, &salen);
  if (r != 0) return r;
  return f1_sa_copy_out(usa, ulenp, sa, salen);
}

#ifdef KERNEL_MODE_UNIT_TEST
/* SEC-6 regression hook: expose a slot's type so tests can assert that no
 * allocation path ever strands a slot in UNINIT (or, before this fix, as a
 * fake FAT16 with garbage fields).  Test builds only. */
/* IceWM M1 test hook: the usock behind a unix fd (NULL otherwise). */
struct usock *fs_test_usock(struct process *p, int fd) {
  struct process *pg = process_group(p);
  int err = 0;
  struct file *f = f1_unix_file(pg, fd, &err);
  return f ? f->usock.ptr : 0;
}

int fs_test_slot_type(int gfd) {
  if (gfd < 0 || gfd >= MAX_GLOBAL_FILES) return -1;
  return (int)gfile(gfd)->type;
}
#endif
