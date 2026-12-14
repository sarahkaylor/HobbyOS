#include "unix.h"

extern void *memcpy(void *dest, const void *src, unsigned long n);
#include "fs.h"
#include "vfs.h"
#include "process.h"
#include "lock.h"
#include "errno.h"
#include "frame.h"

/* P4 (docs/browser/p4-ipc-design.md sections 2-4): the AF_UNIX pair object.
 * Blocking is the pipe park model: a reader/writer with nothing to do sets
 * its pid bit in the direction's mask, flips to PROC_STATE_BLOCKED and
 * returns -2; the trap layer rewinds the syscall and the restarted syscall
 * re-checks.  Lock order stays proc_lock -> f->lock -> usock->lock and wake
 * masks are drained strictly after usock->lock is released (the pipe.c:85
 * deadlock class). */
/* Both ends of a socketpair are full-duplex: end e sends into chan[e] and
 * receives from chan[1-e]. */

static struct usock unix_pool[MAX_UNIX_PAIRS];
static spinlock_t unix_pool_lock;
/* IceWM M1: the name namespace + every listener's accept queue.  Order:
 * proc_lock -> unix_name_lock -> usock->lock; never nested with
 * unix_pool_lock or the frame allocator (ring memory is allocated before
 * this lock is taken and freed after it is released). */
static spinlock_t unix_name_lock;
static uint32_t unix_autobind_seq;
static uint64_t g_next_usock_ino = 200000ULL;

uint64_t usock_ino(struct usock *u, int end) {
  if (!u || !u->in_use || end < 0 || end > 1) return 0;
  return __atomic_load_n(&u->sock_ino[end], __ATOMIC_RELAXED);
}

extern spinlock_t proc_lock;

/* Weak credential hook populated by linux_compat_cred.c (@kernel-sandbox).
 * Must match the exact void signature in src/include/linux_compat_cred.h!
 * Defaults to host uid=0, gid=0 when absent while still reporting real pid. */
extern void linux_cred_get_ids(struct process *p, uint32_t *uid_out,
                               uint32_t *gid_out) __attribute__((weak));

void usock_capture_current_cred(struct k_ucred *out) {
  if (!out) return;
  out->pid = 0;
  out->uid = 0;
  out->gid = 0;
  struct process *cur = current_process();
  if (!cur) return;
  struct process *pg = process_group(cur);
  out->pid = pg ? (int32_t)pg->tgid : (int32_t)cur->pid;
  if (linux_cred_get_ids) {
    uint32_t uid = 0, gid = 0;
    linux_cred_get_ids(cur, &uid, &gid);
    out->uid = uid;
    out->gid = gid;
  }
}

static int ucred_eq(const struct k_ucred *a, const struct k_ucred *b) {
  return a->pid == b->pid && a->uid == b->uid && a->gid == b->gid;
}

void unix_init(void) {
  spinlock_init(&unix_pool_lock);
  spinlock_init(&unix_name_lock);
/* PROCESS class: AF_UNIX syscalls only (no IRQ-side user of either). */
  lock_register(&unix_pool_lock, "unix_pool_lock", LOCK_RANK_BACKEND,
                LOCK_CLASS_PROCESS);
  lock_register(&unix_name_lock, "unix_name_lock", LOCK_RANK_BACKEND,
                LOCK_CLASS_PROCESS);
}

/* --- ring memory (lazy 4 KiB pages from frame pool) --------------------- */

#define UNIX_RING_PAGES (K_UNIX_RING / FRAME_SIZE)
_Static_assert(2 * UNIX_RING_PAGES * sizeof(uint8_t *) <= FRAME_SIZE,
               "AF_UNIX ring page directory must fit in one 4 KiB frame");

static uint8_t **unix_ring_alloc(void) {
  uint64_t r = frame_alloc();
  if (!r) return 0;
  uint8_t **dir = (uint8_t **)phys_to_virt(r);
  for (int i = 0; i < 2 * UNIX_RING_PAGES; i++) dir[i] = 0;
  return dir;
}

static void unix_ring_free(uint8_t **dir) {
  if (!dir) return;
  for (int i = 0; i < 2 * UNIX_RING_PAGES; i++) {
    if (dir[i]) frame_free(virt_to_phys(dir[i]));
  }
  frame_free(virt_to_phys(dir));
}

static void usock_attach_rings(struct usock *u, uint8_t **dir) {
  u->ring_dir = dir;
  u->chan[0].ring_pg = dir;
  u->chan[1].ring_pg = dir ? dir + UNIX_RING_PAGES : 0;
}

static int chan_missing_page(const struct usock_chan *c, uint32_t pos,
                             uint32_t len) {
  if (!c->ring_pg) return -1;
  uint32_t rem = len;
  while (rem > 0) {
    uint32_t pg = pos / FRAME_SIZE;
    if (!c->ring_pg[pg]) return (int)pg;
    uint32_t step = FRAME_SIZE - (pos % FRAME_SIZE);
    if (step > rem) step = rem;
    pos = (pos + step) % K_UNIX_RING;
    rem -= step;
  }
  return -1;
}

/* Wakes every pid in the mask.  MUST be called with no spinlock held:
 * process_wakeup() takes proc_lock and the global order is
 * proc_lock -> f->lock -> usock->lock. */
static void drain_wakeup_mask(const void *poll_obj, const struct pid_mask *mask,
                              int do_poll_notify) {
  if (mask) {
    for (int wi = 0; wi < PID_MASK_WORDS; wi++) {
      uint64_t x = mask->w[wi];
      while (x) {
        int pid = (wi << 6) + __builtin_ctzll(x);
        x &= x - 1;
        process_wakeup(pid);
      }
    }
  }
  /* Keyed poll/epoll notification: wakes only waiters interested in poll_obj
   * instead of broadcasting keyless ~0ull to every epoll/poll thread. */
  if (do_poll_notify)
    poll_notify_obj(poll_obj);
}

static struct usock *usock_alloc_common(int type, int connected) {
  /* A connected pair gets a 4 KiB page directory now; data pages are
   * allocated lazily on first write (listeners never allocate rings). */
  uint8_t **rings = 0;
  if (connected) {
    rings = unix_ring_alloc();
    if (!rings) return 0;
  }
  struct k_ucred me;
  usock_capture_current_cred(&me);
  spinlock_acquire(&unix_pool_lock);
  for (int i = 0; i < MAX_UNIX_PAIRS; i++) {
    struct usock *u = &unix_pool[i];
    if (u->in_use) continue;
    u->in_use = 1;
    usock_attach_rings(u, rings);
    u->name[0].len = 0;
    u->name[1].len = 0;
    u->bound = 0;
    u->listening = 0;
    u->shut[0] = u->shut[1] = 0;
    u->backlog = 0;
    u->qhead = u->qcount = 0;
    u->acc_wait = (struct pid_mask){0};
    u->conn_wait = (struct pid_mask){0};
    u->type = type;
    u->connected = connected;
    u->refs[0] = 1;
    u->refs[1] = connected ? 1 : 0;
    u->nonblock[0] = 0;
    u->nonblock[1] = 0;
    u->passcred[0] = 0;
    u->passcred[1] = 0;
    u->so_priority[0] = 0;
    u->so_priority[1] = 0;
    u->rx_gen[0] = u->rx_gen[1] = 0;
    u->tx_gen[0] = u->tx_gen[1] = 0;
    u->tx_full[0] = u->tx_full[1] = 0;
    u->peer_cred[0] = me;
    u->peer_cred[1] = connected ? me : (struct k_ucred){0, ~0u, ~0u};
    u->owner_uid[0] = me.uid;
    u->owner_uid[1] = connected ? me.uid : ~0u;
    u->sock_ino[0] = __atomic_add_fetch(&g_next_usock_ino, 1ULL, __ATOMIC_RELAXED);
    u->sock_ino[1] = connected
        ? __atomic_add_fetch(&g_next_usock_ino, 1ULL, __ATOMIC_RELAXED)
        : 0ULL;
    for (int d = 0; d < 2; d++) {
      struct usock_chan *c = &u->chan[d];
      c->head = c->tail = c->used = 0;
      c->mhead = c->mtail = 0;
      c->mcount = 0;
      c->wpos = c->rpos = 0; /* cp/sys: stream fd records */
      c->rwait = (struct pid_mask){0};
      c->wwait = (struct pid_mask){0};
      for (int m = 0; m < K_UNIX_MSGS; m++) {
        c->msg_nfds[m] = 0;
        c->msg_has_cred[m] = 0;
      }
    }
    spinlock_release(&unix_pool_lock);
    return u;
  }
  spinlock_release(&unix_pool_lock);
  unix_ring_free(rings);
  return 0;
}

struct usock *usock_alloc_pair(int type) { return usock_alloc_common(type, 1); }

struct usock *usock_alloc_single(int type) {
  return usock_alloc_common(type, 0);
}

void usock_reopen(struct usock *u, int end) {
  if (!u || end < 0 || end > 1) return;
  spinlock_acquire(&u->lock);
  if (u->in_use) u->refs[end]++;
  spinlock_release(&u->lock);
}

/* Discard one direction's queue, collecting any owned fds for release after
 * the lock is dropped.  Caller holds u->lock. */
static void drop_chan_queue(struct usock_chan *c, int *fds, int *nfds) {
  uint32_t mi = c->mtail;
  while (mi != c->mhead) {
    for (int i = 0; i < c->msg_nfds[mi] && i < K_UNIX_MAX_FDS; i++) {
      int gfd = c->msg_fds[mi][i];
      if (gfd >= 0 && *nfds < K_UNIX_MSGS * 2 * K_UNIX_MAX_FDS)
        fds[(*nfds)++] = gfd;
    }
    c->msg_nfds[mi] = 0;
    mi = (mi + 1) % K_UNIX_MSGS;
  }
  c->mhead = c->mtail;
  c->mcount = 0;
  c->head = c->tail = c->used = 0;
  c->wpos = c->rpos = 0;
}

/* Release an end's fd ref.  When the ref drops to zero the direction INTO
 * the closed end can never be delivered: its queued messages are discarded
 * (their fds released) and the peer is woken to observe EOF (read side) /
 * EPIPE (write side).  Data already queued FROM the closing end survives for
 * the peer to drain (Linux).  Both refs zero returns the slot to the pool. */
void usock_close(struct usock *u, int end) {
  if (!u || end < 0 || end > 1) return;
  int close_fds[K_UNIX_MSGS * 2 * K_UNIX_MAX_FDS];
  int nclose = 0;
  struct pid_mask wake;
  pid_mask_zero(&wake);
  struct usock *pending[K_UNIX_BACKLOG];
  int npending = 0;
  uint8_t **free_rings = 0;

  /* IceWM M1: a bound / listening end 0 owns namespace state that is
   * guarded by unix_name_lock (taken first: name -> usock order).  The
   * flags are only ever set on an end the caller holds an fd to. */
  int named = (end == 0) && (u->bound || u->listening);
  if (named) spinlock_acquire(&unix_name_lock);

  spinlock_acquire(&u->lock);
  if (!u->in_use || u->refs[end] == 0) {
    spinlock_release(&u->lock);
    if (named) spinlock_release(&unix_name_lock);
    return;
  }
  u->refs[end]--;
  int closed_end = (u->refs[end] == 0);
  if (closed_end) {
    int peer = 1 - end;
    if (named) {
      /* Closing the listener frees the name; pending connections are
       * released below (their clients observe EOF / EPIPE). */
      u->bound = 0;
      if (u->listening) {
        u->listening = 0;
        while (u->qcount > 0) {
          pending[npending++] = u->accq[u->qhead];
          u->qhead = (u->qhead + 1) % K_UNIX_BACKLOG;
          u->qcount--;
        }
        pid_mask_or(&wake, &u->acc_wait);
        pid_mask_or(&wake, &u->conn_wait);
        pid_mask_zero(&u->acc_wait);
        pid_mask_zero(&u->conn_wait);
      }
    }
    /* The direction into the closed end is undeliverable. */
    drop_chan_queue(&u->chan[peer], close_fds, &nclose);
    /* Peer readers of chan[end] observe EOF; peer writers into chan[peer]
     * observe EPIPE. */
    __atomic_fetch_add(&u->rx_gen[peer], 1u, __ATOMIC_RELEASE);
    __atomic_fetch_add(&u->tx_gen[peer], 1u, __ATOMIC_RELEASE);
    pid_mask_or(&wake, &u->chan[end].rwait);
    pid_mask_zero(&u->chan[end].rwait);
    pid_mask_or(&wake, &u->chan[peer].wwait);
    pid_mask_zero(&u->chan[peer].wwait);
    if (u->refs[peer] == 0) {
      /* Both ends gone: nothing can consume the surviving direction. */
      drop_chan_queue(&u->chan[end], close_fds, &nclose);
      pid_mask_zero(&u->chan[end].wwait);
      pid_mask_zero(&u->chan[peer].rwait);
      free_rings = u->ring_dir;
      usock_attach_rings(u, 0);
      u->in_use = 0;
      u->connected = 0;
    }
  }
  spinlock_release(&u->lock);
  if (named) spinlock_release(&unix_name_lock);

  if (closed_end) drain_wakeup_mask(u, &wake, 1);
  for (int i = 0; i < nclose; i++) fs_close_global(close_fds[i]);
  /* Never-accepted connections: drop the queue's end-1 reference. */
  for (int i = 0; i < npending; i++) usock_close(pending[i], 1);
  unix_ring_free(free_rings);
}

int usock_type(struct usock *u) { return u ? u->type : -1; }

int usock_proc_snapshot(int skip, struct usock_proc_entry *out, int cap,
                        int *total_out) {
  if (total_out) *total_out = 0;
  if (!out && cap > 0) return -EINVAL;
  int total = 0;
  int n = 0;
  spinlock_acquire(&unix_name_lock);
  for (int i = 0; i < MAX_UNIX_PAIRS; i++) {
    struct usock *u = &unix_pool[i];
    spinlock_acquire(&u->lock);
    if (u->in_use) {
      for (int e = 0; e < 2; e++) {
        if (u->refs[e] == 0) continue;
        int idx = total++;
        if (idx >= skip && n < cap) {
          struct usock_proc_entry *dst = &out[n++];
          dst->sock_ino = u->sock_ino[e];
          dst->owner_uid = u->owner_uid[e];
          dst->type = u->type;
          dst->listening = (e == 0) ? u->listening : 0;
          dst->connected = (uint8_t)(u->connected ? 1 : 0);
          dst->ref_count = (int)u->refs[e];
          dst->sk_addr = (uint64_t)(uintptr_t)u + (uint64_t)e * 8ULL;
          uint8_t nl = u->name[e].len;
          if (nl > K_UNIX_PATH_MAX) nl = K_UNIX_PATH_MAX;
          dst->name_len = nl;
          for (uint8_t b = 0; b < nl; b++) dst->name_bytes[b] = u->name[e].bytes[b];
        }
      }
    }
    spinlock_release(&u->lock);
  }
  spinlock_release(&unix_name_lock);
  if (total_out) *total_out = total;
  return n;
}

void usock_set_nonblock(struct usock *u, int end, int on) {
  if (!u || end < 0 || end > 1) return;
  spinlock_acquire(&u->lock);
  u->nonblock[end] = on ? 1 : 0;
  spinlock_release(&u->lock);
}

int usock_get_nonblock(struct usock *u, int end) {
  if (!u || end < 0 || end > 1) return 0;
  spinlock_acquire(&u->lock);
  int v = u->nonblock[end];
  spinlock_release(&u->lock);
  return v;
}

void usock_set_passcred(struct usock *u, int end, int on) {
  if (!u || end < 0 || end > 1) return;
  spinlock_acquire(&u->lock);
  u->passcred[end] = on ? 1 : 0;
  spinlock_release(&u->lock);
}

int usock_get_passcred(struct usock *u, int end) {
  if (!u || end < 0 || end > 1) return 0;
  spinlock_acquire(&u->lock);
  int v = u->passcred[end];
  spinlock_release(&u->lock);
  return v;
}

void usock_set_priority(struct usock *u, int end, int prio) {
  if (!u || end < 0 || end > 1) return;
  spinlock_acquire(&u->lock);
  u->so_priority[end] = prio;
  spinlock_release(&u->lock);
}

int usock_get_priority(struct usock *u, int end) {
  if (!u || end < 0 || end > 1) return 0;
  spinlock_acquire(&u->lock);
  int v = u->so_priority[end];
  spinlock_release(&u->lock);
  return v;
}

void usock_get_peercred(struct usock *u, int end, struct k_ucred *out) {
  if (!out) return;
  out->pid = 0;
  out->uid = ~0u;
  out->gid = ~0u;
  if (!u || end < 0 || end > 1) return;
  spinlock_acquire(&u->lock);
  if (u->connected) *out = u->peer_cred[1 - end];
  spinlock_release(&u->lock);
}

int usock_peer_shut_wr(struct usock *u, int end) {
  if (!u || end < 0 || end > 1) return 0;
  spinlock_acquire(&u->lock);
  int peer = 1 - end;
  int r = u->connected && (u->refs[peer] == 0 || (u->shut[peer] & K_UNIX_SHUT_WR) != 0);
  spinlock_release(&u->lock);
  return r;
}

void usock_edge_gen(struct usock *u, int end, uint32_t *rx_gen,
                    uint32_t *tx_gen) {
  if (!u || end < 0 || end > 1) {
    if (rx_gen) *rx_gen = 0;
    if (tx_gen) *tx_gen = 0;
    return;
  }
  if (rx_gen) *rx_gen = __atomic_load_n(&u->rx_gen[end], __ATOMIC_ACQUIRE);
  if (tx_gen) *tx_gen = __atomic_load_n(&u->tx_gen[end], __ATOMIC_ACQUIRE);
}

/* --- shutdown-aware peer state (caller holds u->lock) ------------------- */

/* Reads on `end` hit EOF once the queue is drained: the peer is gone, the
 * peer shut its write side, or this end shut its read side. */
static int usock_rd_eof(const struct usock *u, int end) {
  int peer = 1 - end;
  return u->refs[peer] == 0 || (u->shut[peer] & K_UNIX_SHUT_WR) ||
         (u->shut[end] & K_UNIX_SHUT_RD);
}

/* Writes from `end` fail EPIPE: the peer is gone, this end shut its write
 * side, or the peer shut its read side. */
static int usock_wr_dead(const struct usock *u, int end) {
  int peer = 1 - end;
  return u->refs[peer] == 0 || (u->shut[end] & K_UNIX_SHUT_WR) ||
         (u->shut[peer] & K_UNIX_SHUT_RD);
}

/* --- probing / accounting ---------------------------------------------- */

/* Queue depth.  The ring cursor pair alone cannot distinguish "8 queued"
 * from "empty" (mhead == mtail is the empty state), so the explicit
 * mcount carries fullness: the note's queue depth is exactly K_UNIX_MSGS
 * queued messages per direction.  Caller holds u->lock. */
static int chan_empty(const struct usock *u, const struct usock_chan *c) {
  if (u->type == K_UNIX_STREAM) return c->used == 0;
  return c->mcount == 0;
}

/* Is the write side full?  Caller holds u->lock. */
static int chan_full(const struct usock *u, const struct usock_chan *c) {
  /* cp/sys: a STREAM is also full while its fd-record slots are (K_UNIX_MSGS
     unread fd-carrying sends); a writer then parks like on a full ring. */
  if (u->type == K_UNIX_STREAM)
    return c->used >= K_UNIX_RING || c->mcount >= K_UNIX_MSGS;
  return c->mcount >= K_UNIX_MSGS;
}

void usock_probe_ex(struct usock *u, int end, int *r, int *w, int *e, int *hup,
                    int *rdhup) {
  *r = *w = *e = *hup = 0;
  if (rdhup) *rdhup = 0;
  if (!u) {
    *e = 1;
    return;
  }
  spinlock_acquire(&u->lock);
  if (u->listening) {
    /* IceWM M1: a listener is readable (POLLIN) while connections are
     * pending; never writable, never an error (Linux). */
    *r = u->qcount > 0;
    spinlock_release(&u->lock);
    return;
  }
  if (!u->connected) {
    /* No peer ever attached: every operation fails ENOTCONN. */
    if (end == 1) *w = 1;
    *e = 1;
    spinlock_release(&u->lock);
    return;
  }
  /* Full-duplex: fd `end` reads chan[1-end] (EOF once refs[1-end] hits 0)
   * and writes into chan[end] (EPIPE once the peer is gone).  Both
   * directions of every end must be probed — the socketpair ends are
   * peers, not pipe-style read/write halves. */
  int peer = 1 - end;
  struct usock_chan *rc = &u->chan[1 - end];
  struct usock_chan *wc = &u->chan[end];
  if (!chan_empty(u, rc)) {
    *r = 1;
  } else if (usock_rd_eof(u, end)) {
    *r = 1; /* drained and no more data can arrive: EOF is readable */
    /* POLLHUP once both directions are dead (peer closed, or shut both
     * ways); a half-close (peer SHUT_WR only) is POLLIN alone (Linux). */
    if (usock_wr_dead(u, end)) *hup = 1;
  }
  if (rdhup && (u->refs[peer] == 0 || (u->shut[peer] & K_UNIX_SHUT_WR) != 0))
    *rdhup = 1;
  if (u->refs[peer] == 0) {
    *w = 1;
    *e = 1; /* peer closed: writes fail EPIPE (POLLOUT|POLLERR) */
  } else if (usock_wr_dead(u, end)) {
    *w = 1; /* shut down: a write fails EPIPE immediately (never blocks) */
  } else if (!chan_full(u, wc)) {
    *w = 1;
  }
  spinlock_release(&u->lock);
}

void usock_probe(struct usock *u, int end, int *r, int *w, int *e, int *hup) {
  usock_probe_ex(u, end, r, w, e, hup, 0);
}

int usock_available(struct usock *u, int end) {
  if (!u || end < 0 || end > 1) return -1;
  spinlock_acquire(&u->lock);
  int avail;
  if (u->type == K_UNIX_STREAM) {
    avail = (int)u->chan[1 - end].used;
  } else {
    int total = 0;
    uint32_t mi = u->chan[1 - end].mtail;
    while (mi != u->chan[1 - end].mhead) {
      total += u->chan[1 - end].msg_len[mi];
      mi = (mi + 1) % K_UNIX_MSGS;
    }
    avail = total;
  }
  spinlock_release(&u->lock);
  return avail;
}

/* --- iovec copy helpers (`base` is a user VA the syscall layer has already
 * range-checked).  They copy with memcpy because they are the hot path: a
 * 3.7 MB frame per presented present goes through the stream ring, and a
 * byte-at-a-time loop here measured 33 MB/s (HBHOST [HBT] put_us=90-210 ms
 * for 921 600 px), which alone caps the display at 6-10 fps. */

/* Copy `n` bytes from `src` into the iovec set at iov-relative offset
 * `off`. */
static void iov_store(const struct k_iovec *io, int niov, int off,
                      const uint8_t *src, int n) {
  int k = 0;
  for (int v = 0; v < niov && k < n; v++) {
    uint64_t len = io[v].len;
    if ((uint64_t)off >= len) {
      off -= (int)len;
      continue;
    }
    uint8_t *dst = (uint8_t *)io[v].base + off;
    int take = (int)(len - (uint64_t)off);
    if (take > n - k) take = n - k;
    memcpy(dst, src + k, (unsigned long)take);
    k += take;
    off = 0;
  }
}

/* Copy `n` bytes out of the iovec set at iov-relative offset `off` into
 * `dst`. */
static void iov_load(const struct k_iovec *io, int niov, int off, uint8_t *dst,
                     int n) {
  int k = 0;
  for (int v = 0; v < niov && k < n; v++) {
    uint64_t len = io[v].len;
    if ((uint64_t)off >= len) {
      off -= (int)len;
      continue;
    }
    const uint8_t *src = (const uint8_t *)io[v].base + off;
    int take = (int)(len - (uint64_t)off);
    if (take > n - k) take = n - k;
    /* memcpy, not a byte loop: this is the display transit (a 3.7 MB frame
     * per present) and the pipe path.  The kernel's memcpy is `rep movsb`. */
    memcpy(dst + k, src, (unsigned long)take);
    k += take;
    off = 0;
  }
}

/* --- parking ------------------------------------------------------------ */

/* Park the caller on its direction's mask when the operation cannot proceed.
 * Self-contained: takes/releases u->lock itself and only sets the mask under
 * proc_lock + u->lock (the pipe.c order).  Returns:
 *   -2         caller was parked (propagate: the trap layer restarts it)
 *    1         the state changed while relocking: retry the outer loop
 *   -errno     terminal (ENOTCONN / EPIPE / EOF 0 / ECONNRESET / EAGAIN) */
static int usock_park(struct usock *u, int end, int read_side, int nonblock) {
  struct process *cur = current_process();
  int peer = 1 - end;
  struct usock_chan *c = &u->chan[read_side ? 1 - end : end];

  spinlock_acquire(&u->lock);
  if (!u->connected) {
    spinlock_release(&u->lock);
    return -ENOTCONN;
  }
  if (read_side ? usock_rd_eof(u, end) : usock_wr_dead(u, end)) {
    int dead = read_side ? ((u->type == K_UNIX_DGRAM && u->refs[peer] == 0)
                                ? -ECONNRESET : 0)
                         : -EPIPE;
    spinlock_release(&u->lock);
    return dead;
  }
  if (nonblock || u->nonblock[end]) {
    spinlock_release(&u->lock);
    return -EAGAIN;
  }
  if (read_side ? !chan_empty(u, c) : !chan_full(u, c)) {
    spinlock_release(&u->lock);
    return 1;
  }
  spinlock_release(&u->lock);

  if (!cur) return -EAGAIN; /* no process context: never block */

  uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
  spinlock_acquire(&u->lock);
  int ret;
  if (!u->connected) {
    ret = -ENOTCONN;
  } else if (read_side ? usock_rd_eof(u, end) : usock_wr_dead(u, end)) {
    ret = read_side ? ((u->type == K_UNIX_DGRAM && u->refs[peer] == 0)
                           ? -ECONNRESET : 0)
                    : -EPIPE;
  } else if (u->nonblock[end]) {
    ret = -EAGAIN;
  } else if (read_side ? !chan_empty(u, c) : !chan_full(u, c)) {
    ret = 1;
  } else {
    if (process_park_ok_locked(cur)) { /* C1-k4: never re-park the dead */
      if (read_side)
        pid_mask_set(&c->rwait, cur->pid);
      else
        pid_mask_set(&c->wwait, cur->pid);
      cur->state = PROC_STATE_BLOCKED;
    }
    ret = -2;
  }
  spinlock_release(&u->lock);
  spinlock_release_irqrestore(&proc_lock, pf);
  return ret;
}

/* --- STREAM byte ring --------------------------------------------------- */

static int usock_stream_send(struct usock *u, int end, const struct k_iovec *io,
                             int niov, int total, const int *gfds, int nfds,
                             const struct k_ucred *cred, int has_cred,
                             int nonblock) {
  if (!u || total < 0 || nfds < 0 || nfds > K_UNIX_MAX_FDS) return -EINVAL;
  struct k_ucred scred;
  if (has_cred && cred) scred = *cred;
  else usock_capture_current_cred(&scred);
  while (1) {
    spinlock_acquire(&u->lock);
    if (!u->connected) {
      spinlock_release(&u->lock);
      return -ENOTCONN;
    }
    if (usock_wr_dead(u, end)) {
      spinlock_release(&u->lock);
      return -EPIPE;
    }
    if (total == 0) {
      spinlock_release(&u->lock);
      return 0;
    }
    struct usock_chan *c = &u->chan[end];
    int peer = 1 - end;
    int need_rec = (nfds > 0 || has_cred);
    int want_pass_rec = 0;
    if (!need_rec && u->passcred[peer]) {
      /* Attach a cred record when peer enabled SO_PASSCRED unless the latest
         queued cred-only record already carries identical credentials. */
      if (c->mcount == 0) {
        want_pass_rec = 1;
      } else {
        uint32_t last = (c->mhead + K_UNIX_MSGS - 1) % K_UNIX_MSGS;
        if (c->msg_nfds[last] != 0 || !c->msg_has_cred[last] ||
            !ucred_eq(&c->msg_cred[last], &scred))
          want_pass_rec = 1;
      }
    }
    int i = 0;
    /* cp/sys: an fd-carrying or explicit-cred send needs a free record slot. */
    int room = !(need_rec && c->mcount >= K_UNIX_MSGS);
    if (room && total > 0 && c->used < K_UNIX_RING) {
      uint32_t want = (uint32_t)total;
      uint32_t free_bytes = K_UNIX_RING - c->used;
      if (want > free_bytes) want = free_bytes;
      int mpg = chan_missing_page(c, c->head, want);
      if (mpg >= 0) {
        spinlock_release(&u->lock);
        uint64_t pa = frame_alloc();
        if (!pa) return -ENOMEM;
        spinlock_acquire(&u->lock);
        if (u->in_use && c->ring_pg && !c->ring_pg[mpg]) {
          c->ring_pg[mpg] = (uint8_t *)phys_to_virt(pa);
          pa = 0;
        }
        spinlock_release(&u->lock);
        if (pa) frame_free(pa);
        continue;
      }
    }
    while (room && i < total && c->used < K_UNIX_RING) {
      uint32_t free_bytes = K_UNIX_RING - c->used;
      int take = total - i;
      if ((uint32_t)take > free_bytes) take = (int)free_bytes;
      uint32_t head = c->head;
      uint32_t pg = head / FRAME_SIZE;
      uint32_t pgoff = head % FRAME_SIZE;
      uint32_t contig = FRAME_SIZE - pgoff;
      if ((uint32_t)take > contig) take = (int)contig;
      iov_load(io, niov, i, c->ring_pg[pg] + pgoff, take);
      c->head = (head + (uint32_t)take) % K_UNIX_RING;
      c->used += (uint32_t)take;
      i += take;
    }
    if (i > 0 && (need_rec || (want_pass_rec && c->mcount < K_UNIX_MSGS))) {
      /* The record is anchored at the first byte of this send. */
      uint32_t mi = c->mhead;
      c->spos[mi] = c->wpos;
      c->msg_nfds[mi] = (uint8_t)nfds;
      for (int f = 0; f < nfds; f++) c->msg_fds[mi][f] = (int16_t)gfds[f];
      c->msg_cred[mi] = scred;
      c->msg_has_cred[mi] = 1;
      c->mhead = (mi + 1) % K_UNIX_MSGS;
      c->mcount++;
    }
    c->wpos += (uint32_t)i;
    struct pid_mask wake;
    pid_mask_zero(&wake);
    if (i > 0) {
      __atomic_fetch_add(&u->rx_gen[peer], 1u, __ATOMIC_RELEASE);
      wake = c->rwait;
      pid_mask_zero(&c->rwait);
    } else {
      u->tx_full[end] = 1;
    }
    spinlock_release(&u->lock);
    if (i > 0) drain_wakeup_mask(u, &wake, 1);
    if (i > 0) return i; /* partial writes are legal on a stream */

    int r = usock_park(u, end, 0, nonblock);
    if (r == 1) continue;
    return r;
  }
}

/* cp/sys: gfds_out == NULL is read()/recv(): fds that arrive with the bytes
 * are closed (there is no control buffer), as Linux discards them.
 * Gate C2: peek != 0 copies bytes non-destructively without advancing cursors,
 * without consuming records, and without installing or closing queued fds. */
static int usock_stream_recv(struct usock *u, int end, const struct k_iovec *io,
                             int niov, int cap, int nonblock, int *gfds_out,
                             int maxfds, int *nfds_out,
                             struct k_ucred *cred_out, int *has_cred_out,
                             int *ctrl_trunc, int cmsg_cloexec, int peek) {
  if (!u || cap < 0) return -EINVAL;
  if (nfds_out) *nfds_out = 0;
  if (has_cred_out) *has_cred_out = 0;
  struct process *grp = (!peek && gfds_out) ? process_group(current_process()) : 0;
  int linux_rx = grp && (grp->abi_flags & PROC_FLAG_LINUX_ABI); /* C1-k5 */
  while (1) {
    spinlock_acquire(&u->lock);
    if (!u->connected) {
      spinlock_release(&u->lock);
      return -ENOTCONN;
    }
    if (cap == 0) {
      spinlock_release(&u->lock);
      return 0;
    }
    struct usock_chan *c = &u->chan[1 - end];
    /* Record boundaries: never read across the next record's first byte;
       a read that starts AT a record takes its fds/creds. */
    int limit = cap;
    int rec = -1;
    if (c->mcount > 0 && c->used > 0) {
      uint32_t mi = c->mtail;
      uint32_t d = c->spos[mi] - c->rpos;
      if (d == 0) {
        rec = (int)mi;
        if (c->mcount > 1) {
          uint32_t d2 = c->spos[(mi + 1) % K_UNIX_MSGS] - c->rpos;
          if (d2 > 0 && d2 < (uint32_t)limit) limit = (int)d2;
        }
      } else if (d < (uint32_t)limit) {
        limit = (int)d;
      }
    }
    int rec_fds[K_UNIX_MAX_FDS];
    int rec_n = 0;
    if (!peek && rec >= 0) {
      rec_n = c->msg_nfds[rec];
      int want = rec_n < maxfds ? rec_n : maxfds;
      if (gfds_out && want > 0 && grp && !linux_rx &&
          grp->num_open_fds + want > MAX_OPEN_FDS) {
        spinlock_release(&u->lock);
        return -EMFILE; /* not consumed: the record keeps its refs */
      }
    }
    int i = 0;
    uint32_t cur_tail = c->tail;
    uint32_t rem = c->used;
    while (i < limit && rem > 0) {
      int take = limit - i;
      if ((uint32_t)take > rem) take = (int)rem;
      uint32_t pg = cur_tail / FRAME_SIZE;
      uint32_t pgoff = cur_tail % FRAME_SIZE;
      uint32_t contig = FRAME_SIZE - pgoff;
      if ((uint32_t)take > contig) take = (int)contig;
      iov_store(io, niov, i, c->ring_pg[pg] + pgoff, take);
      cur_tail = (cur_tail + (uint32_t)take) % K_UNIX_RING;
      rem -= (uint32_t)take;
      i += take;
    }
    int got_cred = 0;
    struct k_ucred rcred = {0, 0, 0};
    if (i > 0 && u->passcred[end]) {
      if (rec >= 0 && c->msg_has_cred[rec]) {
        rcred = c->msg_cred[rec];
      } else {
        rcred = u->peer_cred[1 - end];
      }
      got_cred = 1;
    }
    int took_rec = 0;
    int tx_freed = 0;
    int had_wwait = 0;
    struct pid_mask wake;
    if (!peek) {
      int was_full = chan_full(u, c);
      c->tail = cur_tail;
      c->used = rem;
      c->rpos += (uint32_t)i;
      if (i > 0 && rec >= 0) {
        for (int f = 0; f < rec_n && f < K_UNIX_MAX_FDS; f++)
          rec_fds[f] = c->msg_fds[rec][f];
        c->msg_nfds[rec] = 0;
        c->msg_has_cred[rec] = 0;
        c->mtail = ((uint32_t)rec + 1) % K_UNIX_MSGS;
        c->mcount--;
        took_rec = 1;
      }
      if (i > 0) {
        int peer = 1 - end;
        if (u->tx_full[peer] || was_full) {
          u->tx_full[peer] = 0;
          __atomic_fetch_add(&u->tx_gen[peer], 1u, __ATOMIC_RELEASE);
          tx_freed = 1;
        }
        if (!pid_mask_empty(&c->wwait)) {
          wake = c->wwait; /* space (or a record slot) freed */
          pid_mask_zero(&c->wwait);
          had_wwait = 1;
        }
      }
    }
    spinlock_release(&u->lock);
    if (!peek && (tx_freed || had_wwait))
      drain_wakeup_mask(u, had_wwait ? &wake : 0, 1);
    if (got_cred && cred_out && has_cred_out) {
      *cred_out = rcred;
      *has_cred_out = 1;
    }
    if (!peek && took_rec && rec_n > 0) {
      int installed = 0;
      for (int f = 0; f < rec_n; f++) {
        if (gfds_out && grp && f < maxfds) {
          int ufd = fs_msg_install_gfd(grp, rec_fds[f]);
          if (ufd >= 0) {
            if (cmsg_cloexec) fd_cloexec_set(grp->fd_cloexec, ufd);
            gfds_out[installed++] = ufd;
            continue;
          }
          if (ctrl_trunc) *ctrl_trunc = 1; /* C1-k5: table full: dropped */
        } else if (ctrl_trunc) {
          *ctrl_trunc = 1;
        }
        fs_close_global(rec_fds[f]);
      }
      if (nfds_out) *nfds_out = installed;
    }
    if (i > 0) return i;

    /* Empty: usock_park re-checks under the lock and reports EOF (0) or
     * -ECONNRESET (DGRAM) when the sending peer is gone. */
    int r = usock_park(u, end, 1, nonblock);
    if (r == 1) continue;
    return r;
  }
}

/* --- SEQPACKET / DGRAM message queue ------------------------------------ */

static int usock_msg_send(struct usock *u, int end, const struct k_iovec *io,
                          int niov, int total, const int *gfds, int nfds,
                          const struct k_ucred *cred, int has_cred,
                          int nonblock) {
  if (!u || total < 0 || nfds < 0 || nfds > K_UNIX_MAX_FDS) return -EINVAL;
  if (total > K_UNIX_MSG_MAX) return -EMSGSIZE;
  struct k_ucred scred;
  if (has_cred && cred) scred = *cred;
  else usock_capture_current_cred(&scred);
  while (1) {
    spinlock_acquire(&u->lock);
    if (!u->connected) {
      spinlock_release(&u->lock);
      return -ENOTCONN;
    }
    if (usock_wr_dead(u, end)) {
      spinlock_release(&u->lock);
      return -EPIPE;
    }
    struct usock_chan *c = &u->chan[end];
    if (chan_full(u, c) || c->used + (uint32_t)total > K_UNIX_RING) {
      u->tx_full[end] = 1;
      spinlock_release(&u->lock);
      int r = usock_park(u, end, 0, nonblock);
      if (r == 1) continue;
      return r;
    }
    if (total > 0) {
      int mpg = chan_missing_page(c, c->head, (uint32_t)total);
      if (mpg >= 0) {
        spinlock_release(&u->lock);
        uint64_t pa = frame_alloc();
        if (!pa) return -ENOMEM;
        spinlock_acquire(&u->lock);
        if (u->in_use && c->ring_pg && !c->ring_pg[mpg]) {
          c->ring_pg[mpg] = (uint8_t *)phys_to_virt(pa);
          pa = 0;
        }
        spinlock_release(&u->lock);
        if (pa) frame_free(pa);
        continue;
      }
    }
    uint32_t mi = c->mhead;
    int i = 0;
    while (i < total) {
      int take = total - i;
      uint32_t head = c->head;
      uint32_t pg = head / FRAME_SIZE;
      uint32_t pgoff = head % FRAME_SIZE;
      uint32_t contig = FRAME_SIZE - pgoff;
      if ((uint32_t)take > contig) take = (int)contig;
      iov_load(io, niov, i, c->ring_pg[pg] + pgoff, take);
      c->head = (head + (uint32_t)take) % K_UNIX_RING;
      i += take;
    }
    c->used += (uint32_t)total;
    c->msg_len[mi] = (uint16_t)total;
    c->msg_nfds[mi] = (uint8_t)nfds;
    for (int f = 0; f < nfds; f++) c->msg_fds[mi][f] = (int16_t)gfds[f];
    c->msg_cred[mi] = scred;
    c->msg_has_cred[mi] = 1;
    c->mhead = (mi + 1) % K_UNIX_MSGS;
    c->mcount++;
    __atomic_fetch_add(&u->rx_gen[1 - end], 1u, __ATOMIC_RELEASE);
    struct pid_mask wake = c->rwait;
    pid_mask_zero(&c->rwait);
    spinlock_release(&u->lock);
    drain_wakeup_mask(u, &wake, 1);
    return total;
  }
}

static int usock_msg_recv(struct usock *u, int end, const struct k_iovec *io,
                          int niov, int bufcap, int *got, int *trunc,
                          int *gfds_out, int maxfds, int *nfds_out,
                          struct k_ucred *cred_out, int *has_cred_out,
                          int *ctrl_trunc, int nonblock, int cmsg_cloexec,
                          int peek_flags) {
  int peek = (peek_flags & 1) != 0;
  int ret_full = (peek_flags & 2) != 0;
  struct process *grp = process_group(current_process());
  if (has_cred_out) *has_cred_out = 0;
  while (1) {
    spinlock_acquire(&u->lock);
    if (!u->connected) {
      spinlock_release(&u->lock);
      return -ENOTCONN;
    }
    struct usock_chan *c = &u->chan[1 - end];
    if (c->mcount == 0) {
      spinlock_release(&u->lock);
      int r = usock_park(u, end, 1, nonblock);
      if (r == 1) continue;
      return r;
    }
    uint32_t mi = c->mtail;
    int mlen = c->msg_len[mi];
    int nfds = c->msg_nfds[mi];
    int deliver = (!peek && nfds > maxfds) ? maxfds : (!peek ? nfds : 0);
    if (!peek && deliver > 0 && !grp) {
      spinlock_release(&u->lock);
      return -EINVAL; /* no receiver fd table to install into */
    }
    if (!peek && grp && !(grp->abi_flags & PROC_FLAG_LINUX_ABI) &&
        grp->num_open_fds + deliver > MAX_OPEN_FDS) {
      spinlock_release(&u->lock);
      return -EMFILE;
    }
    int copy = mlen < bufcap ? mlen : bufcap;
    if (copy > 0) {
      int done = 0;
      uint32_t cur_tail = c->tail;
      while (done < copy) {
        int take = copy - done;
        uint32_t pg = cur_tail / FRAME_SIZE;
        uint32_t pgoff = cur_tail % FRAME_SIZE;
        uint32_t contig = FRAME_SIZE - pgoff;
        if ((uint32_t)take > contig) take = (int)contig;
        iov_store(io, niov, done, c->ring_pg[pg] + pgoff, take);
        cur_tail = (cur_tail + (uint32_t)take) % K_UNIX_RING;
        done += take;
      }
    }
    int got_cred = 0;
    struct k_ucred rcred = {0, 0, 0};
    if (u->passcred[end]) {
      rcred = c->msg_has_cred[mi] ? c->msg_cred[mi] : u->peer_cred[1 - end];
      got_cred = 1;
    }
    int gdeliver[K_UNIX_MAX_FDS];
    int gexcess[K_UNIX_MAX_FDS];
    int nexcess = 0;
    int tx_freed = 0;
    int had_wwait = 0;
    struct pid_mask wake;
    if (!peek) {
      int was_full = chan_full(u, c);
      /* Always advance by full mlen so truncated tails do not corrupt the
         next queued datagram/seqpacket message. */
      c->tail = (c->tail + (uint32_t)mlen) % K_UNIX_RING;
      c->used -= (uint32_t)mlen;
      for (int f = 0; f < deliver; f++) gdeliver[f] = c->msg_fds[mi][f];
      for (int f = deliver; f < nfds; f++) gexcess[nexcess++] = c->msg_fds[mi][f];
      c->msg_nfds[mi] = 0;
      c->msg_has_cred[mi] = 0;
      c->mtail = (mi + 1) % K_UNIX_MSGS;
      c->mcount--;
      if (was_full || u->tx_full[1 - end]) {
        u->tx_full[1 - end] = 0;
        __atomic_fetch_add(&u->tx_gen[1 - end], 1u, __ATOMIC_RELEASE);
        tx_freed = 1;
      }
      if (!pid_mask_empty(&c->wwait)) {
        wake = c->wwait;
        pid_mask_zero(&c->wwait);
        had_wwait = 1;
      }
    }
    spinlock_release(&u->lock);
    if (!peek && (tx_freed || had_wwait))
      drain_wakeup_mask(u, had_wwait ? &wake : 0, 1);

    if (got_cred && cred_out && has_cred_out) {
      *cred_out = rcred;
      *has_cred_out = 1;
    }
    if (!peek) {
      int installed = 0;
      for (int f = 0; f < deliver; f++) {
        int ufd = fs_msg_install_gfd(grp, gdeliver[f]);
        if (ufd < 0) {
          fs_close_global(gdeliver[f]);
          if (ctrl_trunc) *ctrl_trunc = 1;
          continue;
        }
        if (cmsg_cloexec) fd_cloexec_set(grp->fd_cloexec, ufd);
        gfds_out[installed++] = ufd;
      }
      if (nfds_out) *nfds_out = installed;
      if (nexcess > 0) {
        if (ctrl_trunc) *ctrl_trunc = 1;
        for (int f = 0; f < nexcess; f++) fs_close_global(gexcess[f]);
      }
    } else if (nfds_out) {
      *nfds_out = 0;
    }
    if (mlen > copy) *trunc = 1;
    *got = copy;
    return ret_full ? mlen : copy;
  }
}

/* --- public wrappers ---------------------------------------------------- */

/* write(): STREAM appends to the byte ring; SEQPACKET/DGRAM frame exactly one
 * message per call (§2.3: whole-or-nothing, > K_UNIX_MSG_MAX -> -EMSGSIZE). */
int usock_send(struct usock *u, int end, const void *buf, int n, int nonblock) {
  if (!u) return -EINVAL;
  struct k_iovec io;
  io.base = (uint64_t)buf;
  io.len = (uint64_t)(n > 0 ? n : 0);
  if (u->type == K_UNIX_STREAM)
    return usock_stream_send(u, end, &io, 1, n, 0, 0, 0, 0, nonblock);
  return usock_msg_send(u, end, &io, 1, n, 0, 0, 0, 0, nonblock);
}

/* read(): STREAM coalesces from the ring; SEQPACKET/DGRAM return exactly one
 * message, discarding any tail beyond the buffer (§2.3).  A message carrying
 * fds is drained with the calls closed (read() has no cmsg out-parameter). */
int usock_recv(struct usock *u, int end, void *buf, int n, int nonblock) {
  if (!u) return -EINVAL;
  struct k_iovec io;
  io.base = (uint64_t)buf;
  io.len = (uint64_t)(n > 0 ? n : 0);
  if (u->type == K_UNIX_STREAM)
    return usock_stream_recv(u, end, &io, 1, n, nonblock, 0, 0, 0, 0, 0, 0, 0, 0);
  int got = 0, trunc = 0, nfds = 0, ctrunc = 0;
  int r = usock_msg_recv(u, end, &io, 1, n, &got, &trunc, 0, 0, &nfds,
                         0, 0, &ctrunc, nonblock, 0, 0);
  return r < 0 ? r : got;
}

int usock_recv_peek(struct usock *u, int end, void *buf, int n, int nonblock) {
  if (!u) return -EINVAL;
  struct k_iovec io;
  io.base = (uint64_t)buf;
  io.len = (uint64_t)(n > 0 ? n : 0);
  if (u->type == K_UNIX_STREAM)
    return usock_stream_recv(u, end, &io, 1, n, nonblock, 0, 0, 0, 0, 0, 0, 0, 1);
  int got = 0, trunc = 0, nfds = 0, ctrunc = 0;
  int r = usock_msg_recv(u, end, &io, 1, n, &got, &trunc, 0, 0, &nfds,
                         0, 0, &ctrunc, nonblock, 0, 1);
  return r < 0 ? r : got;
}

int usock_send_msg_ex(struct usock *u, int end, const struct k_iovec *io,
                      int niov, int total, const int *gfds, int nfds,
                      const struct k_ucred *cred, int has_cred, int nonblock) {
  if (!u) return -EINVAL;
  if (u->type == K_UNIX_STREAM)
    return usock_stream_send(u, end, io, niov, total, gfds, nfds, cred,
                             has_cred, nonblock);
  return usock_msg_send(u, end, io, niov, total, gfds, nfds, cred, has_cred,
                        nonblock);
}

int usock_send_msg(struct usock *u, int end, const struct k_iovec *io,
                   int niov, int total, const int *gfds, int nfds,
                   int nonblock) {
  return usock_send_msg_ex(u, end, io, niov, total, gfds, nfds, 0, 0, nonblock);
}

int usock_recv_msg_ex(struct usock *u, int end, const struct k_iovec *io,
                      int niov, int bufcap, int *got, int *trunc,
                      int *gfds_out, int maxfds, int *nfds_out,
                      struct k_ucred *cred_out, int *has_cred_out,
                      int *ctrl_trunc, int nonblock, int cmsg_cloexec,
                      int peek) {
  *got = 0;
  *trunc = 0;
  *nfds_out = 0;
  *ctrl_trunc = 0;
  if (has_cred_out) *has_cred_out = 0;
  if (!u) return -EINVAL;
  if (u->type == K_UNIX_STREAM) {
    int r = usock_stream_recv(u, end, io, niov, bufcap, nonblock, gfds_out,
                              maxfds, nfds_out, cred_out, has_cred_out,
                              ctrl_trunc, cmsg_cloexec, (peek & 1) != 0);
    if (r > 0) *got = r;
    return r;
  }
  return usock_msg_recv(u, end, io, niov, bufcap, got, trunc, gfds_out,
                        maxfds, nfds_out, cred_out, has_cred_out, ctrl_trunc,
                        nonblock, cmsg_cloexec, peek);
}

int usock_recv_msg(struct usock *u, int end, const struct k_iovec *io,
                   int niov, int bufcap, int *got, int *trunc,
                   int *gfds_out, int maxfds, int *nfds_out, int *ctrl_trunc,
                   int nonblock, int cmsg_cloexec) {
  return usock_recv_msg_ex(u, end, io, niov, bufcap, got, trunc, gfds_out,
                           maxfds, nfds_out, 0, 0, ctrl_trunc, nonblock,
                           cmsg_cloexec, 0);
}

/* --- IceWM M1 (icewm.md section 4.1): named AF_UNIX stream sockets ------
 *
 * The namespace is the pool itself: an end-0 endpoint with `bound` set owns
 * name[0].  Path names ("/tmp/.X11-unix/X0") and abstract names
 * ("\0/tmp/.X11-unix/X0") are distinct keys; nothing touches the
 * filesystem (FAT16 has no socket inodes), so unlink() of a socket path is
 * the caller's harmless no-op and closing the bound end frees the name.
 *
 * connect() completes immediately when the listener's queue has room
 * (Linux AF_UNIX): the connecting endpoint becomes end 0 of a connected
 * pair whose end-1 reference is held by the accept queue until accept()
 * hands it out as a fresh fd.  Blocking accept/connect park on the
 * listener's acc_wait/conn_wait pid masks with the pipe discipline: the
 * mask bit and PROC_STATE_BLOCKED are set under proc_lock + the lock that
 * guards the condition; wakes are drained after every lock is dropped. */

static int usock_name_eq(const struct usock_name *a,
                         const struct usock_name *b) {
  if (a->len != b->len) return 0;
  for (int i = 0; i < a->len; i++)
    if (a->bytes[i] != b->bytes[i]) return 0;
  return 1;
}

static void usock_name_copy(struct usock_name *dst,
                            const struct usock_name *src) {
  dst->len = src->len;
  for (int i = 0; i < src->len; i++) dst->bytes[i] = src->bytes[i];
}

int usock_name_parse(const uint8_t *sa, int salen, struct usock_name *out) {
  out->len = 0;
  if (!sa || salen < 2 || salen > K_UNIX_SUN_LEN) return -EINVAL;
  /* sun_family is a host-order u16; byte-wise so no unaligned load. */
  uint16_t fam = (uint16_t)(sa[0] | ((uint16_t)sa[1] << 8));
  if (fam != K_AF_UNIX) return -EAFNOSUPPORT;
  int plen = salen - 2;
  if (plen == 0) return 0; /* unnamed: autobind (bind) / EINVAL (connect) */
  const uint8_t *path = sa + 2;
  if (path[0] == 0) {
    /* Abstract: every byte is significant, leading NUL included. */
    for (int i = 0; i < plen; i++) out->bytes[i] = path[i];
    out->len = (uint8_t)plen;
    return 0;
  }
  int n = 0;
  while (n < plen && path[n] != 0) n++;
  for (int i = 0; i < n; i++) out->bytes[i] = path[i];
  out->len = (uint8_t)n;
  return 0;
}

int usock_name_format(const struct usock_name *n, uint8_t *sa) {
  sa[0] = (uint8_t)(K_AF_UNIX & 0xFF);
  sa[1] = (uint8_t)(K_AF_UNIX >> 8);
  for (int i = 0; i < n->len; i++) sa[2 + i] = n->bytes[i];
  if (n->len == 0) return 2;
  if (n->bytes[0] == 0) return 2 + n->len; /* abstract: exact length */
  if (n->len < K_UNIX_PATH_MAX) {
    sa[2 + n->len] = 0;
    return 2 + n->len + 1; /* path: Linux counts the terminating NUL */
  }
  return 2 + n->len;
}

/* Caller holds unix_name_lock. */
static struct usock *usock_name_lookup(const struct usock_name *n) {
  for (int i = 0; i < MAX_UNIX_PAIRS; i++) {
    struct usock *c = &unix_pool[i];
    if (c->in_use && c->bound && usock_name_eq(&c->name[0], n)) return c;
  }
  return 0;
}

static const char unix_hex[] = "0123456789abcdef";

extern uint64_t hb_clock_realtime_ms(void);

static int64_t usock_now_sec(void) {
  return (int64_t)(hb_clock_realtime_ms() / 1000ull);
}

int usock_bind(struct usock *u, int end, const struct usock_name *n) {
  if (!u || !n) return -EINVAL;
  struct k_ucred bcred;
  usock_capture_current_cred(&bcred);
  int64_t now = usock_now_sec();
  spinlock_acquire(&unix_name_lock);
  if (end != 0 || u->connected || u->bound || u->listening) {
    spinlock_release(&unix_name_lock);
    return -EINVAL; /* Linux: already bound / not a fresh endpoint */
  }
  struct usock_name nm;
  if (n->len == 0) {
    /* Autobind (Linux): "\0" + 5 hex digits, unique in the namespace. */
    int ok = 0;
    for (int tries = 0; tries < 0x100000 && !ok; tries++) {
      uint32_t v = (unix_autobind_seq++) & 0xFFFFF;
      nm.len = 6;
      nm.bytes[0] = 0;
      for (int d = 0; d < 5; d++)
        nm.bytes[1 + d] = (uint8_t)unix_hex[(v >> (4 * (4 - d))) & 0xF];
      ok = usock_name_lookup(&nm) == 0;
    }
    if (!ok) {
      spinlock_release(&unix_name_lock);
      return -EADDRINUSE;
    }
  } else {
    usock_name_copy(&nm, n);
    if (usock_name_lookup(&nm)) {
      spinlock_release(&unix_name_lock);
      return -EADDRINUSE;
    }
  }
  usock_name_copy(&u->name[0], &nm);
  u->sock_mode = 0777u;
  u->sock_uid = bcred.uid;
  u->sock_gid = bcred.gid;
  u->sock_atime = u->sock_mtime = u->sock_ctime = now;
  u->bound = 1;
  spinlock_release(&unix_name_lock);
  return 0;
}

/* Caller holds unix_name_lock. Matches live bound pathname sockets only. */
static struct usock *usock_path_find_locked(const char *abs_path,
                                            int *idx_out) {
  if (!abs_path || abs_path[0] != '/') return 0;
  int len = 0;
  while (abs_path[len] && len <= K_UNIX_PATH_MAX) len++;
  if (len <= 0 || len > K_UNIX_PATH_MAX) return 0;
  for (int i = 0; i < MAX_UNIX_PAIRS; i++) {
    struct usock *c = &unix_pool[i];
    if (!c->in_use || !c->bound) continue;
    if ((int)c->name[0].len != len || c->name[0].bytes[0] == 0) continue;
    int eq = 1;
    for (int k = 0; k < len; k++) {
      if (c->name[0].bytes[k] != (uint8_t)abs_path[k]) {
        eq = 0;
        break;
      }
    }
    if (eq) {
      if (idx_out) *idx_out = i;
      return c;
    }
  }
  return 0;
}

void usock_set_path_mode(struct usock *u, uint32_t mode) {
  if (!u) return;
  spinlock_acquire(&unix_name_lock);
  if (u->in_use && u->bound) u->sock_mode = (uint16_t)(mode & 07777u);
  spinlock_release(&unix_name_lock);
}

int usock_path_stat(const char *abs_path, struct k_stat *st) {
  if (!abs_path || abs_path[0] != '/' || !st) return 0;
  spinlock_acquire(&unix_name_lock);
  int idx = 0;
  struct usock *c = usock_path_find_locked(abs_path, &idx);
  if (!c) {
    spinlock_release(&unix_name_lock);
    return 0;
  }
  st->st_dev = K_DEV_SOCK;
  st->st_ino = 0x10000ull + (uint64_t)idx;
  st->st_mode = K_S_IFSOCK | (uint32_t)(c->sock_mode & 07777u);
  st->st_nlink = 1;
  st->st_uid = c->sock_uid;
  st->st_gid = c->sock_gid;
  st->st_rdev = 0;
  st->st_size = 0;
  st->st_blksize = 4096;
  st->st_blocks = 0;
  st->st_atime = c->sock_atime;
  st->st_mtime = c->sock_mtime;
  st->st_ctime = c->sock_ctime;
  spinlock_release(&unix_name_lock);
  return 1;
}

int usock_path_setattr(const char *abs_path, const struct vfs_setattr *sa) {
  if (!abs_path || abs_path[0] != '/' || !sa) return -ENOENT;
  /* Gather caller creds/caps BEFORE unix_name_lock (rank 40 < g_cred_lock 66). */
  extern int linux_cred_capable(struct process *p, int cap)
      __attribute__((weak));
  struct process *cur = current_process();
  uint32_t euid = 0, egid = 0;
  int has_cred = 0;
  if (cur && (cur->abi_flags & PROC_FLAG_LINUX_ABI) && linux_cred_get_ids) {
    linux_cred_get_ids(cur, &euid, &egid);
    has_cred = 1;
  }
  int cap_fowner = !has_cred || !linux_cred_capable ||
                   linux_cred_capable(cur, 3 /* CAP_FOWNER */);
  int cap_chown = !has_cred || !linux_cred_capable ||
                  linux_cred_capable(cur, 0 /* CAP_CHOWN */);
  int64_t now = usock_now_sec();

  spinlock_acquire(&unix_name_lock);
  struct usock *c = usock_path_find_locked(abs_path, 0);
  if (!c) {
    spinlock_release(&unix_name_lock);
    return -ENOENT;
  }
  if ((sa->valid & (VFS_SA_UID | VFS_SA_GID)) && !cap_chown) {
    if (((sa->valid & VFS_SA_UID) && sa->uid != c->sock_uid) ||
        ((sa->valid & VFS_SA_GID) && sa->gid != c->sock_gid &&
         sa->gid != egid)) {
      spinlock_release(&unix_name_lock);
      return -EPERM;
    }
  }
  if ((sa->valid & (VFS_SA_MODE | VFS_SA_ATIME | VFS_SA_MTIME |
                    VFS_SA_ATIME_NOW | VFS_SA_MTIME_NOW)) &&
      has_cred && euid != c->sock_uid && !cap_fowner) {
    spinlock_release(&unix_name_lock);
    return -EPERM;
  }
  if (sa->valid & VFS_SA_MODE) c->sock_mode = (uint16_t)(sa->mode & 07777u);
  if (sa->valid & VFS_SA_UID) c->sock_uid = sa->uid;
  if (sa->valid & VFS_SA_GID) c->sock_gid = sa->gid;
  if (sa->valid & VFS_SA_ATIME_NOW) c->sock_atime = now;
  else if (sa->valid & VFS_SA_ATIME) c->sock_atime = sa->atime_sec;
  if (sa->valid & VFS_SA_MTIME_NOW) c->sock_mtime = now;
  else if (sa->valid & VFS_SA_MTIME) c->sock_mtime = sa->mtime_sec;
  c->sock_ctime = now;
  spinlock_release(&unix_name_lock);
  vfs_notify_event(abs_path, VFS_EV_ATTRIB, 0);
  return 0;
}

int usock_path_unlink(const char *abs_path) {
  if (!abs_path || abs_path[0] != '/') return 0;
  spinlock_acquire(&unix_name_lock);
  struct usock *c = usock_path_find_locked(abs_path, 0);
  if (!c) {
    spinlock_release(&unix_name_lock);
    return 0;
  }
  c->bound = 0;
  spinlock_release(&unix_name_lock);
  return 1;
}

int usock_listen(struct usock *u, int end, int backlog) {
  if (!u) return -EINVAL;
  if (u->type == K_UNIX_DGRAM) return -EOPNOTSUPP;
  if (end != 0 || u->connected) return -EINVAL;
  if (!u->bound) {
    struct usock_name none;
    none.len = 0;
    int r = usock_bind(u, end, &none); /* Linux autobinds a listener */
    if (r != 0 && r != -EINVAL) return r;
  }
  spinlock_acquire(&unix_name_lock);
  if (u->connected || !u->bound) {
    spinlock_release(&unix_name_lock);
    return -EINVAL;
  }
  /* Linux admits backlog + 1 pending connections. */
  if (backlog < 0) backlog = 0;
  if (backlog > K_UNIX_BACKLOG - 1) backlog = K_UNIX_BACKLOG - 1;
  struct k_ucred lcred;
  usock_capture_current_cred(&lcred);
  spinlock_acquire(&u->lock);
  u->backlog = backlog + 1;
  u->listening = 1;
  u->peer_cred[0] = lcred;
  spinlock_release(&u->lock);
  struct pid_mask wake = u->conn_wait; /* a grown queue may admit parked peers */
  pid_mask_zero(&u->conn_wait);
  spinlock_release(&unix_name_lock);
  drain_wakeup_mask(u, &wake, 1);
  return 0;
}

int usock_is_listening(struct usock *u) { return u ? u->listening : 0; }

/* Park the current process on *mask under proc_lock + unix_name_lock
 * after `recheck` (evaluated with both held) still says "wait".  Returns
 * -2 parked, 1 retry (state changed), -EAGAIN without a process. */
static int usock_name_park(struct pid_mask *mask,
                           int (*still_wait)(struct usock *, void *),
                           struct usock *l, void *arg) {
  struct process *cur = current_process();
  if (!cur) return -EAGAIN;
  uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
  spinlock_acquire(&unix_name_lock);
  int ret;
  if (still_wait(l, arg)) {
    if (process_park_ok_locked(cur)) { /* C1-k4: never re-park the dead */
      pid_mask_set(mask, cur->pid);
      cur->state = PROC_STATE_BLOCKED;
    }
    ret = -2;
  } else {
    ret = 1;
  }
  spinlock_release(&unix_name_lock);
  spinlock_release_irqrestore(&proc_lock, pf);
  return ret;
}

/* connect() still has to wait: the named listener exists, is listening,
 * and its queue is full.  Caller holds unix_name_lock. */
static int connect_still_full(struct usock *unused, void *arg) {
  (void)unused;
  const struct usock_name *n = (const struct usock_name *)arg;
  struct usock *l = usock_name_lookup(n);
  return l && l->listening && (int)l->qcount >= l->backlog;
}

static int accept_still_empty(struct usock *l, void *arg) {
  (void)arg;
  return l->in_use && l->listening && l->qcount == 0;
}

int usock_connect(struct usock *u, int end, const struct usock_name *n,
                  int nonblock) {
  if (!u || !n) return -EINVAL;
  if (n->len == 0) return -EINVAL;
  if (u->type == K_UNIX_DGRAM) return -EOPNOTSUPP; /* not in scope (4.1) */
  if (u->listening) return -EINVAL;
  if (end != 0 || u->connected) return -EISCONN;

  /* Ring directory first, outside every lock (single 4 KiB frame). */
  if (!u->ring_dir) {
    uint8_t **rings = unix_ring_alloc();
    if (!rings) return -ENOBUFS;
    spinlock_acquire(&u->lock);
    int raced = u->ring_dir != 0;
    if (!raced) usock_attach_rings(u, rings);
    spinlock_release(&u->lock);
    if (raced) unix_ring_free(rings);
  }

  for (;;) {
    spinlock_acquire(&unix_name_lock);
    if (u->connected) {
      spinlock_release(&unix_name_lock);
      return -EISCONN; /* another thread won the race */
    }
    struct usock *l = usock_name_lookup(n);
    if (!l) {
      spinlock_release(&unix_name_lock);
      /* Linux: a missing path is ENOENT; a missing abstract name is
       * ECONNREFUSED. */
      return n->bytes[0] == 0 ? -ECONNREFUSED : -ENOENT;
    }
    if (l == u || !l->listening) {
      spinlock_release(&unix_name_lock);
      return -ECONNREFUSED;
    }
    if (l->type != u->type) {
      spinlock_release(&unix_name_lock);
      return -EPROTOTYPE;
    }
    if ((int)l->qcount >= l->backlog) {
      int nb = nonblock || u->nonblock[end];
      spinlock_release(&unix_name_lock);
      if (nb) return -EAGAIN;
      int r = usock_name_park(&l->conn_wait, connect_still_full, 0,
                              (void *)n);
      if (r == 1) continue;
      return r;
    }
    /* Admit: the pair is connected now; the queue holds end 1's ref. */
    struct k_ucred cli_cred;
    usock_capture_current_cred(&cli_cred);
    spinlock_acquire(&u->lock);
    u->connected = 1;
    u->refs[1] = 1;
    usock_name_copy(&u->name[1], &l->name[0]);
    u->shut[0] = u->shut[1] = 0;
    u->peer_cred[0] = cli_cred;
    u->peer_cred[1] = l->peer_cred[0];
    u->owner_uid[1] = l->owner_uid[0];
    u->sock_ino[1] = __atomic_add_fetch(&g_next_usock_ino, 1ULL, __ATOMIC_RELAXED);
    u->passcred[1] = l->passcred[0];
    spinlock_release(&u->lock);
    uint32_t slot = (l->qhead + l->qcount) % K_UNIX_BACKLOG;
    l->accq[slot] = u;
    l->qcount++;
    __atomic_fetch_add(&l->rx_gen[0], 1u, __ATOMIC_RELEASE);
    struct pid_mask wake = l->acc_wait;
    pid_mask_zero(&l->acc_wait);
    spinlock_release(&unix_name_lock);
    drain_wakeup_mask(l, &wake, 1);
    return 0;
  }
}

int usock_accept(struct usock *l, int end, int nonblock, struct usock **out) {
  if (!l || !out) return -EINVAL;
  *out = 0;
  if (end != 0) return -EINVAL;
  for (;;) {
    spinlock_acquire(&unix_name_lock);
    if (!l->listening) {
      spinlock_release(&unix_name_lock);
      return -EINVAL;
    }
    if (l->qcount > 0) {
      struct usock *c = l->accq[l->qhead];
      l->accq[l->qhead] = 0;
      l->qhead = (l->qhead + 1) % K_UNIX_BACKLOG;
      l->qcount--;
      struct pid_mask wake = l->conn_wait; /* room for a parked connect() */
      pid_mask_zero(&l->conn_wait);
      spinlock_release(&unix_name_lock);
      if (!pid_mask_empty(&wake)) drain_wakeup_mask(l, &wake, 0);
      struct k_ucred acc_cred;
      usock_capture_current_cred(&acc_cred);
      spinlock_acquire(&c->lock);
      c->owner_uid[1] = acc_cred.uid;
      spinlock_release(&c->lock);
      *out = c;
      return 0;
    }
    int nb = nonblock || l->nonblock[end];
    spinlock_release(&unix_name_lock);
    if (nb) return -EAGAIN;
    int r = usock_name_park(&l->acc_wait, accept_still_empty, l, 0);
    if (r == 1) continue;
    return r;
  }
}

int usock_getname(struct usock *u, int end, int peer, struct usock_name *out) {
  out->len = 0;
  if (!u || end < 0 || end > 1) return -EINVAL;
  spinlock_acquire(&unix_name_lock);
  spinlock_acquire(&u->lock);
  int r = 0;
  if (!peer) {
    usock_name_copy(out, &u->name[end]);
  } else if (!u->connected) {
    r = -ENOTCONN;
  } else {
    usock_name_copy(out, &u->name[1 - end]);
  }
  spinlock_release(&u->lock);
  spinlock_release(&unix_name_lock);
  return r;
}

int usock_shutdown(struct usock *u, int end, int how) {
  if (!u || end < 0 || end > 1) return -EINVAL;
  if (how < 0 || how > 2) return -EINVAL;
  uint8_t bits = (how == 0)   ? K_UNIX_SHUT_RD
                 : (how == 1) ? K_UNIX_SHUT_WR
                              : (K_UNIX_SHUT_RD | K_UNIX_SHUT_WR);
  spinlock_acquire(&u->lock);
  if (!u->connected) {
    spinlock_release(&u->lock);
    return -ENOTCONN;
  }
  u->shut[end] |= bits;
  if (bits & K_UNIX_SHUT_WR)
    __atomic_fetch_add(&u->rx_gen[1 - end], 1u, __ATOMIC_RELEASE);
  if (bits & K_UNIX_SHUT_RD)
    __atomic_fetch_add(&u->tx_gen[1 - end], 1u, __ATOMIC_RELEASE);
  /* Everyone parked on either direction re-checks (EOF / EPIPE now). */
  struct pid_mask wake;
  pid_mask_zero(&wake);
  for (int d = 0; d < 2; d++) {
    pid_mask_or(&wake, &u->chan[d].rwait);
    pid_mask_or(&wake, &u->chan[d].wwait);
    pid_mask_zero(&u->chan[d].rwait);
    pid_mask_zero(&u->chan[d].wwait);
  }
  spinlock_release(&u->lock);
  drain_wakeup_mask(u, &wake, 1);
  return 0;
}

#ifdef KERNEL_MODE_UNIT_TEST
/* Test hook: live pool entries (leak checks in unix_test.c). */
int usock_test_live(void) {
  int n = 0;
  for (int i = 0; i < MAX_UNIX_PAIRS; i++) n += unix_pool[i].in_use ? 1 : 0;
  return n;
}
#endif
