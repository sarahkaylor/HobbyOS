/*
 * src/user/linux_probe_c2_ipc.c — Gate C1/C2 comprehensive Linux-ABI probe.
 *
 * Ordinary Linux program (compiles with musl static-PIE or Debian 13 glibc 2.41).
 * Runs differentially on real Linux 6.12 AND live inside HobbyOS x86_64 KVM.
 * Protocol: rows prefixed "[LP] ", final line "[LP] done rc=<fails>".
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MADV_WIPEONFORK
#define MADV_WIPEONFORK 18
#endif
#ifndef MADV_KEEPONFORK
#define MADV_KEEPONFORK 19
#endif
#ifndef EPOLLRDHUP
#define EPOLLRDHUP 0x2000
#endif
#ifndef CLONE_PIDFD
#define CLONE_PIDFD 0x00001000
#endif
#ifndef CLONE_NEWUSER
#define CLONE_NEWUSER 0x10000000
#endif
#ifndef CLONE_NEWPID
#define CLONE_NEWPID 0x20000000
#endif
#ifndef SYS_unshare
#define SYS_unshare 272
#endif
#ifndef P_PIDFD
#define P_PIDFD 3
#endif
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_fchmodat2
#define SYS_fchmodat2 452
#endif
#ifndef AF_NETLINK
#define AF_NETLINK 16
#endif
#ifndef SYS_clone3
#define SYS_clone3 435
#endif
#ifndef SYS_faccessat2
#define SYS_faccessat2 439
#endif
#ifndef SYS_getrandom
#define SYS_getrandom 318
#endif
#ifndef SYS_memfd_create
#define SYS_memfd_create 319
#endif
#ifndef SYS_copy_file_range
#define SYS_copy_file_range 326
#endif
#ifndef SYS_sync_file_range
#define SYS_sync_file_range 277
#endif
#ifndef SYS_sendfile
#define SYS_sendfile 40
#endif
#ifndef SYS_recvmmsg
#define SYS_recvmmsg 299
#endif
#ifndef SYS_sendmmsg
#define SYS_sendmmsg 307
#endif
#if !defined(SYS_getpgrp) && defined(__x86_64__)
#define SYS_getpgrp 111
#endif
#ifndef SYS_futex
#define SYS_futex 202
#endif
#ifndef FUTEX_WAIT
#define FUTEX_WAIT 0
#endif
#ifndef FUTEX_WAKE
#define FUTEX_WAKE 1
#endif
#ifndef MSG_WAITFORONE
#define MSG_WAITFORONE 0x10000
#endif

struct probe_clone_args {
  uint64_t flags;
  uint64_t pidfd;
  uint64_t child_tid;
  uint64_t parent_tid;
  uint64_t exit_signal;
  uint64_t stack;
  uint64_t stack_size;
  uint64_t tls;
  uint64_t set_tid;
  uint64_t set_tid_size;
  uint64_t cgroup;
};

struct probe_ucred {
  int32_t pid;
  uint32_t uid;
  uint32_t gid;
};

struct probe_mmsghdr {
  struct msghdr msg_hdr;
  unsigned int msg_len;
};

static int fails;

static void row(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fputs("[LP] ", stdout);
  vprintf(fmt, ap);
  fputc('\n', stdout);
  fflush(stdout);
  va_end(ap);
}

static void verdict(const char *id, const char *what, int ok,
                    const char *fmt, ...) {
  char b[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(b, sizeof b, fmt, ap);
  va_end(ap);
  if (!ok) fails++;
  row("%s %-42s %s -> %s", id, what, b, ok ? "PASS" : "FAIL");
}

static int64_t mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- C1-C4: EPOLLET / EPOLLONESHOT / EPOLLRDHUP ------------------------- */
static void test_epoll_et_oneshot_rdhup(void) {
  int ep = epoll_create1(EPOLL_CLOEXEC);
  int p[2] = {-1, -1};
  int ok1 = 0, ok2 = 0, ok3 = 0, ok4 = 0;

  if (ep >= 0 && pipe2(p, O_NONBLOCK | O_CLOEXEC) == 0) {
    struct epoll_event ev, out[4];
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLOUT | EPOLLET;
    ev.data.u64 = 1001;
    int a1 = epoll_ctl(ep, EPOLL_CTL_ADD, p[1], &ev);
    int dup_rc = epoll_ctl(ep, EPOLL_CTL_ADD, p[1], &ev);
    int dup_err = (dup_rc < 0 && errno == EEXIST);
    int n1 = epoll_wait(ep, out, 4, 0);
    int spins = 0;
    for (int i = 0; i < 10; i++) spins += epoll_wait(ep, out, 4, 0);
    ok1 = (a1 == 0 && dup_err && n1 == 1 && out[0].data.u64 == 1001 &&
           (out[0].events & EPOLLOUT) && spins == 0);
    epoll_ctl(ep, EPOLL_CTL_DEL, p[1], NULL);

    /* Partial-read EPOLLIN EPOLLET silence + new-data wake. */
    ev.events = EPOLLIN | EPOLLET;
    ev.data.u64 = 1002;
    epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev);
    int z0 = epoll_wait(ep, out, 4, 0);
    ssize_t w1 = write(p[1], "ABCDEFGH", 8);
    int r1 = epoll_wait(ep, out, 4, 0);
    char b[8];
    ssize_t rd1 = read(p[0], b, 4);
    int r2 = epoll_wait(ep, out, 4, 0); /* MUST be 0 (no new write!) */
    ssize_t w2 = write(p[1], "IJKL", 4);
    int r3 = epoll_wait(ep, out, 4, 0); /* new data -> MUST re-trigger! */
    ok2 = (z0 == 0 && w1 == 8 && r1 == 1 && rd1 == 4 && r2 == 0 &&
           w2 == 4 && r3 == 1);
    epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL);

    /* EPOLLONESHOT disarm + EPOLL_CTL_MOD rearm. */
    ev.events = EPOLLIN | EPOLLONESHOT;
    ev.data.u64 = 1003;
    epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev);
    int o1 = epoll_wait(ep, out, 4, 0);
    int o2 = epoll_wait(ep, out, 4, 0); /* disarmed even with data unread! */
    int mrc = epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &ev);
    int o3 = epoll_wait(ep, out, 4, 0); /* rearmed -> fires once */
    int o4 = epoll_wait(ep, out, 4, 0); /* disarmed again */
    ok3 = (o1 == 1 && o2 == 0 && mrc == 0 && o3 == 1 && o4 == 0);
    close(p[0]);
    close(p[1]);
  }
  verdict("C1", "EPOLLET non-spinning EPOLLOUT + EEXIST", ok1, "ok=%d", ok1);
  verdict("C2", "EPOLLET partial-read silence + new-data", ok2, "ok=%d", ok2);
  verdict("C3", "EPOLLONESHOT disarm + EPOLL_CTL_MOD rearm", ok3, "ok=%d", ok3);

  /* C4: EPOLLRDHUP on AF_UNIX peer shutdown(SHUT_WR). */
  int sv[2] = {-1, -1};
  if (ep >= 0 && socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) == 0) {
    struct epoll_event ev, out[4];
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLIN | EPOLLRDHUP | EPOLLET;
    ev.data.u64 = 1004;
    epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &ev);
    int b0 = epoll_wait(ep, out, 4, 0);
    shutdown(sv[1], SHUT_WR);
    int b1 = epoll_wait(ep, out, 4, 50);
    int b2 = epoll_wait(ep, out, 4, 0); /* ET: silent on 2nd wait */
    ok4 = (b0 == 0 && b1 == 1 && (out[0].events & EPOLLRDHUP) && b2 == 0);
    close(sv[0]);
    close(sv[1]);
  }
  if (ep >= 0) close(ep);
  verdict("C4", "EPOLLRDHUP on AF_UNIX peer SHUT_WR (ET)", ok4, "ok=%d", ok4);
}

/* ---- C5: Real inotify(7) + epoll(EPOLLET) + rm_watch(255) --------------- */
static void test_inotify(void) {
  int bad = inotify_init1(0x12345);
  int bad_ok = (bad < 0 && errno == EINVAL);

  int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  int ep = epoll_create1(EPOLL_CLOEXEC);
  char dir[] = "/tmp/c2_ino_dir";
  mkdir(dir, 0755);

  int wd = (ifd >= 0) ? inotify_add_watch(ifd, dir,
                        IN_CREATE | IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB |
                        IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE) : -1;

  int ep_ok = 0, ev_ok = 0, rm_ok = 0, fion_ok = 0, short_ok = 0;
  if (ifd >= 0 && wd >= 0 && ep >= 0) {
    struct epoll_event ev, out[4];
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLIN | EPOLLET;
    ev.data.fd = ifd;
    epoll_ctl(ep, EPOLL_CTL_ADD, ifd, &ev);
    int z0 = epoll_wait(ep, out, 4, 0);

    int f = open("/tmp/c2_ino_dir/a.txt", O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (f >= 0) {
      (void)write(f, "hi", 2);
      close(f);
    }
    chmod("/tmp/c2_ino_dir/a.txt", 0600);
    rename("/tmp/c2_ino_dir/a.txt", "/tmp/c2_ino_dir/b.txt");
    unlink("/tmp/c2_ino_dir/b.txt");

    int e1 = epoll_wait(ep, out, 4, 50);
    ep_ok = (z0 == 0 && e1 == 1 && out[0].data.fd == ifd);

    int avail = 0;
    fion_ok = (ioctl(ifd, FIONREAD, &avail) == 0 && avail > 0);

    /* Short buffer (< sizeof(struct inotify_event)) -> -EINVAL, non-destructive. */
    char tiny[4];
    ssize_t sr = read(ifd, tiny, sizeof tiny);
    short_ok = (sr < 0 && errno == EINVAL);

    uint8_t buf[2048];
    ssize_t got = read(ifd, buf, sizeof buf);
    uint32_t seen = 0, c_from = 0, c_to = 0;
    for (ssize_t off = 0; off + (ssize_t)sizeof(struct inotify_event) <= got; ) {
      struct inotify_event ie;
      memcpy(&ie, buf + off, sizeof ie);
      seen |= ie.mask;
      if (ie.mask & IN_MOVED_FROM) c_from = ie.cookie;
      if (ie.mask & IN_MOVED_TO) c_to = ie.cookie;
      off += (ssize_t)sizeof(struct inotify_event) + (ssize_t)ie.len;
    }
    uint32_t want = IN_CREATE | IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB |
                    IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE;
    ev_ok = ((seen & want) == want && c_from != 0 && c_from == c_to);

    /* inotify_rm_watch (syscall 255 == 0xFF!) must work and emit IN_IGNORED! */
    int rrc = inotify_rm_watch(ifd, wd);
    got = read(ifd, buf, sizeof buf);
    uint32_t ign = 0;
    for (ssize_t off = 0; off + (ssize_t)sizeof(struct inotify_event) <= got; ) {
      struct inotify_event ie;
      memcpy(&ie, buf + off, sizeof ie);
      ign |= ie.mask;
      off += (ssize_t)sizeof(struct inotify_event) + (ssize_t)ie.len;
    }
    rm_ok = (rrc == 0 && (ign & IN_IGNORED) != 0);
  }
  rmdir(dir);
  if (ep >= 0) close(ep);
  if (ifd >= 0) close(ifd);
  verdict("C5", "inotify create/mod/close/attr/mv/del/rm/ep",
          bad_ok && ep_ok && fion_ok && short_ok && ev_ok && rm_ok,
          "bad=%d ep=%d fion=%d short=%d ev=%d rm=%d",
          bad_ok, ep_ok, fion_ok, short_ok, ev_ok, rm_ok);
}

/* ---- C6-C8: AF_UNIX SO_PEERCRED, SCM_CREDENTIALS+SCM_RIGHTS, MSG_PEEK --- */
static void test_af_unix_ipc(void) {
  /* C6: SO_PEERCRED across fork() (actual child pid). */
  int sv[2] = {-1, -1};
  int ok6 = 0;
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
    struct probe_ucred uc = {-1, 99, 99};
    socklen_t ucl = sizeof uc;
    int r0 = getsockopt(sv[0], SOL_SOCKET, SO_PEERCRED, &uc, &ucl);
    ok6 = (r0 == 0 && ucl == sizeof uc && uc.pid == getpid());
    close(sv[0]);
    close(sv[1]);
  }
  verdict("C6", "AF_UNIX SO_PEERCRED returns peer pid", ok6, "ok=%d", ok6);

  /* C7: SO_PASSCRED + SCM_CREDENTIALS + SCM_RIGHTS (with memfd refcount check). */
  int ok7 = 0;
  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0) {
    int one = 1;
    setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &one, sizeof one);
    int mfd = (int)syscall(SYS_memfd_create, "c2_mfd", 0);
    if (mfd >= 0) {
      (void)write(mfd, "MEMFD_OK", 8);
      lseek(mfd, 0, SEEK_SET);
      char body = 'X';
      struct iovec iov = {&body, 1};
      union {
        char buf[CMSG_SPACE(sizeof(struct probe_ucred)) + CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
      } cbuf;
      memset(&cbuf, 0, sizeof cbuf);
      struct msghdr msg;
      memset(&msg, 0, sizeof msg);
      msg.msg_iov = &iov;
      msg.msg_iovlen = 1;
      msg.msg_control = cbuf.buf;
      msg.msg_controllen = sizeof cbuf.buf;
      struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
      cm->cmsg_level = SOL_SOCKET;
      cm->cmsg_type = SCM_CREDENTIALS;
      cm->cmsg_len = CMSG_LEN(sizeof(struct probe_ucred));
      struct probe_ucred sc = {getpid(), geteuid(), getegid()};
      memcpy(CMSG_DATA(cm), &sc, sizeof sc);
      cm = CMSG_NXTHDR(&msg, cm);
      cm->cmsg_level = SOL_SOCKET;
      cm->cmsg_type = SCM_RIGHTS;
      cm->cmsg_len = CMSG_LEN(sizeof(int));
      memcpy(CMSG_DATA(cm), &mfd, sizeof mfd);

      ssize_t sn = sendmsg(sv[1], &msg, 0);
      close(mfd); /* sender drops its ref; in-flight msg MUST keep memfd alive! */

      char rbody = 0;
      struct iovec riov = {&rbody, 1};
      union {
        char buf[256];
        struct cmsghdr align;
      } rcbuf;
      memset(&rcbuf, 0, sizeof rcbuf);
      struct msghdr rmsg;
      memset(&rmsg, 0, sizeof rmsg);
      rmsg.msg_iov = &riov;
      rmsg.msg_iovlen = 1;
      rmsg.msg_control = rcbuf.buf;
      rmsg.msg_controllen = sizeof rcbuf.buf;
      ssize_t rn = recvmsg(sv[0], &rmsg, 0);
      int got_cred = 0, got_fd = -1, mfd_ok = 0;
      if (sn == 1 && rn == 1 && rbody == 'X') {
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&rmsg); c; c = CMSG_NXTHDR(&rmsg, c)) {
          if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS &&
              c->cmsg_len >= CMSG_LEN(sizeof(struct probe_ucred))) {
            struct probe_ucred rc;
            memcpy(&rc, CMSG_DATA(c), sizeof rc);
            if (rc.pid == getpid()) got_cred = 1;
          } else if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
                     c->cmsg_len >= CMSG_LEN(sizeof(int))) {
            memcpy(&got_fd, CMSG_DATA(c), sizeof got_fd);
          }
        }
        if (got_fd >= 0) {
          char mb[16] = {0};
          ssize_t mn = read(got_fd, mb, 8);
          mfd_ok = (mn == 8 && memcmp(mb, "MEMFD_OK", 8) == 0);
          close(got_fd);
        }
      }
      ok7 = (got_cred && mfd_ok);
    }
    close(sv[0]);
    close(sv[1]);
  }
  verdict("C7", "AF_UNIX SCM_CREDENTIALS + SCM_RIGHTS memfd", ok7, "ok=%d", ok7);

  /* C8: AF_UNIX MSG_PEEK (STREAM + DGRAM + SEQPACKET + MSG_DONTWAIT empty). */
  int ok8 = 1;
  int types[3] = {SOCK_STREAM, SOCK_DGRAM, SOCK_SEQPACKET};
  for (int ti = 0; ti < 3; ti++) {
    int sp[2] = {-1, -1};
    if (socketpair(AF_UNIX, types[ti], 0, sp) != 0) { ok8 = 0; break; }
    char ebuf[8];
    ssize_t er = recv(sp[0], ebuf, sizeof ebuf, MSG_PEEK | MSG_DONTWAIT);
    if (!(er < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) ok8 = 0;
    if (send(sp[1], "PEEK1234", 8, 0) != 8) ok8 = 0;
    char p1[16] = {0}, p2[16] = {0}, c1[16] = {0};
    ssize_t n1 = recv(sp[0], p1, 4, MSG_PEEK);
    ssize_t n2 = recv(sp[0], p2, 8, MSG_PEEK);
    ssize_t n3 = recv(sp[0], c1, 8, 0);
    if (n1 != 4 || memcmp(p1, "PEEK", 4) != 0 ||
        n2 != 8 || memcmp(p2, "PEEK1234", 8) != 0 ||
        n3 != 8 || memcmp(c1, "PEEK1234", 8) != 0)
      ok8 = 0;
    close(sp[0]);
    close(sp[1]);
  }
  verdict("C8", "AF_UNIX MSG_PEEK STREAM/DGRAM/SEQPACKET", ok8, "ok=%d", ok8);
}

/* ---- C9: MADV_WIPEONFORK / MADV_KEEPONFORK ------------------------------ */
static void test_madv_wipeonfork(void) {
  size_t ps = 4096;
  uint8_t *anon = mmap(NULL, ps * 2, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t *sh = mmap(NULL, ps, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  int ok = 0;
  if (anon != MAP_FAILED && sh != MAP_FAILED) {
    memset(anon, 0xA5, ps);
    memset(anon + ps, 0x5A, ps);
    int r1 = madvise(anon, ps * 2, MADV_WIPEONFORK);
    int r2 = madvise(anon + ps, ps, MADV_KEEPONFORK);
    int r_sh = madvise(sh, ps, MADV_WIPEONFORK);
    int sh_einval = (r_sh < 0 && errno == EINVAL);

    pid_t ch = fork();
    if (ch == 0) {
      int child_ok = 1;
      for (size_t i = 0; i < ps; i++) {
        if (anon[i] != 0) { child_ok = 0; break; }
        if (anon[ps + i] != 0x5A) { child_ok = 0; break; }
      }
      _exit(child_ok ? 0 : 1);
    }
    int st = 0;
    waitpid(ch, &st, 0);
    int par_ok = (anon[0] == 0xA5 && anon[ps - 1] == 0xA5 &&
                  anon[ps] == 0x5A);
    ok = (r1 == 0 && r2 == 0 && sh_einval && par_ok &&
          WIFEXITED(st) && WEXITSTATUS(st) == 0);
  }
  if (anon != MAP_FAILED) munmap(anon, ps * 2);
  if (sh != MAP_FAILED) munmap(sh, ps);
  verdict("C9", "MADV_WIPEONFORK zero child + KEEPONFORK", ok, "ok=%d", ok);
}

/* ---- C10: Cross-process MAP_SHARED futex (!FUTEX_PRIVATE_FLAG) ---------- */
static void test_shared_futex(void) {
  uint32_t *fw = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  int ok = 0;
  if (fw != MAP_FAILED) {
    *fw = 0;
    pid_t ch = fork();
    if (ch == 0) {
      struct timespec ts = {0, 20 * 1000 * 1000};
      nanosleep(&ts, NULL);
      __atomic_store_n(fw, 1u, __ATOMIC_RELEASE);
      syscall(SYS_futex, fw, FUTEX_WAKE, 1, NULL, NULL, 0);
      _exit(0);
    }
    struct timespec to = {2, 0};
    long wr = 0;
    while (__atomic_load_n(fw, __ATOMIC_ACQUIRE) == 0) {
      wr = syscall(SYS_futex, fw, FUTEX_WAIT, 0, &to, NULL, 0);
      if (wr < 0 && errno == ETIMEDOUT) break;
    }
    int st = 0;
    waitpid(ch, &st, 0);
    ok = (__atomic_load_n(fw, __ATOMIC_ACQUIRE) == 1u &&
          WIFEXITED(st) && WEXITSTATUS(st) == 0);
    munmap(fw, 4096);
  }
  verdict("C10", "Cross-process MAP_SHARED futex wake", ok, "ok=%d", ok);
}

/* ---- C11: getrandom flags (GRND_NONBLOCK|GRND_RANDOM|GRND_INSECURE) ----- */
static void test_getrandom_flags(void) {
  uint8_t b[32];
  long r0 = syscall(SYS_getrandom, b, sizeof b, 0);
  long r1 = syscall(SYS_getrandom, b, sizeof b, 1 /* GRND_NONBLOCK */);
  long r2 = syscall(SYS_getrandom, b, sizeof b, 2 /* GRND_RANDOM */);
  long r4 = syscall(SYS_getrandom, b, sizeof b, 4 /* GRND_INSECURE */);
  long rbad1 = syscall(SYS_getrandom, b, sizeof b, 8);
  int e1 = (rbad1 < 0 && errno == EINVAL);
  long rbad2 = syscall(SYS_getrandom, b, sizeof b, 2 | 4);
  int e2 = (rbad2 < 0 && errno == EINVAL);
  int ok = (r0 == 32 && r1 == 32 && r2 == 32 && r4 == 32 && e1 && e2);
  verdict("C11", "getrandom GRND_NONBLOCK/RANDOM/INSECURE", ok,
          "r=%ld/%ld/%ld/%ld e=%d/%d", r0, r1, r2, r4, e1, e2);
}

/* ---- C12: clone3 + CLONE_PIDFD + pidfd_open + waitid + getpgrp ---------- */
static void test_clone3_pidfd_waitid(void) {
#ifdef SYS_getpgrp
  long pg = syscall(SYS_getpgrp);
#else
  long pg = (long)getpgrp();
#endif
  int pg_ok = (pg > 0 && pg == getpgid(0));

  /* clone3 with CLONE_PIDFD -> child exits 37 -> poll(pidfd) -> waitid(P_PIDFD, WNOWAIT -> reap) */
  int pidfd = -1;
  struct probe_clone_args ca;
  memset(&ca, 0, sizeof ca);
  ca.flags = CLONE_PIDFD;
  ca.pidfd = (uint64_t)(uintptr_t)&pidfd;
  ca.exit_signal = SIGCHLD;
  long cpid = syscall(SYS_clone3, &ca, sizeof ca);
  if (cpid == 0) {
    struct timespec ts = {0, 15 * 1000 * 1000};
    nanosleep(&ts, NULL);
    _exit(37);
  }
  int ok_clone3 = 0, ok_waitid = 0, ok_pidfd_open = 0;
  if (cpid > 0 && pidfd >= 0) {
    int pfd2 = (int)syscall(SYS_pidfd_open, (int)cpid, 0);
    ok_pidfd_open = (pfd2 >= 0);
    struct pollfd pf = {pidfd, POLLIN, 0};
    int pr = poll(&pf, 1, 2000);
    ok_clone3 = (pr == 1 && (pf.revents & POLLIN));

    siginfo_t si;
    memset(&si, 0, sizeof si);
    int w1 = waitid((idtype_t)P_PIDFD, (id_t)pidfd, &si, WEXITED | WNOWAIT);
    int w1_ok = (w1 == 0 && si.si_pid == (pid_t)cpid &&
                 si.si_code == CLD_EXITED && si.si_status == 37);
    memset(&si, 0, sizeof si);
    int w2 = waitid((idtype_t)P_PIDFD, (id_t)pidfd, &si, WEXITED);
    int w2_ok = (w2 == 0 && si.si_pid == (pid_t)cpid && si.si_status == 37);
    int w3 = waitid((idtype_t)P_PIDFD, (id_t)pidfd, &si, WEXITED | WNOHANG);
    int w3_ok = (w3 < 0 && errno == ECHILD);
    ok_waitid = (w1_ok && w2_ok && w3_ok);
    if (pfd2 >= 0) close(pfd2);
    close(pidfd);
  }
  verdict("C12", "clone3(PIDFD)+pidfd_open+waitid+getpgrp",
          pg_ok && ok_clone3 && ok_pidfd_open && ok_waitid,
          "pg=%d c3=%d pfo=%d wid=%d", pg_ok, ok_clone3, ok_pidfd_open, ok_waitid);
}

/* ---- C13: faccessat2 + fstatfs ------------------------------------------ */
static void test_faccessat2_fstatfs(void) {
  int f = open("/tmp/c2_acc_file", O_CREAT | O_RDWR | O_TRUNC, 0644);
  int dfd = open("/tmp", O_RDONLY | O_DIRECTORY);
  int a1 = (dfd >= 0) ? (int)syscall(SYS_faccessat2, dfd, "c2_acc_file", F_OK, 0) : -1;
  int a2 = (f >= 0) ? (int)syscall(SYS_faccessat2, f, "", F_OK, AT_EMPTY_PATH) : -1;
  int abad = (int)syscall(SYS_faccessat2, AT_FDCWD, "/tmp/c2_acc_file", F_OK, 0x8000);
  int a_ok = (a1 == 0 && a2 == 0 && abad < 0 && errno == EINVAL);

  struct statfs sf_pipe, sf_sock, sf_ep, sf_tmp;
  int p[2] = {-1, -1}, sv[2] = {-1, -1};
  int ep = epoll_create1(EPOLL_CLOEXEC);
  pipe(p);
  socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
  int fs1 = (p[0] >= 0 && fstatfs(p[0], &sf_pipe) == 0 && sf_pipe.f_type == 0x50495045);
  int fs2 = (sv[0] >= 0 && fstatfs(sv[0], &sf_sock) == 0 && sf_sock.f_type == 0x534f434b);
  int fs3 = (ep >= 0 && fstatfs(ep, &sf_ep) == 0 && sf_ep.f_type == 0x09041934);
  int fs4 = (f >= 0 && fstatfs(f, &sf_tmp) == 0 && sf_tmp.f_type == 0x01021994);
  if (p[0] >= 0) { close(p[0]); close(p[1]); }
  if (sv[0] >= 0) { close(sv[0]); close(sv[1]); }
  if (ep >= 0) close(ep);
  if (dfd >= 0) close(dfd);
  if (f >= 0) close(f);
  unlink("/tmp/c2_acc_file");
  verdict("C13", "faccessat2 + fstatfs (pipe/sock/anon/tmpfs)",
          a_ok && fs1 && fs2 && fs3 && fs4,
          "acc=%d pipe=%d sock=%d anon=%d tmp=%d", a_ok, fs1, fs2, fs3, fs4);
}

/* ---- C14: recvmmsg + sendfile + copy_file_range + sync_file_range ------- */
static void test_mmsg_and_file_copy(void) {
  int sv[2] = {-1, -1};
  int mmsg_ok = 0;
  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0) {
    char s1[] = "MSG1", s2[] = "MSG22";
    struct iovec si1 = {s1, 4}, si2 = {s2, 5};
    struct probe_mmsghdr sm[2];
    memset(sm, 0, sizeof sm);
    sm[0].msg_hdr.msg_iov = &si1; sm[0].msg_hdr.msg_iovlen = 1;
    sm[1].msg_hdr.msg_iov = &si2; sm[1].msg_hdr.msg_iovlen = 1;
    long sn = syscall(SYS_sendmmsg, sv[1], sm, 2, 0);

    char r1[16] = {0}, r2[16] = {0}, r3[16] = {0};
    struct iovec ri1 = {r1, 16}, ri2 = {r2, 16}, ri3 = {r3, 16};
    struct probe_mmsghdr rm[3];
    memset(rm, 0, sizeof rm);
    rm[0].msg_hdr.msg_iov = &ri1; rm[0].msg_hdr.msg_iovlen = 1;
    rm[1].msg_hdr.msg_iov = &ri2; rm[1].msg_hdr.msg_iovlen = 1;
    rm[2].msg_hdr.msg_iov = &ri3; rm[2].msg_hdr.msg_iovlen = 1;
    struct timespec to = {0, 50 * 1000 * 1000};
    long rn = syscall(SYS_recvmmsg, sv[0], rm, 3, MSG_WAITFORONE, &to);
    mmsg_ok = (sn == 2 && rn == 2 && rm[0].msg_len == 4 && rm[1].msg_len == 5 &&
               memcmp(r1, "MSG1", 4) == 0 && memcmp(r2, "MSG22", 5) == 0);
    close(sv[0]);
    close(sv[1]);
  }

  int f1 = open("/tmp/c2_cp_src", O_CREAT | O_RDWR | O_TRUNC, 0644);
  int f2 = open("/tmp/c2_cp_dst", O_CREAT | O_RDWR | O_TRUNC, 0644);
  int p[2] = {-1, -1};
  int copy_ok = 0, sf_ok = 0, sfr_ok = 0;
  if (f1 >= 0 && f2 >= 0 && pipe(p) == 0) {
    const char *txt = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    (void)write(f1, txt, 36);
    sfr_ok = (syscall(SYS_sync_file_range, f1, 0, 36, 0) == 0);

    int64_t off_in = 10, off_out = 2;
    long cr = syscall(SYS_copy_file_range, f1, &off_in, f2, &off_out, 10, 0);
    char check[16] = {0};
    pread(f2, check, 10, 2);
    copy_ok = (cr == 10 && off_in == 20 && off_out == 12 &&
               memcmp(check, "ABCDEFGHIJ", 10) == 0);

    int64_t soff = 20;
    long sr = syscall(SYS_sendfile, p[1], f1, &soff, 6);
    char pbuf[16] = {0};
    ssize_t pr = read(p[0], pbuf, 6);
    sf_ok = (sr == 6 && soff == 26 && pr == 6 && memcmp(pbuf, "KLMNOP", 6) == 0);
    close(p[0]); close(p[1]);
  }
  if (f1 >= 0) close(f1);
  if (f2 >= 0) close(f2);
  unlink("/tmp/c2_cp_src");
  unlink("/tmp/c2_cp_dst");
  verdict("C14", "recvmmsg + sendfile + copy/sync_file_range",
          mmsg_ok && copy_ok && sf_ok && sfr_ok,
          "mmsg=%d cfr=%d sf=%d sfr=%d", mmsg_ok, copy_ok, sf_ok, sfr_ok);
}

/* ---- C15: Virtual /dev/shm, /dev/fd, /etc/resolv.conf, /proc ----------- */
static volatile int c15_thr_ready, c15_thr_stop;
static volatile pid_t c15_tid;
static void *c15_worker(void *a) {
  (void)a;
  c15_tid = (pid_t)syscall(SYS_gettid);
  __atomic_store_n(&c15_thr_ready, 1, __ATOMIC_RELEASE);
  while (!__atomic_load_n(&c15_thr_stop, __ATOMIC_ACQUIRE)) {
    struct timespec ts = {0, 5 * 1000 * 1000};
    nanosleep(&ts, NULL);
  }
  return NULL;
}

static int read_all(const char *path, char *buf, size_t cap) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  ssize_t n = read(fd, buf, cap - 1);
  close(fd);
  if (n < 0) return -1;
  buf[n] = '\0';
  return (int)n;
}

static void test_virtual_files(void) {
  /* /dev/shm */
  struct statfs sf;
  int shm_sf = (statfs("/dev/shm", &sf) == 0 && sf.f_type == 0x01021994);
  int shm_fd = open("/dev/shm/c2_probe_shm", O_CREAT | O_RDWR | O_TRUNC, 0600);
  int shm_io = 0;
  if (shm_fd >= 0) {
    (void)ftruncate(shm_fd, 4096);
    char *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (m != MAP_FAILED) {
      memcpy(m, "SHM_MAP", 7);
      char rb[8] = {0};
      pread(shm_fd, rb, 7, 0);
      shm_io = (memcmp(rb, "SHM_MAP", 7) == 0);
      munmap(m, 4096);
    }
    close(shm_fd);
    unlink("/dev/shm/c2_probe_shm");
  }

  /* /dev/fd symlink + pipe open (bash process substitution) */
  struct stat lst;
  char rl[64] = {0};
  ssize_t rln = readlink("/dev/fd", rl, sizeof rl - 1);
  int devfd_lnk = (lstat("/dev/fd", &lst) == 0 && S_ISLNK(lst.st_mode) &&
                   rln > 0 && strcmp(rl, "/proc/self/fd") == 0);
  int pp[2] = {-1, -1}, devfd_pipe = 0;
  if (pipe(pp) == 0) {
    char ppath[32];
    snprintf(ppath, sizeof ppath, "/dev/fd/%d", pp[1]);
    int wfd = open(ppath, O_WRONLY);
    if (wfd >= 0) {
      char rb[4] = {0};
      devfd_pipe = (write(wfd, "OK", 2) == 2 && read(pp[0], rb, 2) == 2 &&
                    memcmp(rb, "OK", 2) == 0);
      close(wfd);
    }
    close(pp[0]); close(pp[1]);
  }

  /* /etc/resolv.conf + /proc/{stat,meminfo,filesystems,self/{stat,statm,cmdline,task}} */
  char buf[4096];
  int resolv_ok = (read_all("/etc/resolv.conf", buf, sizeof buf) > 0 &&
                   strstr(buf, "nameserver ") != NULL);
  int pstat_ok = (read_all("/proc/stat", buf, sizeof buf) > 0 &&
                  strstr(buf, "cpu ") != NULL && strstr(buf, "btime ") != NULL);
  int pmem_ok = (read_all("/proc/meminfo", buf, sizeof buf) > 0 &&
                 strstr(buf, "MemTotal:") != NULL && strstr(buf, "MemAvailable:") != NULL);
  int pfs_ok = (read_all("/proc/filesystems", buf, sizeof buf) > 0 &&
                strstr(buf, "tmpfs") != NULL && strstr(buf, "ext2") != NULL);

  int sstat_ok = 0;
  int sn = read_all("/proc/self/stat", buf, sizeof buf);
  if (sn > 0) {
    char *rp = strrchr(buf, ')');
    int cnt = 0, in = 0;
    if (rp) {
      for (char *q = rp + 1; *q; q++) {
        if (*q == ' ' || *q == '\n') in = 0;
        else if (!in) { in = 1; cnt++; }
      }
    }
    sstat_ok = (cnt == 50); /* 52 fields total */
  }
  int sstatm_ok = (read_all("/proc/self/statm", buf, sizeof buf) > 0);
  int scmd_ok = (read_all("/proc/self/cmdline", buf, sizeof buf) > 0);

  /* /proc/self/task lists own tid + live worker tid */
  pthread_t th;
  c15_thr_ready = 0; c15_thr_stop = 0; c15_tid = 0;
  int task_ok = 0;
  if (pthread_create(&th, NULL, c15_worker, NULL) == 0) {
    while (!__atomic_load_n(&c15_thr_ready, __ATOMIC_ACQUIRE)) {
      struct timespec ts = {0, 1000000};
      nanosleep(&ts, NULL);
    }
    DIR *d = opendir("/proc/self/task");
    int saw_self = 0, saw_worker = 0;
    char s_self[16], s_wrk[16];
    snprintf(s_self, sizeof s_self, "%ld", (long)syscall(SYS_gettid));
    snprintf(s_wrk, sizeof s_wrk, "%d", (int)c15_tid);
    if (d) {
      struct dirent *de;
      while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, s_self) == 0) saw_self = 1;
        if (strcmp(de->d_name, s_wrk) == 0) saw_worker = 1;
      }
      closedir(d);
    }
    __atomic_store_n(&c15_thr_stop, 1, __ATOMIC_RELEASE);
    pthread_join(th, NULL);
    task_ok = (saw_self && saw_worker);
  }

  verdict("C15", "virtual /dev/shm+/dev/fd+/etc/resolv+/proc",
          shm_sf && shm_io && devfd_lnk && devfd_pipe && resolv_ok &&
          pstat_ok && pmem_ok && pfs_ok && sstat_ok && sstatm_ok &&
          scmd_ok && task_ok,
          "shm=%d/%d fd=%d/%d res=%d p=%d/%d/%d s=%d/%d/%d/%d",
          shm_sf, shm_io, devfd_lnk, devfd_pipe, resolv_ok,
          pstat_ok, pmem_ok, pfs_ok, sstat_ok, sstatm_ok, scmd_ok, task_ok);
}

/* ---- C16: Scale stress (>= 500 sockets, >= 550 concurrent threads) ------ */
static volatile uint32_t c16_ready, c16_go;
static void *c16_thr(void *a) {
  (void)a;
  __atomic_fetch_add(&c16_ready, 1u, __ATOMIC_ACQ_REL);
  while (__atomic_load_n(&c16_go, __ATOMIC_ACQUIRE) == 0) {
    struct timespec ts = {0, 1000000};
    syscall(SYS_futex, (uint32_t *)&c16_go, FUTEX_WAIT, 0, &ts, NULL, 0);
  }
  return (void *)1;
}

static void test_scale_stress(void) {
  int64_t t0 = mono_ms();
  /* 500 concurrent AF_INET UDP sockets (exceeds old 256 cap!). */
  enum { NSOCK = 500, NTHR = 550 };
  int socks[NSOCK];
  int made = 0;
  for (int i = 0; i < NSOCK; i++) {
    socks[i] = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (socks[i] < 0) break;
    made++;
  }
  for (int i = 0; i < made; i++) close(socks[i]);

  /* 550 CONCURRENT threads (exceeds old MAX_PROCESSES=512 cap!). */
  c16_ready = 0;
  c16_go = 0;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 64 * 1024);
  static pthread_t ts[NTHR];
  int created = 0;
  for (int i = 0; i < NTHR; i++) {
    if (pthread_create(&ts[i], &attr, c16_thr, NULL) == 0) created++;
    else break;
  }
  int64_t dl = mono_ms() + 10000;
  while (__atomic_load_n(&c16_ready, __ATOMIC_ACQUIRE) < (uint32_t)created &&
         mono_ms() < dl) {
    struct timespec sl = {0, 2000000};
    nanosleep(&sl, NULL);
  }
  int peak_live = (int)__atomic_load_n(&c16_ready, __ATOMIC_ACQUIRE);
  __atomic_store_n(&c16_go, 1u, __ATOMIC_RELEASE);
  syscall(SYS_futex, (uint32_t *)&c16_go, FUTEX_WAKE, 0x7fffffff, NULL, NULL, 0);
  int joined = 0;
  for (int i = 0; i < created; i++) {
    void *rv = NULL;
    if (pthread_join(ts[i], &rv) == 0 && rv == (void *)1) joined++;
  }
  pthread_attr_destroy(&attr);
  int64_t dt = mono_ms() - t0;
  verdict("C16", "scale stress 500 sockets + 550 live threads",
          made == NSOCK && peak_live == NTHR && joined == NTHR && dt < 20000,
          "socks=%d/%d live=%d/%d joined=%d/%d ms=%lld",
          made, NSOCK, peak_live, NTHR, joined, NTHR, (long long)dt);
}

/* ---- C17..C20: Security isolation & /dev/fd readdir (verifier #61) ------ */
static void write_proc_str(const char *path, const char *val) {
  int fd = open(path, O_WRONLY);
  if (fd >= 0) {
    ssize_t w = write(fd, val, strlen(val));
    (void)w;
    close(fd);
  }
}

static void test_security_and_devfd(void) {
  /* C17: SO_PEERCRED reports real non-root uid=1000/gid=1000, and unprivileged
   * SCM_CREDENTIALS spoofing of uid=0 is rejected with -EPERM. */
  int c17_ok = 0;
  pid_t cp = fork();
  if (cp == 0) {
    uid_t target_uid = geteuid();
    gid_t target_gid = getegid();
    if (target_uid == 0) {
      target_uid = 1000;
      target_gid = 1000;
      if (setgid(target_gid) != 0 || setuid(target_uid) != 0) _exit(10);
    }
    int sv[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) _exit(11);
    int one = 1;
    setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &one, sizeof one);
    struct ucred pc;
    socklen_t pcl = sizeof pc;
    memset(&pc, 0xff, sizeof pc);
    int gok = (getsockopt(sv[0], SOL_SOCKET, SO_PEERCRED, &pc, &pcl) == 0 &&
               pc.pid == getpid() && pc.uid == target_uid && pc.gid == target_gid &&
               pc.uid != 0);
    /* Attempt to forge uid=0 in SCM_CREDENTIALS -> MUST fail -EPERM. */
    char ch = 'S';
    struct iovec iov = {&ch, 1};
    char cbuf[CMSG_SPACE(sizeof(struct ucred))];
    memset(cbuf, 0, sizeof cbuf);
    struct msghdr m;
    memset(&m, 0, sizeof m);
    m.msg_iov = &iov; m.msg_iovlen = 1;
    m.msg_control = cbuf; m.msg_controllen = sizeof cbuf;
    struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
    cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_CREDENTIALS;
    cm->cmsg_len = CMSG_LEN(sizeof(struct ucred));
    struct ucred fake = {getpid(), 0, 0};
    memcpy(CMSG_DATA(cm), &fake, sizeof fake);
    errno = 0;
    ssize_t sr_bad = sendmsg(sv[1], &m, 0);
    int spoof_blocked = (sr_bad < 0 && errno == EPERM);
    /* Legitimate matching cred succeeds and delivers uid/gid == target. */
    struct ucred realc = {getpid(), target_uid, target_gid};
    memcpy(CMSG_DATA(cm), &realc, sizeof realc);
    ssize_t sr_ok = sendmsg(sv[1], &m, 0);
    char rch = 0;
    struct iovec riov = {&rch, 1};
    char rcbuf[CMSG_SPACE(sizeof(struct ucred))];
    memset(rcbuf, 0, sizeof rcbuf);
    struct msghdr rm;
    memset(&rm, 0, sizeof rm);
    rm.msg_iov = &riov; rm.msg_iovlen = 1;
    rm.msg_control = rcbuf; rm.msg_controllen = sizeof rcbuf;
    ssize_t rr = recvmsg(sv[0], &rm, 0);
    int recv_ok = 0;
    if (rr == 1 && rch == 'S') {
      for (struct cmsghdr *c = CMSG_FIRSTHDR(&rm); c; c = CMSG_NXTHDR(&rm, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS) {
          struct ucred got;
          memcpy(&got, CMSG_DATA(c), sizeof got);
          recv_ok = (got.pid == getpid() && got.uid == target_uid &&
                     got.gid == target_gid);
        }
      }
    }
    close(sv[0]); close(sv[1]);
    _exit((gok && spoof_blocked && sr_ok == 1 && recv_ok) ? 0 : 12);
  }
  if (cp > 0) {
    int st = 0;
    if (waitpid(cp, &st, 0) == cp && WIFEXITED(st) && WEXITSTATUS(st) == 0)
      c17_ok = 1;
  }
  verdict("C17", "SO_PEERCRED uid=1000 + SCM_CREDENTIALS anti-spoof", c17_ok,
          "ok=%d", c17_ok);

  /* C18: inotify_add_watch respects chroot jail (cannot probe/watch outside). */
  int c18_ok = 0;
  mkdir("/tmp/c2_injail", 0755);
  pid_t jp = fork();
  if (jp == 0) {
    uid_t u = geteuid();
    gid_t g = getegid();
    if (u != 0) {
      /* On unprivileged Linux 6.12, gain CAP_SYS_CHROOT via userns. */
      if (syscall(SYS_unshare, CLONE_NEWUSER) != 0) _exit(20);
      write_proc_str("/proc/self/setgroups", "deny");
      char mp[64];
      snprintf(mp, sizeof mp, "0 %u 1\n", (unsigned)u);
      write_proc_str("/proc/self/uid_map", mp);
      snprintf(mp, sizeof mp, "0 %u 1\n", (unsigned)g);
      write_proc_str("/proc/self/gid_map", mp);
    }
    if (chroot("/tmp/c2_injail") != 0 || chdir("/") != 0) _exit(21);
    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd < 0) _exit(22);
    errno = 0;
    int esc = inotify_add_watch(ifd, "/etc/resolv.conf", IN_ATTRIB);
    int esc_blocked = (esc < 0 && errno == ENOENT);
    int inside = inotify_add_watch(ifd, "/", IN_CREATE);
    int inside_ok = (inside >= 1);
    close(ifd);
    _exit((esc_blocked && inside_ok) ? 0 : 23);
  }
  if (jp > 0) {
    int st = 0;
    if (waitpid(jp, &st, 0) == jp && WIFEXITED(st) && WEXITSTATUS(st) == 0)
      c18_ok = 1;
  }
  rmdir("/tmp/c2_injail");
  verdict("C18", "inotify_add_watch chroot confinement", c18_ok, "ok=%d", c18_ok);

  /* C19: CLONE_NEWPID isolation for pidfd_open, /proc/<host_pid>, /proc/1/stat,
   * and waitid si_pid translation. */
  int c19_ok = 0;
  pid_t host_par = getpid();
  struct probe_clone_args nca;
  memset(&nca, 0, sizeof nca);
  nca.flags = CLONE_NEWUSER | CLONE_NEWPID;
  nca.exit_signal = SIGCHLD;
  long np = syscall(SYS_clone3, &nca, sizeof nca);
  if (np == 0) {
    if (getpid() != 1) _exit(30);
    /* Host parent PID MUST NOT be reachable via pidfd_open. */
    errno = 0;
    long hpf = syscall(SYS_pidfd_open, (long)host_par, 0L);
    int pfo_blocked = (hpf < 0 && errno == ESRCH);
    /* Grandchild in child pidns gets vpid=2; waitid reports si_pid == 2. */
    int wid_ok = 0;
    pid_t gc = fork();
    if (gc == 0) _exit(7);
    if (gc == 2) {
      siginfo_t si;
      memset(&si, 0, sizeof si);
      if (waitid(P_PID, (id_t)gc, &si, WEXITED) == 0 &&
          si.si_pid == 2 && si.si_status == 7)
        wid_ok = 1;
    }
    /* When /proc is PID-ns scoped (always true on HobbyOS), verify host PID
     * cannot be read via /proc/<host_pid>/{cmdline,exe} and /proc/1/stat is self. */
    int proc_ok = 1;
    char self_lnk[32] = {0};
    ssize_t sln = readlink("/proc/self", self_lnk, sizeof self_lnk - 1);
    if (sln == 1 && self_lnk[0] == '1') {
      char hp[64];
      snprintf(hp, sizeof hp, "/proc/%d/cmdline", (int)host_par);
      errno = 0;
      int hfd = open(hp, O_RDONLY);
      int cmd_blocked = (hfd < 0 && errno == ENOENT);
      if (hfd >= 0) close(hfd);
      snprintf(hp, sizeof hp, "/proc/%d/exe", (int)host_par);
      char exeb[64];
      errno = 0;
      ssize_t er = readlink(hp, exeb, sizeof exeb);
      int exe_blocked = (er < 0 && errno == ENOENT);
      char sbuf[512] = {0};
      int sn = read_all("/proc/1/stat", sbuf, sizeof sbuf);
      int stat1_ok = 0;
      if (sn > 0 && sbuf[0] == '1' && sbuf[1] == ' ') {
        char *rp = strrchr(sbuf, ')');
        if (rp && rp[1] == ' ' && rp[2] != '\0' && rp[3] == ' ' && rp[4] == '0' &&
            rp[5] == ' ')
          stat1_ok = 1; /* ppid == 0 for namespace PID 1 */
      }
      proc_ok = (cmd_blocked && exe_blocked && stat1_ok);
    }
    _exit((pfo_blocked && wid_ok && proc_ok) ? 0 : 31);
  }
  if (np > 0) {
    int st = 0;
    if (waitpid((pid_t)np, &st, 0) == (pid_t)np && WIFEXITED(st) &&
        WEXITSTATUS(st) == 0)
      c19_ok = 1;
  }
  verdict("C19", "CLONE_NEWPID isolation (pidfd_open, /proc, waitid)", c19_ok,
          "ok=%d", c19_ok);

  /* C20: readdir("/dev/fd") enumerates live open fds (not empty . / ..). */
  int c20_ok = 0;
  int pp[2] = {-1, -1};
  if (pipe(pp) == 0) {
    DIR *d = opendir("/dev/fd");
    if (d) {
      char s0[16], s1[16];
      snprintf(s0, sizeof s0, "%d", pp[0]);
      snprintf(s1, sizeof s1, "%d", pp[1]);
      int got0 = 0, got1 = 0;
      struct dirent *de;
      while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, s0) == 0) got0 = 1;
        if (strcmp(de->d_name, s1) == 0) got1 = 1;
      }
      closedir(d);
      c20_ok = (got0 && got1);
    }
    close(pp[0]); close(pp[1]);
  }
  verdict("C20", "readdir(/dev/fd) enumerates open fds", c20_ok, "ok=%d", c20_ok);

  /* C21: POSIX setsid() in forked child succeeds (Crashpad / daemon requirement)
   * and a second setsid() in the new session leader fails with -EPERM. */
  int c21_ok = 0;
  pid_t sp = fork();
  if (sp == 0) {
    pid_t me = getpid();
    pid_t s1 = setsid();
    pid_t s2 = setsid();
    int e2 = errno;
    int ok = (s1 == me && getsid(0) == me && getpgid(0) == me &&
              s2 == -1 && e2 == EPERM);
    _exit(ok ? 0 : 41);
  }
  if (sp > 0) {
    int st = 0;
    if (waitpid(sp, &st, 0) == sp && WIFEXITED(st) && WEXITSTATUS(st) == 0)
      c21_ok = 1;
  }
  verdict("C21", "fork()+setsid() succeeds; 2nd setsid EPERM", c21_ok,
          "ok=%d", c21_ok);
}

static int check_bound_sock_ops(const char *path) {
  unlink(path);
  int s1 = socket(AF_UNIX, SOCK_STREAM, 0);
  if (s1 < 0) return 0;
  struct sockaddr_un sa;
  memset(&sa, 0, sizeof sa);
  sa.sun_family = AF_UNIX;
  snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
  if (bind(s1, (struct sockaddr *)&sa, sizeof sa) != 0) {
    close(s1);
    return 0;
  }
  struct stat st;
  int ok = (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode));
  if (ok) ok = (chmod(path, 0777) == 0);
  if (ok) ok = (stat(path, &st) == 0 && S_ISSOCK(st.st_mode) &&
                (st.st_mode & 0777) == 0777);
  if (ok) {
    long fc2 = syscall(SYS_fchmodat2, (long)AT_FDCWD, path, 0660L, 0L);
    if (fc2 == 0) {
      ok = (stat(path, &st) == 0 && (st.st_mode & 0777) == 0660);
    } else {
      ok = 0;
    }
  }
  if (ok) ok = (chown(path, (uid_t)-1, (gid_t)-1) == 0);
  if (ok) ok = (access(path, F_OK) == 0);
  /* Unlink while s1 is still open must let s2 immediately re-bind same path. */
  if (ok) ok = (unlink(path) == 0);
  if (ok) {
    errno = 0;
    ok = (lstat(path, &st) < 0 && errno == ENOENT);
  }
  int s2 = socket(AF_UNIX, SOCK_STREAM, 0);
  if (s2 >= 0) {
    if (ok) ok = (bind(s2, (struct sockaddr *)&sa, sizeof sa) == 0);
    unlink(path);
    close(s2);
  } else {
    ok = 0;
  }
  close(s1);
  return ok;
}

static void test_run_tmpfs_sock_attrs_and_msg_trunc(void) {
  /* C22: /run tmpfs + AF_UNIX bound socket chmod/fchmodat2/chown/stat/unlink
   *      (on tmpfs /tmp, /run, and non-tmpfs rootfs when root) + async
   *      sync_file_range(SYNC_FILE_RANGE_WRITE). */
  int tmp_ok = check_bound_sock_ops("/tmp/c2_sock_tmp");
  int run_ok = 1;
  int ext_ok = 1;
  if (geteuid() == 0) {
    mkdir("/run/c2_dbus", 0755);
    run_ok = check_bound_sock_ops("/run/c2_dbus/system_bus_socket");
    rmdir("/run/c2_dbus");
    if (access("/", W_OK) == 0)
      ext_ok = check_bound_sock_ops("/c2_nontmpfs.sock");
  }
  int sfr_ok = 0;
  int sfd = open("/tmp/c2_sfr_w", O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (sfd >= 0) {
    if (write(sfd, "abc", 3) == 3 &&
        syscall(SYS_sync_file_range, sfd, 0L, 0L, 2L /* WRITE */) == 0)
      sfr_ok = 1;
    close(sfd);
    unlink("/tmp/c2_sfr_w");
  }
  verdict("C22", "AF_UNIX socket chmod/fchmodat2/stat/unlink (/run+ext) + async sfr",
          tmp_ok && run_ok && ext_ok && sfr_ok,
          "tmp=%d run=%d ext=%d sfr=%d", tmp_ok, run_ok, ext_ok, sfr_ok);

  /* C23: MSG_PEEK | MSG_TRUNC on AF_UNIX SOCK_DGRAM and AF_NETLINK (ip -br addr). */
  int dgram_ok = 0;
  int sv[2] = {-1, -1};
  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0) {
    const char *payload = "hello-trunc";
    if (send(sv[0], payload, 11, 0) == 11) {
      struct iovec ziov = {NULL, 0};
      struct msghdr zm;
      memset(&zm, 0, sizeof zm);
      zm.msg_iov = &ziov;
      zm.msg_iovlen = 1;
      ssize_t plen = recvmsg(sv[1], &zm, MSG_PEEK | MSG_TRUNC);
      char rbuf[32] = {0};
      struct iovec riov = {rbuf, sizeof rbuf};
      struct msghdr rm;
      memset(&rm, 0, sizeof rm);
      rm.msg_iov = &riov;
      rm.msg_iovlen = 1;
      ssize_t rlen = recvmsg(sv[1], &rm, 0);
      dgram_ok = (plen == 11 && (zm.msg_flags & MSG_TRUNC) != 0 &&
                  rlen == 11 && memcmp(rbuf, payload, 11) == 0);
    }
    close(sv[0]); close(sv[1]);
  }
  int nl_ok = 0;
  int nl = socket(AF_NETLINK, SOCK_RAW, 0);
  if (nl >= 0) {
    struct {
      uint16_t family;
      uint16_t pad;
      uint32_t pid;
      uint32_t groups;
    } nlsa;
    memset(&nlsa, 0, sizeof nlsa);
    nlsa.family = AF_NETLINK;
    if (bind(nl, (struct sockaddr *)&nlsa, sizeof nlsa) == 0) {
      /* RTM_GETADDR (22), NLM_F_REQUEST|NLM_F_DUMP (0x301), seq=1, ifaddrmsg(AF_UNSPEC) */
      uint8_t req[20];
      memset(req, 0, sizeof req);
      req[0] = 20; /* nlmsg_len */
      req[4] = 22; /* RTM_GETADDR */
      req[6] = 0x01; req[7] = 0x03; /* NLM_F_REQUEST | NLM_F_DUMP */
      req[8] = 1;  /* seq */
      if (send(nl, req, sizeof req, 0) == (ssize_t)sizeof req) {
        struct iovec ziov = {NULL, 0};
        struct msghdr zm;
        memset(&zm, 0, sizeof zm);
        zm.msg_iov = &ziov;
        zm.msg_iovlen = 1;
        ssize_t plen = recvmsg(nl, &zm, MSG_PEEK | MSG_TRUNC);
        if (plen > 16) {
          uint8_t *nb = (uint8_t *)malloc((size_t)plen);
          if (nb) {
            struct iovec riov = {nb, (size_t)plen};
            struct msghdr rm;
            memset(&rm, 0, sizeof rm);
            rm.msg_iov = &riov;
            rm.msg_iovlen = 1;
            ssize_t rlen = recvmsg(nl, &rm, 0);
            nl_ok = (rlen == plen);
            free(nb);
          }
        }
      }
    }
    close(nl);
  }
  verdict("C23", "MSG_PEEK|MSG_TRUNC on AF_UNIX DGRAM + AF_NETLINK (ip addr)",
          dgram_ok && nl_ok, "dgram=%d nl=%d", dgram_ok, nl_ok);

  /* C24: mlock/munlock + personality(0xFFFFFFFF) + SMP exit_group vs kill(SIGINT) race. */
  int ml_ok = 0;
  void *mp = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mp != MAP_FAILED) {
    memset(mp, 0x5a, 4096);
    int r1 = mlock(mp, 4096);
    int r2 = munlock(mp, 4096);
    errno = 0;
    int r3 = mlock((void *)(uintptr_t)0x10000ULL, 4096);
    int bad_ok = (r3 < 0 && errno == ENOMEM);
    munmap(mp, 4096);
    ml_ok = (r1 == 0 && r2 == 0 && bad_ok);
  }
  long per = syscall(SYS_personality, 0xFFFFFFFFUL);
  int per_ok = (per >= 0 && (per & 0xFFL) == 0);
  int race_ok = 1;
  for (int it = 0; it < 16; it++) {
    pid_t rc = fork();
    if (rc == 0) {
      _exit(0);
    }
    if (rc < 0) { race_ok = 0; break; }
    /* Race SIGINT directly against child's exit_group(0). */
    (void)kill(rc, SIGINT);
    int st = 0;
    if (waitpid(rc, &st, 0) != rc) { race_ok = 0; break; }
    if (!((WIFEXITED(st) && WEXITSTATUS(st) == 0) ||
          (WIFSIGNALED(st) && WTERMSIG(st) == SIGINT))) {
      race_ok = 0;
      break;
    }
  }
  verdict("C24", "mlock/munlock + personality + SMP exit/SIGINT race",
          ml_ok && per_ok && race_ok, "ml=%d per=%d race=%d", ml_ok, per_ok, race_ok);

  /* C25: Chrome runtime parity: /proc/self/fd/<N> O_RDONLY reopen on memfd +
   * tmpfs O_TMPFILE (F_GETFL == O_RDONLY), AF_UNIX recvmsg with >512B cmsg
   * capacity (Mojo ChannelPosix), and AF_INET MSG_PEEK + sendmsg/recvmsg. */
  int reopen_ok = 0;
  int mfd = (int)syscall(SYS_memfd_create, "c25_shm", MFD_CLOEXEC);
  if (mfd >= 0) {
    char pfd[64];
    snprintf(pfd, sizeof pfd, "/proc/self/fd/%d", mfd);
    int rfd = open(pfd, O_RDONLY | O_CLOEXEC);
    if (rfd >= 0) {
      int fl_rw = fcntl(mfd, F_GETFL);
      int fl_ro = fcntl(rfd, F_GETFL);
      const char *msg = "hello_shm";
      char rbuf[16] = {0};
      ssize_t nw = write(mfd, msg, 9);
      ssize_t nr = read(rfd, rbuf, 9);
      /* Negative security checks: RO-reopened memfd must refuse write/ftruncate/MAP_SHARED PROT_WRITE. */
      errno = 0;
      ssize_t bad_w = write(rfd, "X", 1);
      int w_denied = (bad_w == -1 && errno == EBADF);
      int t_denied = (ftruncate(rfd, 0) == -1);
      errno = 0;
      void *bad_m = mmap(NULL, 4096, PROT_WRITE, MAP_SHARED, rfd, 0);
      int m_denied = (bad_m == MAP_FAILED && errno == EACCES);
      if (bad_m != MAP_FAILED) munmap(bad_m, 4096);
      if ((fl_rw & O_ACCMODE) == O_RDWR && (fl_ro & O_ACCMODE) == O_RDONLY &&
          nw == 9 && nr == 9 && memcmp(rbuf, msg, 9) == 0 &&
          w_denied && t_denied && m_denied)
        reopen_ok = 1;
      close(rfd);
    }
    close(mfd);
  }
  int tshm_ok = 0;
  int tfd = open("/dev/shm", O_RDWR | O_TMPFILE | O_EXCL, 0600);
  if (tfd >= 0) {
    char pfd[64];
    snprintf(pfd, sizeof pfd, "/proc/self/fd/%d", tfd);
    int rfd = open(pfd, O_RDONLY | O_CLOEXEC);
    if (rfd >= 0) {
      int fl_rw = fcntl(tfd, F_GETFL);
      int fl_ro = fcntl(rfd, F_GETFL);
      errno = 0;
      int w_denied = (write(rfd, "X", 1) == -1 && errno == EBADF);
      int t_denied = (ftruncate(rfd, 0) == -1);
      if ((fl_rw & O_ACCMODE) == O_RDWR && (fl_ro & O_ACCMODE) == O_RDONLY &&
          w_denied && t_denied)
        tshm_ok = 1;
      close(rfd);
    }
    close(tfd);
  }
  /* Negative DAC escalation check (uid=1000): fchmod(0400) /dev/shm O_TMPFILE
     must refuse open("/proc/self/fd/<fd>", O_RDWR) with EACCES, AND POSIX
     close(0) + open("/dev/null", O_RDONLY) must return fd 0 (PulseAudio). */
  int dac_and_fd0_ok = 0;
  pid_t cp25 = fork();
  if (cp25 == 0) {
    int ok = 1;
    if (geteuid() == 0) {
      if (setgid(1000) != 0 || setuid(1000) != 0) ok = 0;
    }
    int tf2 = open("/dev/shm", O_RDWR | O_TMPFILE | O_EXCL, 0600);
    if (tf2 < 0) {
      ok = 0;
    } else {
      if (write(tf2, "DATA", 4) != 4 || fchmod(tf2, 0400) != 0) ok = 0;
      char p2[64];
      snprintf(p2, sizeof p2, "/proc/self/fd/%d", tf2);
      errno = 0;
      int bad_rw = open(p2, O_RDWR | O_CLOEXEC);
      if (bad_rw >= 0 || errno != EACCES) {
        if (bad_rw >= 0) close(bad_rw);
        ok = 0;
      }
      int good_ro = open(p2, O_RDONLY | O_CLOEXEC);
      if (good_ro < 0) ok = 0;
      else close(good_ro);
      close(tf2);
    }
    /* POSIX lowest-unused-fd: PulseAudio pa_nullify_stdfds() requires open->0 */
    close(0);
    int zfd = open("/dev/null", O_RDONLY);
    if (zfd != 0) ok = 0;
    if (zfd >= 0) close(zfd);
    _exit(ok ? 0 : 1);
  }
  if (cp25 > 0) {
    int st25 = 0;
    if (waitpid(cp25, &st25, 0) == cp25 && WIFEXITED(st25) && WEXITSTATUS(st25) == 0)
      dac_and_fd0_ok = 1;
  }
  int big_cmsg_ok = 0;
  int sv25[2] = {-1, -1};
  if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv25) == 0) {
    int pfd2[2] = {-1, -1};
    if (pipe(pfd2) == 0) {
      char sb = 'M';
      struct iovec si = {&sb, 1};
      union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } sc;
      memset(&sc, 0, sizeof sc);
      struct msghdr sm;
      memset(&sm, 0, sizeof sm);
      sm.msg_iov = &si; sm.msg_iovlen = 1;
      sm.msg_control = sc.buf; sm.msg_controllen = sizeof sc.buf;
      struct cmsghdr *cm = CMSG_FIRSTHDR(&sm);
      cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS;
      cm->cmsg_len = CMSG_LEN(sizeof(int));
      memcpy(CMSG_DATA(cm), &pfd2[0], sizeof(int));
      if (sendmsg(sv25[0], &sm, 0) == 1) {
        char rb = 0;
        struct iovec ri = {&rb, 1};
        /* Chrome Mojo passes CMSG_SPACE(128 * sizeof(int)) = 528+ bytes! */
        char big_ctl[640];
        memset(big_ctl, 0, sizeof big_ctl);
        struct msghdr rm;
        memset(&rm, 0, sizeof rm);
        rm.msg_iov = &ri; rm.msg_iovlen = 1;
        rm.msg_control = big_ctl; rm.msg_controllen = sizeof big_ctl;
        ssize_t rn = recvmsg(sv25[1], &rm, 0);
        struct cmsghdr *rcm = CMSG_FIRSTHDR(&rm);
        if (rn == 1 && rb == 'M' && rcm && rcm->cmsg_level == SOL_SOCKET &&
            rcm->cmsg_type == SCM_RIGHTS) {
          int gotfd = -1;
          memcpy(&gotfd, CMSG_DATA(rcm), sizeof(int));
          if (gotfd >= 0) {
            big_cmsg_ok = 1;
            close(gotfd);
          }
        }
      }
      close(pfd2[0]); close(pfd2[1]);
    }
    close(sv25[0]); close(sv25[1]);
  }
  int inet_ok = 0;
  int ls = socket(AF_INET, SOCK_STREAM, 0);
  if (ls >= 0) {
    int one = 1;
    (void)setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof sin);
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;
    socklen_t slen = sizeof sin;
    if (bind(ls, (struct sockaddr *)&sin, sizeof sin) == 0 &&
        listen(ls, 4) == 0 &&
        getsockname(ls, (struct sockaddr *)&sin, &slen) == 0) {
      int cs = socket(AF_INET, SOCK_STREAM, 0);
      if (cs >= 0 && connect(cs, (struct sockaddr *)&sin, sizeof sin) == 0) {
        int as = accept(ls, NULL, NULL);
        if (as >= 0) {
          char pc = 0;
          errno = 0;
          ssize_t p0 = recv(cs, &pc, 1, MSG_PEEK | MSG_DONTWAIT);
          int idle_ok = (p0 < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
          char sbuf[4] = {'T', 'C', 'P', '!'};
          struct iovec si = {sbuf, 4};
          struct msghdr sm;
          memset(&sm, 0, sizeof sm);
          sm.msg_iov = &si; sm.msg_iovlen = 1;
          ssize_t sw = sendmsg(as, &sm, 0);
          ssize_t p1 = recv(cs, &pc, 1, MSG_PEEK | MSG_DONTWAIT);
          char rbuf[8] = {0};
          struct iovec ri = {rbuf, 4};
          struct msghdr rm;
          memset(&rm, 0, sizeof rm);
          rm.msg_iov = &ri; rm.msg_iovlen = 1;
          ssize_t rr = recvmsg(cs, &rm, 0);
          if (idle_ok && sw == 4 && p1 == 1 && pc == 'T' && rr == 4 &&
              memcmp(rbuf, "TCP!", 4) == 0)
            inet_ok = 1;
          close(as);
        }
        close(cs);
      } else if (cs >= 0) {
        close(cs);
      }
    }
    close(ls);
  }
  verdict("C25", "Chrome /proc/self/fd O_RDONLY reopen + DAC/RO + fd0 reuse + >512B cmsg + AF_INET MSG_PEEK/sendmsg/recvmsg",
          reopen_ok && tshm_ok && dac_and_fd0_ok && big_cmsg_ok && inet_ok,
          "mfd=%d tshm=%d dac_fd0=%d cmsg=%d inet=%d",
          reopen_ok, tshm_ok, dac_and_fd0_ok, big_cmsg_ok, inet_ok);
}

/* ---- C26: CLONE_SETTLS on process clone/vfork/clone3 + creat(2) ---------- */
static uint64_t c26_child_tcb[32] __attribute__((aligned(64)));
static char c26_child_stack[16384] __attribute__((aligned(16)));

static uint64_t c26_read_tls_base(void) {
#if defined(__x86_64__)
  uint64_t v = 0;
  long rc;
  __asm__ volatile("syscall"
                   : "=a"(rc)
                   : "a"(158L /* SYS_arch_prctl */),
                     "D"(0x1003L /* ARCH_GET_FS */),
                     "S"(&v)
                   : "rcx", "r11", "memory");
  return rc == 0 ? v : 0;
#elif defined(__aarch64__)
  uint64_t v = 0;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v));
  return v;
#else
  return 0;
#endif
}

/* Raw SYS_clone matching Chromium's lss::sys_clone: child runs on its own
 * stack with TLS = child_tcb, records its live TLS base at tcb[6] (+0x30)
 * and the canary at +0x28 into tcb[7] (+0x38), and exits via SYS_exit_group
 * without touching libc/stack-protector epilogues. */
static long c26_raw_clone_vfork(unsigned long flags, void *child_stack_top,
                                unsigned long tls) {
#if defined(__x86_64__)
  long ret;
  unsigned long d_flags = flags;
  void *d_stk = child_stack_top;
  __asm__ volatile(
      "mov %[tls], %%r8\n\t"
      "xor %%r10d, %%r10d\n\t"
      "syscall\n\t"
      "test %%rax, %%rax\n\t"
      "jnz 1f\n\t"
      "mov %%fs:0x28, %%rax\n\t"
      "mov %%rax, %%fs:0x38\n\t"
      "sub $16, %%rsp\n\t"
      "mov $158, %%eax\n\t"
      "mov $0x1003, %%edi\n\t"
      "mov %%rsp, %%rsi\n\t"
      "syscall\n\t"
      "mov (%%rsp), %%rax\n\t"
      "mov %%rax, %%fs:0x30\n\t"
      "mov $231, %%eax\n\t"
      "xor %%edi, %%edi\n\t"
      "syscall\n\t"
      "1:\n\t"
      : "=a"(ret), "+D"(d_flags), "+S"(d_stk)
      : "a"(56L /* SYS_clone */), "d"(0L), [tls] "r"(tls)
      : "rcx", "r8", "r10", "r11", "memory");
  return ret;
#elif defined(__aarch64__)
  register long x8 __asm__("x8") = 220L; /* SYS_clone (CONFIG_CLONE_BACKWARDS) */
  register long x0 __asm__("x0") = (long)flags;
  register long x1 __asm__("x1") = (long)(uintptr_t)child_stack_top;
  register long x2 __asm__("x2") = 0L;
  register long x3 __asm__("x3") = (long)tls;
  register long x4 __asm__("x4") = 0L;
  __asm__ volatile(
      "svc #0\n\t"
      "cbnz x0, 1f\n\t"
      "mrs x9, tpidr_el0\n\t"
      "ldr x10, [x9, #0x28]\n\t"
      "str x9, [x9, #0x30]\n\t"
      "str x10, [x9, #0x38]\n\t"
      "mov x8, #94\n\t"
      "mov x0, #0\n\t"
      "svc #0\n\t"
      "1:\n\t"
      : "+r"(x0), "+r"(x8)
      : "r"(x1), "r"(x2), "r"(x3), "r"(x4)
      : "x9", "x10", "memory");
  return x0;
#else
  (void)flags; (void)child_stack_top; (void)tls;
  return -ENOSYS;
#endif
}

/* Raw SYS_clone3(CLONE_SETTLS): avoids libc syscall() stack-protector epilogue
 * comparing parent canary against the child's newly installed TLS canary. */
static long c26_raw_clone3_write_tls(struct probe_clone_args *ca, size_t sz,
                                     int pipe_wr_fd) {
#if defined(__x86_64__)
  long ret;
  struct probe_clone_args *d_ca = ca;
  size_t d_sz = sz;
  __asm__ volatile(
      "syscall\n\t"
      "test %%rax, %%rax\n\t"
      "jnz 1f\n\t"
      "sub $16, %%rsp\n\t"
      "mov $158, %%eax\n\t"
      "mov $0x1003, %%edi\n\t"
      "mov %%rsp, %%rsi\n\t"
      "syscall\n\t"
      "mov $1, %%eax\n\t"
      "mov %[wfd], %%rdi\n\t"
      "mov %%rsp, %%rsi\n\t"
      "mov $8, %%edx\n\t"
      "syscall\n\t"
      "mov $231, %%eax\n\t"
      "xor %%edi, %%edi\n\t"
      "syscall\n\t"
      "1:\n\t"
      : "=a"(ret), "+D"(d_ca), "+S"(d_sz)
      : "a"(435L /* SYS_clone3 */), [wfd] "r"((long)pipe_wr_fd)
      : "rcx", "rdx", "r11", "memory");
  return ret;
#elif defined(__aarch64__)
  register long x8 __asm__("x8") = 435L; /* SYS_clone3 */
  register long x0 __asm__("x0") = (long)(uintptr_t)ca;
  register long x1 __asm__("x1") = (long)sz;
  register long x9_wfd __asm__("x9") = (long)pipe_wr_fd;
  __asm__ volatile(
      "svc #0\n\t"
      "cbnz x0, 1f\n\t"
      "sub sp, sp, #16\n\t"
      "mrs x10, tpidr_el0\n\t"
      "str x10, [sp]\n\t"
      "mov x8, #64\n\t"
      "mov x0, x9\n\t"
      "mov x1, sp\n\t"
      "mov x2, #8\n\t"
      "svc #0\n\t"
      "mov x8, #94\n\t"
      "mov x0, #0\n\t"
      "svc #0\n\t"
      "1:\n\t"
      : "+r"(x0), "+r"(x1), "+r"(x8)
      : "r"(x9_wfd)
      : "x2", "x10", "memory");
  return x0;
#else
  (void)ca; (void)sz; (void)pipe_wr_fd;
  return -ENOSYS;
#endif
}

static void test_clone_settls_and_creat(void) {
  /* 1. Chromium Credentials::DropFileSystemAccess exact clone flags (0x84311):
   *    CLONE_VM | CLONE_FS | CLONE_VFORK | CLONE_SETTLS | SIGCHLD.
   *    Child gets its own TLS register without clobbering parent's TLS. */
  memset(c26_child_tcb, 0, sizeof c26_child_tcb);
  c26_child_tcb[0] = (uint64_t)(uintptr_t)&c26_child_tcb[0];
  c26_child_tcb[5] = 0xCAFEBABE12345678ULL; /* offset 0x28: x86_64 stack canary */

  uint64_t par_tls_before = c26_read_tls_base();
  unsigned long vflags = (unsigned long)(CLONE_VM | CLONE_FS | CLONE_VFORK |
                                         CLONE_SETTLS | SIGCHLD);
  long cpid = c26_raw_clone_vfork(vflags,
                                  c26_child_stack + sizeof(c26_child_stack),
                                  (unsigned long)(uintptr_t)c26_child_tcb);
  int st = 0;
  int vfork_ok = 0;
  if (cpid > 0 && waitpid((pid_t)cpid, &st, 0) == (pid_t)cpid &&
      WIFEXITED(st) && WEXITSTATUS(st) == 0) {
    uint64_t par_tls_after = c26_read_tls_base();
    uint64_t seen_tls = c26_child_tcb[6];
    uint64_t seen_can = c26_child_tcb[7];
    vfork_ok = (seen_tls == (uint64_t)(uintptr_t)c26_child_tcb &&
                seen_can == 0xCAFEBABE12345678ULL &&
                par_tls_after == par_tls_before &&
                par_tls_before != seen_tls);
  }

  /* 2. clone3(CLONE_SETTLS, exit_signal=SIGCHLD) COW fork also applies tls
   *    to child while keeping parent TLS untouched. */
  int c3_ok = 0;
  int pp[2] = {-1, -1};
  if (pipe(pp) == 0) {
    struct probe_clone_args ca;
    memset(&ca, 0, sizeof ca);
    ca.flags = CLONE_SETTLS;
    ca.exit_signal = SIGCHLD;
    ca.tls = (uint64_t)(uintptr_t)c26_child_tcb;
    long p3 = c26_raw_clone3_write_tls(&ca, sizeof ca, pp[1]);
    if (p3 > 0) {
      close(pp[1]);
      pp[1] = -1;
      uint64_t got = 0;
      ssize_t rn = read(pp[0], &got, sizeof got);
      int st3 = 0;
      int wr3 = (waitpid((pid_t)p3, &st3, 0) == (pid_t)p3 &&
                 WIFEXITED(st3) && WEXITSTATUS(st3) == 0);
      uint64_t par_tls_after3 = c26_read_tls_base();
      c3_ok = (rn == 8 && wr3 &&
               got == (uint64_t)(uintptr_t)c26_child_tcb &&
               par_tls_after3 == par_tls_before);
    }
    if (pp[0] >= 0) close(pp[0]);
    if (pp[1] >= 0) close(pp[1]);
  }

  /* 3. On x86_64, non-canonical CLONE_SETTLS must be rejected with EPERM. */
  int badtls_ok = 1;
#if defined(__x86_64__)
  {
    struct probe_clone_args ca;
    memset(&ca, 0, sizeof ca);
    ca.flags = CLONE_SETTLS;
    ca.exit_signal = SIGCHLD;
    ca.tls = 0x0000800000001000ULL;
    errno = 0;
    long br = syscall(SYS_clone3, &ca, sizeof ca);
    badtls_ok = (br == -1 && errno == EPERM);
  }
#endif

  /* 4. creat(2) works on both non-tmpfs/non-ext2 (/dev/null, x86_64 nr=85 ->
   *    l_tab_fd fallback) and tmpfs (/tmp, create + truncate). */
  int creat_dev_ok = 0, creat_tmp_ok = 0;
#ifdef SYS_creat
  int dn = (int)syscall(SYS_creat, "/dev/null", 0666);
#else
  int dn = creat("/dev/null", 0666);
#endif
  if (dn >= 0) {
    creat_dev_ok = (write(dn, "OK", 2) == 2);
    close(dn);
  }
  const char *ctmp = "/tmp/c26_creat_file";
  unlink(ctmp);
#ifdef SYS_creat
  int cf = (int)syscall(SYS_creat, ctmp, 0644);
#else
  int cf = creat(ctmp, 0644);
#endif
  if (cf >= 0) {
    int w1 = (write(cf, "HELLO", 5) == 5);
    close(cf);
#ifdef SYS_creat
    int cf2 = (int)syscall(SYS_creat, ctmp, 0644);
#else
    int cf2 = creat(ctmp, 0644);
#endif
    if (cf2 >= 0) {
      struct stat stc;
      if (w1 && fstat(cf2, &stc) == 0 && stc.st_size == 0)
        creat_tmp_ok = 1;
      close(cf2);
    }
    unlink(ctmp);
  }

  verdict("C26", "process clone/vfork/clone3 CLONE_SETTLS + creat(2) fallback",
          vfork_ok && c3_ok && badtls_ok && creat_dev_ok && creat_tmp_ok,
          "vfork=%d c3=%d badtls=%d cdev=%d ctmp=%d",
          vfork_ok, c3_ok, badtls_ok, creat_dev_ok, creat_tmp_ok);
}

/* ---- C27: SMP madvise(MADV_DONTNEED) + vm_region churn stress (#99) ------ */
static volatile int c27_stop;
static volatile int c27_madv_errs;
static volatile int c27_zero_errs;
static volatile int c27_churn_errs;
static volatile int c27_madv_ops;

static void *c27_churn_thread(void *arg) {
  (void)arg;
  void *slots[32];
  memset(slots, 0, sizeof slots);
  for (int it = 0; it < 120 && !__atomic_load_n(&c27_stop, __ATOMIC_ACQUIRE); it++) {
    for (int i = 0; i < 32; i++) {
      if (slots[i]) {
        if (munmap(slots[i], 4096) != 0)
          __atomic_fetch_add(&c27_churn_errs, 1, __ATOMIC_RELAXED);
        slots[i] = NULL;
      }
      void *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (p == MAP_FAILED) {
        __atomic_fetch_add(&c27_churn_errs, 1, __ATOMIC_RELAXED);
        continue;
      }
      ((volatile char *)p)[0] = 1;
      /* Split the 2-page region with mprotect + shrink via munmap to maximize
         as->regions[] growth, shifting, and reallocation under vm_lock. */
      (void)mprotect((char *)p + 4096, 4096, PROT_READ);
      if (munmap((char *)p + 4096, 4096) != 0)
        __atomic_fetch_add(&c27_churn_errs, 1, __ATOMIC_RELAXED);
      slots[i] = p;
    }
    if ((it & 15) == 0) {
      int mfd = open("/proc/self/maps", O_RDONLY);
      if (mfd >= 0) {
        char mbuf[512];
        (void)read(mfd, mbuf, sizeof mbuf);
        close(mfd);
      }
    }
  }
  for (int i = 0; i < 32; i++) {
    if (slots[i]) munmap(slots[i], 4096);
  }
  return NULL;
}

static void *c27_madv_thread(void *arg) {
  (void)arg;
  const size_t sz = 0x10000; /* 64 KiB: exact PartitionAlloc superpage chunk */
  char *p = mmap(NULL, sz, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) {
    __atomic_fetch_add(&c27_madv_errs, 1, __ATOMIC_RELAXED);
    return NULL;
  }
  unsigned char vec[16];
  for (int it = 0; it < 350; it++) {
    p[0] = (char)(0x40 + (it & 0x3F));
    p[sz - 4096] = (char)(0x80 + (it & 0x3F));
    if (madvise(p, sz, MADV_DONTNEED) != 0)
      __atomic_fetch_add(&c27_madv_errs, 1, __ATOMIC_RELAXED);
    if (p[0] != 0 || p[sz - 4096] != 0)
      __atomic_fetch_add(&c27_zero_errs, 1, __ATOMIC_RELAXED);
    if ((it & 7) == 0) {
      if (mincore(p, sz, vec) != 0)
        __atomic_fetch_add(&c27_madv_errs, 1, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&c27_madv_ops, 1, __ATOMIC_RELAXED);
  }
  munmap(p, sz);
  return NULL;
}

static void test_smp_madvise_region_churn(void) {
  /* 1. Linux madvise(MADV_DONTNEED) hole semantics: ENOMEM + zap mapped parts. */
  int hole_ok = 0;
  char *b = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (b != MAP_FAILED) {
    b[0] = 0x5A;
    b[8192] = (char)0xA5;
    if (munmap(b + 4096, 4096) == 0) {
      errno = 0;
      int r1 = madvise(b + 4096, 4096, MADV_DONTNEED);
      int e1 = errno;
      errno = 0;
      int r2 = madvise(b, 3 * 4096, MADV_DONTNEED);
      int e2 = errno;
      if (r1 == -1 && e1 == ENOMEM && r2 == -1 && e2 == ENOMEM &&
          b[0] == 0 && b[8192] == 0)
        hole_ok = 1;
    }
    munmap(b, 3 * 4096);
  }

  /* 2. Contiguous multi-VMA MADV_DONTNEED succeeds (rc=0) and zaps all VMAs. */
  int multi_ok = 0;
  char *m = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (m != MAP_FAILED) {
    if (mprotect(m + 4096, 4096, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
      m[0] = 0x11;
      m[4096] = 0x22;
      m[0xF000] = 0x33;
      if (madvise(m, 0x10000, MADV_DONTNEED) == 0 &&
          m[0] == 0 && m[4096] == 0 && m[0xF000] == 0)
        multi_ok = 1;
    }
    munmap(m, 0x10000);
  }

  /* 3. SMP stress: 4 mmap/mprotect/munmap churners vs 4 PartitionAlloc madvise
   *    workers + /proc/self/maps readers (reproduces Chrome #99 PA_CHECK). */
  c27_stop = 0;
  c27_madv_errs = 0;
  c27_zero_errs = 0;
  c27_churn_errs = 0;
  c27_madv_ops = 0;
  pthread_t ch[4], mv[4];
  int ch_up = 0, mv_up = 0;
  for (int i = 0; i < 4; i++)
    if (pthread_create(&ch[ch_up], NULL, c27_churn_thread, NULL) == 0) ch_up++;
  for (int i = 0; i < 4; i++)
    if (pthread_create(&mv[mv_up], NULL, c27_madv_thread, NULL) == 0) mv_up++;
  for (int i = 0; i < mv_up; i++) pthread_join(mv[i], NULL);
  __atomic_store_n(&c27_stop, 1, __ATOMIC_RELEASE);
  for (int i = 0; i < ch_up; i++) pthread_join(ch[i], NULL);

  int smp_ok = (ch_up == 4 && mv_up == 4 && c27_madv_ops == 4 * 350 &&
                c27_madv_errs == 0 && c27_zero_errs == 0 && c27_churn_errs == 0);
  verdict("C27", "SMP madvise(MADV_DONTNEED)/mincore/maps vs mmap/munmap churn (#99)",
          hole_ok && multi_ok && smp_ok,
          "hole=%d multi=%d ops=%d merr=%d zerr=%d cerr=%d",
          hole_ok, multi_ok, c27_madv_ops, c27_madv_errs, c27_zero_errs,
          c27_churn_errs);
}

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  test_epoll_et_oneshot_rdhup();
  test_inotify();
  test_af_unix_ipc();
  test_madv_wipeonfork();
  test_shared_futex();
  test_getrandom_flags();
  test_clone3_pidfd_waitid();
  test_faccessat2_fstatfs();
  test_mmsg_and_file_copy();
  test_virtual_files();
  test_scale_stress();
  test_security_and_devfd();
  test_run_tmpfs_sock_attrs_and_msg_trunc();
  test_clone_settls_and_creat();
  test_smp_madvise_region_churn();
  row("done rc=%d", fails);
  return fails ? 1 : 0;
}
