#ifndef UNIX_H
#define UNIX_H

#include <stdint.h>
#include "lock.h"
#include "ipc_proto.h"
#include "pidmask.h"

/* P4 (docs/browser/p4-ipc-design.md section 2.1): AF_UNIX endpoint pairs.
 * One `struct usock` is a socketpair; each open fd is an end (0|1) with its
 * own ref count, mirroring the pipe model.  A unconnected endpoint (from
 * socket(AF_UNIX,...)) is a pair whose other end never existed
 * (refs[peer] == 0, connected == 0). */

#define K_UNIX_STREAM     1  /* byte ring per direction                */
#define K_UNIX_SEQPACKET  2  /* message queue per direction            */
#define K_UNIX_DGRAM      3  /* message queue per direction            */
#define K_UNIX_RING       524288 /* STREAM bytes per direction          */
#define K_UNIX_MSG_MAX    8192  /* max bytes per message                */
/* cp/sys: 32, was 8.  The same slots hold STREAM fd records, and the
 * wineserver kills a client whose fd sendmsg answers EAGAIN
 * (server/request.c:499-503), so 8 unread fd-carrying sends was too shallow.
 * Cost: ~940 B of .bss per direction (unix_pool, 256 directions). */
#define K_UNIX_MSGS       32    /* queued messages per direction        */
#define K_UNIX_MAX_FDS    K_IPC_MAX_FDS   /* fds per message            */
#define K_UNIX_MAX_IOV    K_IPC_MAX_IOV   /* iovecs per sendmsg/recvmsg */
/* IceWM M1 (icewm.md section 4.1): raised from 16 so an X server plus its
 * clients (one connected pair per client, plus listeners) fit.  The pool
 * entries themselves are small; the 2 x 64 KiB byte rings live in the
 * frame pool and are only allocated for CONNECTED pairs (socketpair, or a
 * connect()), so listeners and unconnected endpoints cost no ring memory
 * and .bss stays far below the ARM limine window (linker.ld ASSERT). */
#define MAX_UNIX_PAIRS    2048
#define K_UNIX_BACKLOG    32    /* max pending connections per listener */
#define K_UNIX_PATH_MAX   108   /* sizeof(sun_path)                     */
#define K_UNIX_SUN_LEN    110   /* sizeof(struct sockaddr_un) (Linux)   */
#define K_UNIX_SHUT_RD    1     /* usock.shut[end] bits                 */
#define K_UNIX_SHUT_WR    2

/* One direction of a pair: sender -> receiver.  STREAM uses ring/head/tail/
 * used as a 65536-byte byte ring; SEQPACKET/DGRAM use them as a byte arena
 * (head = write offset, tail = read offset, used = queued bytes) with the
 * message descriptors in msg_len/msg_fds/msg_nfds indexed by mhead..mtail.
 * rwait/wwait are pid masks of parked readers/writers, exactly like
 * struct pipe's (wakes are drained only after the lock is dropped). */
struct usock_chan {
  uint8_t **ring_pg; /* K_UNIX_RING / 4096 lazy 4 KiB page pointers (NULL until
                        connected; pages allocated on first write) */
  uint16_t msg_len[K_UNIX_MSGS];
  int16_t msg_fds[K_UNIX_MSGS][K_UNIX_MAX_FDS]; /* global fd indices, -1 */
  uint8_t msg_nfds[K_UNIX_MSGS];
  uint32_t head, tail, used; /* byte ring / message arena cursors */
  uint32_t mhead, mtail;     /* SEQPACKET/DGRAM: message ring cursors */
  uint32_t mcount;           /* queued messages; full = K_UNIX_MSGS  */
  struct pid_mask rwait, wwait; /* pid masks: parked readers / writers */
  /* cp/sys: SCM_RIGHTS on STREAM.  A stream carries fds as RECORDS in the
     msg_fds/msg_nfds/mhead/mtail/mcount slots (unused by STREAM otherwise),
     each anchored at the stream offset of the first byte sent with it.
     wpos/rpos count bytes ever written/read (mod 2^32).  A read never
     crosses a record boundary, and the read that starts AT a record takes
     its fds (Linux delivers SCM_RIGHTS with the data of the sendmsg that
     carried them; wineserver's fd protocol depends on it,
     server/request.c:377-455). */
  uint32_t spos[K_UNIX_MSGS];
  uint32_t wpos, rpos;
  /* Gate C2: SCM_CREDENTIALS per queued message / stream ancillary record. */
  struct k_ucred msg_cred[K_UNIX_MSGS];
  uint8_t msg_has_cred[K_UNIX_MSGS];
  uint32_t owner_uid[2];
  uint64_t sock_ino[2];
};

struct usock {
  spinlock_t lock;
  int in_use;
  int type;         /* K_UNIX_STREAM/SEQPACKET/DGRAM */
  int connected;    /* 0 for a socket() endpoint no peer ever attached */
  uint32_t refs[2]; /* open-fd refs per end (0 = side gone) */
  int nonblock[2];  /* per-end O_NONBLOCK (fcntl F_SETFL) */
  uint8_t passcred[2]; /* Gate C2: per-end SO_PASSCRED */
  int so_priority[2];  /* per-end SO_PRIORITY */
  struct k_ucred peer_cred[2]; /* cred[e] = identity of end e (peer of 1-e) */
  struct usock_chan chan[2]; /* chan[d]: d=0 -> A->B, d=1 -> B->A */

  /* --- IceWM M1 (icewm.md section 4.1): named AF_UNIX ------------------ *
   * Names live in this kernel table (the pool itself), never in the
   * filesystem.  name[e] is end e's LOCAL address: for a connected pair
   * made by connect(), end 0 is the connecting client (name[0] = what it
   * bound, usually unnamed) and end 1 is the accepted server end (name[1]
   * = the listener's name), so getpeername(e) reads name[1 - e].  Fields
   * bound/listening/name[0] of an end-0 endpoint and the accept queue are
   * written under unix_name_lock (unix.c). */
  struct usock_name {
    uint8_t len;                    /* bytes of sun_path used; 0 = unnamed */
    uint8_t bytes[K_UNIX_PATH_MAX]; /* path (no NUL) or abstract ([0]==0) */
  } name[2];
  uint8_t bound;     /* name[0] is registered in the namespace */
  uint8_t listening; /* listen() was called: accq is live */
  uint8_t shut[2];   /* K_UNIX_SHUT_RD|WR per end (shutdown(2)) */
  int backlog;       /* accept-queue capacity (1..K_UNIX_BACKLOG) */
  struct usock *accq[K_UNIX_BACKLOG]; /* pending connections (ring) */
  uint32_t qhead, qcount;
  struct pid_mask acc_wait;  /* pid mask: parked accept() callers  */
  struct pid_mask conn_wait; /* pid mask: parked connect() callers (queue full) */
  uint8_t **ring_dir; /* single 4 KiB frame: chan[0].ring_pg | chan[1].ring_pg */
  uint32_t rx_gen[2]; /* Gate C2: EPOLLET RX/EOF/accept generation per end */
  uint32_t tx_gen[2]; /* Gate C2: EPOLLET TX full->writable generation per end */
  uint8_t  tx_full[2];
  /* Pathname AF_UNIX socket inode metadata (for chmod/chown/stat/unlink on
   * non-tmpfs filesystems such as ext2/FAT16). Guarded by unix_name_lock. */
  uint16_t sock_mode;
  uint32_t sock_uid;
  uint32_t sock_gid;
  int64_t  sock_atime;
  int64_t  sock_mtime;
  int64_t  sock_ctime;
  uint32_t owner_uid[2];
  uint64_t sock_ino[2];
};

/* Static pool init (main.c, next to pipes_init). */
void unix_init(void);

/* Constructors: socketpair (both ends, refs 1/1, connected) and
 * socket(AF_UNIX) (one end, refs 1/0, unconnected).  NULL when the pool is
 * exhausted. */
struct usock *usock_alloc_pair(int type);
struct usock *usock_alloc_single(int type);

/* Per-fd ref counting (dup/fork/SCM_RIGHTS install / file close). */
void usock_reopen(struct usock *u, int end);
void usock_close(struct usock *u, int end);

/* Probe one end's readiness.  r/w/e carry the select channels; hup is the
 * split-off hang-up channel (select's exception bit = e|hup; poll maps
 * e -> POLLERR, hup -> POLLHUP).  rdhup (optional) reports peer write close
 * under the same u->lock acquisition. */
void usock_probe(struct usock *u, int end, int *r, int *w, int *e, int *hup);
void usock_probe_ex(struct usock *u, int end, int *r, int *w, int *e, int *hup,
                    int *rdhup);

/* Queued bytes: STREAM bytes / total queued message bytes; -1 when `end` is
 * a write end or `u` is not usable (matches the pipe convention). */
int usock_available(struct usock *u, int end);

void usock_set_nonblock(struct usock *u, int end, int on);
int usock_get_nonblock(struct usock *u, int end);
void usock_set_passcred(struct usock *u, int end, int on);
int usock_get_passcred(struct usock *u, int end);
void usock_set_priority(struct usock *u, int end, int prio);
int usock_get_priority(struct usock *u, int end);
void usock_get_peercred(struct usock *u, int end, struct k_ucred *out);
void usock_capture_current_cred(struct k_ucred *out);
int usock_type(struct usock *u);
int usock_peer_shut_wr(struct usock *u, int end);
void usock_edge_gen(struct usock *u, int end, uint32_t *rx_gen,
                    uint32_t *tx_gen);

/* --- I/O engines (the pipe park model, per direction) ------------------- */

/* STREAM byte ring.  Return bytes read/written (>= 0), -errno, or the -2
 * "parked, restart the syscall" marker.  `nonblock` forces the one-shot
 * nonblocking path (MSG_DONTWAIT). */
int usock_send(struct usock *u, int end, const void *buf, int n, int nonblock);
int usock_recv(struct usock *u, int end, void *buf, int n, int nonblock);
int usock_recv_peek(struct usock *u, int end, void *buf, int n, int nonblock);

/* SEQPACKET/DGRAM/STREAM message send/recv with SCM_RIGHTS + SCM_CREDENTIALS
 * + MSG_PEEK. */
int usock_send_msg(struct usock *u, int end, const struct k_iovec *io,
                   int niov, int total, const int *gfds, int nfds,
                   int nonblock);
int usock_send_msg_ex(struct usock *u, int end, const struct k_iovec *io,
                      int niov, int total, const int *gfds, int nfds,
                      const struct k_ucred *cred, int has_cred, int nonblock);
int usock_recv_msg(struct usock *u, int end, const struct k_iovec *io,
                   int niov, int bufcap, int *got, int *trunc,
                   int *gfds_out, int maxfds, int *nfds_out, int *ctrl_trunc,
                   int nonblock, int cmsg_cloexec);
int usock_recv_msg_ex(struct usock *u, int end, const struct k_iovec *io,
                      int niov, int bufcap, int *got, int *trunc,
                      int *gfds_out, int maxfds, int *nfds_out,
                      struct k_ucred *cred_out, int *has_cred_out,
                      int *ctrl_trunc, int nonblock, int cmsg_cloexec,
                      int peek);

/* --- IceWM M1 (icewm.md section 4.1): named sockets ---------------------
 * All of these take KERNEL buffers (the fs.c syscall layer copies the user
 * struct sockaddr_un in/out byte-wise).  Return 0 / -errno; -2 is the
 * "parked, restart the syscall" marker for blocking connect/accept. */

/* Parse a Linux struct sockaddr_un of `salen` bytes.  Path names are the
 * bytes up to the first NUL; abstract names (sun_path[0] == 0) are all
 * salen - 2 bytes, leading NUL included -- distinct keys from any path.
 * salen == 2 (family only) yields an unnamed result (len 0): bind() treats
 * it as autobind, connect() rejects it.  -EINVAL bad length,
 * -EAFNOSUPPORT wrong family. */
int usock_name_parse(const uint8_t *sa, int salen, struct usock_name *out);
/* Format `n` as a struct sockaddr_un into `sa` (K_UNIX_SUN_LEN bytes);
 * returns the Linux address length (2 unnamed, 2+len+1 path, 2+len abstract). */
int usock_name_format(const struct usock_name *n, uint8_t *sa);

int usock_bind(struct usock *u, int end, const struct usock_name *n);
int usock_listen(struct usock *u, int end, int backlog);
/* Connect the unconnected endpoint `u` (end 0) to the listener named `n`.
 * On success the pair is connected immediately (Linux AF_UNIX semantics:
 * data may flow before accept) and queued on the listener.  -ENOENT (no
 * such path name), -ECONNREFUSED (abstract name absent, or bound but not
 * listening), -EPROTOTYPE (type mismatch), -EISCONN, -EINVAL (listener),
 * -EAGAIN (nonblocking, queue full), -ENOBUFS (no ring memory), -2. */
int usock_connect(struct usock *u, int end, const struct usock_name *n,
                  int nonblock);
/* Pop one pending connection off listener `l`; *out is the connected pair
 * whose END 1 the caller now owns (the queue's reference transfers).
 * -EINVAL not listening, -EAGAIN empty+nonblocking, -2 parked. */
int usock_accept(struct usock *l, int end, int nonblock, struct usock **out);
/* Local (peer == 0) or peer (peer == 1) name of `end`; -ENOTCONN for the
 * peer of an unconnected endpoint. */
int usock_getname(struct usock *u, int end, int peer, struct usock_name *out);
/* shutdown(2): how 0 RD, 1 WR, 2 RDWR.  -EINVAL bad how, -ENOTCONN. */
int usock_shutdown(struct usock *u, int end, int how);
int usock_is_listening(struct usock *u);

struct k_stat;
struct vfs_setattr;
void usock_set_path_mode(struct usock *u, uint32_t mode);
int usock_path_stat(const char *abs_path, struct k_stat *st);
int usock_path_setattr(const char *abs_path, const struct vfs_setattr *sa);
int usock_path_unlink(const char *abs_path);

uint64_t usock_ino(struct usock *u, int end);

struct usock_proc_entry {
  uint64_t sock_ino;
  uint32_t owner_uid;
  int type;
  uint8_t listening;
  uint8_t connected;
  int ref_count;
  uint64_t sk_addr;
  uint8_t name_len;
  uint8_t name_bytes[K_UNIX_PATH_MAX];
};

int usock_proc_snapshot(int skip, struct usock_proc_entry *out, int cap,
                        int *total_out);

#endif /* UNIX_H */
