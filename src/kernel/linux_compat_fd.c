/*
 * src/kernel/linux_compat_fd.c — Linux x86_64 ABI: descriptors, sockets and
 * readiness (the l_tab_fd table).
 *
 * WHY THIS FILE
 * -------------
 * A real Linux program (Doom + libX11) reaches its X server through a named
 * AF_UNIX stream socket, and its event loop is poll()/select() over that fd.
 * The HobbyOS kernel already owns both halves of that machinery — named unix
 * sockets in src/kernel/unix.c, the fd table and the poll/select engines in
 * src/kernel/fs.c — so this file is a TRANSLATOR, never a second socket
 * stack.  Every handler resolves the Linux argument shape, validates the
 * guest pointers (l_copy_* only), and then calls the one native entry point
 * that already implements the semantics.
 *
 * THE TWO CONVENTIONS THAT MUST NOT BE CONFUSED
 * ---------------------------------------------
 * 1. Return value.  A handler writes tf->regs[0] and returns 1: >= 0 is
 *    success, -errno (Linux numbers) is failure.  Returning 0 means "this
 *    number is not mine" and the dispatcher tries the next table.
 * 2. Blocking.  Every operation here parks with the NATIVE -2 convention
 *    (fs.c/unix.c set PROC_STATE_BLOCKED and return -2; the handler rewinds
 *    the 2-byte `syscall` instruction, save_context()s and calls schedule()).
 *    On that path tf->regs[0] MUST NOT be touched: it still holds the
 *    syscall NUMBER, and the guest re-executes `syscall` when it wakes with
 *    exactly that register file — pre-writing a result there would make the
 *    restarted instruction a different syscall (rax=0 means read).  This is
 *    the opposite of the nanosleep shape in linux_compat.c, where the block
 *    is not restarted and therefore the result must be stored before
 *    schedule().  Both are right; mixing them is a hang or a garbage syscall.
 *
 * TWO NATIVE OVERLOADS THAT BITE (both worked around here, both reported)
 * ----------------------------------------------------------------------
 *  - fs.c's unix connect returns -ENOENT (== -2) for "no such path" and -2
 *    for "queue full, parked".  A caller that cannot tell them apart restarts
 *    the syscall forever on a missing name — an X client started before its
 *    server would hang instead of failing.  l_connect() disambiguates by
 *    doing the probe with O_NONBLOCK set (a non-blocking connect can never
 *    park), then re-enters blocking only when the answer was EAGAIN.
 *  - file_dup2() reports an out-of-range newfd as -EINVAL; Linux says EBADF.
 */

#include "linux_compat.h"

#include <stdint.h>

#include "arch/trap.h"
#include "errno.h"
#include "fb_mmap.h" /* GB-025 / M3: FBIOGET_* on /dev/fb0 */
#include "file_obj.h" /* GB-025 / M3: file_is_devfb(); M1: file_is_devgpu() */
#include "nv_drm.h"
#include "ntsync.h"  /* C2-ntsync: /dev/ntsync ioctls */
#include "gpu_abi.h" /* M1: /dev/gpu GPU_IOC_* surface */
#include "hbrdp.h"   /* Remote desktop /dev/hbrdp ioctls */
#include "linux_snd.h" /* C4-audio: /dev/snd ALSA ioctls */
#include "fs.h"
#include "frame.h"
#include "kline.h"
#include "kmem.h"
#include "ipc_proto.h"
#include "linux_compat_ns.h"
#include "linux_fb.h"
#include "linux_syscall.h"
#include "lock.h"
#include "pidmask.h"
#include "pipe.h"
#include "process.h"
#include "timer.h"

/* H4-kglitch: a park sentinel that equals a Linux errno turns that errno into
   an endless restart (C4-audio's -2 == -ENOENT).  Unit test: gpu_abi_m2_test.c. */
_Static_assert(GPU_ABI_PARKED < -4095 && LSND_PARKED < -4095 &&
               HBRDP_PARKED < -4095 && FS_OPEN_PARKED < -4095 &&
               GPU_ABI_PARKED != LSND_PARKED && HBRDP_PARKED != GPU_ABI_PARKED &&
               HBRDP_PARKED != LSND_PARKED,
               "park sentinels must not be errno values");
#include "vfs.h"
#include "frame.h"  /* GB-308: FRAME_SIZE for fsync write-back */
#include "vm.h"      /* GB-308: struct vm_object, vm_object_unref */
#include "virtio_gpu.h" /* GB-025 / M3: the scanout address for FBIOGET_* */
#include "timer.h"
#include "tmpfs.h" /* cp/sys: bind(2) socket inodes in the compat /tmp */
#include "unix.h"  /* cp/sys: K_UNIX_SUN_LEN / K_UNIX_PATH_MAX */
#include "net.h"   /* remote IPv4 TCP server / sockopt / shutdown */

/* C1-k4: AF_NETLINK / NETLINK_ROUTE (linux_compat_netlink.c). */
extern int linux_netlink_is(struct process *p, int fd);
extern int linux_netlink_socket(struct process *p, int type, int protocol);
extern int linux_netlink_bind(struct process *p, int fd, const uint8_t *sa, int len);
extern void linux_netlink_name(struct process *p, int fd, int self, uint8_t *sa);
extern int linux_netlink_send(struct process *p, int fd, const uint8_t *req, int len);

/* Write a 12-byte sockaddr_nl to (usa, *ulenp) the way getsockname does. */
static int l_nl_name_out(struct process *p, int fd, int self, uint64_t usa,
                         uint64_t ulenp) {
  if (!usa || !ulenp) return 0;
  uint32_t ulen = 0;
  if (l_copy_from_user(p, &ulen, ulenp, 4) != 0) return -EFAULT;
  uint8_t sa[12];
  linux_netlink_name(p, fd, self, sa);
  uint32_t n = ulen < 12 ? ulen : 12;
  if (n && l_copy_to_user(p, usa, sa, n) != 0) return -EFAULT;
  uint32_t full = 12;
  if (l_copy_to_user(p, ulenp, &full, 4) != 0) return -EFAULT;
  return 0;
}

/* close_range(2) flags (Linux values; not syscall numbers, so local). */
#define L_CLOSE_RANGE_UNSHARE 0x2u
#define L_CLOSE_RANGE_CLOEXEC 0x4u

/* ---- plumbing ----------------------------------------------------------- */

/* Answer the syscall with `v` (signed: >= 0 success, -errno failure). */
static int l_ret(struct trap_frame *tf, int64_t v) {
  tf->regs[0] = (uint64_t)v;
  return 1;
}

/* The native "parked, restart me" finish.  Deliberately does NOT write
 * tf->regs[0]: see the header comment — rax must still be the syscall
 * number when the guest re-executes the rewound instruction. */
static int l_park(struct process *p, struct trap_frame *tf) {
  /* M6/L33: Linux's syscall restart.  A signal that is pending and unblocked
     NOW must end the wait with -EINTR instead of parking again: the syscall
     entry re-runs after a wake, so this is also the check that answers EINTR
     for the restarted instruction.  The handler itself is planted at this
     trap exit, i.e. before the guest sees the return.
     C1-k4: the backend (usock_park & co.) has already committed the park --
     BLOCKED, pid bit set -- so answering EINTR must undo it, or the thread
     runs on in user space marked BLOCKED and the next tick parks it with
     nothing left to wake it. */
  if (linux_compat_sig_deliverable(p)) {
    uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
    if (p->state == PROC_STATE_BLOCKED)
      p->state = PROC_STATE_RUNNING;
    p->wake_ms = 0;
    p->wake_us = 0;
    p->poll_waiting = 0;
    file_select_forget(p->pid);
    spinlock_release_irqrestore(&proc_lock, pf);
    return l_ret(tf, -EINTR);
  }
#ifdef __x86_64__
  if ((tf->cs & 3) == 3) tf->elr -= 2; /* rewind over the 2-byte `syscall` */
#else
  tf->elr -= 4; /* AArch64 `svc #0`; the compat layer is x64-only today, but
                   the kernel builds this TU for both arches */
#endif
  /* The syscall re-executes on wake, so a signal wake must not overwrite rax
     with -EINTR here; the entry check above is what answers it. */
  p->sig_park_kind = 2;
  p->sig_park_nr = 0;
  save_context(p, tf);
  schedule(tf, 0);
  return 1;
}

/* Read a Linux timeout (struct timeval for select, struct timespec for
 * pselect6/ppoll) into microseconds: -1 = wait forever, rounded UP like
 * Linux.  C1-k6: was milliseconds, which made select({0,100}) a 1 ms wait
 * and every sub-tick timeout a tick.  Returns 0 or -errno. */
static int l_timeout_us(struct process *p, uint64_t uptr, int is_timespec,
                        int64_t *out_us) {
  if (uptr == 0) {
    *out_us = -1;
    return 0;
  }
  int64_t tv[2];
  int r = l_copy_from_user(p, tv, uptr, sizeof tv);
  if (r != 0) return -EFAULT;
  if (tv[0] < 0 || tv[1] < 0) return -EINVAL;
  if (tv[0] > 100000LL) tv[0] = 100000LL; /* 27.8 h is "forever" (the old cap) */
  if (is_timespec) {
    if (tv[1] >= 1000000000LL) return -EINVAL;
    *out_us = tv[0] * 1000000LL + (tv[1] + 999) / 1000;
  } else {
    if (tv[1] >= 1000000LL) return -EINVAL;
    *out_us = tv[0] * 1000000LL + tv[1];
  }
  return 0;
}

/* Is `fd` an open socket?  1 yes, 0 no, -errno bad fd.  fs.c keeps its fd
 * table private, so this uses the one public probe that answers for BOTH
 * backends: getsockopt(SOL_SOCKET, SO_TYPE), which is -ENOTSOCK for a pipe
 * or a file and -EBADF for a closed descriptor. */
static int l_is_socket(struct process *p, int fd) {
  int type = 0, len = (int)sizeof type;
  int r = file_socket_getopt(p, fd, K_SOL_SOCKET, K_SO_TYPE, &type, &len);
  if (r == 0) return 1;
  if (r == -EBADF) return -EBADF;
  return 0;
}

/* Temporarily force O_NONBLOCK on `fd` for an MSG_DONTWAIT call.  Returns
 * the previous flag word (>= 0) or -errno. */
static int l_nonblock_push(struct process *p, int fd) {
  int fl = file_fcntl(p, fd, K_F_GETFL, 0);
  if (fl < 0) return fl;
  if (!(fl & K_O_NONBLOCK)) (void)file_fcntl(p, fd, K_F_SETFL, K_O_NONBLOCK);
  return fl;
}

static void l_nonblock_pop(struct process *p, int fd, int saved) {
  if (saved >= 0 && !(saved & K_O_NONBLOCK))
    (void)file_fcntl(p, fd, K_F_SETFL, 0);
}

/* ---- socket(2) family --------------------------------------------------- */

/* socket(domain, type, protocol).  file_socket() already honours
 * SOCK_NONBLOCK/SOCK_CLOEXEC and returns Linux errnos (EAFNOSUPPORT,
 * EPROTONOSUPPORT, EMFILE). */
static int l_fd_socket(struct process *p, struct trap_frame *tf) {
  int domain = (int)l_argi(tf, 0);
  int type = (int)l_argi(tf, 1);
  int protocol = (int)l_argi(tf, 2);
  if (domain == 16 /* AF_NETLINK */)
    return l_ret(tf, linux_netlink_socket(p, type, protocol));
  if (domain == NET_AF_INET6 || domain == K_AF_INET) {
    int base_type = type & ~(K_SOCK_NONBLOCK | K_SOCK_CLOEXEC);
    int fd = file_socket(p, K_AF_INET, base_type, protocol);
    if (fd >= 0) {
      if (domain == NET_AF_INET6) {
        struct socket_pcb *pcb = file_socket_pcb(p, fd);
        if (pcb) {
          pcb->family = NET_AF_INET6;
          if (pcb->protocol == IP_PROTO_TCP) pcb->peer_mss = TCP6_MAX_PAYLOAD;
        }
      }
      if (type & K_SOCK_NONBLOCK) (void)file_fcntl(p, fd, K_F_SETFL, K_O_NONBLOCK);
      if (type & K_SOCK_CLOEXEC) (void)file_fcntl(p, fd, K_F_SETFD, K_FD_CLOEXEC);
    }
    return l_ret(tf, fd);
  }
  return l_ret(tf, file_socket(p, domain, type, protocol));
}

/* socketpair(domain, type, protocol, int sv[2]). */
static int l_fd_socketpair(struct process *p, struct trap_frame *tf) {
  int domain = (int)l_argi(tf, 0);
  int type = (int)l_argi(tf, 1);
  int protocol = (int)l_argi(tf, 2);
  uint64_t usv = l_arg(tf, 3);

  if (!usv || (usv & 3) != 0 || !l_user_ok(p, usv, 2 * sizeof(int), 1))
    return l_ret(tf, -EFAULT);

  int kfds[2] = {-1, -1};
  int r = file_socketpair(p, domain, type, protocol, kfds);
  if (r != 0) return l_ret(tf, r);
  if (l_copy_to_user(p, usv, kfds, sizeof kfds) != 0) {
    /* The pair exists but the guest cannot see it: close both ends rather
     * than leak two fds into a process that will retry. */
    (void)file_close(p, kfds[0]);
    (void)file_close(p, kfds[1]);
    return l_ret(tf, -EFAULT);
  }
  return l_ret(tf, 0);
}

/* cp/sys: pathname AF_UNIX addresses.
 *
 * unix.c keys its namespace on the sun_path BYTES, which is right for an
 * absolute name and wrong for a relative one: wineserver binds "socket"
 * after chdir()ing into its server directory and every client connects to
 * "socket" from the same directory (server/request.c:814-818,
 * dlls/ntdll/unix/server.c:1446-1460), so two servers for two prefixes
 * would collide on the same key.  A relative name is therefore resolved
 * against the caller's cwd here, exactly as Linux resolves it, before the
 * namespace sees it.  `ksa` is a kernel copy of the caller's address
 * (K_UNIX_SUN_LEN bytes of room); *klen is updated.  `abs_out` receives the
 * canonical path for a pathname address ("" for abstract/unnamed/INET).
 * Returns 0 or -errno. */
static int l_unix_sa_prepare(struct process *p, uint64_t usa, int salen,
                             uint8_t *ksa, int *klen, char *abs_out,
                             int follow_links) {
  abs_out[0] = '\0';
  if (salen < 2 || salen > K_UNIX_SUN_LEN) return -EINVAL;
  if (!usa) return -EFAULT;
  int r = l_copy_from_user(p, ksa, usa, (uint64_t)salen);
  if (r) return r;
  *klen = salen;
  uint16_t fam = (uint16_t)(ksa[0] | ((uint16_t)ksa[1] << 8));
  if (fam != K_AF_UNIX || salen == 2) return 0;
  if (ksa[2] == 0) {
    /* Abstract AF_UNIX sockets (\0 + name) are scoped to the caller's network
       namespace on Linux. Prefix non-init netns names with "\x01NSxxxx:\x01"
       so a CLONE_NEWNET process cannot connect to host abstract sockets
       (e.g. @/tmp/.X11-unix/X0). */
    int nid = linux_ns_net_id(p);
    if (nid != 0) {
      static const char hex[] = "0123456789abcdef";
      uint8_t tag[9];
      tag[0] = 0x01;
      tag[1] = 'N';
      tag[2] = 'S';
      tag[3] = (uint8_t)hex[(nid >> 12) & 0xF];
      tag[4] = (uint8_t)hex[(nid >> 8) & 0xF];
      tag[5] = (uint8_t)hex[(nid >> 4) & 0xF];
      tag[6] = (uint8_t)hex[nid & 0xF];
      tag[7] = ':';
      tag[8] = 0x01;
      int name_len = salen - 3;
      if (3 + (int)sizeof(tag) + name_len > K_UNIX_SUN_LEN)
        return -ENAMETOOLONG;
      for (int i = name_len - 1; i >= 0; i--)
        ksa[3 + (int)sizeof(tag) + i] = ksa[3 + i];
      for (int i = 0; i < (int)sizeof(tag); i++) ksa[3 + i] = tag[i];
      *klen = salen + (int)sizeof(tag);
    }
    return 0;
  }
  char path[K_UNIX_PATH_MAX + 1];
  int n = 0;
  while (n < salen - 2 && n < K_UNIX_PATH_MAX && ksa[2 + n]) {
    path[n] = (char)ksa[2 + n];
    n++;
  }
  path[n] = '\0';
  char abs[VFS_PATH_MAX];
  int chrooted = linux_ns_has_chroot(p);
  if (chrooted) {
    int cr = linux_ns_resolve_path_ex(
        p, L_AT_FDCWD, path, follow_links ? LNS_FOLLOW_SYMLINKS : 1, abs,
        sizeof abs);
    if (cr != 0) return cr;
  } else {
    if (vfs_abs_path(path, abs, sizeof abs) != 0) return -ENAMETOOLONG;
  }
  int an = 0;
  while (abs[an]) an++;
  if (path[0] != '/' || chrooted) {
    if (an >= K_UNIX_PATH_MAX) return -ENAMETOOLONG;
    for (int i = 0; i < an; i++) ksa[2 + i] = (uint8_t)abs[i];
    ksa[2 + an] = 0;
    *klen = 2 + an + 1;
  }
  for (int i = 0; i <= an; i++) abs_out[i] = abs[i];
  return 0;
}

/* bind(fd, const struct sockaddr *addr, socklen_t len).
 * cp/sys: a pathname bound inside the compat /tmp also creates the socket
 * INODE there (S_IFSOCK, 0777 & ~umask, like Linux): Wine's client lstat()s
 * the name and refuses anything that is not a socket owned by the caller
 * (dlls/ntdll/unix/server.c:1432-1443).  An existing name is EADDRINUSE,
 * which is the answer acquire_lock() expects (server/request.c:821-828). */
static int l_fd_bind(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t usa = l_arg(tf, 1);
  int salen = (int)l_argi(tf, 2);
  if (salen < 2) return l_ret(tf, -EINVAL);
  if (linux_netlink_is(p, fd)) { /* C1-k4 */
    uint8_t nsa[12] = {0};
    if (salen < 12 || l_copy_from_user(p, nsa, usa, 12) != 0) return l_ret(tf, -EINVAL);
    return l_ret(tf, linux_netlink_bind(p, fd, nsa, salen));
  }
  struct socket_pcb *pcb = file_socket_pcb(p, fd);
  if (pcb) {
    if (salen < 8 || salen > 128) return l_ret(tf, -EINVAL);
    if (!usa) return l_ret(tf, -EFAULT);
    uint8_t ksa[28];
    int cpy = salen < 28 ? salen : 28;
    if (l_copy_from_user(p, ksa, usa, (uint64_t)cpy) != 0)
      return l_ret(tf, -EFAULT);
    uint16_t fam = (uint16_t)(ksa[0] | ((uint16_t)ksa[1] << 8));
    if (fam == NET_AF_INET6) {
      if (salen < 28) return l_ret(tf, -EINVAL);
      uint16_t port_host = (uint16_t)(((uint16_t)ksa[2] << 8) | ksa[3]);
      int nrc = linux_ns_net_check_bind(p, pcb->protocol, 1, 0, ksa + 8,
                                        port_host);
      if (nrc != 0) return l_ret(tf, nrc);
      int br = net_socket_bind6(pcb, ksa + 8, port_host);
      if (br == 0 && pcb->local_port != 0)
        linux_ns_net_record_bind(p, pcb->protocol, pcb->local_port);
      return l_ret(tf, br);
    }
    if (fam != K_AF_INET) return l_ret(tf, -EAFNOSUPPORT);
    if (pcb->family == NET_AF_INET6) return l_ret(tf, -EINVAL);
    uint16_t port_host = (uint16_t)(((uint16_t)ksa[2] << 8) | ksa[3]);
    uint32_t ip_be = (uint32_t)ksa[4] | ((uint32_t)ksa[5] << 8) |
                     ((uint32_t)ksa[6] << 16) | ((uint32_t)ksa[7] << 24);
    int nrc = linux_ns_net_check_bind(p, pcb->protocol, 0, ip_be, 0, port_host);
    if (nrc != 0) return l_ret(tf, nrc);
    int br = net_socket_bind(pcb, ip_be, port_host);
    if (br == 0 && pcb->local_port != 0)
      linux_ns_net_record_bind(p, pcb->protocol, pcb->local_port);
    return l_ret(tf, br);
  }
  if (salen > K_UNIX_SUN_LEN) return l_ret(tf, file_bind_user(p, fd, usa, salen));
  uint8_t ksa[K_UNIX_SUN_LEN + 1];
  int klen = salen;
  char abs[VFS_PATH_MAX];
  int r = l_unix_sa_prepare(p, usa, salen, ksa, &klen, abs, 0);
  if (r) return l_ret(tf, r);
  int made = 0;
  if (abs[0] && tmpfs_owns(abs)) {
    if (l_is_socket(p, fd) <= 0) return l_ret(tf, l_is_socket(p, fd) < 0 ? -EBADF : -ENOTSOCK);
    r = tmpfs_mksock(abs, (int)(0777u & ~linux_compat_umask()));
    if (r == TMPFS_EXTERNAL) r = 0; /* a symlinked dir leading off /tmp */
    else if (r) return l_ret(tf, r);
    else made = 1;
  }
  r = file_bind(p, fd, ksa, klen);
  if (r != 0 && made) {
    tmpfs_unmksock(abs);
  } else if (r == 0 && abs[0]) {
    file_usock_set_path_mode(p, fd, 0777u & ~linux_compat_umask());
    if (!made) vfs_notify_event(abs, VFS_EV_CREATE, 0);
  }
  return l_ret(tf, r);
}

/* listen(fd, backlog). */
static int l_fd_listen(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  int backlog = (int)l_argi(tf, 1);
  struct socket_pcb *pcb = file_socket_pcb(p, fd);
  if (pcb) return l_ret(tf, net_socket_listen(pcb, backlog));
  return l_ret(tf, file_listen(p, fd, backlog));
}

/* accept(43) / accept4(288): (fd, addr, lenp [, flags]). */
static int l_accept_common(struct process *p, struct trap_frame *tf,
                           int flags) {
  int fd = (int)l_argi(tf, 0);
  uint64_t usa = l_arg(tf, 1);
  uint64_t ulenp = l_arg(tf, 2);

  if (flags & ~(K_SOCK_NONBLOCK | K_SOCK_CLOEXEC)) return l_ret(tf, -EINVAL);
  uint32_t orig_cap = 0;
  int have_cap = (usa && ulenp && l_copy_from_user(p, &orig_cap, ulenp, sizeof orig_cap) == 0 &&
                  (int32_t)orig_cap >= 0);
  int r = file_accept_user(p, fd, usa, ulenp, flags);
  if (r == -2) return l_park(p, tf);
  if (r >= 0 && usa && ulenp && have_cap) {
    struct socket_pcb *sp = file_socket_pcb(p, r);
    if (sp && sp->family == NET_AF_INET6) {
      uint8_t sa6[28];
      if (net_socket_getname6(sp, 1, sa6) == 0) {
        uint32_t n = orig_cap < 28u ? orig_cap : 28u;
        if (n > 0) (void)l_copy_to_user(p, usa, sa6, n);
        uint32_t full = 28;
        (void)l_copy_to_user(p, ulenp, &full, sizeof full);
      }
    } else if (sp && sp->peer == 0 && sp->remote_ip != 0) {
      uint8_t sa[16];
      if (net_socket_getname(sp, 1, sa) == 0) {
        uint32_t n = orig_cap < 16u ? orig_cap : 16u;
        if (n > 0) (void)l_copy_to_user(p, usa, sa, n);
      }
    }
  }
  return l_ret(tf, r);
}

static int l_fd_accept(struct process *p, struct trap_frame *tf) {
  return l_accept_common(p, tf, 0);
}

static int l_fd_accept4(struct process *p, struct trap_frame *tf) {
  return l_accept_common(p, tf, (int)l_argi(tf, 3));
}

/* connect(fd, addr, len) — see the header comment for the -2/ENOENT split.
 * Doing the first probe non-blocking also gives the correct Linux answer for
 * an O_NONBLOCK socket whose peer's backlog is full (EAGAIN, not a park).
 *
 * Returns the Linux result and sets *parked when the caller must park.  That
 * out-parameter is not decoration: -ENOENT IS -2, so a caller that re-tests
 * `r == -2` after this function has already resolved the ambiguity would park
 * on "no such file" — the very bug this function exists to avoid. */
static int l_connect(struct process *p, int fd, uint64_t usa, int salen,
                     int *parked) {
  *parked = 0;
  /* cp/sys: a relative AF_UNIX pathname is resolved against the cwd first
     (see l_unix_sa_prepare); INET and sockaddr_storage-sized callers keep
     the user-pointer path. */
  uint8_t ksa[K_UNIX_SUN_LEN + 1];
  int klen = 0;
  int use_k = 0;
  int is_unix = 0;
  if (salen >= 2 && usa) {
    uint8_t fam[2];
    if (l_copy_from_user(p, fam, usa, 2) == 0 && fam[0] == K_AF_UNIX && fam[1] == 0)
      is_unix = 1;
  }
  if (!is_unix) {
    struct socket_pcb *pcb = file_socket_pcb(p, fd);
    if (pcb && salen >= 2 && usa) {
      uint8_t fam[2];
      if (l_copy_from_user(p, fam, usa, 2) != 0) return -EFAULT;
      uint16_t af = (uint16_t)(fam[0] | ((uint16_t)fam[1] << 8));
      if (af == NET_AF_INET6) {
        if (salen < 28) return -EINVAL;
        uint8_t ksa6[28];
        if (l_copy_from_user(p, ksa6, usa, 28) != 0) return -EFAULT;
        uint16_t port_host = (uint16_t)(((uint16_t)ksa6[2] << 8) | ksa6[3]);
        int nrc = linux_ns_net_check_peer(p, pcb->protocol, 1, 0, ksa6 + 8,
                                          port_host);
        if (nrc != 0) return nrc;
        return net_socket_connect6(pcb, ksa6 + 8, port_host);
      }
      if (af == K_AF_INET) {
        if (salen < 8) return -EINVAL;
        uint8_t ksa4[8];
        if (l_copy_from_user(p, ksa4, usa, 8) != 0) return -EFAULT;
        uint16_t port_host = (uint16_t)(((uint16_t)ksa4[2] << 8) | ksa4[3]);
        uint32_t ip_be = (uint32_t)ksa4[4] | ((uint32_t)ksa4[5] << 8) |
                         ((uint32_t)ksa4[6] << 16) | ((uint32_t)ksa4[7] << 24);
        int nrc = linux_ns_net_check_peer(p, pcb->protocol, 0, ip_be, 0,
                                          port_host);
        if (nrc != 0) return nrc;
      }
    }
    /* H4-kglitch round 2 (K10): only unix connect needs the non-blocking
       probe below (its -2 is ambiguous).  Forcing O_NONBLOCK on an AF_INET
       socket made a BLOCKING TCP connect return EINPROGRESS (fs.c
       file_socket_connect takes the pcb->nonblock branch), where Linux
       blocks until the handshake ends (linux_probe_tcpconn C1). */
    return file_connect_user(p, fd, usa, salen); /* INET never parks: it is synchronous */
  }
  if (salen >= 2 && salen <= K_UNIX_SUN_LEN && usa) {
    char abs[VFS_PATH_MAX];
    int pr = l_unix_sa_prepare(p, usa, salen, ksa, &klen, abs, 1);
    if (pr) return pr;
    use_k = 1;
  }
  int fl = file_fcntl(p, fd, K_F_GETFL, 0);
  int was_nonblock = (fl >= 0) && (fl & K_O_NONBLOCK);
  if (!was_nonblock) (void)file_fcntl(p, fd, K_F_SETFL, K_O_NONBLOCK);

  int r = use_k ? file_connect_sa(p, fd, ksa, klen)
                : file_connect_user(p, fd, usa, salen);
  if (r == -2) {
    /* Non-blocking: fs.c can only mean "no such name" here. */
    r = -ENOENT;
  } else if (r == -EAGAIN && !was_nonblock) {
    /* Backlog full on a blocking socket: re-enter with the flag cleared so
     * usock_connect() parks us (blocking connect blocks, as Linux). */
    (void)file_fcntl(p, fd, K_F_SETFL, 0);
    r = use_k ? file_connect_sa(p, fd, ksa, klen)
              : file_connect_user(p, fd, usa, salen);
    if (r == -2) *parked = 1;
  }
  if (!was_nonblock) (void)file_fcntl(p, fd, K_F_SETFL, 0);
  return r;
}

static int l_fd_connect(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t usa = l_arg(tf, 1);
  int salen = (int)l_argi(tf, 2);
  int parked = 0;
  int r = l_connect(p, fd, usa, salen, &parked);
  if (parked) return l_park(p, tf);
  return l_ret(tf, r);
}

/* getsockname(51) / getpeername(52): (fd, addr, socklen_t *lenp). */
static int l_fd_sockname(struct process *p, struct trap_frame *tf, int peer) {
  int fd = (int)l_argi(tf, 0);
  uint64_t usa = l_arg(tf, 1);
  uint64_t ulenp = l_arg(tf, 2);
  if (linux_netlink_is(p, fd)) /* C1-k4 */
    return l_ret(tf, l_nl_name_out(p, fd, !peer, usa, ulenp));
  struct socket_pcb *pcb = file_socket_pcb(p, fd);
  if (pcb) {
    if (!usa || !ulenp) return l_ret(tf, -EFAULT);
    uint32_t cap = 0;
    if (l_copy_from_user(p, &cap, ulenp, sizeof cap) != 0)
      return l_ret(tf, -EFAULT);
    if ((int32_t)cap < 0) return l_ret(tf, -EINVAL);
    if (pcb->family == NET_AF_INET6) {
      uint8_t sa6[28];
      int r = net_socket_getname6(pcb, peer, sa6);
      if (r != 0) return l_ret(tf, r);
      uint32_t n = cap < 28u ? cap : 28u;
      if (n > 0 && l_copy_to_user(p, usa, sa6, n) != 0)
        return l_ret(tf, -EFAULT);
      uint32_t full = 28;
      if (l_copy_to_user(p, ulenp, &full, sizeof full) != 0)
        return l_ret(tf, -EFAULT);
      return l_ret(tf, 0);
    }
    uint8_t sa[16];
    int r = net_socket_getname(pcb, peer, sa);
    if (r != 0) return l_ret(tf, r);
    uint32_t n = cap < 16u ? cap : 16u;
    if (n > 0 && l_copy_to_user(p, usa, sa, n) != 0)
      return l_ret(tf, -EFAULT);
    uint32_t full = 16;
    if (l_copy_to_user(p, ulenp, &full, sizeof full) != 0)
      return l_ret(tf, -EFAULT);
    return l_ret(tf, 0);
  }
  int r = file_sockname_user(p, fd, peer, usa, ulenp);
  if (r == 0 && usa && ulenp && linux_ns_net_id(p) != 0) {
    uint32_t ulen = 0;
    uint8_t ksa[K_UNIX_SUN_LEN];
    if (l_copy_from_user(p, &ulen, ulenp, 4) == 0 && ulen >= 12u) {
      uint32_t n = ulen < K_UNIX_SUN_LEN ? ulen : K_UNIX_SUN_LEN;
      if (l_copy_from_user(p, ksa, usa, n) == 0 && ksa[0] == K_AF_UNIX &&
          ksa[1] == 0 && ksa[2] == 0 && ksa[3] == 0x01 && ksa[4] == 'N' &&
          ksa[5] == 'S' && ksa[10] == ':' && ksa[11] == 0x01) {
        uint32_t scopy = n - 9u;
        for (uint32_t i = 3; i < scopy; i++) ksa[i] = ksa[i + 9u];
        (void)l_copy_to_user(p, usa, ksa, scopy);
        uint32_t sfull = ulen - 9u;
        (void)l_copy_to_user(p, ulenp, &sfull, 4);
      }
    }
  }
  return l_ret(tf, r);
}

static int l_fd_getsockname(struct process *p, struct trap_frame *tf) {
  return l_fd_sockname(p, tf, 0);
}

static int l_fd_getpeername(struct process *p, struct trap_frame *tf) {
  return l_fd_sockname(p, tf, 1);
}

/* shutdown(fd, how). */
static int l_fd_shutdown(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  int how = (int)l_argi(tf, 1);
  struct socket_pcb *pcb = file_socket_pcb(p, fd);
  if (pcb) return l_ret(tf, net_socket_shutdown(pcb, how));
  return l_ret(tf, file_shutdown(p, fd, how));
}

/* ---- socket options ----------------------------------------------------- */

#define L_SOCKOPT_MAX 256

/* setsockopt(fd, level, optname, const void *val, socklen_t len). */
static int l_fd_setsockopt(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  int level = (int)l_argi(tf, 1);
  int optname = (int)l_argi(tf, 2);
  uint64_t uval = l_arg(tf, 3);
  int64_t len = l_argi(tf, 4);

  if (len < 0) return l_ret(tf, -EINVAL);
  if (linux_netlink_is(p, fd)) return l_ret(tf, 0); /* C1-k4: SO_RCVBUF, NETLINK_* */
  uint8_t kbuf[L_SOCKOPT_MAX];
  int klen = (int)len;
  if (klen > L_SOCKOPT_MAX) klen = L_SOCKOPT_MAX;
  if (klen > 0) {
    if (!uval) return l_ret(tf, -EFAULT);
    int r = l_copy_from_user(p, kbuf, uval, (uint64_t)klen);
    if (r != 0) return l_ret(tf, r);
  }
  struct socket_pcb *pcb = file_socket_pcb(p, fd);
  if (pcb) {
    return l_ret(tf, net_socket_setsockopt(pcb, level, optname,
                                           klen > 0 ? kbuf : NULL, klen));
  }
  return l_ret(tf, file_socket_setopt(p, fd, level, optname, kbuf, klen));
}

/* getsockopt(fd, level, optname, void *val, socklen_t *lenp).  Value-result:
 * the caller's *lenp is the buffer size in and the written size out (Linux
 * truncation semantics). */
static int l_fd_getsockopt(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  int level = (int)l_argi(tf, 1);
  int optname = (int)l_argi(tf, 2);
  uint64_t uval = l_arg(tf, 3);
  uint64_t ulenp = l_arg(tf, 4);

  if (!uval || !ulenp) return l_ret(tf, -EFAULT);
  uint32_t len;
  int r = l_copy_from_user(p, &len, ulenp, sizeof len);
  if (r != 0) return l_ret(tf, r);
  if ((int32_t)len < 0) return l_ret(tf, -EINVAL);
  if (len > L_SOCKOPT_MAX) len = L_SOCKOPT_MAX;

  uint8_t kbuf[L_SOCKOPT_MAX];
  int klen = (int)len;
  struct socket_pcb *pcb = file_socket_pcb(p, fd);
  if (pcb) {
    r = net_socket_getsockopt(pcb, level, optname, kbuf, &klen);
  } else {
    r = file_socket_getopt(p, fd, level, optname, kbuf, &klen);
  }
  if (r != 0) return l_ret(tf, r);
  if (klen < 0) klen = 0;
  if (klen > (int)len) klen = (int)len;

  if (klen > 0 && l_copy_to_user(p, uval, kbuf, (uint64_t)klen) != 0)
    return l_ret(tf, -EFAULT);
  uint32_t out = (uint32_t)klen;
  if (l_copy_to_user(p, ulenp, &out, sizeof out) != 0)
    return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

/* ---- data transfer ------------------------------------------------------ */

/* sendto(44) / recvfrom(45) are send(2)/recv(2) plus an address.  On a
 * connected AF_UNIX stream socket Linux ignores the address on sendto, which
 * is exactly the shape libX11's Xtrans uses (send(fd, buf, n, MSG_NOSIGNAL)
 * becomes sendto(..., NULL, 0)); a directed send to a name is not part of
 * the unix engine and is refused with EOPNOTSUPP rather than silently
 * delivered to the connected peer. */
static int l_fd_sendto(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t ubuf = l_arg(tf, 1);
  int64_t len = l_argi(tf, 2);
  int flags = (int)l_argi(tf, 3);
  uint64_t udest = l_arg(tf, 4);
  int64_t dlen = l_argi(tf, 5);

  if (len < 0) return l_ret(tf, -EINVAL);
  if (linux_netlink_is(p, fd)) { /* C1-k4: a request to the kernel */
    static uint8_t nreq[4096];
    int n = len > (int64_t)sizeof nreq ? (int)sizeof nreq : (int)len;
    if (n > 0 && l_copy_from_user(p, nreq, ubuf, (uint64_t)n) != 0) return l_ret(tf, -EFAULT);
    (void)udest; (void)dlen;
    return l_ret(tf, linux_netlink_send(p, fd, nreq, n));
  }
  if (flags & ~(K_MSG_DONTWAIT | K_MSG_NOSIGNAL)) return l_ret(tf, -EOPNOTSUPP);
  if (len > 0 && !l_user_ok(p, ubuf, (uint64_t)len, 0))
    return l_ret(tf, -EFAULT);

  int issock = l_is_socket(p, fd);
  if (issock < 0) return l_ret(tf, -EBADF);
  if (issock == 0) return l_ret(tf, -ENOTSOCK);

  if (udest != 0 && dlen > 0) {
    struct socket_pcb *pcb = file_socket_pcb(p, fd);
    if (!pcb) return l_ret(tf, -EOPNOTSUPP);
    if (pcb->protocol == IP_PROTO_UDP) {
      if (dlen < 8 || dlen > 128) return l_ret(tf, -EINVAL);
      uint8_t ksa[28];
      int cpy = dlen < 28 ? (int)dlen : 28;
      if (l_copy_from_user(p, ksa, udest, (uint64_t)cpy) != 0)
        return l_ret(tf, -EFAULT);
      uint16_t fam = (uint16_t)(ksa[0] | ((uint16_t)ksa[1] << 8));
      if (len > UDP_MAX_PAYLOAD) return l_ret(tf, -EMSGSIZE);
      uint8_t kpay[1500];
      if (len > 0 && l_copy_from_user(p, kpay, ubuf, (uint64_t)len) != 0)
        return l_ret(tf, -EFAULT);
      uint16_t port_host = (uint16_t)(((uint16_t)ksa[2] << 8) | ksa[3]);
      if (fam == NET_AF_INET6) {
        if (dlen < 28) return l_ret(tf, -EINVAL);
        int nrc = linux_ns_net_check_peer(p, pcb->protocol, 1, 0, ksa + 8,
                                          port_host);
        if (nrc != 0) return l_ret(tf, nrc);
        return l_ret(tf, net_socket_sendto6(pcb, kpay, (uint32_t)len, ksa + 8, port_host));
      }
      if (fam == K_AF_INET) {
        uint32_t ip_be = (uint32_t)ksa[4] | ((uint32_t)ksa[5] << 8) |
                         ((uint32_t)ksa[6] << 16) | ((uint32_t)ksa[7] << 24);
        int nrc = linux_ns_net_check_peer(p, pcb->protocol, 0, ip_be, 0,
                                          port_host);
        if (nrc != 0) return l_ret(tf, nrc);
        return l_ret(tf, net_socket_sendto(pcb, kpay, (uint32_t)len, ip_be, port_host));
      }
      return l_ret(tf, -EAFNOSUPPORT);
    }
  }

  int saved = -1;
  if (flags & K_MSG_DONTWAIT) {
    saved = l_nonblock_push(p, fd);
    if (saved < 0) return l_ret(tf, saved);
  }
  int r = file_write(p, fd, (const void *)ubuf, (int)len, tf);
  l_nonblock_pop(p, fd, saved);
  if (r == -2) return l_park(p, tf);
  if (r == -1) return l_ret(tf, -EBADF); /* fs.c's generic failure code */
  return l_ret(tf, r);
}

static int l_fd_recvfrom(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t ubuf = l_arg(tf, 1);
  int64_t len = l_argi(tf, 2);
  int flags = (int)l_argi(tf, 3);
  uint64_t usrc = l_arg(tf, 4);
  uint64_t ulenp = l_arg(tf, 5);

  if (len < 0) return l_ret(tf, -EINVAL);
  if (flags & ~(K_MSG_DONTWAIT | K_MSG_NOSIGNAL | K_MSG_PEEK))
    return l_ret(tf, -EOPNOTSUPP);
  if (len > 0 && !l_user_ok(p, ubuf, (uint64_t)len, 1))
    return l_ret(tf, -EFAULT);

  int issock = l_is_socket(p, fd);
  if (issock < 0) return l_ret(tf, -EBADF);
  if (issock == 0) return l_ret(tf, -ENOTSOCK);

  int r;
  if (flags & K_MSG_PEEK) {
    struct socket_pcb *ppcb = file_socket_pcb(p, fd);
    if (ppcb) {
      uint8_t pbuf[2048];
      uint32_t want = (len > (int64_t)sizeof(pbuf)) ? (uint32_t)sizeof(pbuf)
                                                    : (uint32_t)len;
      r = net_socket_recv_peek(ppcb, pbuf, want,
                               (flags & K_MSG_DONTWAIT) != 0);
      if (r > 0 && l_copy_to_user(p, ubuf, pbuf, (uint64_t)r) != 0)
        return l_ret(tf, -EFAULT);
    } else {
      r = file_unix_recv_peek(p, fd, ubuf, (int)len,
                              (flags & K_MSG_DONTWAIT) != 0);
    }
  } else {
    int saved = -1;
    if (flags & K_MSG_DONTWAIT) {
      saved = l_nonblock_push(p, fd);
      if (saved < 0) return l_ret(tf, saved);
    }
    /* GB-308: recv target is a user VA too — bounce it like every read. */
    r = file_read_user(p, fd, ubuf, len, tf);
    l_nonblock_pop(p, fd, saved);
  }
  if (r == -2) return l_park(p, tf);
  if (r == -1) return l_ret(tf, -EBADF);

  if (r >= 0 && usrc != 0 && ulenp != 0) {
    /* Best effort, like Linux for a connected socket: the peer's name.  A
     * socket with no peer leaves the address untouched. */
    if (linux_netlink_is(p, fd)) (void)l_nl_name_out(p, fd, 0, usrc, ulenp); /* C1-k4 */
    else {
      struct socket_pcb *pcb = file_socket_pcb(p, fd);
      if (pcb && pcb->family == NET_AF_INET6) {
        uint32_t cap = 0;
        if (l_copy_from_user(p, &cap, ulenp, sizeof cap) == 0 && (int32_t)cap >= 0) {
          uint8_t sa6[28];
          int got_name = 0;
          if (pcb->protocol == IP_PROTO_UDP && pcb->last_rx_port != 0) {
            for (int i = 0; i < 28; i++) sa6[i] = 0;
            sa6[0] = NET_AF_INET6;
            sa6[2] = (uint8_t)(pcb->last_rx_port >> 8);
            sa6[3] = (uint8_t)(pcb->last_rx_port & 0xFF);
            for (int i = 0; i < 16; i++) sa6[8 + i] = pcb->last_rx_ip6[i];
            got_name = 1;
          } else if (net_socket_getname6(pcb, 1, sa6) == 0) {
            got_name = 1;
          }
          if (got_name) {
            uint32_t n = cap < 28u ? cap : 28u;
            if (n > 0) (void)l_copy_to_user(p, usrc, sa6, n);
            uint32_t full = 28;
            (void)l_copy_to_user(p, ulenp, &full, sizeof full);
          }
        }
      } else if (pcb && pcb->protocol == IP_PROTO_UDP && pcb->last_rx_port != 0) {
        uint32_t cap = 0;
        if (l_copy_from_user(p, &cap, ulenp, sizeof cap) == 0 && (int32_t)cap >= 0) {
          uint8_t sa[16];
          for (int i = 0; i < 16; i++) sa[i] = 0;
          sa[0] = NET_AF_INET;
          sa[2] = (uint8_t)(pcb->last_rx_port >> 8);
          sa[3] = (uint8_t)(pcb->last_rx_port & 0xFF);
          sa[4] = (uint8_t)(pcb->last_rx_ip & 0xFF);
          sa[5] = (uint8_t)((pcb->last_rx_ip >> 8) & 0xFF);
          sa[6] = (uint8_t)((pcb->last_rx_ip >> 16) & 0xFF);
          sa[7] = (uint8_t)((pcb->last_rx_ip >> 24) & 0xFF);
          uint32_t n = cap < 16u ? cap : 16u;
          if (n > 0) (void)l_copy_to_user(p, usrc, sa, n);
          uint32_t full = 16;
          (void)l_copy_to_user(p, ulenp, &full, sizeof full);
        }
      } else {
        (void)file_sockname_user(p, fd, 1, usrc, ulenp);
      }
    }
  }
  return l_ret(tf, r);
}

/* sendmsg(46) / recvmsg(47): the native engine takes the guest msghdr
 * directly (structure-identical to Linux's) and owns the iovec/control
 * validation.  Only the guest range of the msghdr itself is checked here. */
static int l_msg_common(struct process *p, struct trap_frame *tf, int recv) {
  int fd = (int)l_argi(tf, 0);
  uint64_t umsg = l_arg(tf, 1);
  int flags = (int)l_argi(tf, 2);

  if (!l_user_ok(p, umsg, sizeof(struct k_msghdr), 1))
    return l_ret(tf, -EFAULT);
  /* AF_INET / AF_INET6 sendmsg & recvmsg (Chrome UDPSocketPosix DNS/QUIC
     and TCPSocketPosix). */
  struct socket_pcb *ipcb = file_socket_pcb(p, fd);
  if (ipcb) {
    if (flags & ~(K_MSG_DONTWAIT | K_MSG_NOSIGNAL | K_MSG_PEEK | K_MSG_TRUNC))
      return l_ret(tf, -EOPNOTSUPP);
    struct k_msghdr imh;
    if (l_copy_from_user(p, &imh, umsg, sizeof imh) != 0)
      return l_ret(tf, -EFAULT);
    if (imh.iovlen > K_IPC_MAX_IOV) return l_ret(tf, -EMSGSIZE);
    struct k_iovec iov[K_IPC_MAX_IOV];
    if (imh.iovlen > 0 &&
        l_copy_from_user(p, iov, imh.iov,
                         imh.iovlen * sizeof(struct k_iovec)) != 0)
      return l_ret(tf, -EFAULT);
    if (!recv) {
      uint8_t sbuf[2048];
      uint32_t tot = 0;
      for (uint64_t i = 0; i < imh.iovlen; i++) {
        if (iov[i].len == 0) continue;
        uint64_t rem = (uint64_t)sizeof(sbuf) - (uint64_t)tot;
        uint32_t take = (iov[i].len < rem) ? (uint32_t)iov[i].len : (uint32_t)rem;
        if (take > 0) {
          if (l_copy_from_user(p, sbuf + tot, iov[i].base, take) != 0)
            return l_ret(tf, -EFAULT);
          tot += take;
        }
        if (tot >= sizeof(sbuf)) break;
      }
      if (imh.name && ipcb->protocol == IP_PROTO_UDP) {
        if (imh.namelen < 8) return l_ret(tf, -EINVAL);
        uint8_t sa[28];
        uint32_t cp = imh.namelen < 28 ? imh.namelen : 28;
        if (l_copy_from_user(p, sa, imh.name, cp) != 0)
          return l_ret(tf, -EFAULT);
        uint16_t af = (uint16_t)(sa[0] | ((uint16_t)sa[1] << 8));
        uint16_t port_host = (uint16_t)(((uint16_t)sa[2] << 8) | sa[3]);
        if (af == NET_AF_INET6 && imh.namelen >= 28) {
          int nrc = linux_ns_net_check_peer(p, IP_PROTO_UDP, 1, 0, sa + 8,
                                            port_host);
          if (nrc != 0) return l_ret(tf, nrc);
          return l_ret(tf, net_socket_sendto6(ipcb, sbuf, tot, sa + 8, port_host));
        }
        if (af == K_AF_INET) {
          uint32_t ip_be = (uint32_t)sa[4] | ((uint32_t)sa[5] << 8) |
                           ((uint32_t)sa[6] << 16) | ((uint32_t)sa[7] << 24);
          int nrc = linux_ns_net_check_peer(p, IP_PROTO_UDP, 0, ip_be, 0,
                                            port_host);
          if (nrc != 0) return l_ret(tf, nrc);
          return l_ret(tf, net_socket_sendto(ipcb, sbuf, tot, ip_be, port_host));
        }
        return l_ret(tf, -EAFNOSUPPORT);
      }
      int saved = -1;
      if (flags & K_MSG_DONTWAIT) {
        saved = l_nonblock_push(p, fd);
        if (saved < 0) return l_ret(tf, saved);
      }
      int wr = net_socket_send(ipcb, sbuf, tot);
      l_nonblock_pop(p, fd, saved);
      return l_ret(tf, wr);
    }
    /* recvmsg on AF_INET / AF_INET6 */
    uint64_t total_cap = 0;
    for (uint64_t i = 0; i < imh.iovlen; i++) {
      if (iov[i].len > 0x7fffffffULL - total_cap) {
        total_cap = 0x7fffffffULL;
        break;
      }
      total_cap += iov[i].len;
    }
    int rr = 0;
    if (imh.iovlen == 1 && !(flags & K_MSG_PEEK)) {
      int saved = -1;
      if (flags & K_MSG_DONTWAIT) {
        saved = l_nonblock_push(p, fd);
        if (saved < 0) return l_ret(tf, saved);
      }
      rr = file_read_user(p, fd, iov[0].base, (int64_t)iov[0].len, tf);
      l_nonblock_pop(p, fd, saved);
      if (rr == -2) return l_park(p, tf);
      if (rr == -1) return l_ret(tf, -EBADF);
    } else if (total_cap > 0) {
      uint8_t rbuf[2048];
      uint32_t want = total_cap > sizeof(rbuf) ? (uint32_t)sizeof(rbuf)
                                               : (uint32_t)total_cap;
      if (flags & K_MSG_PEEK) {
        rr = net_socket_recv_peek(ipcb, rbuf, want,
                                  (flags & K_MSG_DONTWAIT) != 0);
      } else {
        int saved = -1;
        if (flags & K_MSG_DONTWAIT) {
          saved = l_nonblock_push(p, fd);
          if (saved < 0) return l_ret(tf, saved);
        }
        rr = net_socket_recv(ipcb, rbuf, want);
        l_nonblock_pop(p, fd, saved);
        if (rr == -1) rr = -EAGAIN;
      }
      if (rr == -2) return l_park(p, tf);
      if (rr > 0) {
        uint32_t off = 0, rem = (uint32_t)rr;
        for (uint64_t i = 0; i < imh.iovlen && rem > 0; i++) {
          if (iov[i].len == 0) continue;
          uint32_t chunk = (iov[i].len < rem) ? (uint32_t)iov[i].len : rem;
          if (l_copy_to_user(p, iov[i].base, rbuf + off, chunk) != 0)
            return l_ret(tf, -EFAULT);
          off += chunk;
          rem -= chunk;
        }
      }
    }
    if (rr < 0) return l_ret(tf, rr);
    if (imh.name && imh.namelen > 0) {
      if (ipcb->family == NET_AF_INET6) {
        uint8_t sa6[28];
        int got = 0;
        if (ipcb->protocol == IP_PROTO_UDP && ipcb->last_rx_port != 0) {
          for (int k = 0; k < 28; k++) sa6[k] = 0;
          sa6[0] = NET_AF_INET6;
          sa6[2] = (uint8_t)(ipcb->last_rx_port >> 8);
          sa6[3] = (uint8_t)(ipcb->last_rx_port & 0xFF);
          for (int k = 0; k < 16; k++) sa6[8 + k] = ipcb->last_rx_ip6[k];
          got = 1;
        } else if (net_socket_getname6(ipcb, 1, sa6) == 0) {
          got = 1;
        }
        uint32_t full = got ? 28u : 0u;
        uint32_t cp = imh.namelen < full ? imh.namelen : full;
        if (cp > 0 && l_copy_to_user(p, imh.name, sa6, cp) != 0)
          return l_ret(tf, -EFAULT);
        if (l_copy_to_user(p, umsg + offsetof(struct k_msghdr, namelen),
                           &full, sizeof full) != 0)
          return l_ret(tf, -EFAULT);
      } else {
        uint8_t sa4[16];
        int got = 0;
        if (ipcb->protocol == IP_PROTO_UDP && ipcb->last_rx_port != 0) {
          for (int k = 0; k < 16; k++) sa4[k] = 0;
          sa4[0] = NET_AF_INET;
          sa4[2] = (uint8_t)(ipcb->last_rx_port >> 8);
          sa4[3] = (uint8_t)(ipcb->last_rx_port & 0xFF);
          sa4[4] = (uint8_t)(ipcb->last_rx_ip & 0xFF);
          sa4[5] = (uint8_t)((ipcb->last_rx_ip >> 8) & 0xFF);
          sa4[6] = (uint8_t)((ipcb->last_rx_ip >> 16) & 0xFF);
          sa4[7] = (uint8_t)((ipcb->last_rx_ip >> 24) & 0xFF);
          got = 1;
        } else if (net_socket_getname(ipcb, 1, sa4) == 0) {
          got = 1;
        }
        uint32_t full = got ? 16u : 0u;
        uint32_t cp = imh.namelen < full ? imh.namelen : full;
        if (cp > 0 && l_copy_to_user(p, imh.name, sa4, cp) != 0)
          return l_ret(tf, -EFAULT);
        if (l_copy_to_user(p, umsg + offsetof(struct k_msghdr, namelen),
                           &full, sizeof full) != 0)
          return l_ret(tf, -EFAULT);
      }
    }
    uint64_t zero_ctl = 0;
    int32_t zero_fl = 0;
    if (l_copy_to_user(p, umsg + offsetof(struct k_msghdr, controllen),
                       &zero_ctl, sizeof zero_ctl) != 0)
      return l_ret(tf, -EFAULT);
    if (l_copy_to_user(p, umsg + offsetof(struct k_msghdr, flags),
                       &zero_fl, sizeof zero_fl) != 0)
      return l_ret(tf, -EFAULT);
    return l_ret(tf, rr);
  }
  int nl = linux_netlink_is(p, fd);
  struct k_msghdr mh;
  if (nl && l_copy_from_user(p, &mh, umsg, sizeof mh) != 0) return l_ret(tf, -EFAULT);
  if (nl && !recv) { /* C1-k4: gather the request datagram, answer it */
    static uint8_t nreq[4096];
    int n = 0;
    for (uint64_t i = 0; i < mh.iovlen && i < 64; i++) {
      uint64_t iv[2];
      if (l_copy_from_user(p, iv, mh.iov + i * 16, 16) != 0) return l_ret(tf, -EFAULT);
      uint64_t take = iv[1];
      if (take > sizeof nreq - (uint64_t)n) take = sizeof nreq - (uint64_t)n;
      if (take && l_copy_from_user(p, nreq + n, iv[0], take) != 0) return l_ret(tf, -EFAULT);
      n += (int)take;
    }
    return l_ret(tf, linux_netlink_send(p, fd, nreq, n));
  }
  if (nl && recv) {
    /* the unix engine refuses msg_name/msg_namelen (connected sockets
       only): hide them for the call and answer the name ourselves below */
    uint64_t z[2] = {0, 0};
    (void)l_copy_to_user(p, umsg, z, 12);
  }
  int r = recv ? file_recvmsg(p, fd, umsg, flags)
               : file_sendmsg(p, fd, umsg, flags);
  if (nl && recv)
    (void)l_copy_to_user(p, umsg, &mh, 12); /* name + namelen back */
  if (r == -2) return l_park(p, tf);
  if (nl && recv && mh.name && r >= 0) {
    uint8_t sa[12];
    linux_netlink_name(p, fd, 0, sa);
    uint32_t n = mh.namelen < 12 ? mh.namelen : 12;
    if (n) (void)l_copy_to_user(p, mh.name, sa, n);
    uint32_t full = 12;
    (void)l_copy_to_user(p, umsg + 8, &full, 4);
  }
  return l_ret(tf, r);
}

static int l_fd_sendmsg(struct process *p, struct trap_frame *tf) {
  return l_msg_common(p, tf, 0);
}

static int l_fd_recvmsg(struct process *p, struct trap_frame *tf) {
  return l_msg_common(p, tf, 1);
}

/* ---- descriptor bookkeeping --------------------------------------------- */

/* dup(fd). */
static int l_fd_dup(struct process *p, struct trap_frame *tf) {
  return l_ret(tf, file_dup(p, (int)l_argi(tf, 0)));
}

/* dup2(oldfd, newfd). */
static int l_fd_dup2(struct process *p, struct trap_frame *tf) {
  int r = file_dup2(p, (int)l_argi(tf, 0), (int)l_argi(tf, 1));
  if (r == -EINVAL) r = -EBADF; /* fs.c's range error; Linux says EBADF */
  return l_ret(tf, r);
}

/* dup3(oldfd, newfd, flags): dup2 restricted to O_CLOEXEC, and
 * oldfd == newfd is EINVAL (not a no-op, as in dup2). */
static int l_fd_dup3(struct process *p, struct trap_frame *tf) {
  int oldfd = (int)l_argi(tf, 0);
  int newfd = (int)l_argi(tf, 1);
  int flags = (int)l_argi(tf, 2);

  if (flags & ~L_O_CLOEXEC) return l_ret(tf, -EINVAL);
  if (oldfd == newfd) return l_ret(tf, -EINVAL);
  int r = file_dup2(p, oldfd, newfd);
  if (r == -EINVAL) return l_ret(tf, -EBADF);
  if (r < 0) return l_ret(tf, r);
  if (flags & L_O_CLOEXEC)
    (void)file_fcntl(p, r, K_F_SETFD, K_FD_CLOEXEC);
  return l_ret(tf, r);
}

/* pipe2(int fds[2], int flags).  fs.c's file_pipe() has no flags parameter,
 * so O_NONBLOCK / O_CLOEXEC / O_DIRECT are applied to the fresh fds afterwards. */
static int l_fd_pipe2(struct process *p, struct trap_frame *tf) {
  uint64_t ufds = l_arg(tf, 0);
  int flags = (int)l_argi(tf, 1);

  if (flags & ~(L_O_NONBLOCK | L_O_CLOEXEC | L_O_DIRECT)) return l_ret(tf, -EINVAL);
  if (!ufds || (ufds & 3) != 0 || !l_user_ok(p, ufds, 2 * sizeof(int), 1))
    return l_ret(tf, -EFAULT);

  int kfds[2] = {-1, -1};
  int r = file_pipe(p, kfds);
  if (r != 0) return l_ret(tf, r < -1 ? r : -EMFILE); /* C1-k5: EMFILE/ENFILE */
  uint32_t r_fl = (flags & L_O_NONBLOCK) ? (uint32_t)K_O_NONBLOCK : 0u;
  uint32_t w_fl = r_fl | ((flags & L_O_DIRECT) ? (uint32_t)K_O_DIRECT : 0u);
  if (r_fl)
    (void)file_fcntl(p, kfds[0], K_F_SETFL, r_fl);
  if (w_fl)
    (void)file_fcntl(p, kfds[1], K_F_SETFL, w_fl);
  if (flags & L_O_CLOEXEC) {
    (void)file_fcntl(p, kfds[0], K_F_SETFD, K_FD_CLOEXEC);
    (void)file_fcntl(p, kfds[1], K_F_SETFD, K_FD_CLOEXEC);
  }
  if (l_copy_to_user(p, ufds, kfds, sizeof kfds) != 0) {
    (void)file_close(p, kfds[0]);
    (void)file_close(p, kfds[1]);
    return l_ret(tf, -EFAULT);
  }
  return l_ret(tf, 0);
}

/* close_range(first, last, flags).  CLOSE_RANGE_UNSHARE is accepted and
 * ignored: a compat process has no shared fd table to unshare from. */
static int l_fd_close_range(struct process *p, struct trap_frame *tf) {
  uint32_t first = (uint32_t)l_arg(tf, 0);
  uint32_t last = (uint32_t)l_arg(tf, 1);
  uint32_t flags = (uint32_t)l_arg(tf, 2);

  if (flags & ~(L_CLOSE_RANGE_UNSHARE | L_CLOSE_RANGE_CLOEXEC))
    return l_ret(tf, -EINVAL);
  if (first > last) return l_ret(tf, -EINVAL);
  if (last >= (uint32_t)MAX_OPEN_FDS) last = (uint32_t)MAX_OPEN_FDS - 1;
  /* L57: record the call itself -- a whole-range close is exactly the kind of
   * sweep that can kill a peer thread's live fd, and one row proves whether
   * it happens at all. */
  {
    extern void fs_fd_ev_range(struct process *, int, int);
    fs_fd_ev_range(p, (int)first, (int)last);
  }

  struct process *pg = process_group(p);
  for (uint32_t fd = first; fd <= last; fd++) {
    /* C1-k5: 4096 slots -- skip the closed ones (and never mark a closed
       slot CLOEXEC: the next fd allocated there would inherit the bit). */
    if (pg && pg->open_fds[fd] == -1) continue;
    if (flags & L_CLOSE_RANGE_CLOEXEC)
      (void)file_fcntl(p, (int)fd, K_F_SETFD, K_FD_CLOEXEC);
    else
      (void)file_close(p, (int)fd); /* EBADF for a closed slot: skip it */
  }
  return l_ret(tf, 0);
}

/* ---- readiness ---------------------------------------------------------- */

/* poll(struct pollfd *fds, nfds_t nfds, int timeout_ms).  fs.c's engine
 * writes revents through the guest pointer (the same pointer the native
 * sys_poll passes), so only the range/alignment is checked here.
 * C1-k5: nfds is bounded by RLIMIT_NOFILE (Linux do_sys_poll: EINVAL above
 * it), not by the native 256-entry cap. */
static int l_poll_common(struct process *p, struct trap_frame *tf, uint64_t ufds,
                         int64_t nfds, int64_t timeout_us) {
  if (nfds < 0 || nfds > (int64_t)process_fd_limit(process_group(p)))
    return l_ret(tf, -EINVAL);
  if (nfds > 0) {
    if (!ufds || (ufds & 3) != 0) return l_ret(tf, -EFAULT);
    if (!l_user_ok(p, ufds, (uint64_t)nfds * sizeof(struct k_pollfd), 1))
      return l_ret(tf, -EFAULT);
  }
  int r = file_poll_us(p, (struct k_pollfd *)ufds, (int)nfds, timeout_us);
  if (r == -2) return l_park(p, tf);
  return l_ret(tf, r);
}

static int l_fd_poll(struct process *p, struct trap_frame *tf) {
  int tmo = (int)l_argi(tf, 2); /* ms; any negative value is "forever" */
  return l_poll_common(p, tf, l_arg(tf, 0), l_argi(tf, 1),
                       tmo < 0 ? -1 : (int64_t)tmo * 1000);
}

/* C1-k5: ppoll(fds, nfds, const struct timespec *tmo, sigmask, sigsetsize).
 * A NULL timeout waits forever.  C1-k7 (OpenSSH serverloop): the temporary
 * signal mask IS applied for the duration of the wait, and the pre-call mask
 * is restored when the wait returns normally or before the interrupting
 * signal's handler frame is built (see linux_compat_signal_deliver).  OpenSSH
 * blocks SIGCHLD around collect_children() and passes the old (unblocked)
 * mask to ppoll; without this swap SIGCHLD stayed blocked and sshd-session
 * never saw its child exit (sessions hung after medium-length commands). */
extern uint64_t linux_compat_sigmask_get(struct process *p);
extern void linux_compat_sigmask_set(struct process *p, uint64_t mask);

static int l_poll_mask_begin(struct process *p, uint64_t usigmask,
                             uint64_t sigsetsize) {
  if (!usigmask) return 0;
  if (sigsetsize != 8) return -EINVAL;
  uint64_t nm;
  if (l_copy_from_user(p, &nm, usigmask, sizeof nm) != 0) return -EFAULT;
  nm &= ~((1ull << (L_SIGKILL - 1)) | (1ull << (L_SIGSTOP - 1)));
  if (!p->sig_poll_mask_active) {
    p->sig_poll_saved_mask = linux_compat_sigmask_get(p);
    p->sig_poll_mask_active = 1;
  }
  linux_compat_sigmask_set(p, nm);
  return 0;
}

/* Restore the pre-call mask after a completed wait.  If the syscall was
 * interrupted (-EINTR) by a deliverable signal, leave the temporary mask
 * active: linux_compat_signal_deliver() restores the saved mask at the point
 * the handler frame is built, matching Linux's order. */
static void l_poll_mask_done(struct process *p, struct trap_frame *tf) {
  if (!p->sig_poll_mask_active) return;
  if ((int64_t)tf->regs[0] == -EINTR && linux_compat_sig_deliverable(p))
    return;
  linux_compat_sigmask_set(p, p->sig_poll_saved_mask);
  p->sig_poll_mask_active = 0;
  p->sig_poll_saved_mask = 0;
}

static int l_fd_ppoll(struct process *p, struct trap_frame *tf) {
  int64_t us = -1;
  int err = l_timeout_us(p, l_arg(tf, 2), 1, &us);
  if (err != 0) return l_ret(tf, err);
  if (l_arg(tf, 3)) {
    err = l_poll_mask_begin(p, l_arg(tf, 3), l_arg(tf, 4));
    if (err != 0) return l_ret(tf, err);
  }
  int r = l_poll_common(p, tf, l_arg(tf, 0), l_argi(tf, 1), us);
  l_poll_mask_done(p, tf);
  return r;
}

/* select(23) / pselect6(270).  C1-k5: Linux semantics for any nfds: the sets
 * are FDS_BYTES(nfds) = ceil(nfds/64) longs (a glibc fd_set is 1024 bits, a
 * program that wants more passes a bigger array), nfds is clamped to the fd
 * table (Linux clamps to the table's max_fds), and only the first nfds bits
 * are examined or written back.  The kernel copies hold up to MAX_OPEN_FDS
 * bits (3 x 512 bytes on the syscall stack). */
#define L_SEL_WORDS64 ((MAX_OPEN_FDS + 63) / 64)
static int l_select_common(struct process *p, struct trap_frame *tf,
                           int is_timespec) {
  int64_t nfds = l_argi(tf, 0);
  uint64_t urd = l_arg(tf, 1);
  uint64_t uwr = l_arg(tf, 2);
  uint64_t uex = l_arg(tf, 3);
  uint64_t utimeout = l_arg(tf, 4);

  if (nfds < 0) return l_ret(tf, -EINVAL);
  if (nfds > (int64_t)MAX_OPEN_FDS) nfds = MAX_OPEN_FDS;

  int64_t us = -1;
  int err = l_timeout_us(p, utimeout, is_timespec, &us);
  if (err != 0) return l_ret(tf, err);

  uint64_t rd[L_SEL_WORDS64], wr[L_SEL_WORDS64], ex[L_SEL_WORDS64];
  int nl = (int)((nfds + 63) / 64);
  uint64_t bytes = (uint64_t)nl * 8u;
  uint64_t *prd = 0, *pwr = 0, *pex = 0;
  if (urd && nl) {
    if (l_copy_from_user(p, rd, urd, bytes) != 0) return l_ret(tf, -EFAULT);
    prd = rd;
  }
  if (uwr && nl) {
    if (l_copy_from_user(p, wr, uwr, bytes) != 0) return l_ret(tf, -EFAULT);
    pwr = wr;
  }
  if (uex && nl) {
    if (l_copy_from_user(p, ex, uex, bytes) != 0) return l_ret(tf, -EFAULT);
    pex = ex;
  }
  /* Bits at or past nfds are not examined (Linux); they come back as 0 in
     the last long, as Linux's whole-long write-back leaves them. */
  if (nl && (nfds & 63)) {
    uint64_t mask = (1ull << (nfds & 63)) - 1;
    if (prd) rd[nl - 1] &= mask;
    if (pwr) wr[nl - 1] &= mask;
    if (pex) ex[nl - 1] &= mask;
  }

  /* x86_64 is little-endian: a long array is the same bits as 2*nl u32. */
  int r = file_select_words_us(p, (int)nfds, (uint32_t *)(void *)prd, (uint32_t *)(void *)pwr,
                               (uint32_t *)(void *)pex, nl * 2, us);
  if (r == -2) return l_park(p, tf);
  if (r >= 0) {
    /* Ready sets (or all-zero on timeout) go back to the guest: exactly
       FDS_BYTES(nfds), as Linux writes them. */
    if (prd && l_copy_to_user(p, urd, prd, bytes) != 0) return l_ret(tf, -EFAULT);
    if (pwr && l_copy_to_user(p, uwr, pwr, bytes) != 0) return l_ret(tf, -EFAULT);
    if (pex && l_copy_to_user(p, uex, pex, bytes) != 0) return l_ret(tf, -EFAULT);
  }
  return l_ret(tf, r);
}

static int l_fd_select(struct process *p, struct trap_frame *tf) {
  return l_select_common(p, tf, 0);
}

/* pselect6's sixth argument is {const sigset_t *ss; size_t ss_len;} in the
 * kernel ABI (x86_64 psABI); apply ss as a temporary mask like ppoll. */
static int l_fd_pselect6(struct process *p, struct trap_frame *tf) {
  uint64_t sigarg = l_arg(tf, 5);
  if (sigarg) {
    uint64_t pair[2];
    if (l_copy_from_user(p, pair, sigarg, sizeof pair) != 0)
      return l_ret(tf, -EFAULT);
    if (pair[0]) {
      int err = l_poll_mask_begin(p, pair[0], pair[1]);
      if (err != 0) return l_ret(tf, err);
    }
  }
  int r = l_select_common(p, tf, 1);
  l_poll_mask_done(p, tf);
  return r;
}

/* C1-k5 (C8-game: the wineserver calls it once per boot): fadvise64(fd,
 * offset, len, advice).  Advice is only a hint and this kernel has no
 * readahead policy to tune, so a valid call is 0 -- Linux's answers for the
 * invalid ones: EBADF for a closed fd, ESPIPE for a pipe, EINVAL for an
 * unknown advice (POSIX_FADV_NORMAL..NOREUSE = 0..5) or a negative len. */
static int l_fd_fadvise64(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  int64_t len = l_argi(tf, 2);
  int advice = (int)l_argi(tf, 3);
  struct process *pg = process_group(p);
  if (!pg || fd < 0 || fd >= MAX_OPEN_FDS || pg->open_fds[fd] < 0)
    return l_ret(tf, -EBADF);
  if (file_gfd_is_pipe(pg->open_fds[fd]) ||
      file_fd_type(p, fd) == (int)FILE_TYPE_FIFO)
    return l_ret(tf, -ESPIPE);
  if (advice < 0 || advice > 5 || len < 0) return l_ret(tf, -EINVAL);
  return l_ret(tf, 0);
}

/* fallocate(285): glibc's posix_fallocate() only runs its userspace write/grow
 * fallback when the kernel returns -EOPNOTSUPP (NOT -ENOSYS, which glibc
 * returns straight to callers like Mesa's disk_cache_os.c).  Return -EBADF
 * for closed descriptors, -EINVAL for negative offset/len, and -EOPNOTSUPP
 * otherwise so standard fallbacks run cleanly. */
static int l_fd_fallocate(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  int64_t offset = l_argi(tf, 2);
  int64_t len = l_argi(tf, 3);
  struct process *pg = process_group(p);
  if (!pg || fd < 0 || fd >= MAX_OPEN_FDS || pg->open_fds[fd] < 0)
    return l_ret(tf, -EBADF);
  if (offset < 0 || len <= 0)
    return l_ret(tf, -EINVAL);
  return l_ret(tf, -EOPNOTSUPP);
}

/* ---- Linux PTY (/dev/ptmx + /dev/pts/<N>) ------------------------------- */

#define L_PTY_MAX 32
#define L_PTY_BUF_SIZE 16384u
#define L_PTY_CANON_MAX 4096u
#define L_PTY_PAGES 9u /* 4 pages m2s + 4 pages s2m + 1 page canon */

#ifndef L_TCSETSW
#define L_TCSETSW 0x5403u
#endif
#ifndef L_TCSETSF
#define L_TCSETSF 0x5404u
#endif
#ifndef L_TCGETS2
#define L_TCGETS2 0x802C542Au
#endif
#ifndef L_TCSETS2
#define L_TCSETS2 0x402C542Bu
#endif
#ifndef L_TCSETSW2
#define L_TCSETSW2 0x402C542Cu
#endif
#ifndef L_TCSETSF2
#define L_TCSETSF2 0x402C542Du
#endif
#ifndef L_TCFLSH
#define L_TCFLSH 0x540Bu
#endif
#ifndef L_TIOCSCTTY
#define L_TIOCSCTTY 0x540Eu
#endif
#ifndef L_TIOCGPGRP
#define L_TIOCGPGRP 0x540Fu
#endif
#ifndef L_TIOCSPGRP
#define L_TIOCSPGRP 0x5410u
#endif
#ifndef L_TIOCOUTQ
#define L_TIOCOUTQ 0x5411u
#endif
#ifndef L_TIOCSWINSZ
#define L_TIOCSWINSZ 0x5414u
#endif
#ifndef L_TIOCNOTTY
#define L_TIOCNOTTY 0x5422u
#endif
#ifndef L_TIOCGPTN
#define L_TIOCGPTN 0x80045430u
#endif
#ifndef L_TIOCSPTLCK
#define L_TIOCSPTLCK 0x40045431u
#endif
#ifndef L_TIOCGPTLCK
#define L_TIOCGPTLCK 0x80045439u
#endif
#ifndef L_TIOCGPTPEER
#define L_TIOCGPTPEER 0x5441u
#endif

/* Linux x86_64 termios bitflags (verified against Debian 13 asm/termbits.h). */
#define L_ICRNL 0x0100u
#define L_OPOST 0x0001u
#define L_ONLCR 0x0004u
#define L_ISIG  0x0001u
#define L_ICANON 0x0002u
#define L_ECHO  0x0008u
#define L_ECHOE 0x0010u
#define L_ECHOK 0x0020u
#define L_NOFLSH 0x0080u

#define L_VINTR  0
#define L_VQUIT  1
#define L_VERASE 2
#define L_VKILL  3
#define L_VEOF   4
#define L_VSUSP  10
#define L_VEOL   11

struct l_k_termios {
  uint32_t c_iflag;
  uint32_t c_oflag;
  uint32_t c_cflag;
  uint32_t c_lflag;
  uint8_t c_line;
  uint8_t c_cc[19];
};

struct l_k_termios2 {
  uint32_t c_iflag;
  uint32_t c_oflag;
  uint32_t c_cflag;
  uint32_t c_lflag;
  uint8_t c_line;
  uint8_t c_cc[19];
  uint32_t c_ispeed;
  uint32_t c_ospeed;
};

struct l_k_winsize {
  uint16_t ws_row;
  uint16_t ws_col;
  uint16_t ws_xpixel;
  uint16_t ws_ypixel;
};

struct l_pty {
  spinlock_t lock;
  int active;
  int master_refs;
  int slave_refs;
  int slave_ever_opened;
  int locked;
  int pgid;
  int session_pid;
  uint32_t uid;
  uint32_t gid;
  uint32_t mode;
  uint64_t pa;
  uint8_t *m2s_buf;
  uint8_t *s2m_buf;
  uint8_t *canon_buf;
  uint32_t m2s_head;
  uint32_t m2s_tail;
  uint32_t m2s_count;
  uint32_t s2m_head;
  uint32_t s2m_tail;
  uint32_t s2m_count;
  uint32_t canon_len;
  uint32_t eof_pending;
  uint32_t rx_gen;
  uint32_t tx_gen;
  struct l_k_termios2 termios;
  struct l_k_winsize winsize;
};

static struct l_pty g_ptys[L_PTY_MAX];
static volatile int g_pty_init_state;

extern void linux_cred_get_ids(struct process *p, uint32_t *uid_out,
                               uint32_t *gid_out) __attribute__((weak));

static void pty_init_once(void) {
  if (__atomic_load_n(&g_pty_init_state, __ATOMIC_ACQUIRE) == 2) return;
  if (__atomic_exchange_n(&g_pty_init_state, 1, __ATOMIC_ACQ_REL) == 0) {
    for (int i = 0; i < L_PTY_MAX; i++) {
      spinlock_init(&g_ptys[i].lock);
      lock_register(&g_ptys[i].lock, "pty_slot", LOCK_RANK_BACKEND, LOCK_CLASS_PROCESS);
      g_ptys[i].active = 0;
    }
    __atomic_store_n(&g_pty_init_state, 2, __ATOMIC_RELEASE);
  } else {
    while (__atomic_load_n(&g_pty_init_state, __ATOMIC_ACQUIRE) != 2) {
      __asm__ volatile("" ::: "memory");
    }
  }
}

static void pty_free_pages(uint64_t pa) {
  if (!pa) return;
  for (uint32_t k = 0; k < L_PTY_PAGES; k++)
    frame_free(pa + (uint64_t)k * 4096ULL);
}

static void pty_default_termios(struct l_k_termios2 *t) {
  for (unsigned i = 0; i < sizeof(*t); i++) ((uint8_t *)t)[i] = 0;
  t->c_iflag = L_ICRNL | 0x0400u; /* ICRNL | IXON */
  t->c_oflag = L_OPOST | L_ONLCR;
  t->c_cflag = 0x04BFu; /* B38400 | CS8 | CREAD | HUPCL */
  t->c_lflag = 0x8A3Bu; /* ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN */
  t->c_cc[L_VINTR] = 3;
  t->c_cc[L_VQUIT] = 28;
  t->c_cc[L_VERASE] = 127;
  t->c_cc[L_VKILL] = 21;
  t->c_cc[L_VEOF] = 4;
  t->c_cc[5] = 0; /* VTIME */
  t->c_cc[6] = 1; /* VMIN */
  t->c_cc[8] = 17; /* VSTART */
  t->c_cc[9] = 19; /* VSTOP */
  t->c_cc[L_VSUSP] = 26;
  t->c_cc[12] = 18; /* VREPRINT */
  t->c_cc[13] = 15; /* VDISCARD */
  t->c_cc[14] = 23; /* VWERASE */
  t->c_cc[15] = 22; /* VLNEXT */
  t->c_ispeed = 38400u;
  t->c_ospeed = 38400u;
}

static void pty_set_path_pts(char *out, int cap, int num) {
  static const char pfx[] = "/dev/pts/";
  int i = 0;
  for (; pfx[i] && i < cap - 4; i++) out[i] = pfx[i];
  if (num >= 10 && i < cap - 2) out[i++] = (char)('0' + (num / 10));
  if (i < cap - 1) out[i++] = (char)('0' + (num % 10));
  out[i] = '\0';
}

static int pty_ring_push(uint8_t *buf, uint32_t *tail, uint32_t *count, uint8_t b) {
  if (*count >= L_PTY_BUF_SIZE) return -1;
  buf[*tail] = b;
  *tail = (*tail + 1u) % L_PTY_BUF_SIZE;
  (*count)++;
  return 0;
}

static int pty_ring_pop(const uint8_t *buf, uint32_t *head, uint32_t *count, uint8_t *out) {
  if (*count == 0) return -1;
  *out = buf[*head];
  *head = (*head + 1u) % L_PTY_BUF_SIZE;
  (*count)--;
  return 0;
}

static void pty_s2m_emit_opost(struct l_pty *pt, uint8_t ch) {
  if (ch == '\n' && (pt->termios.c_oflag & (L_OPOST | L_ONLCR)) == (L_OPOST | L_ONLCR)) {
    (void)pty_ring_push(pt->s2m_buf, &pt->s2m_tail, &pt->s2m_count, '\r');
    (void)pty_ring_push(pt->s2m_buf, &pt->s2m_tail, &pt->s2m_count, '\n');
  } else {
    (void)pty_ring_push(pt->s2m_buf, &pt->s2m_tail, &pt->s2m_count, ch);
  }
}

static void pty_flush_canon_locked(struct l_pty *pt) {
  uint32_t i = 0;
  while (i < pt->canon_len && pt->m2s_count < L_PTY_BUF_SIZE) {
    (void)pty_ring_push(pt->m2s_buf, &pt->m2s_tail, &pt->m2s_count, pt->canon_buf[i++]);
  }
  if (i > 0 && i < pt->canon_len) {
    uint32_t rem = pt->canon_len - i;
    for (uint32_t j = 0; j < rem; j++) pt->canon_buf[j] = pt->canon_buf[i + j];
    pt->canon_len = rem;
  } else if (i == pt->canon_len) {
    pt->canon_len = 0;
  }
}

static int pty_copy_in(struct process *cur, void *kdst, const void *src,
                       int off, int n) {
  if (n <= 0) return 0;
  if (cur && cur->as)
    return l_copy_from_user(cur, kdst, (uint64_t)(uintptr_t)src + (uint64_t)off,
                            (uint64_t)n);
  const uint8_t *s = (const uint8_t *)src + off;
  uint8_t *d = (uint8_t *)kdst;
  for (int i = 0; i < n; i++) d[i] = s[i];
  return 0;
}

static int pty_copy_out(struct process *cur, void *dst, int off,
                        const void *ksrc, int n) {
  if (n <= 0) return 0;
  if (cur && cur->as)
    return l_copy_to_user(cur, (uint64_t)(uintptr_t)dst + (uint64_t)off, ksrc,
                          (uint64_t)n);
  uint8_t *d = (uint8_t *)dst + off;
  const uint8_t *s = (const uint8_t *)ksrc;
  for (int i = 0; i < n; i++) d[i] = s[i];
  return 0;
}

int l_pty_open_ptmx(struct file *f, struct process *cur, uint32_t flags) {
  pty_init_once();
  uint64_t pa = frame_alloc_contig((int)L_PTY_PAGES);
  if (!pa) return -ENOMEM;

  uint32_t uid = 0, gid = 0;
  if (linux_cred_get_ids) linux_cred_get_ids(cur, &uid, &gid);

  int slot = -1;
  for (int i = 0; i < L_PTY_MAX; i++) {
    struct l_pty *pt = &g_ptys[i];
    spinlock_acquire(&pt->lock);
    if (!pt->active) {
      slot = i;
      pt->active = 1;
      pt->master_refs = 1;
      pt->slave_refs = 0;
      pt->slave_ever_opened = 0;
      pt->locked = 1;
      pt->pgid = 0;
      pt->session_pid = 0;
      pt->uid = uid;
      pt->gid = 5u; /* standard Linux tty gid */
      pt->mode = 0620u;
      pt->pa = pa;
      uint8_t *base = (uint8_t *)phys_to_virt(pa);
      pt->m2s_buf = base;
      pt->s2m_buf = base + L_PTY_BUF_SIZE;
      pt->canon_buf = base + 2u * L_PTY_BUF_SIZE;
      pt->m2s_head = pt->m2s_tail = pt->m2s_count = 0;
      pt->s2m_head = pt->s2m_tail = pt->s2m_count = 0;
      pt->canon_len = 0;
      pt->eof_pending = 0;
      pt->rx_gen = 1;
      pt->tx_gen = 1;
      pty_default_termios(&pt->termios);
      pt->winsize.ws_row = 24;
      pt->winsize.ws_col = 80;
      pt->winsize.ws_xpixel = 0;
      pt->winsize.ws_ypixel = 0;
      spinlock_release(&pt->lock);
      break;
    }
    spinlock_release(&pt->lock);
  }
  if (slot < 0) {
    pty_free_pages(pa);
    return -ENOSPC;
  }

  f->type = FILE_TYPE_PTY;
  f->pty.slot = slot;
  f->pty.is_master = 1;
  f->open_flags = flags;
  static const char ptmx_path[] = "/dev/ptmx";
  for (int i = 0; i < (int)sizeof(ptmx_path); i++) f->path[i] = ptmx_path[i];
  return 0;
}

int l_pty_open_slave(struct file *f, struct process *cur, int pty_num,
                     uint32_t flags) {
  (void)cur;
  pty_init_once();
  if (pty_num < 0 || pty_num >= L_PTY_MAX) return -ENOENT;

  struct l_pty *pt = &g_ptys[pty_num];
  spinlock_acquire(&pt->lock);
  if (!pt->active) {
    spinlock_release(&pt->lock);
    return -ENOENT;
  }
  if (pt->locked) {
    spinlock_release(&pt->lock);
    return -EIO;
  }
  pt->slave_refs++;
  pt->slave_ever_opened = 1;
  pt->rx_gen++;
  pt->tx_gen++;
  spinlock_release(&pt->lock);

  f->type = FILE_TYPE_PTY;
  f->pty.slot = pty_num;
  f->pty.is_master = 0;
  f->open_flags = flags;
  pty_set_path_pts(f->path, (int)sizeof(f->path), pty_num);
  poll_notify_obj(pt);
  return 0;
}

void l_pty_release(int slot, int is_master) {
  if (slot < 0 || slot >= L_PTY_MAX) return;
  pty_init_once();
  uint64_t free_pa = 0;

  struct l_pty *pt = &g_ptys[slot];
  spinlock_acquire(&pt->lock);
  if (is_master) {
    if (pt->master_refs > 0) pt->master_refs--;
  } else {
    if (pt->slave_refs > 0) pt->slave_refs--;
  }
  pt->rx_gen++;
  pt->tx_gen++;
  if (pt->active && pt->master_refs == 0 && pt->slave_refs == 0) {
    free_pa = pt->pa;
    pt->pa = 0;
    pt->m2s_buf = 0;
    pt->s2m_buf = 0;
    pt->canon_buf = 0;
    pt->active = 0;
  }
  spinlock_release(&pt->lock);

  if (free_pa) pty_free_pages(free_pa);
  poll_notify_obj(pt);
}

const void *l_pty_poll_key(struct file *f) {
  if (!f || f->type != FILE_TYPE_PTY) return 0;
  if (f->pty.slot < 0 || f->pty.slot >= L_PTY_MAX) return 0;
  return &g_ptys[f->pty.slot];
}

int l_pty_avail(struct file *f) {
  if (!f || f->type != FILE_TYPE_PTY) return -EBADF;
  int slot = f->pty.slot;
  if (slot < 0 || slot >= L_PTY_MAX) return -EBADF;
  pty_init_once();
  struct l_pty *pt = &g_ptys[slot];
  spinlock_acquire(&pt->lock);
  int avail = 0;
  if (pt->active)
    avail = (int)(f->pty.is_master ? pt->s2m_count : pt->m2s_count);
  spinlock_release(&pt->lock);
  return avail;
}

void l_pty_poll_probe(struct file *f, int *r, int *w, int *e, int *hup,
                      uint32_t *rx_gen, uint32_t *tx_gen) {
  if (!f || f->type != FILE_TYPE_PTY) return;
  int slot = f->pty.slot;
  if (slot < 0 || slot >= L_PTY_MAX) return;
  pty_init_once();
  struct l_pty *pt = &g_ptys[slot];
  spinlock_acquire(&pt->lock);
  if (!pt->active) {
    *hup = 1;
    spinlock_release(&pt->lock);
    return;
  }
  if (f->pty.is_master) {
    int peer_closed = (pt->slave_ever_opened && pt->slave_refs == 0);
    if (pt->s2m_count > 0) *r = 1;
    if (peer_closed) {
      *hup = 1;
      *r = 1;
    } else if (pt->m2s_count < L_PTY_BUF_SIZE) {
      *w = 1;
    }
    if (rx_gen) *rx_gen = pt->rx_gen;
    if (tx_gen) *tx_gen = pt->tx_gen;
  } else {
    int peer_closed = (pt->master_refs == 0);
    if (pt->m2s_count > 0 || pt->eof_pending > 0) *r = 1;
    if (peer_closed) {
      *hup = 1;
      *r = 1;
      *e = 1;
    } else if (pt->s2m_count < L_PTY_BUF_SIZE) {
      *w = 1;
    }
    if (rx_gen) *rx_gen = pt->rx_gen;
    if (tx_gen) *tx_gen = pt->tx_gen;
  }
  spinlock_release(&pt->lock);
}

int l_pty_stat_fd(struct file *f, struct k_stat *st, int *errp) {
  if (!f || f->type != FILE_TYPE_PTY || !st) {
    if (errp) *errp = EBADF;
    return -1;
  }
  int slot = f->pty.slot;
  if (slot < 0 || slot >= L_PTY_MAX) {
    if (errp) *errp = EBADF;
    return -1;
  }
  pty_init_once();
  for (unsigned i = 0; i < sizeof(*st); i++) ((uint8_t *)st)[i] = 0;
  st->st_dev = 16u; /* K_DEV_DEVFS */
  st->st_nlink = 1;
  st->st_blksize = 512;
  if (f->pty.is_master) {
    st->st_ino = 7u;
    st->st_mode = K_S_IFCHR | 0666u;
    st->st_rdev = (5u << 8) | 2u;
  } else {
    struct l_pty *pt = &g_ptys[slot];
    spinlock_acquire(&pt->lock);
    uint32_t pty_uid = pt->uid, pty_gid = pt->gid, pty_mode = pt->mode;
    spinlock_release(&pt->lock);
    st->st_uid = pty_uid;
    st->st_gid = pty_gid;
    st->st_ino = 401u + (unsigned long)slot;
    st->st_mode = K_S_IFCHR | (pty_mode & 07777u);
    st->st_rdev = (136u << 8) | (uint32_t)slot;
  }
  return 0;
}

int l_pty_stat_path(int pty_num, struct k_stat *st, int *errp) {
  pty_init_once();
  if (pty_num < 0 || pty_num >= L_PTY_MAX || !st) {
    if (errp) *errp = ENOENT;
    return -1;
  }
  struct l_pty *pt = &g_ptys[pty_num];
  spinlock_acquire(&pt->lock);
  if (!pt->active) {
    spinlock_release(&pt->lock);
    if (errp) *errp = ENOENT;
    return -1;
  }
  uint32_t uid = pt->uid, gid = pt->gid, mode = pt->mode;
  spinlock_release(&pt->lock);

  for (unsigned i = 0; i < sizeof(*st); i++) ((uint8_t *)st)[i] = 0;
  st->st_dev = 16u; /* K_DEV_DEVFS */
  st->st_ino = 401u + (unsigned long)pty_num;
  st->st_mode = K_S_IFCHR | (mode & 07777u);
  st->st_nlink = 1;
  st->st_uid = uid;
  st->st_gid = gid;
  st->st_rdev = (136u << 8) | (uint32_t)pty_num;
  st->st_blksize = 512;
  return 0;
}

int l_pty_getdents64(uint32_t *cursor, void *ubuf, int bufsize) {
  if (!cursor || !ubuf || bufsize <= 0) return -EINVAL;
  pty_init_once();
  int used = 0;
  uint32_t from = *cursor;
  for (uint32_t q = from; q < (uint32_t)(2 + L_PTY_MAX) && used < bufsize; q++) {
    char nm[16];
    uint8_t dtype = 2; /* DT_CHR */
    uint64_t ino = 400u;
    if (q == 0) {
      nm[0] = '.'; nm[1] = '\0';
      dtype = 4; ino = 400u;
    } else if (q == 1) {
      nm[0] = '.'; nm[1] = '.'; nm[2] = '\0';
      dtype = 4; ino = 1u;
    } else {
      int slot = (int)(q - 2u);
      int act = __atomic_load_n(&g_ptys[slot].active, __ATOMIC_ACQUIRE);
      if (!act) {
        *cursor = q + 1u;
        continue;
      }
      int pos = 0;
      if (slot >= 10) nm[pos++] = (char)('0' + (slot / 10));
      nm[pos++] = (char)('0' + (slot % 10));
      nm[pos] = '\0';
      ino = 401u + (uint64_t)slot;
    }
    int nl = 0;
    while (nm[nl]) nl++;
    int reclen = (19 + nl + 1 + 7) & ~7;
    if (used + reclen > bufsize) break;
    uint8_t *pb = (uint8_t *)ubuf + used;
    uint64_t off = (uint64_t)(q + 1u);
    for (int k = 0; k < 8; k++) pb[k] = (uint8_t)(ino >> (k * 8));
    for (int k = 0; k < 8; k++) pb[8 + k] = (uint8_t)(off >> (k * 8));
    pb[16] = (uint8_t)(reclen & 0xFF);
    pb[17] = (uint8_t)((reclen >> 8) & 0xFF);
    pb[18] = dtype;
    for (int n = 0; n < nl; n++) pb[19 + n] = (uint8_t)nm[n];
    pb[19 + nl] = 0;
    used += reclen;
    *cursor = q + 1u;
  }
  return used;
}

int l_pty_read(struct file *f, void *buf, int size) {
  if (!f || f->type != FILE_TYPE_PTY) return -EBADF;
  if ((f->open_flags & 3u) == 1u) return -EBADF;
  if (size < 0) return -EINVAL;
  if (size == 0) return 0;
  int slot = f->pty.slot;
  if (slot < 0 || slot >= L_PTY_MAX) return -EBADF;
  pty_init_once();
  struct l_pty *pt = &g_ptys[slot];
  struct process *cur = current_process();
  if (cur && cur->as && !l_user_ok(cur, (uint64_t)(uintptr_t)buf, (uint64_t)size, 1))
    return -EFAULT;

  for (;;) {
    uint64_t seen = poll_seq_snapshot();
    uint8_t kbuf[512];
    int got = 0;
    int eof = 0;
    int canon = 0;

    spinlock_acquire(&pt->lock);
    if (!pt->active) {
      spinlock_release(&pt->lock);
      return -EIO;
    }
    int want = size < (int)sizeof(kbuf) ? size : (int)sizeof(kbuf);
    if (f->pty.is_master) {
      while (got < want && pt->s2m_count > 0) {
        uint8_t b = 0;
        (void)pty_ring_pop(pt->s2m_buf, &pt->s2m_head, &pt->s2m_count, &b);
        kbuf[got++] = b;
      }
      if (got > 0) {
        pt->rx_gen++;
        pt->tx_gen++;
      } else if (pt->slave_ever_opened && pt->slave_refs == 0) {
        eof = 1;
      }
    } else {
      canon = (pt->termios.c_lflag & L_ICANON) != 0;
      if (pt->m2s_count > 0) {
        while (got < want && pt->m2s_count > 0) {
          uint8_t b = 0;
          (void)pty_ring_pop(pt->m2s_buf, &pt->m2s_head, &pt->m2s_count, &b);
          kbuf[got++] = b;
          if (canon && (b == '\n' ||
                        (pt->termios.c_cc[L_VEOL] && b == pt->termios.c_cc[L_VEOL])))
            break;
        }
        pt->rx_gen++;
        pt->tx_gen++;
      } else if (pt->eof_pending > 0) {
        pt->eof_pending--;
        eof = 1;
      } else if (pt->master_refs == 0) {
        eof = 1;
      }
    }
    spinlock_release(&pt->lock);

    if (got > 0) {
      if (pty_copy_out(cur, buf, 0, kbuf, got) != 0) return -EFAULT;
      poll_notify_obj(pt);
      return got;
    }
    if (eof) return 0;
    if (f->open_flags & L_O_NONBLOCK) return -EAGAIN;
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
    if (poll_park_bloom_locked(cur, seen, 1ull << poll_key_bit(pt))) {
      spinlock_release_irqrestore(&proc_lock, pf);
      continue;
    }
    proc_set_deadline_us(cur, timer_get_us() + 250000);
    cur->state = PROC_STATE_BLOCKED;
    spinlock_release_irqrestore(&proc_lock, pf);
    return -2;
  }
}

int l_pty_write(struct file *f, const void *buf, int size) {
  if (!f || f->type != FILE_TYPE_PTY) return -EBADF;
  if ((f->open_flags & 3u) == 0u) return -EBADF;
  if (size < 0) return -EINVAL;
  if (size == 0) return 0;
  int slot = f->pty.slot;
  if (slot < 0 || slot >= L_PTY_MAX) return -EBADF;
  pty_init_once();
  struct l_pty *pt = &g_ptys[slot];
  struct process *cur = current_process();
  if (cur && cur->as && !l_user_ok(cur, (uint64_t)(uintptr_t)buf, (uint64_t)size, 0))
    return -EFAULT;

  int total = 0;
  for (;;) {
    uint64_t seen = poll_seq_snapshot();
    uint8_t kbuf[512];
    int chunk = (size - total) < (int)sizeof(kbuf) ? (size - total) : (int)sizeof(kbuf);
    if (pty_copy_in(cur, kbuf, buf, total, chunk) != 0)
      return total > 0 ? total : -EFAULT;

    int accepted = 0;
    int peer_err = 0;
    int pending_sig = 0;
    int sig_pgid = 0;

    spinlock_acquire(&pt->lock);
    if (!pt->active) {
      spinlock_release(&pt->lock);
      return total > 0 ? total : -EIO;
    }
    if (f->pty.is_master) {
      if (pt->slave_ever_opened && pt->slave_refs == 0) {
        peer_err = -EIO;
      } else {
        for (int i = 0; i < chunk; i++) {
          uint8_t c = kbuf[i];
          if ((pt->termios.c_iflag & L_ICRNL) && c == '\r') c = '\n';
          if (pt->termios.c_lflag & L_ISIG) {
            int s = 0;
            if (pt->termios.c_cc[L_VINTR] && c == pt->termios.c_cc[L_VINTR]) s = L_SIGINT;
            else if (pt->termios.c_cc[L_VQUIT] && c == pt->termios.c_cc[L_VQUIT]) s = 3;
            else if (pt->termios.c_cc[L_VSUSP] && c == pt->termios.c_cc[L_VSUSP]) s = 20;
            if (s) {
              if (!(pt->termios.c_lflag & L_NOFLSH)) {
                pt->canon_len = 0;
                pt->m2s_head = pt->m2s_tail = pt->m2s_count = 0;
              }
              pending_sig = s;
              sig_pgid = pt->pgid;
              accepted++;
              continue;
            }
          }
          if (pt->termios.c_lflag & L_ICANON) {
            if (c != 0 && (c == pt->termios.c_cc[L_VERASE] || c == '\b')) {
              if (pt->canon_len > 0) {
                pt->canon_len--;
                if ((pt->termios.c_lflag & (L_ECHO | L_ECHOE)) == (L_ECHO | L_ECHOE)) {
                  pty_s2m_emit_opost(pt, '\b');
                  pty_s2m_emit_opost(pt, ' ');
                  pty_s2m_emit_opost(pt, '\b');
                }
              }
              accepted++;
              continue;
            }
            if (c != 0 && c == pt->termios.c_cc[L_VKILL]) {
              pt->canon_len = 0;
              if ((pt->termios.c_lflag & (L_ECHO | L_ECHOK)) == (L_ECHO | L_ECHOK))
                pty_s2m_emit_opost(pt, '\n');
              accepted++;
              continue;
            }
            if (c != 0 && c == pt->termios.c_cc[L_VEOF]) {
              if (pt->canon_len == 0) pt->eof_pending++;
              else pty_flush_canon_locked(pt);
              accepted++;
              continue;
            }
            if (pt->canon_len >= L_PTY_CANON_MAX && pt->m2s_count >= L_PTY_BUF_SIZE)
              break;
            if (pt->canon_len < L_PTY_CANON_MAX) pt->canon_buf[pt->canon_len++] = c;
            if (pt->termios.c_lflag & L_ECHO) pty_s2m_emit_opost(pt, c);
            if (c == '\n' ||
                (pt->termios.c_cc[L_VEOL] && c == pt->termios.c_cc[L_VEOL]) ||
                pt->canon_len >= L_PTY_CANON_MAX) {
              pty_flush_canon_locked(pt);
            }
            accepted++;
          } else {
            if (pt->m2s_count >= L_PTY_BUF_SIZE) break;
            (void)pty_ring_push(pt->m2s_buf, &pt->m2s_tail, &pt->m2s_count, c);
            if (pt->termios.c_lflag & L_ECHO) pty_s2m_emit_opost(pt, c);
            accepted++;
          }
        }
        if (accepted > 0) {
          pt->rx_gen++;
          pt->tx_gen++;
        }
      }
    } else {
      if (pt->master_refs == 0) {
        peer_err = -EIO;
      } else {
        int onlcr = (pt->termios.c_oflag & (L_OPOST | L_ONLCR)) == (L_OPOST | L_ONLCR);
        for (int i = 0; i < chunk; i++) {
          uint8_t c = kbuf[i];
          if (onlcr && c == '\n') {
            if (L_PTY_BUF_SIZE - pt->s2m_count < 2u) break;
            (void)pty_ring_push(pt->s2m_buf, &pt->s2m_tail, &pt->s2m_count, '\r');
            (void)pty_ring_push(pt->s2m_buf, &pt->s2m_tail, &pt->s2m_count, '\n');
          } else {
            if (pt->s2m_count >= L_PTY_BUF_SIZE) break;
            (void)pty_ring_push(pt->s2m_buf, &pt->s2m_tail, &pt->s2m_count, c);
          }
          accepted++;
        }
        if (accepted > 0) {
          pt->rx_gen++;
          pt->tx_gen++;
        }
      }
    }
    spinlock_release(&pt->lock);

    if (pending_sig && sig_pgid > 0) (void)process_signal(sig_pgid, pending_sig);
    if (accepted > 0) {
      total += accepted;
      poll_notify_obj(pt);
      if (total == size || accepted < chunk) return total;
      continue;
    }
    if (total > 0) return total;
    if (peer_err) return peer_err;
    if (f->open_flags & L_O_NONBLOCK) return -EAGAIN;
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
    if (poll_park_bloom_locked(cur, seen, 1ull << poll_key_bit(pt))) {
      spinlock_release_irqrestore(&proc_lock, pf);
      continue;
    }
    proc_set_deadline_us(cur, timer_get_us() + 250000);
    cur->state = PROC_STATE_BLOCKED;
    spinlock_release_irqrestore(&proc_lock, pf);
    return -2;
  }
}

int l_pty_ioctl_file(struct process *p, struct file *f, uint32_t req,
                     uint64_t arg, int *handled) {
  *handled = 1;
  if (!f || f->type != FILE_TYPE_PTY) {
    *handled = 0;
    return -ENOTTY;
  }
  int slot = f->pty.slot;
  if (slot < 0 || slot >= L_PTY_MAX) return -EBADF;
  pty_init_once();
  struct l_pty *pt = &g_ptys[slot];
  struct process *grp = process_group(p);
  int gpid = grp ? grp->pid : (p ? p->pid : 0);

  switch (req) {
  case L_TCGETS: {
    if (!arg) return -EFAULT;
    struct l_k_termios t;
    spinlock_acquire(&pt->lock);
    for (unsigned i = 0; i < sizeof(t); i++)
      ((uint8_t *)&t)[i] = ((const uint8_t *)&pt->termios)[i];
    spinlock_release(&pt->lock);
    return pty_copy_out(p, (void *)(uintptr_t)arg, 0, &t, (int)sizeof(t));
  }
  case L_TCGETS2: {
    if (!arg) return -EFAULT;
    struct l_k_termios2 t2;
    spinlock_acquire(&pt->lock);
    t2 = pt->termios;
    spinlock_release(&pt->lock);
    return pty_copy_out(p, (void *)(uintptr_t)arg, 0, &t2, (int)sizeof(t2));
  }
  case L_TCSETS:
  case L_TCSETSW:
  case L_TCSETSF: {
    if (!arg) return -EFAULT;
    struct l_k_termios t;
    if (pty_copy_in(p, &t, (const void *)(uintptr_t)arg, 0, (int)sizeof(t)) != 0)
      return -EFAULT;
    int woke = 0;
    spinlock_acquire(&pt->lock);
    uint32_t was_canon = pt->termios.c_lflag & L_ICANON;
    for (unsigned i = 0; i < sizeof(t); i++)
      ((uint8_t *)&pt->termios)[i] = ((const uint8_t *)&t)[i];
    if (req == L_TCSETSF) {
      pt->m2s_head = pt->m2s_tail = pt->m2s_count = 0;
      pt->canon_len = 0;
      pt->eof_pending = 0;
      woke = 1;
    } else if (was_canon && !(pt->termios.c_lflag & L_ICANON) && pt->canon_len > 0) {
      pty_flush_canon_locked(pt);
      pt->rx_gen++;
      woke = 1;
    }
    spinlock_release(&pt->lock);
    if (woke) poll_notify_obj(pt);
    return 0;
  }
  case L_TCSETS2:
  case L_TCSETSW2:
  case L_TCSETSF2: {
    if (!arg) return -EFAULT;
    struct l_k_termios2 t2;
    if (pty_copy_in(p, &t2, (const void *)(uintptr_t)arg, 0, (int)sizeof(t2)) != 0)
      return -EFAULT;
    int woke = 0;
    spinlock_acquire(&pt->lock);
    uint32_t was_canon = pt->termios.c_lflag & L_ICANON;
    pt->termios = t2;
    if (req == L_TCSETSF2) {
      pt->m2s_head = pt->m2s_tail = pt->m2s_count = 0;
      pt->canon_len = 0;
      pt->eof_pending = 0;
      woke = 1;
    } else if (was_canon && !(pt->termios.c_lflag & L_ICANON) && pt->canon_len > 0) {
      pty_flush_canon_locked(pt);
      pt->rx_gen++;
      woke = 1;
    }
    spinlock_release(&pt->lock);
    if (woke) poll_notify_obj(pt);
    return 0;
  }
  case L_TCFLSH: {
    int q = (int)(int64_t)arg;
    if (q < 0 || q > 2) return -EINVAL;
    spinlock_acquire(&pt->lock);
    if (q == 0 || q == 2) {
      pt->m2s_head = pt->m2s_tail = pt->m2s_count = 0;
      pt->canon_len = 0;
      pt->eof_pending = 0;
    }
    if (q == 1 || q == 2) {
      pt->s2m_head = pt->s2m_tail = pt->s2m_count = 0;
    }
    pt->rx_gen++;
    pt->tx_gen++;
    spinlock_release(&pt->lock);
    poll_notify_obj(pt);
    return 0;
  }
  case L_TIOCGWINSZ: {
    if (!arg) return -EFAULT;
    struct l_k_winsize ws;
    spinlock_acquire(&pt->lock);
    ws = pt->winsize;
    spinlock_release(&pt->lock);
    return pty_copy_out(p, (void *)(uintptr_t)arg, 0, &ws, (int)sizeof(ws));
  }
  case L_TIOCSWINSZ: {
    if (!arg) return -EFAULT;
    struct l_k_winsize ws;
    if (pty_copy_in(p, &ws, (const void *)(uintptr_t)arg, 0, (int)sizeof(ws)) != 0)
      return -EFAULT;
    int changed = 0, pg = 0;
    spinlock_acquire(&pt->lock);
    if (ws.ws_row != pt->winsize.ws_row || ws.ws_col != pt->winsize.ws_col)
      changed = 1;
    pt->winsize = ws;
    pg = pt->pgid;
    spinlock_release(&pt->lock);
    if (changed && pg > 0) (void)process_signal(pg, L_SIGWINCH);
    return 0;
  }
  case L_TIOCGPTN: {
    if (!f->pty.is_master) return -ENOTTY;
    if (!arg) return -EFAULT;
    uint32_t n = (uint32_t)slot;
    return pty_copy_out(p, (void *)(uintptr_t)arg, 0, &n, (int)sizeof(n));
  }
  case L_TIOCSPTLCK: {
    if (!f->pty.is_master) return -ENOTTY;
    if (!arg) return -EFAULT;
    int32_t v = 0;
    if (pty_copy_in(p, &v, (const void *)(uintptr_t)arg, 0, (int)sizeof(v)) != 0)
      return -EFAULT;
    spinlock_acquire(&pt->lock);
    pt->locked = (v != 0) ? 1 : 0;
    spinlock_release(&pt->lock);
    return 0;
  }
  case L_TIOCGPTLCK: {
    if (!f->pty.is_master) return -ENOTTY;
    if (!arg) return -EFAULT;
    int32_t v = 0;
    spinlock_acquire(&pt->lock);
    v = pt->locked;
    spinlock_release(&pt->lock);
    return pty_copy_out(p, (void *)(uintptr_t)arg, 0, &v, (int)sizeof(v));
  }
  case L_TIOCGPTPEER: {
    if (!f->pty.is_master) return -ENOTTY;
    uint32_t oflags = (uint32_t)arg;
    char spath[VFS_PATH_MAX];
    pty_set_path_pts(spath, (int)sizeof(spath), slot);
    int kflags = l_open_flags_to_kernel((int)(oflags & ~(uint32_t)L_O_CLOEXEC));
    int sfd = file_open_mode(p, spath, kflags, 0620);
    if (sfd >= 0 && (oflags & (uint32_t)L_O_CLOEXEC))
      (void)file_fcntl(p, sfd, K_F_SETFD, K_FD_CLOEXEC);
    return sfd;
  }
  case L_TIOCSCTTY: {
    spinlock_acquire(&pt->lock);
    pt->session_pid = gpid;
    if (pt->pgid == 0) pt->pgid = gpid;
    spinlock_release(&pt->lock);
    return 0;
  }
  case L_TIOCNOTTY: {
    spinlock_acquire(&pt->lock);
    if (pt->session_pid == gpid) pt->session_pid = 0;
    spinlock_release(&pt->lock);
    return 0;
  }
  case L_TIOCGPGRP: {
    if (!arg) return -EFAULT;
    int32_t pg = 0;
    spinlock_acquire(&pt->lock);
    pg = (int32_t)pt->pgid;
    spinlock_release(&pt->lock);
    return pty_copy_out(p, (void *)(uintptr_t)arg, 0, &pg, (int)sizeof(pg));
  }
  case L_TIOCSPGRP: {
    if (!arg) return -EFAULT;
    int32_t pg = 0;
    if (pty_copy_in(p, &pg, (const void *)(uintptr_t)arg, 0, (int)sizeof(pg)) != 0)
      return -EFAULT;
    if (pg < 0) return -EINVAL;
    spinlock_acquire(&pt->lock);
    pt->pgid = pg;
    spinlock_release(&pt->lock);
    return 0;
  }
  case L_TIOCOUTQ: {
    if (!arg) return -EFAULT;
    int32_t outq = 0;
    spinlock_acquire(&pt->lock);
    outq = (int32_t)(f->pty.is_master ? pt->m2s_count : pt->s2m_count);
    spinlock_release(&pt->lock);
    return pty_copy_out(p, (void *)(uintptr_t)arg, 0, &outq, (int)sizeof(outq));
  }
  default:
    return -ENOTTY;
  }
}

static int pty_setattr_common(struct process *p, struct l_pty *pt,
                              const struct vfs_setattr *sa) {
  if (!pt || !sa) return -EINVAL;
  uint32_t euid = 0, egid = 0;
  if (linux_cred_get_ids) linux_cred_get_ids(p, &euid, &egid);
  spinlock_acquire(&pt->lock);
  /* Linux tty ownership rules: root may chown/chmod anything; the owner may
   * chmod its tty; an unprivileged process may only chown to itself (or the
   * standard tty group 5, matching login/sshd pty_setowner). */
  if ((sa->valid & VFS_SA_UID) && euid != 0 && sa->uid != euid) {
    spinlock_release(&pt->lock);
    return -EPERM;
  }
  if ((sa->valid & VFS_SA_GID) && euid != 0 &&
      sa->gid != egid && sa->gid != 5u) {
    spinlock_release(&pt->lock);
    return -EPERM;
  }
  if ((sa->valid & VFS_SA_MODE) && euid != 0 && euid != pt->uid) {
    spinlock_release(&pt->lock);
    return -EPERM;
  }
  if (sa->valid & VFS_SA_UID) pt->uid = sa->uid;
  if (sa->valid & VFS_SA_GID) pt->gid = sa->gid;
  if (sa->valid & VFS_SA_MODE) pt->mode = sa->mode & 07777u;
  spinlock_release(&pt->lock);
  return 0;
}

int l_pty_setattr_file(struct process *p, struct file *f,
                       const struct vfs_setattr *sa) {
  if (!f || f->type != FILE_TYPE_PTY ||
      f->pty.slot < 0 || f->pty.slot >= L_PTY_MAX)
    return -ENOTTY;
  pty_init_once();
  struct l_pty *pt = &g_ptys[f->pty.slot];
  if (!__atomic_load_n(&pt->active, __ATOMIC_ACQUIRE)) return -ENOENT;
  return pty_setattr_common(p, pt, sa);
}

/* Path form for /dev/pts/<N>: sshd's pty_setowner() calls chown(2) and
 * chmod(2) on the slave pathname (not an fd), so the generic VFS setattr
 * path needs this hook before giving up with ENOENT.  Returns -ENOENT for
 * any path that is not a live pty slave so the normal lookup can continue. */
int l_pty_setattr_path(const char *path, const struct vfs_setattr *sa) {
  static const char pfx[] = "/dev/pts/";
  if (!path || !sa) return -ENOENT;
  int i = 0;
  while (pfx[i]) {
    if (path[i] != pfx[i]) return -ENOENT;
    i++;
  }
  if (path[i] < '0' || path[i] > '9') return -ENOENT;
  int num = 0;
  while (path[i] >= '0' && path[i] <= '9') {
    num = num * 10 + (path[i] - '0');
    if (num >= L_PTY_MAX) return -ENOENT;
    i++;
  }
  if (path[i] != '\0') return -ENOENT;
  pty_init_once();
  struct l_pty *pt = &g_ptys[num];
  if (!__atomic_load_n(&pt->active, __ATOMIC_ACQUIRE)) return -ENOENT;
  return pty_setattr_common(current_process(), pt, sa);
}

int l_pty_chown_file(struct process *p, struct file *f, uint32_t uid,
                     uint32_t gid) {
  struct vfs_setattr sa;
  for (unsigned i = 0; i < sizeof(sa); i++) ((uint8_t *)&sa)[i] = 0;
  if (uid != 0xFFFFFFFFu) {
    sa.valid |= VFS_SA_UID;
    sa.uid = uid;
  }
  if (gid != 0xFFFFFFFFu) {
    sa.valid |= VFS_SA_GID;
    sa.gid = gid;
  }
  return l_pty_setattr_file(p, f, &sa);
}

extern int file_pty_ioctl(struct process *p, int fd, uint32_t req,
                          uint64_t arg, int *handled);
extern int file_pty_chown(struct process *p, int fd, uint32_t uid, uint32_t gid);
extern void file_pty_probe(struct process *p, int fd, int *r, int *w, int *e,
                           int *hup);

/* ---- ioctl / fcntl ------------------------------------------------------ */

/* ioctl(16).  The honest subset for this surface: the fd-flag requests
 * (FIONBIO), the byte count of a socket (FIONREAD, which Xtrans polls via
 * BytesReadable), and F_GETFL/F_SETFL, which Linux accepts here as well.
 * A tty-class request answers ENOTTY: this surface has no tty, and Linux
 * answers ENOTTY for those on a non-tty WITHOUT dereferencing the argument. */
static int l_fd_getfl_linux(struct process *p, int fd) {
  int r = file_fcntl(p, fd, K_F_GETFL, 0);
  if (r < 0) return r;
  int has_dir = file_fd_is_pipe_or_fifo(p, fd) && ((r & K_O_DIRECT) != 0);
  int out = l_open_flags_from_kernel(r & ~(int)K_O_DIRECT);
  if (has_dir) out |= L_O_DIRECT;
  return out;
}

static int l_fd_setfl_linux(struct process *p, int fd, uint64_t arg) {
  int karg = l_open_flags_to_kernel((int)arg);
  if (file_fd_is_pipe_or_fifo(p, fd) && (((int)arg & L_O_DIRECT) != 0))
    karg |= K_O_DIRECT;
  return file_fcntl(p, fd, K_F_SETFL, (uint64_t)(unsigned int)karg);
}

static int l_fd_ioctl(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint32_t req = (uint32_t)l_argi(tf, 1);
  uint64_t arg = l_arg(tf, 2);

  if (fd < 0 || fd >= MAX_OPEN_FDS) return l_ret(tf, -EBADF);

  if (req == L_FIONBIO) {
    int32_t on;
    if (!arg) return l_ret(tf, -EFAULT);
    int r = l_copy_from_user(p, &on, arg, sizeof on);
    if (r != 0) return l_ret(tf, r);
    return l_ret(tf, file_fcntl(p, fd, K_F_SETFL,
                                on ? (uint64_t)K_O_NONBLOCK : 0));
  }
  if (req == L_FIONREAD) {
    int32_t n;
    if (!arg) return l_ret(tf, -EFAULT);
    /* F_GETFL resolves the fd slot (a closed fd is -EBADF); F_GETFD does
     * NOT — fs.c answers it from the cloexec bitmap alone. */
    if (file_fcntl(p, fd, K_F_GETFL, 0) < 0) return l_ret(tf, -EBADF);
    int avail = file_available(p, fd);
    n = avail < 0 ? 0 : (int32_t)avail;
    int r = l_copy_to_user(p, arg, &n, sizeof n);
    return l_ret(tf, r != 0 ? r : 0);
  }
  if (file_fd_type(p, fd) == (int)FILE_TYPE_PTY) {
    int handled = 0;
    int pr = file_pty_ioctl(p, fd, req, arg, &handled);
    if (handled) return l_ret(tf, pr);
  }
  if (req == L_TCGETS || req == L_TCSETS || req == L_TCSETSW ||
      req == L_TCSETSF || req == L_TCGETS2 || req == L_TCSETS2 ||
      req == L_TCSETSW2 || req == L_TCSETSF2 || req == L_TCFLSH ||
      req == L_TIOCGWINSZ || req == L_TIOCSWINSZ || req == L_TIOCSCTTY ||
      req == L_TIOCNOTTY || req == L_TIOCGPGRP || req == L_TIOCSPGRP ||
      req == L_TIOCGPTN || req == L_TIOCSPTLCK || req == L_TIOCGPTLCK ||
      req == L_TIOCGPTPEER)
    return l_ret(tf, -ENOTTY);
  /* C2-ntsync (docs/cp-ntsync.md): /dev/ntsync and its objects.  The driver
     answers (tf->regs[0]) or parks a wait with the -2 convention itself. */
  if (file_is_ntsync(p, fd)) return ntsync_ioctl(p, tf, fd, req, arg);
  /* GB-025 / M3: the /dev/fb0 ioctl surface (docs/linux-abi.md §9).  A
   * compat X11 client reads its geometry with FBIOGET_VSCREENINFO before
   * mmap, and SDL's fbcon driver reads both structs.  The node answers the
   * same Linux-layout fills the native SYS_FB_IOCTL returns, through the one
   * device-free route helper (fb_mmap.c), so the two paths cannot drift.
   * The fill is rendered into a kernel buffer and then range-checked into
   * the guest by l_copy_to_user (the route helper itself never sees a user
   * pointer). */
  if (file_is_devfb(p, fd)) {
    size_t sz = hb_fb_ioctl_arg_size((unsigned long)req);
    if (sz == (size_t)-1) return l_ret(tf, -ENOTTY); /* not an fb request */
    if (sz == 0) return l_ret(tf, 0);                /* FBIOBLANK: no-op */
    if (sz > 160) return l_ret(tf, -EINVAL);
    if (!arg) return l_ret(tf, -EFAULT);
    unsigned char kbuf[160];
    int rr = hb_fb_ioctl_route((unsigned long)req, kbuf,
                               kimg_pa(virtio_gpu_get_framebuffer()));
    if (rr != 0) return l_ret(tf, rr);
    int cr = l_copy_to_user(p, arg, kbuf, sz);
    return l_ret(tf, cr != 0 ? cr : 0);
  }
  /* M1 (docs/gpu-abi.md): the /dev/gpu request set.  Unlike the fb node the
   * debugfs structs are read-modify-write (ctx/res ids out, submit fence out),
   * so the handler owns the copy-in/copy-out: gpu_abi_ioctl() takes the user
   * pointer and does every access through vm_user_read/vm_kwrite. */
  if (file_is_devgpu(p, fd)) {
    int gr = gpu_abi_ioctl(p, fd, (unsigned long)req, arg);
    /* P6 (docs/gpu-abi.md §10.5): FENCE_WAIT2 parks (GPU_ABI_PARKED, never
       an errno); the ioctl restarts on wake and re-checks its fence. */
    if (gr == GPU_ABI_PARKED) return l_park(p, tf);
    return l_ret(tf, gr);
  }
  if (file_is_drm(p, fd)) {
    int dr = nv_drm_ioctl(p, fd, (unsigned long)req, arg);
    if (dr == NV_DRM_PARKED) return l_park(p, tf);
    return l_ret(tf, dr);
  }
  if (file_is_hbrdp(p, fd)) {
    int hr = hbrdp_ioctl(p, fd, (unsigned long)req, arg);
    if (hr == HBRDP_PARKED) return l_park(p, tf);
    return l_ret(tf, hr);
  }
  if (file_is_blkdev(p, fd)) {
    return l_ret(tf, file_blkdev_ioctl(p, fd, (unsigned long)req, arg));
  }
  /* C4-audio (docs/cp-audio.md): the ALSA control/PCM request set.  A blocking
     WRITEI/DRAIN parks (LSND_PARKED, never an errno) and restarts on the TX
     completion wake. */
  {
    int sminor = file_devsnd_minor(p, fd);
    if (sminor >= 0) {
      uint32_t of = 0;
      (void)file_open_flags(p, fd, &of);
      int sr = linux_snd_ioctl(p, sminor, of, req, arg);
      if (sr == LSND_PARKED) return l_park(p, tf);
      return l_ret(tf, sr);
    }
  }
  if (req == (uint32_t)L_F_GETFL) return l_ret(tf, l_fd_getfl_linux(p, fd));
  if (req == (uint32_t)L_F_SETFL) return l_ret(tf, l_fd_setfl_linux(p, fd, arg));
  return l_ret(tf, -ENOTTY);
}

/* fcntl(72): (fd, cmd, arg64).  file_fcntl owns the real work (fd flags,
 * status flags, record locks, memfd seals).  C1-k5: F_DUPFD and
 * F_DUPFD_CLOEXEC are fs.c's file_dup_min ("lowest free fd >= arg", bounded
 * by RLIMIT_NOFILE: arg at or past it is EINVAL, a full table EMFILE); they
 * used to be refused with EINVAL. */
#define L_F_DUPFD_CLOEXEC 1030
static int l_fd_fcntl(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  int cmd = (int)l_argi(tf, 1);
  uint64_t arg = l_arg(tf, 2);

  if (cmd == L_F_DUPFD || cmd == L_F_DUPFD_CLOEXEC) {
    int64_t minfd = (int64_t)arg;
    if (minfd < 0 || minfd > (int64_t)MAX_OPEN_FDS) return l_ret(tf, -EINVAL);
    int r = file_dup_min(p, fd, (int)minfd);
    if (r >= 0 && cmd == L_F_DUPFD_CLOEXEC)
      (void)file_fcntl(p, r, K_F_SETFD, K_FD_CLOEXEC);
    return l_ret(tf, r);
  }
  if (cmd == K_F_GETFL)
    return l_ret(tf, l_fd_getfl_linux(p, fd));
  if (cmd == K_F_SETFL)
    return l_ret(tf, l_fd_setfl_linux(p, fd, arg));
  return l_ret(tf, file_fcntl(p, fd, cmd, arg));
}

/* ---- openat / fchmod / fchown ------------------------------------------- */

/* "/proc/self/fd/<decimal>" exactly -- the path the host trace re-opens 639
 * times in a 20 s Unity run (libudev/sysfs probes).  Linux resolves the link
 * and opens the underlying file with a FRESH description: offset 0, its own
 * status flags.  That is not dup() (which would share the offset): the
 * caller re-opens precisely to read the file again from the start. */
static int l_parse_fd_decimal(const char *n, int *fd_out) {
  if (!n || !*n) return 0;
  unsigned v = 0;
  for (; *n; n++) {
    if (*n < '0' || *n > '9') return 0;
    v = v * 10 + (unsigned)(*n - '0');
    if (v > 100000u) return 0;
  }
  *fd_out = (int)v;
  return 1;
}

static int l_parse_self_fd(struct process *p, const char *path, int *fd_out) {
  static const char pfx_proc[] = "/proc/self/fd/";
  static const char pfx_dev[] = "/dev/fd/";
  int i = 0;
  for (; pfx_proc[i] && path[i] == pfx_proc[i]; i++) {}
  if (!pfx_proc[i]) return l_parse_fd_decimal(path + i, fd_out);
  i = 0;
  for (; pfx_dev[i] && path[i] == pfx_dev[i]; i++) {}
  if (!pfx_dev[i]) return l_parse_fd_decimal(path + i, fd_out);
  if (path[0] == '/' && path[1] == 'd' && path[2] == 'e' && path[3] == 'v' &&
      path[4] == '/') {
    const char *r = path + 5;
    if (r[0]=='s'&&r[1]=='t'&&r[2]=='d'&&r[3]=='i'&&r[4]=='n'&&r[5]=='\0') { *fd_out = 0; return 1; }
    if (r[0]=='s'&&r[1]=='t'&&r[2]=='d'&&r[3]=='o'&&r[4]=='u'&&r[5]=='t'&&r[6]=='\0') { *fd_out = 1; return 1; }
    if (r[0]=='s'&&r[1]=='t'&&r[2]=='d'&&r[3]=='e'&&r[4]=='r'&&r[5]=='r'&&r[6]=='\0') { *fd_out = 2; return 1; }
  }
  /* /proc/<own-pid>/fd/<N> */
  if (p && path[0] == '/' && path[1] == 'p' && path[2] == 'r' &&
      path[3] == 'o' && path[4] == 'c' && path[5] == '/') {
    const char *q = path + 6;
    if (*q >= '0' && *q <= '9') {
      unsigned pid = 0;
      while (*q >= '0' && *q <= '9' && pid <= 100000u) {
        pid = pid * 10u + (unsigned)(*q - '0');
        q++;
      }
      int my_vpid = linux_ns_getpid(p);
      if (my_vpid > 0 && (int)pid == my_vpid && q[0] == '/' && q[1] == 'f' &&
          q[2] == 'd' && q[3] == '/')
        return l_parse_fd_decimal(q + 4, fd_out);
    }
  }
  return 0;
}

/* openat(dirfd, path, flags, mode).  glibc's ld.so opens every DSO candidate
 * through openat(AT_FDCWD, ...), so this is the first call of the M1 startup
 * gate.
 *
 * Translation, not a second open path: the path is made absolute through
 * vfs_abs_path (the same cwd resolution the native file_open eventually does,
 * applied HERE so a relative name is resolved before the O_DIRECTORY probe
 * below), then handed to file_open — the one routine that owns FAT16 / NFS /
 * device / /proc dispatch, O_CREAT|O_EXCL atomicity and the fd table.
 *
 * Flag handling:
 *   O_CLOEXEC   is stripped from the word file_open records (Linux's F_GETFL
 *               does not report it either) and applied afterwards through
 *               file_fcntl(K_F_SETFD, K_FD_CLOEXEC) — the same mechanism dup3
 *               and pipe2 already use.
 *   O_DIRECTORY is passed through; fs.c routes it to fat16_open_dir.  A
 *               regular file then answers ENOTDIR (Linux) instead of fs.c's
 *               internal ENOENT, decided by one file_stat_path probe so the
 *               two ABIs cannot disagree about what exists.
 *   everything else (access mode, O_CREAT/O_EXCL/O_TRUNC/O_APPEND) keeps the
 *               Linux bit values, which fs.c's K_O_* mirror.
 *
 * dirfd is compared as an int (low 32 bits): measured on the M1 gate, glibc's
 * ld.so materialises AT_FDCWD with a 32-bit `mov`, leaving the upper half of
 * %rdi zero, so a full-width -100 test read +4294967196 and every open
 * answered -ENOTSUP (ld.so then reported "libc.so.6: cannot open shared
 * object file: Error 95").
 *
 * A real dirfd (not AT_FDCWD) is refused with -ENOTSUP unless the path is
 * absolute: an fd is a slot in the file table, not a node in a namespace, and
 * this VFS has no way to name the directory an fd refers to.  That is the same
 * answer newfstatat/readlinkat give for the same argument, and it is better
 * than silently resolving the name against the cwd (which would open the WRONG
 * file).
 */
static int l_fd_openat_kpath(struct process *p, struct trap_frame *tf,
                               int dirfd, char path[VFS_PATH_MAX], int flags,
                               int mode) {
  if (path[0] == '\0') return l_ret(tf, -ENOENT);
  if (flags & L_O_PATH)
    flags &= (L_O_PATH | L_O_CLOEXEC | L_O_DIRECTORY | L_O_NOFOLLOW);
  int follow_magic = (flags & L_O_NOFOLLOW)
                         ? 0
                         : (((flags & L_O_CREAT) && (flags & L_O_EXCL))
                                ? 1
                                : LNS_FOLLOW_SYMLINKS);
  if ((flags & L_O_NOFOLLOW) && !(flags & L_O_PATH)) {
    int m_sub = 0;
    if (lns_parse_proc_magic_link(path, 0, 0, &m_sub, 0) && !m_sub)
      return l_ret(tf, -ELOOP);
  }
  int real_chroot = linux_ns_has_real_chroot(p);
  int chrooted = linux_ns_has_chroot(p);
  int from_fd_subpath = 0;
  if (!chrooted) {
    char fd_exp[VFS_PATH_MAX];
    int expanded = 0;
    int fr = linux_ns_resolve_fd_subpath_base_ex(p, dirfd, path, follow_magic,
                                                 fd_exp, sizeof(fd_exp),
                                                 &expanded);
    if (fr != 0) return l_ret(tf, fr);
    if (expanded > 0) {
      int ri = 0;
      while (fd_exp[ri] && ri < VFS_PATH_MAX - 1) {
        path[ri] = fd_exp[ri];
        ri++;
      }
      path[ri] = '\0';
      from_fd_subpath = 1;
    } else if (dirfd != L_AT_FDCWD && path[0] != '/') {
      char base[VFS_PATH_MAX];
      int br = file_path_of(p, dirfd, base, sizeof base);
      if (br == -EBADF) return l_ret(tf, -EBADF);
      if (br != 0) return l_ret(tf, -ENOTDIR);
      char joined[VFS_PATH_MAX];
      int n = 0;
      for (int i = 0; base[i] && n < VFS_PATH_MAX - 1; i++) joined[n++] = base[i];
      if (n == 0 || joined[n - 1] != '/') {
        if (n >= VFS_PATH_MAX - 1) return l_ret(tf, -ENAMETOOLONG);
        joined[n++] = '/';
      }
      for (int i = 0; path[i]; i++) {
        if (n >= VFS_PATH_MAX - 1) return l_ret(tf, -ENAMETOOLONG);
        joined[n++] = path[i];
      }
      joined[n] = '\0';
      if (vfs_abs_path(joined, path, VFS_PATH_MAX) != 0)
        return l_ret(tf, -ENAMETOOLONG);
    }
  }

  int kflags = l_open_flags_to_kernel(flags) & ~L_O_CLOEXEC;

  /* /proc/self/fd/N: re-open the file the fd names with an independent open
     file description and new open_flags (e.g. Chrome O_TMPFILE/memfd ->
     open("/proc/self/fd/N", O_RDONLY|O_CLOEXEC)).  Disabled under real chroot
     unless resolved via a pre-chroot capability dirfd. */
  int self_fd = -1;
  if (!real_chroot && l_parse_self_fd(p, path, &self_fd)) {
    int rfd = file_reopen_fd(p, self_fd, kflags,
                             (flags & L_O_CLOEXEC) != 0);
    if (rfd == FS_OPEN_PARKED) return l_park(p, tf);
    return l_ret(tf, rfd);
  }

  /* vfs_clean() truncates at 255 characters, so a longer name would silently
     open a DIFFERENT file; refuse it instead. */
  int len = 0;
  while (path[len]) len++;
  if (!chrooted && !from_fd_subpath && len >= 255)
    return l_ret(tf, -ENAMETOOLONG);
  if (len >= VFS_PATH_MAX) return l_ret(tf, -ENAMETOOLONG);

  char abs[VFS_PATH_MAX];
  char cap_dir[VFS_PATH_MAX];
  uint32_t mnt_id = 0;
  char mnt_rel[VFS_PATH_MAX];
  mnt_rel[0] = '\0';
  if (chrooted) {
    int cr = linux_ns_resolve_path_mnt(p, dirfd, path, follow_magic, abs,
                                       sizeof abs, &mnt_id, mnt_rel,
                                       sizeof mnt_rel);
    if (cr != 0) return l_ret(tf, cr);
    linux_ns_cap_dirfd_begin(p, dirfd, path, cap_dir, sizeof cap_dir);
  } else {
    if (vfs_abs_path(path, abs, sizeof abs) != 0)
      return l_ret(tf, -ENAMETOOLONG);
    if (!real_chroot)
      (void)linux_ns_mnt_anchor_for_ns_path(p, abs, &mnt_id, mnt_rel,
                                            sizeof mnt_rel);
  }

  int fd = file_open_mode(p, abs, kflags, mode);
  if (fd == -ENOENT && !(flags & L_O_CREAT) &&
      abs[0] == '/' && abs[1] == 'd' && abs[2] == 'e' && abs[3] == 'v' &&
      abs[4] == '/' && abs[5] == 'f' && abs[6] == 'u' && abs[7] == 'l' &&
      abs[8] == 'l' && abs[9] == '\0') {
    char zpath[VFS_PATH_MAX] = "/dev/zero";
    fd = file_open_mode(p, zpath, kflags, mode);
  }
  /* M6/L31: the engine's ScriptingAssemblies.json read is a NATIVE Unity
     path and its failure silently empties the assembly list.  One row here
     says whether the open happened and with which flags. */
  {
    const char *tail = "ScriptingAssemblies.json";
    int tl = 0, al = 0;
    while (tail[tl]) tl++;
    while (abs[al]) al++;
    if (al >= tl) {
      int k = al - tl, hit = 1;
      for (int i = 0; i < tl; i++)
        if (abs[k + i] != tail[i]) { hit = 0; break; }
      if (hit) {
        struct kline kl; kl_init(&kl);
        kl_s(&kl, "[XOPEN] "); kl_s(&kl, abs);
        kl_s(&kl, " flags="); kl_i(&kl, (long)flags);
        kl_s(&kl, " -> "); kl_i(&kl, (long)fd); kl_c(&kl, '\n');
        kl_emit(&kl);
      }
    }
  }
  if (fd == -ENOENT && (flags & L_O_DIRECTORY)) {
    struct k_stat ks;
    int err = 0;
    if (file_stat_path(p, abs, &ks, &err) == 0 &&
        (ks.st_mode & L_S_IFMT) != L_S_IFDIR) {
      if (chrooted) linux_ns_cap_dirfd_end(p);
      return l_ret(tf, -ENOTDIR);
    }
  }
  if (chrooted) linux_ns_cap_dirfd_end(p);
  /* L55: name every failed open, with the errno and how full the process's fd
     table was.  `Could not open file` inside a def load is either EMFILE (the
     old MAX_OPEN_FDS 64 / MAX_GLOBAL_FILES 128) or a lookup error, and the two
     have opposite fixes; a bounded row settles it in one run. */
  if (fd < 0) {
    static int ofail_rows;
    /* L55: keep the boot's benign glibc probe ENOENTs (/LIB64/tls/...,
     * /proc/stat) out of the record, but never hide a failed /NFS open or a
     * non-ENOENT error — those are the def-load failures this row exists for. */
    int is_nfs = abs[0] == '/' && abs[1] == 'N' && abs[2] == 'F' &&
                 abs[3] == 'S' && abs[4] == '/';
    if ((fd != -ENOENT || is_nfs) && fd != FS_OPEN_PARKED && ofail_rows < 256) {
      ofail_rows++;
      struct process *gp = process_group(p);
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[LOPENF] err=");
      kl_i(&kl, (long)fd);
      kl_s(&kl, " nfd=");
      kl_i(&kl, gp ? (long)gp->num_open_fds : -1L);
      kl_s(&kl, " flags=");
      kl_i(&kl, (long)flags);
      kl_s(&kl, " ");
      kl_s(&kl, abs);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
  if (fd < 0) {
    if (fd == FS_OPEN_PARKED) return l_park(p, tf);
    return l_ret(tf, fd);
  }
  if (mnt_id != 0)
    (void)file_set_mnt_anchor(p, fd, mnt_id, mnt_rel);
  if (flags & L_O_CLOEXEC)
    (void)file_fcntl(p, fd, K_F_SETFD, K_FD_CLOEXEC);
  return l_ret(tf, fd);
}

static int l_fd_openat_common(struct process *p, struct trap_frame *tf,
                              int dirfd, uint64_t upath, int flags, int mode) {
  char path[VFS_PATH_MAX];
  int r = l_copy_cstr(p, path, upath, sizeof path);
  if (r != 0) return l_ret(tf, r);
  return l_fd_openat_kpath(p, tf, dirfd, path, flags, mode);
}

static int l_fd_openat2(struct process *p, struct trap_frame *tf) {
  int dirfd = (int)l_argi(tf, 0);
  uint64_t upath = l_arg(tf, 1);
  uint64_t uhow = l_arg(tf, 2);
  uint64_t usize = l_arg(tf, 3);
  if (!uhow) return l_ret(tf, -EFAULT);
  struct {
    uint64_t flags;
    uint64_t mode;
    uint64_t resolve;
  } how;
  if (usize < sizeof how || usize > 4096) return l_ret(tf, -EINVAL);
  int r = l_copy_from_user(p, &how, uhow, sizeof how);
  if (r != 0) return l_ret(tf, r);
  if (how.resolve & ~0x3FULL) return l_ret(tf, -EINVAL);

  char path[VFS_PATH_MAX];
  r = l_copy_cstr(p, path, upath, sizeof path);
  if (r != 0) return l_ret(tf, r);
  if (path[0] == '\0') return l_ret(tf, -ENOENT);

  /* RESOLVE_IN_ROOT (0x10): treat leading '/' as relative to dirfd. */
  if ((how.resolve & 0x10ULL) && dirfd != L_AT_FDCWD && path[0] == '/') {
    int skip = 0;
    while (path[skip] == '/') skip++;
    if (path[skip] == '\0') {
      path[0] = '.';
      path[1] = '\0';
    } else {
      int j = 0;
      while (path[skip + j]) {
        path[j] = path[skip + j];
        j++;
      }
      path[j] = '\0';
    }
  }

  int flags = (int)how.flags;
  if (flags & L_O_PATH)
    flags &= (L_O_PATH | L_O_CLOEXEC | L_O_DIRECTORY | L_O_NOFOLLOW);
  int mode = (flags & L_O_CREAT) ? (int)how.mode : 0666;
  return l_fd_openat_kpath(p, tf, dirfd, path, flags, mode);
}

static int l_fd_openat(struct process *p, struct trap_frame *tf) {
  int flags = (int)l_argi(tf, 2);
  int mode = (flags & L_O_CREAT) ? (int)l_argi(tf, 3) : 0666;
  return l_fd_openat_common(p, tf, (int)l_argi(tf, 0), l_arg(tf, 1), flags,
                            mode);
}

static int l_fd_open(struct process *p, struct trap_frame *tf) {
  uint64_t upath = l_arg(tf, 0);
  int flags = (int)l_argi(tf, 1);
  char path[VFS_PATH_MAX];
  if (l_copy_cstr(p, path, upath, sizeof path) != 0)
    return 0; /* decline: let fallback compat_open return exact errno */
  int self_fd = -1;
  if (!linux_ns_has_real_chroot(p) && l_parse_self_fd(p, path, &self_fd)) {
    if (flags & L_O_PATH)
      flags &= (L_O_PATH | L_O_CLOEXEC | L_O_DIRECTORY | L_O_NOFOLLOW);
    int kflags = l_open_flags_to_kernel(flags) & ~L_O_CLOEXEC;
    return l_ret(tf, file_reopen_fd(p, self_fd, kflags,
                                    (flags & L_O_CLOEXEC) != 0));
  }
  int sub_fd = -1;
  const char *sub = 0;
  if (linux_ns_has_chroot(p) ||
      lns_parse_fd_subpath(path, linux_ns_getpid(p), &sub_fd, &sub) ||
      lns_parse_proc_magic_link(path, 0, 0, 0, 0)) {
    int mode = (flags & L_O_CREAT) ? (int)l_argi(tf, 2) : 0666;
    return l_fd_openat_common(p, tf, L_AT_FDCWD, upath, flags, mode);
  }
  {
    char abs[VFS_PATH_MAX];
    if (vfs_abs_path(path, abs, sizeof abs) == 0) {
      struct k_stat ks;
      int ferr = 0;
      if (file_stat_path_ex(p, abs, !(flags & L_O_NOFOLLOW), &ks, &ferr) == 0 &&
          (ks.st_mode & K_S_IFMT) == K_S_IFIFO) {
        int mode = (flags & L_O_CREAT) ? (int)l_argi(tf, 2) : 0666;
        return l_fd_openat_common(p, tf, L_AT_FDCWD, upath, flags, mode);
      }
    }
  }
  return 0; /* decline: preserve legacy compat_open SONAME staging */
}

static int l_fd_creat(struct process *p, struct trap_frame *tf) {
  return l_fd_openat_common(p, tf, L_AT_FDCWD, l_arg(tf, 0),
                            L_O_CREAT | L_O_WRONLY | L_O_TRUNC,
                            (int)l_argi(tf, 1));
}

/* fchmod(fd, mode) / fchown(fd, uid, gid).
 *
 * FAT16 has no permission bits and no owner: every node is synthesized as 0644
 * (files) / 0755 (directories), owned by uid/gid 0, and there is no on-disk
 * field to write even if the kernel wanted one.  The two honest translations:
 *
 *  - fchmod is a no-op that still VALIDATES the descriptor (EBADF for a closed
 *    one) and masks the mode to 07777 as Linux does.  It succeeds because no
 *    access decision on this volume consults the mode — a portable copier that
 *    chmods after writing must not abort — and the header says plainly that a
 *    caller which READS the mode back sees the synthesized one.
 *  - fchown succeeds only when it asks for the owner every file already has
 *    (0, with (uid_t)-1 meaning "leave alone"); a request for a foreign owner
 *    is -EPERM rather than a success that the next stat() would contradict. */
static int l_fd_valid(struct process *p, int fd) {
  int fl = file_fcntl(p, fd, K_F_GETFL, 0);
  if (fl < 0) return fl == -EINVAL ? -EBADF : fl;
  return 0;
}

static int l_fd_fchmod(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint32_t mode = (uint32_t)l_arg(tf, 1) & 07777u;
  (void)mode; /* recorded nowhere: see the header note above */
  int rc = l_fd_valid(p, fd);
  return l_ret(tf, rc);
}

static int l_fd_fchown(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint32_t uid = (uint32_t)l_arg(tf, 1);
  uint32_t gid = (uint32_t)l_arg(tf, 2);
  if (file_fd_type(p, fd) == (int)FILE_TYPE_PTY) {
    return l_ret(tf, file_pty_chown(p, fd, uid, gid));
  }
  if ((uid != 0xFFFFFFFFu && uid != 0) ||
      (gid != 0xFFFFFFFFu && gid != 0))
    return l_ret(tf, -EPERM);
  int rc = l_fd_valid(p, fd);
  return l_ret(tf, rc);
}

/* ---- cp/sys: sendmmsg ---------------------------------------------------
 *
 * Not Wine's own call: glibc 2.31's resolver (res_send.c send_dg) sends the
 * A and AAAA queries of one getaddrinfo() in a single sendmmsg on a
 * CONNECTED UDP socket (Wine reaches it from wineboot.exe's host-name
 * lookup, docs/cyberpunk-evidence.md §3.1 rank 6).  Each struct mmsghdr is a
 * msghdr (56 bytes) followed by msg_len (u32) + 4 bytes of padding.
 *   AF_UNIX  -> one file_sendmsg per entry (fds and all);
 *   AF_INET  -> one datagram per entry through the connected-socket write
 *               path (a single iovec, no msg_name: the resolver's shape).
 * Linux semantics: the count of messages sent; an error only when the FIRST
 * message fails; a would-block on the first parks the whole call. */
#ifndef L_SYS_sendmmsg
#define L_SYS_sendmmsg 307
#endif
#define L_MMSG_SIZE 64

static int l_fd_sendmmsg(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t uvec = l_arg(tf, 1);
  int64_t vlen = l_argi(tf, 2);
  int flags = (int)l_argi(tf, 3);
  if (vlen < 0) return l_ret(tf, -EINVAL);
  if (vlen > 1024) vlen = 1024; /* UIO_MAXIOV, as Linux clamps */
  if (vlen == 0) return l_ret(tf, 0);
  int issock = l_is_socket(p, fd);
  if (issock < 0) return l_ret(tf, -EBADF);
  if (issock == 0) return l_ret(tf, -ENOTSOCK);
  if (!l_user_ok(p, uvec, (uint64_t)vlen * L_MMSG_SIZE, 1))
    return l_ret(tf, -EFAULT);
  int64_t sent = 0;
  for (int64_t i = 0; i < vlen; i++) {
    uint64_t um = uvec + (uint64_t)i * L_MMSG_SIZE;
    int r = file_sendmsg(p, fd, um, flags);
    if (r == -EOPNOTSUPP) {
      /* INET: the connected-datagram write path. */
      struct k_msghdr m;
      if (l_copy_from_user(p, &m, um, sizeof m) != 0) {
        r = -EFAULT;
      } else if (m.name != 0 && m.namelen != 0) {
        r = -EOPNOTSUPP; /* directed send: no sendto-with-address engine */
      } else if (m.iovlen != 1) {
        r = -EOPNOTSUPP;
      } else {
        uint64_t io[2];
        if (l_copy_from_user(p, io, m.iov, sizeof io) != 0) r = -EFAULT;
        else if (io[1] > 0x10000) r = -EMSGSIZE;
        else if (io[1] > 0 && !l_user_ok(p, io[0], io[1], 0)) r = -EFAULT;
        else {
          int saved = -1;
          if (flags & K_MSG_DONTWAIT) saved = l_nonblock_push(p, fd);
          r = file_write(p, fd, (const void *)(uintptr_t)io[0], (int)io[1], tf);
          l_nonblock_pop(p, fd, saved);
          if (r == -1) r = -EIO;
        }
      }
    }
    if (r == -2) {
      if (sent == 0) return l_park(p, tf);
      break;
    }
    if (r < 0) {
      if (sent == 0) return l_ret(tf, r);
      break;
    }
    uint32_t mlen = (uint32_t)r;
    if (l_copy_to_user(p, um + 56, &mlen, sizeof mlen) != 0) {
      if (sent == 0) return l_ret(tf, -EFAULT);
      break;
    }
    sent++;
  }
  return l_ret(tf, sent);
}

/* Gate C1/C2: recvmmsg(299) — symmetric partner to sendmmsg(307).
 * Supports AF_UNIX (via file_recvmsg, preserving SCM_RIGHTS/SCM_CREDENTIALS/
 * MSG_PEEK) and AF_INET/AF_INET6 (with optional msg_name fill), MSG_WAITFORONE,
 * and optional relative struct timespec *timeout. */
#ifndef L_SYS_sendfile
#define L_SYS_sendfile        40
#endif
#ifndef L_SYS_sync_file_range
#define L_SYS_sync_file_range 277
#endif
#ifndef L_SYS_recvmmsg
#define L_SYS_recvmmsg        299
#endif
#ifndef L_SYS_copy_file_range
#define L_SYS_copy_file_range 326
#endif
#define L_MSG_WAITFORONE      0x10000

static void l_recvmmsg_fill_inet_name(struct process *p, int fd,
                                      uint64_t uname, uint32_t cap,
                                      uint64_t ulenp) {
  if (!uname || !ulenp) return;
  if (linux_netlink_is(p, fd)) {
    (void)l_nl_name_out(p, fd, 0, uname, ulenp);
    return;
  }
  struct socket_pcb *pcb = file_socket_pcb(p, fd);
  if (pcb && pcb->family == NET_AF_INET6) {
    uint8_t sa6[28];
    int got = 0;
    if (pcb->protocol == IP_PROTO_UDP && pcb->last_rx_port != 0) {
      for (int i = 0; i < 28; i++) sa6[i] = 0;
      sa6[0] = NET_AF_INET6;
      sa6[2] = (uint8_t)(pcb->last_rx_port >> 8);
      sa6[3] = (uint8_t)(pcb->last_rx_port & 0xFF);
      for (int i = 0; i < 16; i++) sa6[8 + i] = pcb->last_rx_ip6[i];
      got = 1;
    } else if (net_socket_getname6(pcb, 1, sa6) == 0) {
      got = 1;
    }
    if (got) {
      uint32_t n = cap < 28u ? cap : 28u;
      if (n > 0) (void)l_copy_to_user(p, uname, sa6, n);
      uint32_t full = 28u;
      (void)l_copy_to_user(p, ulenp, &full, sizeof full);
    }
  } else if (pcb && pcb->protocol == IP_PROTO_UDP && pcb->last_rx_port != 0) {
    uint8_t sa[16];
    for (int i = 0; i < 16; i++) sa[i] = 0;
    sa[0] = NET_AF_INET;
    sa[2] = (uint8_t)(pcb->last_rx_port >> 8);
    sa[3] = (uint8_t)(pcb->last_rx_port & 0xFF);
    sa[4] = (uint8_t)(pcb->last_rx_ip & 0xFF);
    sa[5] = (uint8_t)((pcb->last_rx_ip >> 8) & 0xFF);
    sa[6] = (uint8_t)((pcb->last_rx_ip >> 16) & 0xFF);
    sa[7] = (uint8_t)((pcb->last_rx_ip >> 24) & 0xFF);
    uint32_t n = cap < 16u ? cap : 16u;
    if (n > 0) (void)l_copy_to_user(p, uname, sa, n);
    uint32_t full = 16u;
    (void)l_copy_to_user(p, ulenp, &full, sizeof full);
  } else {
    (void)file_sockname_user(p, fd, 1, uname, ulenp);
  }
}

static int l_fd_recvmmsg(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t uvec = l_arg(tf, 1);
  uint64_t vlen = (uint32_t)l_arg(tf, 2);
  int flags = (int)l_argi(tf, 3);
  uint64_t utimeout = l_arg(tf, 4);

  if (vlen > 1024) vlen = 1024;
  int issock = l_is_socket(p, fd);
  if (issock < 0) return l_ret(tf, -EBADF);
  if (issock == 0) return l_ret(tf, -ENOTSOCK);

  int64_t timeout_us = -1;
  if (utimeout != 0) {
    int tr = l_timeout_us(p, utimeout, 1, &timeout_us);
    if (tr != 0) return l_ret(tf, tr);
  }
  if (vlen == 0) return l_ret(tf, 0);
  if (!l_user_ok(p, uvec, vlen * L_MMSG_SIZE, 1))
    return l_ret(tf, -EFAULT);

  int waitforone = (flags & L_MSG_WAITFORONE) != 0;
  int base_flags = flags & ~L_MSG_WAITFORONE;

  if (utimeout != 0 && !(base_flags & K_MSG_DONTWAIT)) {
    struct k_pollfd pfd;
    pfd.fd = fd;
    pfd.events = K_POLLIN;
    pfd.revents = 0;
    int pr = file_poll_us(p, &pfd, 1, timeout_us);
    if (pr == -2) return l_park(p, tf);
    if (pr <= 0) return l_ret(tf, pr);
  }

  int64_t recvd = 0;
  for (uint64_t i = 0; i < vlen; i++) {
    uint64_t um = uvec + i * L_MMSG_SIZE;
    int mflags = base_flags;
    if (recvd > 0 && waitforone) mflags |= K_MSG_DONTWAIT;

    int r = file_recvmsg(p, fd, um, mflags);
    if (r == -EOPNOTSUPP) {
      /* AF_INET / AF_INET6 socket */
      struct k_msghdr m;
      if (l_copy_from_user(p, &m, um, sizeof m) != 0) {
        r = -EFAULT;
      } else if (m.iovlen > 64) {
        r = -EMSGSIZE;
      } else if (m.iovlen == 0) {
        r = 0;
      } else {
        int saved = -1;
        if (mflags & K_MSG_DONTWAIT) saved = l_nonblock_push(p, fd);
        if (m.iovlen == 1) {
          uint64_t io[2];
          if (l_copy_from_user(p, io, m.iov, sizeof io) != 0) r = -EFAULT;
          else if (io[1] > 0 && !l_user_ok(p, io[0], io[1], 1)) r = -EFAULT;
          else r = file_read_user(p, fd, io[0], (int64_t)io[1], tf);
        } else {
          uint64_t total_cap = 0;
          uint64_t iovs[64][2];
          r = 0;
          for (uint64_t k = 0; k < m.iovlen; k++) {
            if (l_copy_from_user(p, iovs[k], m.iov + k * 16, 16) != 0) {
              r = -EFAULT;
              break;
            }
            if (iovs[k][1] > 0 && !l_user_ok(p, iovs[k][0], iovs[k][1], 1)) {
              r = -EFAULT;
              break;
            }
            total_cap += iovs[k][1];
            if (total_cap > 2048) total_cap = 2048;
          }
          if (r == 0) {
            uint8_t kbuf[2048];
            int got = file_read(p, fd, kbuf, (int)total_cap, tf);
            if (got > 0) {
              int off = 0;
              for (uint64_t k = 0; k < m.iovlen && off < got; k++) {
                uint64_t take = iovs[k][1];
                if (take > (uint64_t)(got - off)) take = (uint64_t)(got - off);
                if (take > 0 &&
                    l_copy_to_user(p, iovs[k][0], kbuf + off, take) != 0) {
                  got = -EFAULT;
                  break;
                }
                off += (int)take;
              }
            }
            r = got;
          }
        }
        l_nonblock_pop(p, fd, saved);
        if (r == -1) r = -EIO;
        if (r >= 0) {
          if (m.name != 0 && m.namelen > 0)
            l_recvmmsg_fill_inet_name(p, fd, m.name, m.namelen, um + 8);
          uint64_t zero64 = 0;
          uint32_t zero32 = 0;
          (void)l_copy_to_user(p, um + 40, &zero64, sizeof zero64);
          (void)l_copy_to_user(p, um + 48, &zero32, sizeof zero32);
        }
      }
    }
    if (r == -2) {
      if (recvd > 0) {
        process_cancel_park(p);
        break;
      }
      return l_park(p, tf);
    }
    if (r < 0) {
      if (recvd == 0) return l_ret(tf, r);
      break;
    }
    uint32_t mlen = (uint32_t)r;
    if (l_copy_to_user(p, um + 56, &mlen, sizeof mlen) != 0) {
      if (recvd == 0) return l_ret(tf, -EFAULT);
      break;
    }
    if (r == 0) {
      /* Stream EOF: do not spin up to vlen zero-byte entries. */
      struct socket_pcb *pcb = file_socket_pcb(p, fd);
      if (!pcb || pcb->protocol == IP_PROTO_TCP) {
        if (recvd == 0) return l_ret(tf, 0);
        break;
      }
    }
    recvd++;
  }
  return l_ret(tf, recvd);
}

/* Gate C1/C2: sync_file_range(277), sendfile(40), copy_file_range(326). */
static int l_fd_is_regular_like(int ft) {
  return ft == FILE_TYPE_EXT2 || ft == FILE_TYPE_TMPFS ||
         ft == FILE_TYPE_FAT16 || ft == FILE_TYPE_NFS ||
         ft == FILE_TYPE_MEMFD;
}

static int l_fd_is_dir_type(int ft) {
  return ft == FILE_TYPE_EXT2DIR || ft == FILE_TYPE_TMPFSDIR ||
         ft == FILE_TYPE_FAT16DIR || ft == FILE_TYPE_NFSDIR ||
         ft == FILE_TYPE_PROCFD || ft == FILE_TYPE_PROCTASK ||
         ft == FILE_TYPE_DRIDIR || ft == FILE_TYPE_PTSDIR;
}

static int l_fd_sync_file_range(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  int64_t offset = l_argi(tf, 1);
  int64_t nbytes = l_argi(tf, 2);
  uint32_t flags = (uint32_t)l_argi(tf, 3);
  int ft = file_fd_type(p, fd);
  if (ft < 0) return l_ret(tf, -EBADF);
  if (offset < 0 || nbytes < 0 || (flags & ~7u)) return l_ret(tf, -EINVAL);
  if (ft == FILE_TYPE_PIPE || ft == FILE_TYPE_SOCKET ||
      ft == FILE_TYPE_UNIXSOCK)
    return l_ret(tf, -ESPIPE);
  /* On Linux, SYNC_FILE_RANGE_WRITE(2) alone is an asynchronous writeback hint
   * (dpkg issues it for every extracted file, followed by fsync at unpack end).
   * Only flush synchronously when WAIT_BEFORE(1) or WAIT_AFTER(4) is set. */
  if (flags & (1u | 4u)) {
    if (ft == FILE_TYPE_EXT2) {
      extern int ext2v_sync(void);
      (void)ext2v_sync();
    } else {
      (void)file_fsync(p, fd);
    }
  }
  return l_ret(tf, 0);
}

static int l_fd_sendfile(struct process *p, struct trap_frame *tf) {
  int out_fd = (int)l_argi(tf, 0);
  int in_fd = (int)l_argi(tf, 1);
  uint64_t uoff = l_arg(tf, 2);
  uint64_t count = l_arg(tf, 3);

  int ft_out = file_fd_type(p, out_fd);
  int ft_in = file_fd_type(p, in_fd);
  if (ft_out < 0 || ft_in < 0) return l_ret(tf, -EBADF);
  if (!l_fd_is_regular_like(ft_in)) return l_ret(tf, -EINVAL);
  if (l_fd_is_dir_type(ft_out) || ft_out == FILE_TYPE_EPOLL ||
      ft_out == FILE_TYPE_INOTIFY || ft_out == FILE_TYPE_PIDFD ||
      ft_out == FILE_TYPE_TIMERFD || ft_out == FILE_TYPE_SIGNALFD)
    return l_ret(tf, -EINVAL);

  int64_t off = 0;
  if (uoff) {
    if (l_copy_from_user(p, &off, uoff, sizeof off) != 0)
      return l_ret(tf, -EFAULT);
    if (off < 0) return l_ret(tf, -EINVAL);
    if (!l_user_ok(p, uoff, sizeof off, 1)) return l_ret(tf, -EFAULT);
  }
  if (count == 0) return l_ret(tf, 0);
  if (count > 0x7ffff000ULL) count = 0x7ffff000ULL;

  uint8_t kbuf[2048];
  int64_t total = 0;
  while ((uint64_t)total < count) {
    int want = (count - (uint64_t)total) > sizeof kbuf
                   ? (int)sizeof kbuf
                   : (int)(count - (uint64_t)total);
    int64_t off_before = off;
    int got = file_read_kbuf(p, in_fd, kbuf, want, uoff ? &off : 0, tf);
    if (got < 0) {
      if (total > 0) break;
      return l_ret(tf, got == -1 ? -EIO : got);
    }
    if (got == 0) break;

    int written = 0;
    int werr = 0;
    while (written < got) {
      int w = file_write_kbuf(p, out_fd, kbuf + written, got - written, 0, tf);
      if (w == -2) {
        /* Undo unread tail from in_fd so no bytes are lost. */
        int rem = got - written;
        if (uoff) off = off_before + written;
        else { int err = 0; (void)file_seek(p, in_fd, -(int64_t)rem, 1, &err); }
        total += written;
        if (total > 0) {
          process_cancel_park(p);
          if (uoff) (void)l_copy_to_user(p, uoff, &off, sizeof off);
          return l_ret(tf, total);
        }
        return l_park(p, tf);
      }
      if (w <= 0) {
        int rem = got - written;
        if (uoff) off = off_before + written;
        else { int err = 0; (void)file_seek(p, in_fd, -(int64_t)rem, 1, &err); }
        werr = (w == 0) ? -EIO : (w == -1 ? -EIO : w);
        break;
      }
      written += w;
    }
    total += written;
    if (werr != 0) {
      if (total > 0) break;
      return l_ret(tf, werr);
    }
    if (got < want) break;
  }
  if (uoff && l_copy_to_user(p, uoff, &off, sizeof off) != 0)
    return l_ret(tf, total > 0 ? total : -EFAULT);
  return l_ret(tf, total);
}

static int l_fd_copy_file_range(struct process *p, struct trap_frame *tf) {
  int fd_in = (int)l_argi(tf, 0);
  uint64_t uoff_in = l_arg(tf, 1);
  int fd_out = (int)l_argi(tf, 2);
  uint64_t uoff_out = l_arg(tf, 3);
  uint64_t len = l_arg(tf, 4);
  uint32_t flags = (uint32_t)l_argi(tf, 5);

  if (flags != 0) return l_ret(tf, -EINVAL);
  int ft_in = file_fd_type(p, fd_in);
  int ft_out = file_fd_type(p, fd_out);
  if (ft_in < 0 || ft_out < 0) return l_ret(tf, -EBADF);
  if (l_fd_is_dir_type(ft_in) || l_fd_is_dir_type(ft_out))
    return l_ret(tf, -EISDIR);
  if (!l_fd_is_regular_like(ft_in) || !l_fd_is_regular_like(ft_out))
    return l_ret(tf, -EINVAL);

  int64_t off_in = 0, off_out = 0;
  if (uoff_in) {
    if (l_copy_from_user(p, &off_in, uoff_in, sizeof off_in) != 0)
      return l_ret(tf, -EFAULT);
    if (off_in < 0) return l_ret(tf, -EINVAL);
    if (!l_user_ok(p, uoff_in, sizeof off_in, 1)) return l_ret(tf, -EFAULT);
  }
  if (uoff_out) {
    if (l_copy_from_user(p, &off_out, uoff_out, sizeof off_out) != 0)
      return l_ret(tf, -EFAULT);
    if (off_out < 0) return l_ret(tf, -EINVAL);
    if (!l_user_ok(p, uoff_out, sizeof off_out, 1)) return l_ret(tf, -EFAULT);
  }
  if (len == 0) return l_ret(tf, 0);
  if (len > 0x7ffff000ULL) len = 0x7ffff000ULL;
  if (fd_in == fd_out) {
    if (!uoff_in && !uoff_out) return l_ret(tf, -EINVAL);
    if (uoff_in && uoff_out &&
        off_in < off_out + (int64_t)len && off_out < off_in + (int64_t)len)
      return l_ret(tf, -EINVAL);
  }

  uint8_t kbuf[2048];
  int64_t total = 0;
  while ((uint64_t)total < len) {
    int want = (len - (uint64_t)total) > sizeof kbuf
                   ? (int)sizeof kbuf
                   : (int)(len - (uint64_t)total);
    int64_t in_before = off_in;
    int got = file_read_kbuf(p, fd_in, kbuf, want, uoff_in ? &off_in : 0, tf);
    if (got < 0) {
      if (total > 0) break;
      return l_ret(tf, got == -1 ? -EIO : got);
    }
    if (got == 0) break;

    int written = 0;
    int werr = 0;
    while (written < got) {
      int w = file_write_kbuf(p, fd_out, kbuf + written, got - written,
                              uoff_out ? &off_out : 0, tf);
      if (w <= 0) {
        int rem = got - written;
        if (uoff_in) off_in = in_before + written;
        else { int err = 0; (void)file_seek(p, fd_in, -(int64_t)rem, 1, &err); }
        werr = (w == 0) ? -EIO : (w == -1 ? -EIO : w);
        break;
      }
      written += w;
    }
    total += written;
    if (werr != 0) {
      if (total > 0) break;
      return l_ret(tf, werr);
    }
    if (got < want) break;
  }
  if (uoff_in && l_copy_to_user(p, uoff_in, &off_in, sizeof off_in) != 0)
    return l_ret(tf, total > 0 ? total : -EFAULT);
  if (uoff_out && l_copy_to_user(p, uoff_out, &off_out, sizeof off_out) != 0)
    return l_ret(tf, total > 0 ? total : -EFAULT);
  return l_ret(tf, total);
}

/* ---- cp/sys: extended attributes -----------------------------------------
 *
 * No volume here stores xattrs, so every one answers as a Linux filesystem
 * without xattr support does: get/set/remove are -EOPNOTSUPP (== ENOTSUP,
 * 95) and list is an empty list (0).  That is the errno Wine tolerates on
 * EVERY path that uses them:
 *   get  (DOS attributes, reparse tag): dlls/ntdll/unix/file.c:1704-1712
 *        and :1820-1830 return quietly on ENOTSUP (also ENODATA/ENOATTR);
 *   set/remove (fd_set_dos_attrib):     file.c:1764 ignores ENOTSUP;
 *   the reparse-point READ (file.c:4060) fails the one operation that
 *        needs a reparse point, which cannot exist on these volumes.
 * The arguments are still validated the way Linux validates them before it
 * reaches the filesystem: a path that does not exist is -ENOENT, a closed fd
 * is -EBADF, a NULL name is -EFAULT. */
#ifdef LINUX_ABI_ARM64
#define L_SYS_setxattr 5
#define L_SYS_lsetxattr 6
#define L_SYS_fsetxattr 7
#define L_SYS_getxattr 8
#define L_SYS_lgetxattr 9
#define L_SYS_fgetxattr 10
#define L_SYS_listxattr 11
#define L_SYS_llistxattr 12
#define L_SYS_flistxattr 13
#define L_SYS_removexattr 14
#define L_SYS_lremovexattr 15
#define L_SYS_fremovexattr 16
#else
#define L_SYS_setxattr 188
#define L_SYS_lsetxattr 189
#define L_SYS_fsetxattr 190
#define L_SYS_getxattr 191
#define L_SYS_lgetxattr 192
#define L_SYS_fgetxattr 193
#define L_SYS_listxattr 194
#define L_SYS_llistxattr 195
#define L_SYS_flistxattr 196
#define L_SYS_removexattr 197
#define L_SYS_lremovexattr 198
#define L_SYS_fremovexattr 199
#endif

/* 0 when the target exists, -errno otherwise.  by_fd: arg0 is an fd. */
static int l_xattr_target(struct process *p, struct trap_frame *tf, int by_fd,
                          int follow) {
  if (by_fd) {
    struct k_stat ks;
    int err = 0;
    return file_stat_fd(p, (int)l_argi(tf, 0), &ks, &err) == 0 ? 0 : -EBADF;
  }
  char path[VFS_PATH_MAX];
  int r = l_copy_cstr(p, path, l_arg(tf, 0), sizeof path);
  if (r) return r;
  if (path[0] == '\0') return -ENOENT;
  char abs[VFS_PATH_MAX];
  if (vfs_abs_path(path, abs, sizeof abs) != 0) return -ENAMETOOLONG;
  struct k_stat ks;
  if (!follow && tmpfs_owns(abs)) {
    int tr = tmpfs_stat(abs, 0, &ks);
    if (tr != TMPFS_EXTERNAL) return tr;
  }
  int err = 0;
  return file_stat_path(p, abs, &ks, &err) == 0 ? 0 : -(err ? err : ENOENT);
}

static int l_xattr_name(struct process *p, uint64_t uname) {
  if (!uname) return -EFAULT;
  char nm[256];
  int r = l_copy_cstr(p, nm, uname, sizeof nm);
  if (r == -ENAMETOOLONG) return -ERANGE; /* XATTR_NAME_MAX exceeded */
  if (r) return r;
  if (nm[0] == '\0') return -ERANGE;
  return 0;
}

static int l_xattr_common(struct process *p, struct trap_frame *tf, int by_fd,
                          int follow, int is_list) {
  int r = l_xattr_target(p, tf, by_fd, follow);
  if (r) return l_ret(tf, r);
  if (is_list) return l_ret(tf, 0); /* an empty list */
  r = l_xattr_name(p, l_arg(tf, 1));
  if (r) return l_ret(tf, r);
  return l_ret(tf, -EOPNOTSUPP);
}

static int l_fd_setxattr(struct process *p, struct trap_frame *tf) { return l_xattr_common(p, tf, 0, 1, 0); }
static int l_fd_lsetxattr(struct process *p, struct trap_frame *tf) { return l_xattr_common(p, tf, 0, 0, 0); }
static int l_fd_fsetxattr(struct process *p, struct trap_frame *tf) { return l_xattr_common(p, tf, 1, 1, 0); }
static int l_fd_getxattr(struct process *p, struct trap_frame *tf) { return l_xattr_common(p, tf, 0, 1, 0); }
static int l_fd_lgetxattr(struct process *p, struct trap_frame *tf) { return l_xattr_common(p, tf, 0, 0, 0); }
static int l_fd_fgetxattr(struct process *p, struct trap_frame *tf) { return l_xattr_common(p, tf, 1, 1, 0); }
static int l_fd_listxattr(struct process *p, struct trap_frame *tf) { return l_xattr_common(p, tf, 0, 1, 1); }
static int l_fd_llistxattr(struct process *p, struct trap_frame *tf) { return l_xattr_common(p, tf, 0, 0, 1); }
static int l_fd_flistxattr(struct process *p, struct trap_frame *tf) { return l_xattr_common(p, tf, 1, 1, 1); }
static int l_fd_removexattr(struct process *p, struct trap_frame *tf) { return l_xattr_common(p, tf, 0, 1, 0); }
static int l_fd_lremovexattr(struct process *p, struct trap_frame *tf) { return l_xattr_common(p, tf, 0, 0, 0); }
static int l_fd_fremovexattr(struct process *p, struct trap_frame *tf) { return l_xattr_common(p, tf, 1, 1, 0); }

/* ---- cp/sys: eventfd ------------------------------------------------------
 *
 * A real counter (Linux eventfd(2)): write adds a u64, read returns and
 * clears it (or returns 1 and decrements it with EFD_SEMAPHORE); readable
 * while the counter is non-zero, writable while another 1 fits below
 * 0xfffffffffffffffe.  A blocking read/write parks in 10 ms slices through
 * the scheduler (the timerfd model: the condition is re-polled on the
 * restarted syscall), never spins.  Upstream Wine 11.0 does not call it
 * (no eventfd in server/ or dlls/ntdll/unix/); the host Proton run shows 4
 * calls (docs/cp-p0-host.md §4), so it is implemented, not refused. */
#define L_EFD_SEMAPHORE 0x1
#define L_EFD_NONBLOCK 0x800
#define L_EFD_CLOEXEC 0x80000
/* C1-k5: 1024 system-wide (was 256).  A slot is ~150 B of BSS (two pid
   masks), so 1024 cost ~110 KiB more; upstream Wine 11.0 uses none (no
   esync), the host Proton trace 4.  Exhaustion is ENFILE, as Linux. */
#define L_EVENTFD_SLOTS 1024
#define L_EVENTFD_MAX 0xfffffffffffffffeULL

static struct {
  int used;
  int sem;
  uint64_t count;
  uint32_t rx_gen;
  uint32_t tx_gen;
  uint8_t tx_full;
  /* C1-k4: parked readers / writers.  A blocking read used to re-poll in
     10 ms slices with nobody waking it: an eventfd ping-pong ran at 50 round
     trips a second (linux_probe_pipestorm R10). */
  struct pid_mask rwait, wwait;
} l_efd[L_EVENTFD_SLOTS];
static spinlock_t l_efd_lock;

static void l_efd_drain(struct pid_mask *m) {
  for (int wi = 0; wi < PID_MASK_WORDS; wi++) {
    uint64_t x = m->w[wi];
    while (x) {
      int pid = (wi << 6) + __builtin_ctzll(x);
      x &= x - 1;
      process_wakeup(pid);
    }
  }
}

int l_eventfd_new(unsigned int initval, int flags) {
  uint64_t fl = spinlock_acquire_irqsave(&l_efd_lock);
  int slot = -ENFILE;
  for (int i = 0; i < L_EVENTFD_SLOTS; i++) {
    if (!l_efd[i].used) {
      l_efd[i].used = 1;
      l_efd[i].sem = (flags & L_EFD_SEMAPHORE) != 0;
      l_efd[i].count = initval;
      l_efd[i].rx_gen = 0;
      l_efd[i].tx_gen = 0;
      l_efd[i].tx_full = 0;
      pid_mask_zero(&l_efd[i].rwait);
      pid_mask_zero(&l_efd[i].wwait);
      slot = i;
      break;
    }
  }
  spinlock_release_irqrestore(&l_efd_lock, fl);
  return slot;
}

/* C1-k6 round 2: an eventfd's poll notification key. */
const void *l_eventfd_key(int slot) {
  return (slot >= 0 && slot < L_EVENTFD_SLOTS) ? (const void *)&l_efd[slot] : 0;
}

void l_eventfd_release(int slot) {
  if (slot < 0 || slot >= L_EVENTFD_SLOTS) return;
  uint64_t fl = spinlock_acquire_irqsave(&l_efd_lock);
  l_efd[slot].used = 0;
  l_efd[slot].count = 0;
  spinlock_release_irqrestore(&l_efd_lock, fl);
}

void l_eventfd_probe(int slot, int *r, int *w) {
  if (slot < 0 || slot >= L_EVENTFD_SLOTS) return;
  uint64_t fl = spinlock_acquire_irqsave(&l_efd_lock);
  uint64_t c = l_efd[slot].count;
  spinlock_release_irqrestore(&l_efd_lock, fl);
  if (c > 0) *r = 1;
  if (c < L_EVENTFD_MAX) *w = 1;
}

void l_eventfd_edge_gen(int slot, uint32_t *rx_gen, uint32_t *tx_gen) {
  if (slot < 0 || slot >= L_EVENTFD_SLOTS) {
    if (rx_gen) *rx_gen = 0;
    if (tx_gen) *tx_gen = 0;
    return;
  }
  if (rx_gen) *rx_gen = __atomic_load_n(&l_efd[slot].rx_gen, __ATOMIC_ACQUIRE);
  if (tx_gen) *tx_gen = __atomic_load_n(&l_efd[slot].tx_gen, __ATOMIC_ACQUIRE);
}

/* Park the calling THREAD until the counter changes; the syscall restarts.
 * C1-k4: the condition is re-checked and the waiter registered under
 * proc_lock -> l_efd_lock (the pipe.c order), so a write between the first
 * check and the park cannot be lost.  Returns -2 (parked), 1 (the condition
 * changed: try again) or -EINTR. */
static int l_efd_park(int slot, int read_side) {
  struct process *cur = current_process();
  if (!cur) return -EAGAIN;
  uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
  if (linux_compat_sig_deliverable(cur)) {
    spinlock_release_irqrestore(&proc_lock, pf);
    return -EINTR;
  }
  spinlock_acquire(&l_efd_lock);
  uint64_t c = l_efd[slot].count;
  int ready = read_side ? (c > 0) : (c < L_EVENTFD_MAX);
  if (!ready && process_park_ok_locked(cur)) { /* C1-k4: not the dead */
    pid_mask_set(read_side ? &l_efd[slot].rwait : &l_efd[slot].wwait, cur->pid);
    cur->wake_ms = 0;
    cur->state = PROC_STATE_BLOCKED;
  }
  spinlock_release(&l_efd_lock);
  spinlock_release_irqrestore(&proc_lock, pf);
  return ready ? 1 : -2;
}

int l_eventfd_read(struct file *f, void *buf, int size) {
  if (size < 8) return -EINVAL;
  int slot = f->eventfd.slot;
  if (slot < 0 || slot >= L_EVENTFD_SLOTS) return -EBADF;
  for (;;) {
    struct pid_mask wake;
    pid_mask_zero(&wake);
    uint64_t fl = spinlock_acquire_irqsave(&l_efd_lock);
    uint64_t c = l_efd[slot].count;
    uint64_t v = 0;
    if (c > 0) {
      v = l_efd[slot].sem ? 1 : c;
      l_efd[slot].count = c - v;
      if (l_efd[slot].tx_full || c == L_EVENTFD_MAX) {
        l_efd[slot].tx_full = 0;
        __atomic_fetch_add(&l_efd[slot].tx_gen, 1u, __ATOMIC_RELEASE);
      }
      wake = l_efd[slot].wwait; /* room for a parked writer */
      pid_mask_zero(&l_efd[slot].wwait);
    }
    spinlock_release_irqrestore(&l_efd_lock, fl);
    if (c == 0) {
      if (f->open_flags & L_EFD_NONBLOCK) return -EAGAIN;
      int r = l_efd_park(slot, 1);
      if (r == 1) continue;
      return r;
    }
    l_efd_drain(&wake);
    poll_notify_obj(&l_efd[slot]); /* C1-k6 round 2: keyed */
    struct process *rcur = current_process();
    if (rcur && rcur->is_kernel_process) {
      uint8_t *dst = (uint8_t *)buf;
      const uint8_t *src = (const uint8_t *)&v;
      for (int i = 0; i < 8; i++) dst[i] = src[i];
    } else if (l_copy_to_user(rcur, (uint64_t)(uintptr_t)buf, &v, 8) != 0) {
      /* Put the value back: the read did not happen. */
      fl = spinlock_acquire_irqsave(&l_efd_lock);
      l_efd[slot].count += v;
      spinlock_release_irqrestore(&l_efd_lock, fl);
      return -EFAULT;
    }
    return 8;
  }
}

int l_eventfd_write(struct file *f, const void *buf, int size) {
  if (size < 8) return -EINVAL;
  int slot = f->eventfd.slot;
  if (slot < 0 || slot >= L_EVENTFD_SLOTS) return -EBADF;
  uint64_t v = 0;
  struct process *wcur = current_process();
  if (wcur && wcur->is_kernel_process) {
    const uint8_t *src = (const uint8_t *)buf;
    uint8_t *dst = (uint8_t *)&v;
    for (int i = 0; i < 8; i++) dst[i] = src[i];
  } else if (l_copy_from_user(wcur, &v, (uint64_t)(uintptr_t)buf, 8) != 0) {
    return -EFAULT;
  }
  if (v == 0xffffffffffffffffULL) return -EINVAL;
  for (;;) {
    struct pid_mask wake;
    pid_mask_zero(&wake);
    uint64_t fl = spinlock_acquire_irqsave(&l_efd_lock);
    uint64_t c = l_efd[slot].count;
    int fits = v <= L_EVENTFD_MAX - c;
    if (fits) {
      l_efd[slot].count = c + v;
      if (v) {
        __atomic_fetch_add(&l_efd[slot].rx_gen, 1u, __ATOMIC_RELEASE);
        wake = l_efd[slot].rwait;
        pid_mask_zero(&l_efd[slot].rwait);
      }
    } else {
      l_efd[slot].tx_full = 1;
    }
    spinlock_release_irqrestore(&l_efd_lock, fl);
    if (!fits) {
      if (f->open_flags & L_EFD_NONBLOCK) return -EAGAIN;
      int r = l_efd_park(slot, 0);
      if (r == 1) continue;
      return r;
    }
    l_efd_drain(&wake);
    if (v) poll_notify_obj(&l_efd[slot]); /* C1-k6 round 2: keyed */
    return 8;
  }
}

static int l_fd_eventfd_common(struct process *p, struct trap_frame *tf,
                               unsigned int initval, int flags) {
  if (flags & ~(L_EFD_SEMAPHORE | L_EFD_NONBLOCK | L_EFD_CLOEXEC))
    return l_ret(tf, -EINVAL);
  return l_ret(tf, file_eventfd_create(p, initval, flags));
}

static int l_fd_eventfd(struct process *p, struct trap_frame *tf) {
  return l_fd_eventfd_common(p, tf, (unsigned int)l_arg(tf, 0), 0);
}

static int l_fd_eventfd2(struct process *p, struct trap_frame *tf) {
  return l_fd_eventfd_common(p, tf, (unsigned int)l_arg(tf, 0),
                             (int)l_argi(tf, 1));
}

/* ---- C1-k6: signalfd / signalfd4 (docs/cp-k6.md §4) ---------------------
 *
 * signalfd(fd, const sigset_t *mask, size_t sizemask) and signalfd4(..., flags).
 * fd == -1 makes a new signalfd; otherwise fd must be a signalfd and its mask
 * is replaced.  sizemask must be 8 (the kernel sigset); flags SFD_CLOEXEC |
 * SFD_NONBLOCK (O_CLOEXEC/O_NONBLOCK values).  SIGKILL and SIGSTOP are
 * silently dropped from the mask, as Linux does.
 *
 * A read dequeues the READER's pending signals that are in the mask -- its
 * thread-directed set first, then its own process-directed bits, then the
 * group's -- lowest number first, one 128-byte signalfd_siginfo each, up to
 * count / 128.  Nothing pending: EAGAIN (O_NONBLOCK) or a park that the next
 * signal sent to a Linux-ABI process ends (process_signal_directed ->
 * l_signalfd_notify -> poll_notify, only while a signalfd exists), with a
 * 250 ms re-check as the safety net.  Programs block the signals they read
 * this way; a blocked SIG_DFL signal stays pending for it (process.c). */
#define L_SFD_CLOEXEC 0x80000
#define L_SFD_NONBLOCK 0x800
#ifndef L_SYS_signalfd4
#define L_SYS_signalfd4 289
#endif
#define L_SSI_SIZE 128
static int l_sfd_live; /* open signalfds; 0 = signal sends skip the notify */

void l_signalfd_count(int delta) {
  __atomic_fetch_add(&l_sfd_live, delta, __ATOMIC_SEQ_CST);
}

/* process.c, after a signal has been made pending (no lock held). */
void l_signalfd_notify(void) {
  if (__atomic_load_n(&l_sfd_live, __ATOMIC_SEQ_CST) > 0) poll_notify();
}

static uint64_t l_sfd_pending(struct process *cur, uint64_t mask) {
  struct process *grp = process_group(cur);
  uint64_t pend = cur->sig_pending_dir | cur->sig_pending;
  if (grp && grp != cur) pend |= grp->sig_pending;
  return pend & mask;
}

int l_signalfd_ready(struct file *f) {
  struct process *cur = current_process();
  if (!cur) return 0;
  return l_sfd_pending(cur, __atomic_load_n(&f->sigfd.mask, __ATOMIC_SEQ_CST)) != 0;
}

struct l_ssi_rec {
  int sig, code, pid, status;
};

int l_signalfd_read(struct file *f, void *buf, int size) {
  struct process *cur = current_process();
  if (!cur) return -EINVAL;
  if (size < L_SSI_SIZE) return -EINVAL;
  struct process *grp = process_group(cur);
  int max = size / L_SSI_SIZE;
  if (max > 16) max = 16;
  struct l_ssi_rec rec[16];
  int n = 0;
  for (;;) {
    uint64_t seen = poll_seq_snapshot();
    uint64_t mask = __atomic_load_n(&f->sigfd.mask, __ATOMIC_SEQ_CST);
    uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
    while (n < max) {
      uint64_t dir = cur->sig_pending_dir & mask;
      uint64_t own = cur->sig_pending & mask;
      uint64_t sh = (grp && grp != cur) ? (grp->sig_pending & mask) : 0;
      uint64_t any = dir | own | sh;
      if (!any) break;
      int sig = __builtin_ctzll(any) + 1;
      uint64_t bit = 1ull << (sig - 1);
      int directed = (dir & bit) != 0;
      if (directed) cur->sig_pending_dir &= ~bit;
      else if (own & bit) cur->sig_pending &= ~bit;
      else grp->sig_pending &= ~bit;
      rec[n].sig = sig;
      rec[n].code = directed ? -6 /* SI_TKILL */ : 0 /* SI_USER */;
      /* C1-k6 round 2: the sender's tgid (0 = the kernel) */
      rec[n].pid = directed ? cur->sig_sender[sig]
                            : ((own & bit) ? cur->sig_sender[sig] : grp->sig_sender[sig]);
      rec[n].status = 0;
      if (sig == 17 /* SIGCHLD */ && grp && grp->sig_child_pid > 0) {
        int st = grp->sig_child_status;
        rec[n].pid = grp->sig_child_pid;
        if ((st & 0x7f) == 0) {
          rec[n].code = 1; /* CLD_EXITED */
          rec[n].status = (st >> 8) & 0xff;
        } else {
          rec[n].code = 2; /* CLD_KILLED */
          rec[n].status = st & 0x7f;
        }
      }
      n++;
    }
    if (n > 0 || (f->open_flags & L_SFD_NONBLOCK)) {
      spinlock_release_irqrestore(&proc_lock, pf);
      break;
    }
    if (linux_compat_sig_deliverable(cur)) {
      spinlock_release_irqrestore(&proc_lock, pf);
      return -EINTR;
    }
    if (!process_park_ok_locked(cur)) { /* killed inside the syscall */
      spinlock_release_irqrestore(&proc_lock, pf);
      return -EINTR;
    }
    if (poll_park_locked(cur, seen)) { /* a signal raced the scan */
      spinlock_release_irqrestore(&proc_lock, pf);
      continue;
    }
    proc_set_deadline_us(cur, timer_get_us() + 250000);
    cur->state = PROC_STATE_BLOCKED;
    spinlock_release_irqrestore(&proc_lock, pf);
    return -2; /* parked: the read restarts */
  }
  if (n == 0) return -EAGAIN;
  for (int i = 0; i < n; i++) {
    uint8_t ssi[L_SSI_SIZE];
    for (int k = 0; k < L_SSI_SIZE; k++) ssi[k] = 0;
    uint32_t v[11] = {(uint32_t)rec[i].sig, 0, (uint32_t)rec[i].code,
                      (uint32_t)rec[i].pid, 0, 0, 0, 0, 0, 0,
                      (uint32_t)rec[i].status};
    /* ssi_signo@0 errno@4 code@8 pid@12 uid@16 fd@20 tid@24 band@28
       overrun@32 trapno@36 status@40 (byte-wise: no unaligned stores) */
    for (int w = 0; w < 11; w++)
      for (int b = 0; b < 4; b++) ssi[w * 4 + b] = (uint8_t)(v[w] >> (8 * b));
    if (l_copy_to_user(cur, (uint64_t)(uintptr_t)buf + (uint64_t)i * L_SSI_SIZE,
                       ssi, L_SSI_SIZE) != 0)
      return i ? i * L_SSI_SIZE : -EFAULT;
  }
  return n * L_SSI_SIZE;
}

/* C1-k6 round 2: dequeue the lowest pending signal of `mask` for `cur`
   (its directed set, its own, the group's), as a signalfd read does.
   Returns the signal number or 0; *code / *pid as in signalfd_siginfo. */
int l_sig_dequeue(struct process *cur, uint64_t mask, int *code, int *pid) {
  struct process *grp = process_group(cur);
  uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
  uint64_t dir = cur->sig_pending_dir & mask;
  uint64_t own = cur->sig_pending & mask;
  uint64_t sh = (grp && grp != cur) ? (grp->sig_pending & mask) : 0;
  uint64_t any = dir | own | sh;
  int sig = 0;
  if (any) {
    sig = __builtin_ctzll(any) + 1;
    uint64_t bit = 1ull << (sig - 1);
    int directed = (dir & bit) != 0;
    if (directed) cur->sig_pending_dir &= ~bit;
    else if (own & bit) cur->sig_pending &= ~bit;
    else grp->sig_pending &= ~bit;
    *code = directed ? -6 : 0;
    *pid = (directed || (own & bit)) ? cur->sig_sender[sig] : grp->sig_sender[sig];
  }
  spinlock_release_irqrestore(&proc_lock, pf);
  return sig;
}

static int l_fd_signalfd_common(struct process *p, struct trap_frame *tf,
                                int fd, uint64_t umask, uint64_t sizemask,
                                int flags) {
  if (flags & ~(L_SFD_CLOEXEC | L_SFD_NONBLOCK)) return l_ret(tf, -EINVAL);
  if (sizemask != 8) return l_ret(tf, -EINVAL);
  uint64_t mask = 0;
  if (l_copy_from_user(p, &mask, umask, 8) != 0) return l_ret(tf, -EFAULT);
  mask &= ~((1ull << (9 - 1)) | (1ull << (19 - 1))); /* never SIGKILL/SIGSTOP */
  if (fd == -1) return l_ret(tf, file_signalfd_create(p, mask, flags));
  return l_ret(tf, file_signalfd_set_mask(p, fd, mask));
}

static int l_fd_signalfd(struct process *p, struct trap_frame *tf) {
  return l_fd_signalfd_common(p, tf, (int)l_argi(tf, 0), l_arg(tf, 1),
                              l_arg(tf, 2), 0);
}

static int l_fd_signalfd4(struct process *p, struct trap_frame *tf) {
  return l_fd_signalfd_common(p, tf, (int)l_argi(tf, 0), l_arg(tf, 1),
                              l_arg(tf, 2), (int)l_argi(tf, 3));
}

/* ---- Gate C2: real inotify(7) (linux_compat_inotify.c) ------------------- */
#include "linux_compat_inotify.h"
#ifdef LINUX_ABI_ARM64
#define L_SYS_inotify_init (-1)
#else
#define L_SYS_inotify_init 253
#define L_SYS_inotify_add_watch 254
#define L_SYS_inotify_rm_watch 255
#endif

static int l_fd_inotify_init(struct process *p, struct trap_frame *tf) {
  return l_ret(tf, l_inotify_sys_init1(p, 0));
}

static int l_fd_inotify_init1(struct process *p, struct trap_frame *tf) {
  return l_ret(tf, l_inotify_sys_init1(p, (int)l_argi(tf, 0)));
}

static int l_fd_inotify_add_watch(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t upath = l_arg(tf, 1);
  uint32_t mask = (uint32_t)l_argi(tf, 2);
  char path[VFS_PATH_MAX];
  int r = l_copy_cstr(p, path, upath, sizeof path);
  if (r != 0) return l_ret(tf, r);
  return l_ret(tf, l_inotify_sys_add_watch(p, fd, path, mask));
}

static int l_fd_inotify_rm_watch(struct process *p, struct trap_frame *tf) {
  return l_ret(tf, l_inotify_sys_rm_watch(p, (int)l_argi(tf, 0),
                                          (int)l_argi(tf, 1)));
}

/* ---- the table --------------------------------------------------------- */

/* GB-308 fsync(2) / fdatasync(2).
 *
 * Historically none of sync/fsync/fdatasync existed, so a program could not ask
 * for durability at all.  What is worth flushing here is the mmap half: pages
 * modified through a MAP_SHARED mapping that nobody has force()d.  Ordinary
 * write(2) data already reaches the device through fat16_write as it goes.
 *
 * The flush walks the process's MAPPINGS (l_mem_fsync_file), not the page-cache
 * object: a write invalidates the cache, so an object-based flush refills from
 * disk and writes stale bytes back -- measured, see linux_compat_mem.c.
 * A file that this process has not mapped has nothing of ours to flush: 0.
 */
static int l_fd_fsync(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint16_t cl = 0;
  uint32_t sz = 0;
  int r = file_fat16_ident(p, fd, &cl, &sz);
  if (r == -EBADF) return l_ret(tf, -EBADF);
  if (r != 0) {
    /* cp-sync (merge of main): every other open fd keeps its earlier answer.
       This row is consulted before l_tab_misc's l_misc_fsync, so without this
       arm fsync() of a pipe, socket, memfd, NFS file or /dev/fb0 answered
       -ENOTSUP (and /dev/fb0 lost its GB-032 present verb).  ext2 and tmpfs
       fds never get here: their tables answer first. */
    if (file_fd_is_devfb(p, fd)) {
      extern void virtio_gpu_flush(void);
      virtio_gpu_flush();
    }
    return l_ret(tf, 0);
  }
  return l_ret(tf, l_mem_fsync_file(p, cl, sz, tf));
}

const struct l_sysent l_tab_fd[] = { {L_SYS_fsync, l_fd_fsync, "fsync"},
    {L_SYS_fdatasync, l_fd_fsync, "fdatasync"},
  /* descriptors */
  {L_SYS_open, l_fd_open, "open"},
  {L_SYS_openat, l_fd_openat, "openat"},
#ifdef L_SYS_openat2
  {L_SYS_openat2, l_fd_openat2, "openat2"},
#endif
  {L_SYS_creat, l_fd_creat, "creat"},
  {L_SYS_fchmod, l_fd_fchmod, "fchmod"},
  {L_SYS_fchown, l_fd_fchown, "fchown"},
  /* sockets: the X11 transport */
  {L_SYS_socket, l_fd_socket, "socket"},
  {L_SYS_socketpair, l_fd_socketpair, "socketpair"},
  {L_SYS_bind, l_fd_bind, "bind"},
  {L_SYS_connect, l_fd_connect, "connect"},
  {L_SYS_listen, l_fd_listen, "listen"},
  {L_SYS_accept, l_fd_accept, "accept"},
  {L_SYS_accept4, l_fd_accept4, "accept4"},
  {L_SYS_getsockname, l_fd_getsockname, "getsockname"},
  {L_SYS_getpeername, l_fd_getpeername, "getpeername"},
  {L_SYS_setsockopt, l_fd_setsockopt, "setsockopt"},
  {L_SYS_getsockopt, l_fd_getsockopt, "getsockopt"},
  {L_SYS_shutdown, l_fd_shutdown, "shutdown"},
  {L_SYS_sendto, l_fd_sendto, "sendto"},
  {L_SYS_recvfrom, l_fd_recvfrom, "recvfrom"},
  {L_SYS_sendmsg, l_fd_sendmsg, "sendmsg"},
  {L_SYS_recvmsg, l_fd_recvmsg, "recvmsg"},
  /* descriptors */
  {L_SYS_dup, l_fd_dup, "dup"},
  {L_SYS_dup2, l_fd_dup2, "dup2"},
  {L_SYS_dup3, l_fd_dup3, "dup3"},
  {L_SYS_pipe2, l_fd_pipe2, "pipe2"},
  {L_SYS_close_range, l_fd_close_range, "close_range"},
  /* readiness + fd control */
  {L_SYS_poll, l_fd_poll, "poll"},
  {L_SYS_select, l_fd_select, "select"},
  {L_SYS_pselect6, l_fd_pselect6, "pselect6"},
  {L_SYS_ppoll, l_fd_ppoll, "ppoll"},
  {L_SYS_fadvise64, l_fd_fadvise64, "fadvise64"},
  {L_SYS_fallocate, l_fd_fallocate, "fallocate"},
  {L_SYS_ioctl, l_fd_ioctl, "ioctl"},
  {L_SYS_fcntl, l_fd_fcntl, "fcntl"},
  /* cp/sys (docs/cp-sys.md): rows Wine reaches */
  {L_SYS_sendmmsg, l_fd_sendmmsg, "sendmmsg"},
  {L_SYS_recvmmsg, l_fd_recvmmsg, "recvmmsg"},
  {L_SYS_sendfile, l_fd_sendfile, "sendfile"},
  {L_SYS_sync_file_range, l_fd_sync_file_range, "sync_file_range"},
  {L_SYS_copy_file_range, l_fd_copy_file_range, "copy_file_range"},
  {L_SYS_setxattr, l_fd_setxattr, "setxattr"},
  {L_SYS_lsetxattr, l_fd_lsetxattr, "lsetxattr"},
  {L_SYS_fsetxattr, l_fd_fsetxattr, "fsetxattr"},
  {L_SYS_getxattr, l_fd_getxattr, "getxattr"},
  {L_SYS_lgetxattr, l_fd_lgetxattr, "lgetxattr"},
  {L_SYS_fgetxattr, l_fd_fgetxattr, "fgetxattr"},
  {L_SYS_listxattr, l_fd_listxattr, "listxattr"},
  {L_SYS_llistxattr, l_fd_llistxattr, "llistxattr"},
  {L_SYS_flistxattr, l_fd_flistxattr, "flistxattr"},
  {L_SYS_removexattr, l_fd_removexattr, "removexattr"},
  {L_SYS_lremovexattr, l_fd_lremovexattr, "lremovexattr"},
  {L_SYS_fremovexattr, l_fd_fremovexattr, "fremovexattr"},
  {L_SYS_eventfd, l_fd_eventfd, "eventfd"},
  {L_SYS_eventfd2, l_fd_eventfd2, "eventfd2"},
  {L_SYS_signalfd, l_fd_signalfd, "signalfd"},
  {L_SYS_signalfd4, l_fd_signalfd4, "signalfd4"},
  {L_SYS_inotify_init, l_fd_inotify_init, "inotify_init"},
  {L_SYS_inotify_init1, l_fd_inotify_init1, "inotify_init1"},
  {L_SYS_inotify_add_watch, l_fd_inotify_add_watch, "inotify_add_watch"},
  {L_SYS_inotify_rm_watch, l_fd_inotify_rm_watch, "inotify_rm_watch"},
  L_SYSENT_END
};

/* ---- Linux S_IFIFO named pipes ------------------------------------------ */

#define L_FIFO_MAX 128

struct l_fifo {
  uint8_t active;
  uint32_t gen;
  uint64_t dev;
  uint64_t ino;
  uint32_t mode;
  uint32_t uid;
  uint32_t gid;
  int64_t atime;
  int64_t mtime;
  int64_t ctime;
  struct pipe *pp;
  uint32_t refs;
  uint32_t r_counter;
  uint32_t w_counter;
  struct pid_mask r_open_mask;
  struct pid_mask w_open_mask;
};

struct l_fifo_pend {
  uint8_t active;
  uint8_t is_write;
  int slot;
  uint32_t gen;
  uint32_t partner_snap;
};

static struct l_fifo l_fifos[L_FIFO_MAX];
static struct l_fifo_pend l_fifo_pending[MAX_PROCESSES];
static spinlock_t l_fifo_lock;
static volatile int l_fifo_inited;
extern spinlock_t proc_lock;

static void l_fifo_init_once(void) {
  if (__atomic_load_n(&l_fifo_inited, __ATOMIC_ACQUIRE) == 2) return;
  if (__atomic_exchange_n(&l_fifo_inited, 1, __ATOMIC_ACQ_REL) == 0) {
    spinlock_init(&l_fifo_lock);
    lock_register(&l_fifo_lock, "l_fifo_lock", LOCK_RANK_BACKEND,
                  LOCK_CLASS_PROCESS);
    __atomic_store_n(&l_fifo_inited, 2, __ATOMIC_RELEASE);
  } else {
    while (__atomic_load_n(&l_fifo_inited, __ATOMIC_ACQUIRE) != 2) {
      __asm__ volatile("" ::: "memory");
    }
  }
}

static void l_fifo_wake_mask(const struct pid_mask *mask) {
  for (int wi = 0; wi < PID_MASK_WORDS; wi++) {
    uint64_t x = mask->w[wi];
    while (x) {
      int pid = (wi << 6) + __builtin_ctzll(x);
      x &= x - 1;
      process_wakeup(pid);
    }
  }
}

static int l_fifo_find_locked(uint64_t dev, uint64_t ino) {
  for (int i = 0; i < L_FIFO_MAX; i++) {
    if (l_fifos[i].active && l_fifos[i].dev == dev && l_fifos[i].ino == ino)
      return i;
  }
  return -1;
}

static void l_fifo_sync_stat_locked(struct l_fifo *s, const struct k_stat *ks) {
  s->mode = ks->st_mode;
  s->uid = ks->st_uid;
  s->gid = ks->st_gid;
  s->atime = ks->st_atime;
  s->mtime = ks->st_mtime;
  s->ctime = ks->st_ctime;
}

static void l_fifo_mask_clr(struct pid_mask *m, int pid) {
  if (pid > 0 && pid < PID_MASK_BITS)
    m->w[pid >> 6] &= ~(1ull << (pid & 63));
}

static void l_fifo_kstat_fill(struct k_stat *st, uint32_t dev, uint64_t ino,
                              uint32_t mode, uint32_t uid, uint32_t gid,
                              int64_t atime, int64_t mtime, int64_t ctime) {
  uint8_t *z = (uint8_t *)st;
  for (unsigned i = 0; i < sizeof(*st); i++) z[i] = 0;
  st->st_dev = dev;
  st->st_ino = ino;
  st->st_mode = mode;
  st->st_nlink = 1;
  st->st_uid = uid;
  st->st_gid = gid;
  st->st_blksize = 4096;
  st->st_atime = atime;
  st->st_mtime = mtime;
  st->st_ctime = ctime;
}

static void l_fifo_fill_file(struct file *f, int slot, uint32_t acc,
                             uint32_t seen_w, int kflags) {
  f->type = FILE_TYPE_FIFO;
  f->vfs_mnt = 0;
  f->fifo.slot = slot;
  f->fifo.acc = acc;
  f->fifo.seen_w = seen_w;
  f->open_flags =
      (uint32_t)(kflags & ~(0100 | 0200 | 0400 | 01000));
}

void linux_fifo_forget(int pid) {
  if (pid <= 0 || pid >= MAX_PROCESSES) return;
  if (__atomic_load_n(&l_fifo_inited, __ATOMIC_ACQUIRE) != 2) return;
  if (!__atomic_load_n(&l_fifo_pending[pid].active, __ATOMIC_ACQUIRE)) return;

  spinlock_acquire(&l_fifo_lock);
  struct l_fifo_pend *pend = &l_fifo_pending[pid];
  if (!pend->active) {
    spinlock_release(&l_fifo_lock);
    return;
  }
  int slot = pend->slot;
  uint32_t gen = pend->gen;
  int is_write = pend->is_write;
  pend->active = 0;
  struct pipe *pp = 0;
  struct pipe *free_pp = 0;
  if (slot >= 0 && slot < L_FIFO_MAX && l_fifos[slot].active &&
      l_fifos[slot].gen == gen) {
    struct l_fifo *s = &l_fifos[slot];
    l_fifo_mask_clr(is_write ? &s->w_open_mask : &s->r_open_mask, pid);
    pp = s->pp;
    if (s->refs > 0) s->refs--;
    if (s->refs == 0) {
      free_pp = s->pp;
      s->active = 0;
      s->pp = 0;
    }
  }
  spinlock_release(&l_fifo_lock);
  if (pp) pipe_close_fifo_end(pp, is_write ? 0 : 1, is_write ? 1 : 0);
  if (free_pp) pipe_free_fifo(free_pp);
}

int linux_fifo_open(struct process *task, struct file *f,
                    const struct k_stat *ks, int kflags) {
  if (!f || !ks) return -EINVAL;
  int acc = kflags & 3;
  if (acc == 3) return -EINVAL;
  int nonblock = (kflags & K_O_NONBLOCK) != 0;
  int pid = task ? task->pid : 0;
  l_fifo_init_once();

  int slot = -1;
  uint32_t gen = 0;
  uint32_t partner_snap = 0;
  int is_write = 0;

  spinlock_acquire(&l_fifo_lock);
  if (pid > 0 && pid < MAX_PROCESSES && l_fifo_pending[pid].active) {
    struct l_fifo_pend *pend = &l_fifo_pending[pid];
    int ps = pend->slot;
    if (ps >= 0 && ps < L_FIFO_MAX && l_fifos[ps].active &&
        l_fifos[ps].gen == pend->gen && l_fifos[ps].dev == ks->st_dev &&
        l_fifos[ps].ino == ks->st_ino && acc == (pend->is_write ? 1 : 0)) {
      struct l_fifo *s = &l_fifos[ps];
      l_fifo_sync_stat_locked(s, ks);
      int arrived = pend->is_write
                        ? ((s->r_counter != pend->partner_snap) ||
                           (__atomic_load_n(&s->pp->reader_count,
                                           __ATOMIC_ACQUIRE) > 0))
                        : ((s->w_counter != pend->partner_snap) ||
                           (__atomic_load_n(&s->pp->writer_count,
                                           __ATOMIC_ACQUIRE) > 0));
      if (arrived) {
        uint32_t sw = !pend->is_write ? pend->partner_snap : 0u;
        pend->active = 0;
        l_fifo_fill_file(f, ps, (uint32_t)acc, sw, kflags);
        spinlock_release(&l_fifo_lock);
        return 0;
      }
      slot = ps;
      gen = s->gen;
      is_write = pend->is_write;
      partner_snap = pend->partner_snap;
      spinlock_release(&l_fifo_lock);
      goto park_wait;
    }
    /* Stale pending entry from a prior aborted/different syscall: clean it up. */
    uint32_t og = pend->gen;
    int ow = pend->is_write;
    pend->active = 0;
    struct pipe *opp = 0;
    struct pipe *ofree = 0;
    if (ps >= 0 && ps < L_FIFO_MAX && l_fifos[ps].active &&
        l_fifos[ps].gen == og) {
      struct l_fifo *os = &l_fifos[ps];
      l_fifo_mask_clr(ow ? &os->w_open_mask : &os->r_open_mask, pid);
      opp = os->pp;
      if (os->refs > 0) os->refs--;
      if (os->refs == 0) {
        ofree = os->pp;
        os->active = 0;
        os->pp = 0;
      }
    }
    spinlock_release(&l_fifo_lock);
    if (opp) pipe_close_fifo_end(opp, ow ? 0 : 1, ow ? 1 : 0);
    if (ofree) pipe_free_fifo(ofree);
    spinlock_acquire(&l_fifo_lock);
  }

  for (;;) {
    slot = l_fifo_find_locked(ks->st_dev, ks->st_ino);
    if (acc == 1 && nonblock &&
        (slot < 0 ||
         __atomic_load_n(&l_fifos[slot].pp->reader_count, __ATOMIC_ACQUIRE) ==
             0)) {
      spinlock_release(&l_fifo_lock);
      return -ENXIO;
    }
    if (slot >= 0) break;

    spinlock_release(&l_fifo_lock);
    struct pipe *new_pp = pipe_alloc_fifo(1);
    if (!new_pp) return -ENFILE;
    spinlock_acquire(&l_fifo_lock);
    slot = l_fifo_find_locked(ks->st_dev, ks->st_ino);
    if (slot >= 0) {
      spinlock_release(&l_fifo_lock);
      pipe_free_fifo(new_pp);
      spinlock_acquire(&l_fifo_lock);
      break;
    }
    int free_i = -1;
    for (int i = 0; i < L_FIFO_MAX; i++) {
      if (!l_fifos[i].active) {
        free_i = i;
        break;
      }
    }
    if (free_i < 0) {
      spinlock_release(&l_fifo_lock);
      pipe_free_fifo(new_pp);
      return -ENFILE;
    }
    struct l_fifo *ns = &l_fifos[free_i];
    ns->active = 1;
    ns->gen++;
    ns->dev = ks->st_dev;
    ns->ino = ks->st_ino;
    l_fifo_sync_stat_locked(ns, ks);
    ns->pp = new_pp;
    ns->refs = 0;
    ns->r_counter = 0;
    ns->w_counter = 0;
    pid_mask_zero(&ns->r_open_mask);
    pid_mask_zero(&ns->w_open_mask);
    slot = free_i;
    break;
  }

  struct l_fifo *s = &l_fifos[slot];
  l_fifo_sync_stat_locked(s, ks);
  struct pipe *pp = s->pp;
  struct pid_mask wake_r, wake_w;
  pid_mask_zero(&wake_r);
  pid_mask_zero(&wake_w);

  if (acc == 0) {
    uint32_t init_w = s->w_counter;
    uint32_t cur_writers =
        __atomic_load_n(&pp->writer_count, __ATOMIC_ACQUIRE);
    s->refs++;
    s->r_counter++;
    pipe_open_fifo_end(pp, 1, 0);
    wake_w = s->w_open_mask;
    pid_mask_zero(&s->w_open_mask);
    if (nonblock || cur_writers > 0 || pid <= 0 || pid >= MAX_PROCESSES) {
      uint32_t sw = (cur_writers > 0) ? (init_w - 1u) : init_w;
      l_fifo_fill_file(f, slot, 0, sw, kflags);
      spinlock_release(&l_fifo_lock);
      l_fifo_wake_mask(&wake_w);
      poll_notify_obj(pp);
      return 0;
    }
    gen = s->gen;
    is_write = 0;
    partner_snap = init_w;
    l_fifo_pending[pid].active = 1;
    l_fifo_pending[pid].is_write = 0;
    l_fifo_pending[pid].slot = slot;
    l_fifo_pending[pid].gen = gen;
    l_fifo_pending[pid].partner_snap = partner_snap;
    spinlock_release(&l_fifo_lock);
    l_fifo_wake_mask(&wake_w);
    poll_notify_obj(pp);
  } else if (acc == 1) {
    uint32_t cur_readers =
        __atomic_load_n(&pp->reader_count, __ATOMIC_ACQUIRE);
    if (nonblock && cur_readers == 0) {
      struct pipe *free_pp = 0;
      if (s->refs == 0) {
        free_pp = s->pp;
        s->active = 0;
        s->pp = 0;
      }
      spinlock_release(&l_fifo_lock);
      if (free_pp) pipe_free_fifo(free_pp);
      return -ENXIO;
    }
    uint32_t init_r = s->r_counter;
    s->refs++;
    s->w_counter++;
    pipe_open_fifo_end(pp, 0, 1);
    wake_r = s->r_open_mask;
    pid_mask_zero(&s->r_open_mask);
    if (nonblock || cur_readers > 0 || pid <= 0 || pid >= MAX_PROCESSES) {
      l_fifo_fill_file(f, slot, 1, 0, kflags);
      spinlock_release(&l_fifo_lock);
      l_fifo_wake_mask(&wake_r);
      poll_notify_obj(pp);
      return 0;
    }
    gen = s->gen;
    is_write = 1;
    partner_snap = init_r;
    l_fifo_pending[pid].active = 1;
    l_fifo_pending[pid].is_write = 1;
    l_fifo_pending[pid].slot = slot;
    l_fifo_pending[pid].gen = gen;
    l_fifo_pending[pid].partner_snap = partner_snap;
    spinlock_release(&l_fifo_lock);
    l_fifo_wake_mask(&wake_r);
    poll_notify_obj(pp);
  } else {
    s->refs++;
    s->r_counter++;
    s->w_counter++;
    pipe_open_fifo_end(pp, 1, 1);
    wake_r = s->r_open_mask;
    wake_w = s->w_open_mask;
    pid_mask_zero(&s->r_open_mask);
    pid_mask_zero(&s->w_open_mask);
    l_fifo_fill_file(f, slot, 2, s->w_counter - 1u, kflags);
    spinlock_release(&l_fifo_lock);
    l_fifo_wake_mask(&wake_r);
    l_fifo_wake_mask(&wake_w);
    poll_notify_obj(pp);
    return 0;
  }

park_wait:;
  uint64_t pflags = spinlock_acquire_irqsave(&proc_lock);
  spinlock_acquire(&l_fifo_lock);
  if (slot < 0 || slot >= L_FIFO_MAX || !l_fifos[slot].active ||
      l_fifos[slot].gen != gen) {
    if (pid > 0 && pid < MAX_PROCESSES) l_fifo_pending[pid].active = 0;
    spinlock_release(&l_fifo_lock);
    spinlock_release_irqrestore(&proc_lock, pflags);
    return -EIO;
  }
  struct l_fifo *ws = &l_fifos[slot];
  int ready = is_write ? ((ws->r_counter != partner_snap) ||
                          (__atomic_load_n(&ws->pp->reader_count,
                                           __ATOMIC_ACQUIRE) > 0))
                       : ((ws->w_counter != partner_snap) ||
                          (__atomic_load_n(&ws->pp->writer_count,
                                           __ATOMIC_ACQUIRE) > 0));
  if (ready) {
    if (pid > 0 && pid < MAX_PROCESSES) l_fifo_pending[pid].active = 0;
    l_fifo_fill_file(f, slot, is_write ? 1u : 0u,
                     is_write ? 0u : partner_snap, kflags);
    spinlock_release(&l_fifo_lock);
    spinlock_release_irqrestore(&proc_lock, pflags);
    return 0;
  }
  if (task && linux_compat_sig_deliverable(task)) {
    if (pid > 0 && pid < MAX_PROCESSES) l_fifo_pending[pid].active = 0;
    l_fifo_mask_clr(is_write ? &ws->w_open_mask : &ws->r_open_mask, pid);
    struct pipe *wpp = ws->pp;
    struct pipe *free_pp = 0;
    if (ws->refs > 0) ws->refs--;
    if (ws->refs == 0) {
      free_pp = ws->pp;
      ws->active = 0;
      ws->pp = 0;
    }
    spinlock_release(&l_fifo_lock);
    spinlock_release_irqrestore(&proc_lock, pflags);
    if (wpp) pipe_close_fifo_end(wpp, is_write ? 0 : 1, is_write ? 1 : 0);
    if (free_pp) pipe_free_fifo(free_pp);
    return -EINTR;
  }
  if (task && process_park_ok_locked(task)) {
    pid_mask_set(is_write ? &ws->w_open_mask : &ws->r_open_mask, pid);
    task->state = PROC_STATE_BLOCKED;
  }
  spinlock_release(&l_fifo_lock);
  spinlock_release_irqrestore(&proc_lock, pflags);
  return FS_OPEN_PARKED;
}

int linux_fifo_reopen_desc(struct process *task, struct file *orig, int kflags,
                           struct file *nf) {
  if (!orig || !nf || orig->type != FILE_TYPE_FIFO) return -ENOENT;
  l_fifo_init_once();
  int slot = orig->fifo.slot;
  struct k_stat ks;
  spinlock_acquire(&l_fifo_lock);
  if (slot < 0 || slot >= L_FIFO_MAX || !l_fifos[slot].active) {
    spinlock_release(&l_fifo_lock);
    return -ENOENT;
  }
  struct l_fifo *s = &l_fifos[slot];
  if (kflags & 0x200000 /* L_O_PATH */) {
    s->refs++;
    l_fifo_fill_file(nf, slot, 3u, 0u, kflags);
    for (int i = 0; i < VFS_PATH_MAX; i++) {
      nf->path[i] = orig->path[i];
      if (!orig->path[i]) break;
    }
    spinlock_release(&l_fifo_lock);
    return 0;
  }
  l_fifo_kstat_fill(&ks, (uint32_t)s->dev, (unsigned long)s->ino, s->mode,
                    s->uid, s->gid, s->atime, s->mtime, s->ctime);
  spinlock_release(&l_fifo_lock);
  int rc = linux_fifo_open(task, nf, &ks, kflags);
  if (rc == 0) {
    for (int i = 0; i < VFS_PATH_MAX; i++) {
      nf->path[i] = orig->path[i];
      if (!orig->path[i]) break;
    }
  }
  return rc;
}

void linux_fifo_close(int slot, uint32_t acc) {
  if (slot < 0 || slot >= L_FIFO_MAX) return;
  if (__atomic_load_n(&l_fifo_inited, __ATOMIC_ACQUIRE) != 2) return;
  spinlock_acquire(&l_fifo_lock);
  if (!l_fifos[slot].active) {
    spinlock_release(&l_fifo_lock);
    return;
  }
  struct l_fifo *s = &l_fifos[slot];
  struct pipe *pp = s->pp;
  int r_dec = (acc == 0u || acc == 2u) ? 1 : 0;
  int w_dec = (acc == 1u || acc == 2u) ? 1 : 0;
  struct pipe *free_pp = 0;
  if (s->refs > 0) s->refs--;
  if (s->refs == 0) {
    free_pp = s->pp;
    s->active = 0;
    s->pp = 0;
  }
  spinlock_release(&l_fifo_lock);
  if (pp && (r_dec || w_dec)) pipe_close_fifo_end(pp, r_dec, w_dec);
  if (free_pp) pipe_free_fifo(free_pp);
}

struct pipe *linux_fifo_pipe(const struct file *f) {
  if (!f || f->type != FILE_TYPE_FIFO) return 0;
  int slot = f->fifo.slot;
  if (slot < 0 || slot >= L_FIFO_MAX) return 0;
  return l_fifos[slot].pp;
}

int linux_fifo_read(struct file *f, void *buf, int size) {
  if (!f || f->type != FILE_TYPE_FIFO) return -EBADF;
  if (f->fifo.acc != 0u && f->fifo.acc != 2u) return -EBADF;
  struct pipe *pp = linux_fifo_pipe(f);
  if (!pp) return -EBADF;
  return pipe_read_ex(pp, buf, size,
                      ((f->open_flags & K_O_NONBLOCK) ? PIPE_RW_NONBLOCK : 0) |
                      ((f->open_flags & K_O_DIRECT) ? PIPE_RW_DIRECT : 0));
}

int linux_fifo_writev(struct file *f, const struct pipe_seg *seg, int nseg,
                      uint64_t key, struct trap_frame *tf) {
  if (!f || f->type != FILE_TYPE_FIFO) return -EBADF;
  if (f->fifo.acc != 1u && f->fifo.acc != 2u) return -EBADF;
  struct pipe *pp = linux_fifo_pipe(f);
  if (!pp) return -EBADF;
  return pipe_writev_ex(pp, seg, nseg,
                        ((f->open_flags & K_O_NONBLOCK) ? PIPE_RW_NONBLOCK : 0) |
                        ((f->open_flags & K_O_DIRECT) ? PIPE_RW_DIRECT : 0),
                        key, tf);
}

int linux_fifo_avail(struct file *f) {
  if (!f || f->type != FILE_TYPE_FIFO) return -1;
  struct pipe *pp = linux_fifo_pipe(f);
  if (!pp) return -1;
  return pipe_available(pp);
}

int linux_fifo_probe(struct file *f, int *r, int *w, int *e, int *hup,
                     uint32_t *rx_gen, uint32_t *tx_gen) {
  if (!f || f->type != FILE_TYPE_FIFO) return -1;
  if (f->open_flags & 0x200000 /* L_O_PATH */) return 0;
  int slot = f->fifo.slot;
  if (slot < 0 || slot >= L_FIFO_MAX) return -1;
  struct l_fifo *s = &l_fifos[slot];
  struct pipe *pp = s->pp;
  if (!pp) return -1;

  uint32_t count = __atomic_load_n(&pp->count, __ATOMIC_ACQUIRE);
  uint32_t readers = __atomic_load_n(&pp->reader_count, __ATOMIC_ACQUIRE);
  uint32_t writers = __atomic_load_n(&pp->writer_count, __ATOMIC_ACQUIRE);
  uint32_t cap = __atomic_load_n(&pp->cap, __ATOMIC_ACQUIRE);
  uint32_t w_cnt = __atomic_load_n(&s->w_counter, __ATOMIC_ACQUIRE);
  uint32_t space = cap > count ? cap - count : 0;
  uint16_t *pkt_ring = __atomic_load_n(&pp->pkt_ring, __ATOMIC_ACQUIRE);
  uint16_t pkt_cnt = __atomic_load_n(&pp->pkt_count, __ATOMIC_ACQUIRE);
  int writable = (cap > PIPE_BUF_ATOMIC ? space >= PIPE_BUF_ATOMIC : space > 0) &&
                 (!pkt_ring || pkt_cnt < (uint16_t)PIPE_PKT_CAP);

  if (f->fifo.acc == 0u || f->fifo.acc == 2u) {
    if (rx_gen) *rx_gen = __atomic_load_n(&pp->rx_gen, __ATOMIC_ACQUIRE);
    if (count > 0) *r = 1;
    if (writers == 0 && f->fifo.seen_w != w_cnt) {
      *r = 1;
      *hup = 1;
    }
  }
  if (f->fifo.acc == 1u || f->fifo.acc == 2u) {
    if (tx_gen) *tx_gen = __atomic_load_n(&pp->tx_gen, __ATOMIC_ACQUIRE);
    if (readers == 0) {
      *w = 1;
      *e = 1;
    } else if (writable) {
      *w = 1;
    }
  }
  return 0;
}

int linux_fifo_fstat(struct file *f, int g_fd, struct k_stat *st) {
  if (!f || f->type != FILE_TYPE_FIFO || !st) return -1;
  int slot = f->fifo.slot;
  if (slot >= 0 && slot < L_FIFO_MAX &&
      __atomic_load_n(&l_fifo_inited, __ATOMIC_ACQUIRE) == 2) {
    spinlock_acquire(&l_fifo_lock);
    if (l_fifos[slot].active) {
      struct l_fifo *s = &l_fifos[slot];
      l_fifo_kstat_fill(st, (uint32_t)s->dev, (unsigned long)s->ino,
                        K_S_IFIFO | (s->mode & 07777u), s->uid, s->gid,
                        s->atime, s->mtime, s->ctime);
      spinlock_release(&l_fifo_lock);
      return 0;
    }
    spinlock_release(&l_fifo_lock);
  }
  l_fifo_kstat_fill(st, 0x00000802u /* K_DEV_PIPE */,
                    (unsigned long)g_fd + 1, K_S_IFIFO | 0600, 0, 0, 0, 0, 0);
  return 0;
}

#if KERNEL_MODE_UNIT_TEST && defined(__x86_64__)
#include "unit_test.h"
#include "vm.h"

static void l_fd_test_set_arg(struct trap_frame *tf, int i, uint64_t v) {
  static const int x64_idx[6] = {5, 4, 3, 9, 7, 8};
  tf->regs[x64_idx[i]] = v;
}

void linux_compat_pty_test_suite(void) {
  tests_run++;
  uart_puts("  Running linux_compat_pty_test_suite...\n");

  int old_pid = cpu_current_pids[0];
  int pid = process_create();
  ASSERT(pid > 0);
  struct process *p = process_get_pcb(pid);
  ASSERT(p != 0);
  p->is_kernel_process = 1;
  p->state = PROC_STATE_RUNNING;
  p->abi_flags |= PROC_FLAG_LINUX_ABI;
  p->as = vm_as_create((uint64_t)pid);
  ASSERT(p->as != 0);
  set_current_process_pid(0, pid);

  int64_t ubase = vm_mmap(p, 0, 4096, VM_PROT_READ | VM_PROT_WRITE,
                          VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
  ASSERT(ubase > 0);
  uint64_t u_arg = (uint64_t)ubase;
  uint32_t fault_in = 0;
  EXPECT_EQ(l_copy_to_user(p, u_arg, &fault_in, sizeof(fault_in)), 0);
  uint64_t frames_before = frame_free_count();

  /* Open /dev/ptmx master. */
  int mfd = file_open_mode(p, "/dev/ptmx", 2 | L_O_NONBLOCK, 0);
  ASSERT(mfd >= 0);
  EXPECT_EQ(file_fd_type(p, mfd), (int)FILE_TYPE_PTY);

  struct k_stat st;
  int err = 0;
  EXPECT_EQ(file_stat_path(p, "/dev/ptmx", &st, &err), 0);
  EXPECT_EQ((st.st_mode & L_S_IFMT), (unsigned int)L_S_IFCHR);
  EXPECT_EQ((unsigned int)st.st_rdev, ((5u << 8) | 2u));

  /* TIOCGPTN -> slot index. */
  struct trap_frame tf;
  for (unsigned i = 0; i < sizeof(tf); i++) ((uint8_t *)&tf)[i] = 0;
  l_fd_test_set_arg(&tf, 0, (uint64_t)mfd);
  l_fd_test_set_arg(&tf, 1, L_TIOCGPTN);
  l_fd_test_set_arg(&tf, 2, u_arg);
  EXPECT_EQ(l_fd_ioctl(p, &tf), 1);
  EXPECT_EQ((int)tf.regs[0], 0);
  uint32_t ptn = 999u;
  EXPECT_EQ(l_copy_from_user(p, &ptn, u_arg, sizeof(ptn)), 0);
  ASSERT(ptn < (uint32_t)L_PTY_MAX);

  /* Locked slave refuses open with -EIO. */
  char spath[32];
  pty_set_path_pts(spath, (int)sizeof(spath), (int)ptn);
  EXPECT_EQ(file_open_mode(p, spath, 2 | L_O_NONBLOCK, 0), -EIO);

  /* TIOCGPTLCK == 1, TIOCSPTLCK(0), TIOCGPTLCK == 0. */
  int32_t lck = -1;
  l_fd_test_set_arg(&tf, 0, (uint64_t)mfd);
  l_fd_test_set_arg(&tf, 1, L_TIOCGPTLCK);
  l_fd_test_set_arg(&tf, 2, u_arg);
  EXPECT_EQ(l_fd_ioctl(p, &tf), 1);
  EXPECT_EQ((int)tf.regs[0], 0);
  EXPECT_EQ(l_copy_from_user(p, &lck, u_arg, sizeof(lck)), 0);
  EXPECT_EQ(lck, 1);

  lck = 0;
  EXPECT_EQ(l_copy_to_user(p, u_arg, &lck, sizeof(lck)), 0);
  l_fd_test_set_arg(&tf, 0, (uint64_t)mfd);
  l_fd_test_set_arg(&tf, 1, L_TIOCSPTLCK);
  l_fd_test_set_arg(&tf, 2, u_arg);
  EXPECT_EQ(l_fd_ioctl(p, &tf), 1);
  EXPECT_EQ((int)tf.regs[0], 0);

  /* Open slave /dev/pts/<N> and check stat + /dev/pts readdir. */
  int sfd = file_open_mode(p, spath, 2 | L_O_NONBLOCK, 0);
  ASSERT(sfd >= 0);
  EXPECT_EQ(file_fd_type(p, sfd), (int)FILE_TYPE_PTY);

  struct k_stat st_s, st_p;
  EXPECT_EQ(file_stat_fd(p, sfd, &st_s, &err), 0);
  EXPECT_EQ(file_stat_path(p, spath, &st_p, &err), 0);
  EXPECT_EQ((st_s.st_mode & L_S_IFMT), (unsigned int)L_S_IFCHR);
  EXPECT_EQ((unsigned int)st_s.st_rdev, ((136u << 8) | ptn));
  EXPECT_EQ(st_s.st_rdev, st_p.st_rdev);
  EXPECT_EQ(st_s.st_ino, st_p.st_ino);

  /* sshd pty_setowner() path chown/chmod on /dev/pts/<N> (OpenSSH 10.x). */
  {
    struct vfs_setattr psa;
    for (unsigned i = 0; i < sizeof(psa); i++) ((uint8_t *)&psa)[i] = 0;
    psa.valid = VFS_SA_UID | VFS_SA_GID | VFS_SA_MODE;
    psa.uid = 1000;
    psa.gid = 1000;
    psa.mode = 0600;
    EXPECT_EQ(vfs_setattr_path(spath, 1, &psa), 0);
    struct k_stat st_own;
    EXPECT_EQ(file_stat_path(p, spath, &st_own, &err), 0);
    EXPECT_EQ(st_own.st_uid, 1000u);
    EXPECT_EQ(st_own.st_gid, 1000u);
    EXPECT_EQ((st_own.st_mode & 07777u), 0600u);
    EXPECT_EQ(file_stat_fd(p, sfd, &st_own, &err), 0);
    EXPECT_EQ(st_own.st_uid, 1000u);
    EXPECT_EQ((st_own.st_mode & 07777u), 0600u);
  }

  int dfd = file_open_mode(p, "/dev/pts", 0, 0);
  ASSERT(dfd >= 0);
  EXPECT_EQ(file_fd_type(p, dfd), (int)FILE_TYPE_PTSDIR);
  uint8_t dbuf[512];
  int dn = file_getdents64(p, dfd, dbuf, (int)sizeof(dbuf));
  ASSERT(dn > 0);
  int found_ptn = 0;
  char expected_nm[8];
  if (ptn >= 10) {
    expected_nm[0] = (char)('0' + ptn / 10u);
    expected_nm[1] = (char)('0' + ptn % 10u);
    expected_nm[2] = '\0';
  } else {
    expected_nm[0] = (char)('0' + ptn);
    expected_nm[1] = '\0';
  }
  for (int off = 0; off < dn;) {
    uint16_t rl = (uint16_t)dbuf[off + 16] | ((uint16_t)dbuf[off + 17] << 8);
    if (rl == 0) break;
    const char *nm = (const char *)&dbuf[off + 19];
    int eq = 1;
    for (int k = 0; nm[k] || expected_nm[k]; k++) {
      if (nm[k] != expected_nm[k]) { eq = 0; break; }
    }
    if (eq && dbuf[off + 18] == 2) found_ptn = 1;
    off += rl;
  }
  EXPECT_EQ(found_ptn, 1);
  file_close(p, dfd);

  /* TCGETS on non-PTY returns -ENOTTY. */
  int nfd = file_open_mode(p, "/dev/null", 2, 0);
  ASSERT(nfd >= 0);
  l_fd_test_set_arg(&tf, 0, (uint64_t)nfd);
  l_fd_test_set_arg(&tf, 1, L_TCGETS);
  l_fd_test_set_arg(&tf, 2, u_arg);
  EXPECT_EQ(l_fd_ioctl(p, &tf), 1);
  EXPECT_EQ((int64_t)tf.regs[0], -ENOTTY);
  file_close(p, nfd);

  /* TCGETS + TIOCGWINSZ/SWINSZ + TIOCSCTTY/SPGRP/GPGRP on slave. */
  struct l_k_termios kt;
  l_fd_test_set_arg(&tf, 0, (uint64_t)sfd);
  l_fd_test_set_arg(&tf, 1, L_TCGETS);
  l_fd_test_set_arg(&tf, 2, u_arg);
  EXPECT_EQ(l_fd_ioctl(p, &tf), 1);
  EXPECT_EQ((int)tf.regs[0], 0);
  EXPECT_EQ(l_copy_from_user(p, &kt, u_arg, sizeof(kt)), 0);
  EXPECT_EQ((kt.c_oflag & (L_OPOST | L_ONLCR)), (L_OPOST | L_ONLCR));
  EXPECT_EQ((kt.c_lflag & L_ICANON), L_ICANON);

  struct l_k_winsize ws = {40, 120, 960, 640};
  EXPECT_EQ(l_copy_to_user(p, u_arg, &ws, sizeof(ws)), 0);
  l_fd_test_set_arg(&tf, 0, (uint64_t)mfd);
  l_fd_test_set_arg(&tf, 1, L_TIOCSWINSZ);
  l_fd_test_set_arg(&tf, 2, u_arg);
  EXPECT_EQ(l_fd_ioctl(p, &tf), 1);
  EXPECT_EQ((int)tf.regs[0], 0);
  struct l_k_winsize ws_got;
  for (unsigned i = 0; i < sizeof(ws_got); i++) ((uint8_t *)&ws_got)[i] = 0;
  l_fd_test_set_arg(&tf, 0, (uint64_t)sfd);
  l_fd_test_set_arg(&tf, 1, L_TIOCGWINSZ);
  l_fd_test_set_arg(&tf, 2, u_arg);
  EXPECT_EQ(l_fd_ioctl(p, &tf), 1);
  EXPECT_EQ(l_copy_from_user(p, &ws_got, u_arg, sizeof(ws_got)), 0);
  EXPECT_EQ((int)ws_got.ws_row, 40);
  EXPECT_EQ((int)ws_got.ws_col, 120);

  /* OPOST|ONLCR: slave write "hi\n" -> master reads "hi\r\n". */
  EXPECT_EQ(l_copy_to_user(p, u_arg, "hi\n", 3), 0);
  EXPECT_EQ(file_write(p, sfd, (const void *)(uintptr_t)u_arg, 3, 0), 3);
  EXPECT_EQ(file_available(p, mfd), 4);
  char rbuf[32];
  for (int i = 0; i < (int)sizeof(rbuf); i++) rbuf[i] = 0;
  EXPECT_EQ(file_read(p, mfd, (void *)(uintptr_t)u_arg, 16, 0), 4);
  EXPECT_EQ(l_copy_from_user(p, rbuf, u_arg, 4), 0);
  EXPECT_EQ(rbuf[0], 'h');
  EXPECT_EQ(rbuf[1], 'i');
  EXPECT_EQ(rbuf[2], '\r');
  EXPECT_EQ(rbuf[3], '\n');

  /* ICANON + ECHO: partial "ab" buffered until '\n'. */
  EXPECT_EQ(l_copy_to_user(p, u_arg, "ab", 2), 0);
  EXPECT_EQ(file_write(p, mfd, (const void *)(uintptr_t)u_arg, 2, 0), 2);
  EXPECT_EQ(file_read(p, sfd, (void *)(uintptr_t)u_arg, 16, 0), -EAGAIN);
  EXPECT_EQ(l_copy_to_user(p, u_arg, "\n", 1), 0);
  EXPECT_EQ(file_write(p, mfd, (const void *)(uintptr_t)u_arg, 1, 0), 1);
  EXPECT_EQ(file_read(p, sfd, (void *)(uintptr_t)u_arg, 16, 0), 3);
  EXPECT_EQ(l_copy_from_user(p, rbuf, u_arg, 3), 0);
  EXPECT_EQ(rbuf[0], 'a');
  EXPECT_EQ(rbuf[1], 'b');
  EXPECT_EQ(rbuf[2], '\n');
  /* Master saw echo "ab\r\n". */
  EXPECT_EQ(file_read(p, mfd, (void *)(uintptr_t)u_arg, 16, 0), 4);

  /* dup(mfd) keeps master alive; closing last master triggers POLLHUP/EOF on slave. */
  int mfd2 = file_dup(p, mfd);
  ASSERT(mfd2 >= 0);
  file_close(p, mfd);
  EXPECT_EQ(file_read(p, sfd, (void *)(uintptr_t)u_arg, 16, 0), -EAGAIN);
  file_close(p, mfd2);
  int pr = 0, pw = 0, pe = 0, phup = 0;
  file_pty_probe(p, sfd, &pr, &pw, &pe, &phup);
  EXPECT_EQ(phup, 1);
  EXPECT_EQ(file_read(p, sfd, (void *)(uintptr_t)u_arg, 16, 0), 0);

  file_close(p, sfd);
  EXPECT_EQ(frame_free_count(), frames_before);

  /* pipe2(O_CLOEXEC | O_DIRECT): Steam controllerxinput_linux.cpp(33) path. */
  {
    tests_run++;
    struct trap_frame ptf;
    for (unsigned zi = 0; zi < sizeof(ptf); zi++) ((uint8_t *)&ptf)[zi] = 0;
    l_fd_test_set_arg(&ptf, 0, u_arg);
    l_fd_test_set_arg(&ptf, 1, (uint64_t)0x40000000U);
    EXPECT_EQ(l_fd_pipe2(p, &ptf), 1);
    EXPECT_EQ((int64_t)ptf.regs[0], -EINVAL);

    l_fd_test_set_arg(&ptf, 0, u_arg);
    l_fd_test_set_arg(&ptf, 1, (uint64_t)(L_O_CLOEXEC | L_O_DIRECT));
    EXPECT_EQ(l_fd_pipe2(p, &ptf), 1);
    EXPECT_EQ((int64_t)ptf.regs[0], 0);
    int pfds[2] = {-1, -1};
    EXPECT_EQ(l_copy_from_user(p, pfds, u_arg, sizeof(pfds)), 0);
    ASSERT(pfds[0] >= 0 && pfds[1] >= 0);

    /* F_GETFD == FD_CLOEXEC; F_GETFL == 0 on read end, O_WRONLY|O_DIRECT on write end. */
    EXPECT_EQ(file_fcntl(p, pfds[0], K_F_GETFD, 0), K_FD_CLOEXEC);
    EXPECT_EQ(file_fcntl(p, pfds[1], K_F_GETFD, 0), K_FD_CLOEXEC);
    l_fd_test_set_arg(&ptf, 0, (uint64_t)pfds[0]);
    l_fd_test_set_arg(&ptf, 1, K_F_GETFL);
    l_fd_test_set_arg(&ptf, 2, 0);
    EXPECT_EQ(l_fd_fcntl(p, &ptf), 1);
    EXPECT_EQ((int)ptf.regs[0], 0);
    l_fd_test_set_arg(&ptf, 0, (uint64_t)pfds[1]);
    EXPECT_EQ(l_fd_fcntl(p, &ptf), 1);
    EXPECT_EQ((int)ptf.regs[0], 1 | L_O_DIRECT);

    /* F_SETFL(fl | O_NONBLOCK) preserves O_DIRECT; F_SETFL(O_NONBLOCK) clears it. */
    l_fd_test_set_arg(&ptf, 0, (uint64_t)pfds[1]);
    l_fd_test_set_arg(&ptf, 1, K_F_SETFL);
    l_fd_test_set_arg(&ptf, 2, (uint64_t)(L_O_DIRECT | L_O_NONBLOCK));
    EXPECT_EQ(l_fd_fcntl(p, &ptf), 1);
    EXPECT_EQ((int)ptf.regs[0], 0);
    l_fd_test_set_arg(&ptf, 1, K_F_GETFL);
    l_fd_test_set_arg(&ptf, 2, 0);
    EXPECT_EQ(l_fd_fcntl(p, &ptf), 1);
    EXPECT_EQ((int)ptf.regs[0], 1 | L_O_DIRECT | L_O_NONBLOCK);

    /* Multi-packet writes + short-read tail discard + FIONREAD. */
    EXPECT_EQ(file_write(p, pfds[1], "HELLO", 5, 0), 5);
    EXPECT_EQ(file_write(p, pfds[1], "WORLD!!", 7, 0), 7);
    EXPECT_EQ(file_available(p, pfds[0]), 12);
    char pbuf[16];
    for (int i = 0; i < (int)sizeof(pbuf); i++) pbuf[i] = 0;
    EXPECT_EQ(file_read(p, pfds[0], pbuf, 2, 0), 2);
    EXPECT_EQ(pbuf[0], 'H');
    EXPECT_EQ(pbuf[1], 'E');
    EXPECT_EQ(file_available(p, pfds[0]), 7);
    for (int i = 0; i < (int)sizeof(pbuf); i++) pbuf[i] = 0;
    EXPECT_EQ(file_read(p, pfds[0], pbuf, 16, 0), 7);
    EXPECT_EQ(pbuf[0], 'W');
    EXPECT_EQ(pbuf[6], '!');

    /* Clear O_DIRECT via F_SETFL(O_NONBLOCK), verify cleared, then restore. */
    l_fd_test_set_arg(&ptf, 0, (uint64_t)pfds[1]);
    l_fd_test_set_arg(&ptf, 1, K_F_SETFL);
    l_fd_test_set_arg(&ptf, 2, (uint64_t)L_O_NONBLOCK);
    EXPECT_EQ(l_fd_fcntl(p, &ptf), 1);
    l_fd_test_set_arg(&ptf, 1, K_F_GETFL);
    l_fd_test_set_arg(&ptf, 2, 0);
    EXPECT_EQ(l_fd_fcntl(p, &ptf), 1);
    EXPECT_EQ((int)ptf.regs[0], 1 | L_O_NONBLOCK);

    l_fd_test_set_arg(&ptf, 1, K_F_SETFL);
    l_fd_test_set_arg(&ptf, 2, (uint64_t)(L_O_DIRECT | L_O_NONBLOCK));
    EXPECT_EQ(l_fd_fcntl(p, &ptf), 1);
    l_fd_test_set_arg(&ptf, 1, K_F_GETFL);
    l_fd_test_set_arg(&ptf, 2, 0);
    EXPECT_EQ(l_fd_fcntl(p, &ptf), 1);
    EXPECT_EQ((int)ptf.regs[0], 1 | L_O_DIRECT | L_O_NONBLOCK);

    /* Set O_NONBLOCK on read end, then empty -> -EAGAIN; 0-byte write -> no-op; 1-byte wakeup -> 1. */
    l_fd_test_set_arg(&ptf, 0, (uint64_t)pfds[0]);
    l_fd_test_set_arg(&ptf, 1, K_F_SETFL);
    l_fd_test_set_arg(&ptf, 2, (uint64_t)L_O_NONBLOCK);
    EXPECT_EQ(l_fd_fcntl(p, &ptf), 1);
    EXPECT_EQ((int)ptf.regs[0], 0);
    EXPECT_EQ(file_read(p, pfds[0], pbuf, 4, 0), -EAGAIN);
    EXPECT_EQ(file_write(p, pfds[1], "x", 0, 0), 0);
    EXPECT_EQ(file_read(p, pfds[0], pbuf, 4, 0), -EAGAIN);
    EXPECT_EQ(file_write(p, pfds[1], "\x01", 1, 0), 1);
    EXPECT_EQ(file_read(p, pfds[0], pbuf, 1, 0), 1);
    EXPECT_EQ(pbuf[0], 1);

    /* Full >PIPE_BUF_ATOMIC write (4100 B) in Linux-ABI proc splits into 4096 + 4 packets. */
    (void)file_fcntl(p, pfds[1], K_F_SETFL, K_O_DIRECT);
    static uint8_t big_w[4100], big_r[4100];
    for (int bi = 0; bi < 4100; bi++) big_w[bi] = (uint8_t)(bi & 0xFF);
    EXPECT_EQ(file_write(p, pfds[1], big_w, 4100, 0), 4100);
    EXPECT_EQ(file_read(p, pfds[0], big_r, sizeof(big_r), 0), 4096);
    EXPECT_EQ(file_read(p, pfds[0], big_r, sizeof(big_r), 0), 4);
    EXPECT_EQ(big_r[0], (uint8_t)(4096 & 0xFF));
    EXPECT_EQ(big_r[3], (uint8_t)(4099 & 0xFF));

    file_close(p, pfds[0]);
    file_close(p, pfds[1]);
    EXPECT_EQ(frame_free_count(), frames_before);

    /* Also test pipe2(O_DIRECT | O_NONBLOCK) sets both ends in a single call. */
    l_fd_test_set_arg(&ptf, 0, u_arg);
    l_fd_test_set_arg(&ptf, 1, (uint64_t)(L_O_CLOEXEC | L_O_NONBLOCK | L_O_DIRECT));
    EXPECT_EQ(l_fd_pipe2(p, &ptf), 1);
    EXPECT_EQ((int64_t)ptf.regs[0], 0);
    EXPECT_EQ(l_copy_from_user(p, pfds, u_arg, sizeof(pfds)), 0);
    l_fd_test_set_arg(&ptf, 0, (uint64_t)pfds[0]);
    l_fd_test_set_arg(&ptf, 1, K_F_GETFL);
    l_fd_test_set_arg(&ptf, 2, 0);
    EXPECT_EQ(l_fd_fcntl(p, &ptf), 1);
    EXPECT_EQ((int)ptf.regs[0], L_O_NONBLOCK);
    l_fd_test_set_arg(&ptf, 0, (uint64_t)pfds[1]);
    EXPECT_EQ(l_fd_fcntl(p, &ptf), 1);
    EXPECT_EQ((int)ptf.regs[0], 1 | L_O_NONBLOCK | L_O_DIRECT);
    file_close(p, pfds[0]);
    file_close(p, pfds[1]);
    EXPECT_EQ(frame_free_count(), frames_before);
  }

  struct addr_space *as = p->as;
  p->as = 0;
  vm_as_teardown(as);
  set_current_process_pid(0, old_pid);
  p->state = PROC_STATE_FREE;
}
#endif
