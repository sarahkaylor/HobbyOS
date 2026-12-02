/*
 * src/user/linux_probe_sandbox.c — Live T3 Linux differential & negative
 * security probe for Gate C6 (Multi-Layer Chrome Security Sandbox).
 *
 * Pure Linux userspace C (includes NO HobbyOS headers): compiles unchanged on
 * real Linux (gcc or musl-gcc) AND runs as a static-PIE probe on HobbyOS!
 *
 * Verifies every Gate C6 requirement including NEGATIVE security checks:
 *   S1  Credentials + Capabilities + Negative escalation (-EPERM) + DAC (-EACCES)
 *   S2  no_new_privs irreversibility + fork inheritance + /proc/self/status
 *   S3  User namespace (CLONE_NEWUSER) + setgroups("deny") + uid_map/gid_map +
 *       write-once (-EPERM) + Chrome prctl probes (CAPBSET_READ 0..48,
 *       PR_SET_PTRACER, PR_GET/SET_SPECULATION_CTRL)
 *   S4  PID namespace (CLONE_NEWPID): child PID==1, PPID==0, cross-ns kill
 *       fails -ESRCH, PID 1 exit cascades SIGKILL to namespace children
 *   S5  Network namespace (CLONE_NEWNET): external connect -> -ENETUNREACH,
 *       same-ns loopback works
 *   S6  Chroot confinement: Chrome chroot("/proc/self/fdinfo/") + chdir("/") +
 *       getcwd() == "/" + open("/etc/passwd") -> -ENOENT + open("../../etc/passwd")
 *       -> -ENOENT + unprivileged chroot -> -EPERM
 *   S7  Seccomp-BPF Chrome probe sequence (NULL -> -EFAULT, TSYNC, SPEC_ALLOW),
 *       RET_ERRNO blocks syscall without side effect, RET_TRAP delivers SIGSYS
 *       with exact siginfo_t (_sigsys) and ucontext REG_RAX rewrite via
 *       rt_sigreturn, RET_KILL_PROCESS terminates with WTERMSIG == SIGSYS,
 *       SECCOMP_MODE_STRICT kills disallowed syscall with SIGKILL!
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

/* Self-contained Linux UAPI definitions (musl-gcc sysroot omits linux headers). */
#ifndef AUDIT_ARCH_X86_64
#define AUDIT_ARCH_X86_64 0xC000003EU
#endif
#ifndef AUDIT_ARCH_AARCH64
#define AUDIT_ARCH_AARCH64 0xC00000B7U
#endif
#ifndef SECCOMP_MODE_STRICT
#define SECCOMP_MODE_STRICT 1
#endif
#ifndef SECCOMP_MODE_FILTER
#define SECCOMP_MODE_FILTER 2
#endif
#ifndef SECCOMP_SET_MODE_STRICT
#define SECCOMP_SET_MODE_STRICT 0
#endif
#ifndef SECCOMP_SET_MODE_FILTER
#define SECCOMP_SET_MODE_FILTER 1
#endif
#ifndef SECCOMP_FILTER_FLAG_TSYNC
#define SECCOMP_FILTER_FLAG_TSYNC (1UL << 0)
#endif
#ifndef SECCOMP_FILTER_FLAG_SPEC_ALLOW
#define SECCOMP_FILTER_FLAG_SPEC_ALLOW (1UL << 2)
#endif
#ifndef SECCOMP_RET_KILL_PROCESS
#define SECCOMP_RET_KILL_PROCESS 0x80000000U
#endif
#ifndef SECCOMP_RET_TRAP
#define SECCOMP_RET_TRAP 0x00030000U
#endif
#ifndef SECCOMP_RET_ERRNO
#define SECCOMP_RET_ERRNO 0x00050000U
#endif
#ifndef SECCOMP_RET_ALLOW
#define SECCOMP_RET_ALLOW 0x7fff0000U
#endif
#ifndef BPF_LD
#define BPF_LD   0x00
#define BPF_JMP  0x05
#define BPF_RET  0x06
#define BPF_W    0x00
#define BPF_ABS  0x20
#define BPF_JEQ  0x10
#define BPF_K    0x00
#define BPF_STMT(code, k) { (unsigned short)(code), 0, 0, (unsigned int)(k) }
#define BPF_JUMP(code, k, jt, jf) { (unsigned short)(code), (unsigned char)(jt), (unsigned char)(jf), (unsigned int)(k) }
#endif
struct sb_sock_filter {
  uint16_t code;
  uint8_t jt;
  uint8_t jf;
  uint32_t k;
};
struct sb_sock_fprog {
  uint16_t len;
  struct sb_sock_filter *filter;
};
struct sb_seccomp_data {
  int32_t nr;
  uint32_t arch;
  uint64_t instruction_pointer;
  uint64_t args[6];
};
#ifndef CLONE_NEWUSER
#define CLONE_NEWUSER 0x10000000
#endif
#ifndef CLONE_NEWPID
#define CLONE_NEWPID  0x20000000
#endif
#ifndef CLONE_NEWNET
#define CLONE_NEWNET  0x40000000
#endif
#ifndef PR_SET_SECCOMP
#define PR_SET_SECCOMP 22
#endif
#ifndef PR_GET_SECCOMP
#define PR_GET_SECCOMP 21
#endif

#ifndef PR_SET_NO_NEW_PRIVS
#define PR_SET_NO_NEW_PRIVS 38
#endif
#ifndef PR_GET_NO_NEW_PRIVS
#define PR_GET_NO_NEW_PRIVS 39
#endif
#ifndef PR_CAPBSET_READ
#define PR_CAPBSET_READ 23
#endif
#ifndef PR_SET_KEEPCAPS
#define PR_SET_KEEPCAPS 8
#endif
#ifndef PR_GET_KEEPCAPS
#define PR_GET_KEEPCAPS 7
#endif
#ifndef PR_SET_PTRACER
#define PR_SET_PTRACER 0x59616d61
#endif
#ifndef PR_GET_SPECULATION_CTRL
#define PR_GET_SPECULATION_CTRL 52
#endif
#ifndef PR_SET_SPECULATION_CTRL
#define PR_SET_SPECULATION_CTRL 53
#endif
#ifndef SECCOMP_FILTER_FLAG_SPEC_ALLOW
#define SECCOMP_FILTER_FLAG_SPEC_ALLOW (1UL << 2)
#endif
#ifndef SECCOMP_RET_KILL_PROCESS
#define SECCOMP_RET_KILL_PROCESS 0x80000000U
#endif
#ifndef SYS_SECCOMP
#define SYS_SECCOMP 1
#endif
#ifndef SYS_seccomp
#define SYS_seccomp 317
#endif

static int g_pass = 0;
static int g_fail = 0;

static void check(int cond, const char *name) {
  if (cond) {
    g_pass++;
    printf("[LP] PASS %s\n", name);
  } else {
    g_fail++;
    printf("[LP] FAIL %s (errno=%d)\n", name, errno);
  }
  fflush(stdout);
}

static int write_all(const char *path, const char *s) {
  int fd = open(path, O_WRONLY);
  if (fd < 0) return -errno;
  ssize_t w = write(fd, s, strlen(s));
  int e = (w < 0) ? -errno : 0;
  close(fd);
  return e;
}

static int read_file_str(const char *path, char *buf, size_t cap) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -errno;
  size_t off = 0;
  while (off + 1 < cap) {
    ssize_t r = read(fd, buf + off, cap - 1 - off);
    if (r <= 0) break;
    off += (size_t)r;
  }
  buf[off] = '\0';
  close(fd);
  return (int)off;
}

/* ---- S1 & S2: Credentials, DAC, no_new_privs, /proc/self/status --------- */

static void test_s1_s2_cred_and_status(void) {
  /* Check Chrome prctl surface */
  int cb0 = prctl(PR_CAPBSET_READ, 0, 0, 0, 0);
  check(cb0 == 0 || cb0 == 1, "S1 prctl(PR_CAPBSET_READ, 0) valid");
  errno = 0;
  int cb48 = prctl(PR_CAPBSET_READ, 48, 0, 0, 0);
  check(cb48 == -1 && errno == EINVAL, "S1 prctl(PR_CAPBSET_READ, 48) -> EINVAL");
  check(prctl(PR_SET_PTRACER, (unsigned long)-1, 0, 0, 0) == 0 || errno == EINVAL,
        "S1 prctl(PR_SET_PTRACER, ANY) accepted");
  int sp = prctl(PR_GET_SPECULATION_CTRL, 0, 0, 0, 0);
  check(sp >= 0 || errno == ENODEV, "S1 prctl(PR_GET_SPECULATION_CTRL) valid");

  /* Check /proc/self/status contains sandbox fields */
  char sbuf[4096];
  int slen = read_file_str("/proc/self/status", sbuf, sizeof(sbuf));
  check(slen > 0 && strstr(sbuf, "Uid:") && strstr(sbuf, "Gid:") &&
            strstr(sbuf, "CapEff:") && strstr(sbuf, "NoNewPrivs:") &&
            strstr(sbuf, "Seccomp:") && strstr(sbuf, "NSpid:"),
        "S2 /proc/self/status has Uid/Gid/CapEff/NoNewPrivs/Seccomp/NSpid");

  /* Child tests: privilege drop, negative escalation, DAC 0600 denial, NNP */
  pid_t pid = fork();
  if (pid == 0) {
    int ok = 1;
    if (geteuid() == 0) {
      /* Create root-only 0600 file in /tmp before dropping privs */
      int fd = open("/tmp/sb_root_secret", O_CREAT | O_TRUNC | O_RDWR, 0600);
      if (fd >= 0) {
        (void)write(fd, "TOPSECRET", 9);
        close(fd);
      }
      if (setresgid(1000, 1000, 1000) != 0) ok = 0;
      if (setresuid(1000, 1000, 1000) != 0) ok = 0;
      if (getuid() != 1000 || geteuid() != 1000) ok = 0;
      if (getgid() != 1000 || getegid() != 1000) ok = 0;

      /* NEGATIVE: uid=1000 MUST NOT re-escalate to uid 0 */
      errno = 0;
      if (!(setuid(0) == -1 && errno == EPERM)) ok = 0;
      errno = 0;
      if (!(setresuid(0, 0, 0) == -1 && errno == EPERM)) ok = 0;

      /* NEGATIVE: uid=1000 MUST NOT open 0600 root:root file */
      errno = 0;
      int sfd = open("/tmp/sb_root_secret", O_RDONLY);
      if (sfd >= 0) {
        close(sfd);
        ok = 0;
      } else if (errno != EACCES) {
        ok = 0;
      }

      /* NEGATIVE: uid=1000 without CAP_SYS_CHROOT cannot chroot */
      errno = 0;
      if (!(chroot("/tmp") == -1 && errno == EPERM)) ok = 0;
    }

    /* no_new_privs irreversibility + inheritance */
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) ok = 0;
    if (prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1) ok = 0;
    errno = 0;
    if (!(prctl(PR_SET_NO_NEW_PRIVS, 0, 0, 0, 0) == -1 && errno == EINVAL))
      ok = 0;

    char st2[4096];
    if (read_file_str("/proc/self/status", st2, sizeof(st2)) <= 0 ||
        !strstr(st2, "NoNewPrivs:\t1"))
      ok = 0;

    pid_t gc = fork();
    if (gc == 0) {
      int gok = (prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1);
      _exit(gok ? 0 : 1);
    }
    int gst = 0;
    if (gc < 0 || waitpid(gc, &gst, 0) != gc || !WIFEXITED(gst) ||
        WEXITSTATUS(gst) != 0)
      ok = 0;
    _exit(ok ? 0 : 1);
  }
  int st = 0;
  check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0,
        "S1/S2 drop uid=1000, block setuid(0), block 0600 root file, block unpriv chroot, NNP");
  unlink("/tmp/sb_root_secret");
}

/* ---- S3: User Namespace (unshare(CLONE_NEWUSER) + uid_map/gid_map) ------ */

static void test_s3_userns(void) {
  char uval[32];
  int r = read_file_str("/proc/sys/kernel/unprivileged_userns_clone", uval,
                        sizeof(uval));
  check(r > 0 || errno == ENOENT, "S3 /proc/sys/kernel/unprivileged_userns_clone readable");

  pid_t pid = fork();
  if (pid == 0) {
    int ok = 1;
    uint32_t orig_uid = (uint32_t)geteuid();
    uint32_t orig_gid = (uint32_t)getegid();
    if (unshare(CLONE_NEWUSER) != 0) _exit(2);

    /* CVE-2014-8989: setgroups("deny") then gid_map & uid_map */
    if (write_all("/proc/self/setgroups", "deny\n") != 0) ok = 0;
    char line[64];
    snprintf(line, sizeof(line), "0 %u 1\n", orig_uid);
    if (write_all("/proc/self/uid_map", line) != 0) ok = 0;
    snprintf(line, sizeof(line), "0 %u 1\n", orig_gid);
    if (write_all("/proc/self/gid_map", line) != 0) ok = 0;

    if (geteuid() != 0 || getegid() != 0) ok = 0;

    /* NEGATIVE: write-once enforcement on uid_map */
    if (write_all("/proc/self/uid_map", line) != -EPERM) ok = 0;

    _exit(ok ? 0 : 1);
  }
  int st = 0;
  check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0,
        "S3 unshare(CLONE_NEWUSER) + setgroups(deny) + uid_map/gid_map + write-once");

  /* S3 NEGATIVE: userns CAP_SYS_RESOURCE MUST NOT raise host hard rlim_max */
  pid = fork();
  if (pid == 0) {
    int ok = 1;
    if (geteuid() == 0) {
      if (setresgid(1000, 1000, 1000) != 0) ok = 0;
      if (setresuid(1000, 1000, 1000) != 0) ok = 0;
    }
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) ok = 0;
    if (rl.rlim_max >= 128) {
      rl.rlim_cur = 64;
      rl.rlim_max = 64;
      if (setrlimit(RLIMIT_NOFILE, &rl) != 0) ok = 0;
      if (unshare(CLONE_NEWUSER) != 0) _exit(2);
      rl.rlim_cur = 64;
      rl.rlim_max = 128;
      errno = 0;
      if (!(setrlimit(RLIMIT_NOFILE, &rl) == -1 && errno == EPERM)) ok = 0;
    }
    _exit(ok ? 0 : 1);
  }
  st = 0;
  check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0,
        "S3 NEG: userns CAP_SYS_RESOURCE cannot raise host hard RLIMIT_NOFILE");

  /* S3 NEGATIVE: unrelated sibling userns MUST NOT write /proc/<victim>/setgroups or uid_map */
  {
    int v_ready[2] = {-1, -1}, v_go[2] = {-1, -1};
    if (pipe(v_ready) == 0 && pipe(v_go) == 0) {
      pid_t vpid = fork();
      if (vpid == 0) {
        close(v_ready[0]);
        close(v_go[1]);
        char ch = (unshare(CLONE_NEWUSER) == 0) ? 'R' : 'F';
        (void)write(v_ready[1], &ch, 1);
        close(v_ready[1]);
        char d = 0;
        (void)read(v_go[0], &d, 1);
        close(v_go[0]);
        _exit(0);
      }
      close(v_ready[1]);
      close(v_go[0]);
      char rch = 0;
      int vr = (vpid > 0 && read(v_ready[0], &rch, 1) == 1 && rch == 'R');
      close(v_ready[0]);

      int atk_ok = 0;
      if (vr) {
        pid_t apid = fork();
        if (apid == 0) {
          close(v_go[1]);
          int ok = 1;
          /* Enter a SEPARATE userns (full caps in attacker ns, NOT victim ns) */
          if (unshare(CLONE_NEWUSER) != 0) _exit(2);
          char pbuf[64];
          snprintf(pbuf, sizeof(pbuf), "/proc/%d/setgroups", (int)vpid);
          int w1 = write_all(pbuf, "deny\n");
          if (w1 != -EPERM && w1 != -EACCES) ok = 0;
          snprintf(pbuf, sizeof(pbuf), "/proc/%d/uid_map", (int)vpid);
          char uline[64];
          snprintf(uline, sizeof(uline), "0 %u 1\n", (uint32_t)geteuid());
          int w2 = write_all(pbuf, uline);
          if (w2 != -EPERM && w2 != -EACCES) ok = 0;
          _exit(ok ? 0 : 1);
        }
        int ast = 0;
        atk_ok = (apid > 0 && waitpid(apid, &ast, 0) == apid &&
                  WIFEXITED(ast) && WEXITSTATUS(ast) == 0);
      }
      (void)write(v_go[1], "X", 1);
      close(v_go[1]);
      if (vpid > 0) (void)waitpid(vpid, NULL, 0);
      check(atk_ok,
            "S3 NEG: unrelated userns cannot write /proc/<victim>/{setgroups,uid_map}");
    } else {
      check(0, "S3 NEG: cross-proc procfs tamper setup");
    }
  }
}

/* ---- S4 & S5 & S6: CLONE_NEWUSER|CLONE_NEWPID|CLONE_NEWNET + Chrome chroot */

struct layer1_arg {
  uint32_t orig_uid;
  uint32_t orig_gid;
  pid_t parent_host_pid;
  int ready_rd;
  int ready_wr;
  int cascade_wr;
  char host_abs_name[64];
};

static int layer1_child_fn(void *arg) {
  const struct layer1_arg *la = (const struct layer1_arg *)arg;
  int ok = 1;

  /* PID namespace: first child MUST be PID 1 with PPID 0 */
  if (getpid() != 1) ok = 0;
  if (getppid() != 0) ok = 0;

  /* S4 NEGATIVE: cross-ns kill(parent_host_pid, 0) MUST fail with -ESRCH */
  if (la->parent_host_pid > 1) {
    errno = 0;
    if (!(kill(la->parent_host_pid, 0) == -1 && errno == ESRCH)) ok = 0;
  }

  /* Map self to 0 inside userns (works both as root and as uid=1000!) */
  char line[64];
  (void)write_all("/proc/self/setgroups", "deny\n");
  snprintf(line, sizeof(line), "0 %u 1\n", la->orig_uid);
  (void)write_all("/proc/self/uid_map", line);
  snprintf(line, sizeof(line), "0 %u 1\n", la->orig_gid);
  (void)write_all("/proc/self/gid_map", line);

  /* S4: legacy fork(57) inside child PID ns MUST return vpid 2, and when PID 1
     exits below, the sleeping grandchild MUST be killed by SIGKILL cascade! */
#ifdef SYS_fork
  long gc = syscall(SYS_fork);
#else
  long gc = (long)fork();
#endif
  if (gc == 0) {
    close(la->ready_rd);
    char tag = (getpid() == 2 && getppid() == 1) ? 'G' : 'B';
    (void)write(la->ready_wr, &tag, 1);
    close(la->ready_wr);
    /* Hold la->cascade_wr open while sleeping; PID 1 exit MUST SIGKILL us! */
    for (;;) {
      struct timespec ts = {0, 50000000};
      nanosleep(&ts, NULL);
    }
    _exit(0);
  }
  close(la->ready_wr);
  close(la->cascade_wr);
  if (gc != 2) {
    ok = 0;
  } else {
    char tag = 0;
    if (read(la->ready_rd, &tag, 1) != 1 || tag != 'G') ok = 0;
  }
  close(la->ready_rd);

  /* S5 NEGATIVE: external network connect inside isolated netns -> ENETUNREACH */
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  if (s < 0) {
    ok = 0;
  } else {
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    dst.sin_addr.s_addr = htonl(0x08080808u); /* 8.8.8.8 */
    errno = 0;
    int cr = connect(s, (struct sockaddr *)&dst, sizeof(dst));
    if (cr == 0) {
      /* UDP connect might defer error to sendto on some stacks */
      errno = 0;
      ssize_t sr = send(s, "x", 1, 0);
      if (!(sr == -1 && (errno == ENETUNREACH || errno == EHOSTUNREACH)))
        ok = 0;
    } else if (errno != ENETUNREACH && errno != EHOSTUNREACH) {
      ok = 0;
    }
    close(s);
  }

  /* S5 NEGATIVE: CLONE_NEWNET isolates abstract AF_UNIX sockets from host! */
  {
    int ucli = socket(AF_UNIX, SOCK_STREAM, 0);
    if (ucli < 0) {
      ok = 0;
    } else {
      struct sockaddr_un ua;
      memset(&ua, 0, sizeof(ua));
      ua.sun_family = AF_UNIX;
      size_t nlen = strlen(la->host_abs_name);
      ua.sun_path[0] = '\0';
      memcpy(ua.sun_path + 1, la->host_abs_name, nlen);
      socklen_t ulen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);
      errno = 0;
      if (connect(ucli, (struct sockaddr *)&ua, ulen) == 0) ok = 0;
      close(ucli);
    }
    /* Same-netns abstract AF_UNIX bind + getsockname + connect MUST still work */
    int lsrv = socket(AF_UNIX, SOCK_STREAM, 0);
    int lcli = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lsrv < 0 || lcli < 0) {
      ok = 0;
    } else {
      struct sockaddr_un la_un;
      memset(&la_un, 0, sizeof(la_un));
      la_un.sun_family = AF_UNIX;
      const char *lname = "hobbyos_sb_ns_local";
      size_t ln = strlen(lname);
      la_un.sun_path[0] = '\0';
      memcpy(la_un.sun_path + 1, lname, ln);
      socklen_t llen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + ln);
      if (bind(lsrv, (struct sockaddr *)&la_un, llen) != 0 ||
          listen(lsrv, 2) != 0) {
        ok = 0;
      } else {
        struct sockaddr_un chk;
        socklen_t clen = sizeof(chk);
        memset(&chk, 0, sizeof(chk));
        if (getsockname(lsrv, (struct sockaddr *)&chk, &clen) != 0 ||
            clen != llen || chk.sun_path[0] != '\0' ||
            memcmp(chk.sun_path + 1, lname, ln) != 0) {
          ok = 0;
        }
        if (connect(lcli, (struct sockaddr *)&la_un, llen) != 0) ok = 0;
      }
      close(lcli);
      close(lsrv);
    }
  }

  /* S6: Chrome's EXACT measured chroot("/proc/self/fdinfo/") + chdir("/") */
  if (chroot("/proc/self/fdinfo/") != 0) ok = 0;
  if (chdir("/") != 0) ok = 0;
  char cwd[128];
  if (!getcwd(cwd, sizeof(cwd)) || strcmp(cwd, "/") != 0) ok = 0;

  /* S6 NEGATIVE: escape attempts outside chroot MUST fail with ENOENT! */
  errno = 0;
  int e1 = open("/etc/passwd", O_RDONLY);
  if (e1 >= 0) {
    close(e1);
    ok = 0;
  } else if (errno != ENOENT) {
    ok = 0;
  }
  errno = 0;
  int e2 = open("../../../../../../etc/passwd", O_RDONLY);
  if (e2 >= 0) {
    close(e2);
    ok = 0;
  } else if (errno != ENOENT) {
    ok = 0;
  }
  errno = 0;
  int e3 = open("/proc/self/status", O_RDONLY);
  if (e3 >= 0) {
    close(e3);
    ok = 0;
  } else if (errno != ENOENT) {
    ok = 0;
  }

  _exit(ok ? 0 : 1);
}

static void test_s4_s5_s6_layer1_clone_and_chroot(void) {
  static char child_stack[65536];
  int ready_p[2] = {-1, -1};
  int cascade_p[2] = {-1, -1};
  if (pipe(ready_p) != 0 || pipe(cascade_p) != 0) {
    check(0, "S4/S5/S6 setup pipes");
    return;
  }

  /* Bind a host abstract AF_UNIX socket to prove CLONE_NEWNET isolates it. */
  int abs_srv = socket(AF_UNIX, SOCK_STREAM, 0);
  struct layer1_arg la;
  memset(&la, 0, sizeof(la));
  la.orig_uid = (uint32_t)geteuid();
  la.orig_gid = (uint32_t)getegid();
  la.parent_host_pid = getpid();
  la.ready_rd = ready_p[0];
  la.ready_wr = ready_p[1];
  la.cascade_wr = cascade_p[1];
  snprintf(la.host_abs_name, sizeof(la.host_abs_name), "hobbyos_sb_host_%d",
           (int)getpid());
  if (abs_srv >= 0) {
    struct sockaddr_un ha;
    memset(&ha, 0, sizeof(ha));
    ha.sun_family = AF_UNIX;
    size_t nlen = strlen(la.host_abs_name);
    ha.sun_path[0] = '\0';
    memcpy(ha.sun_path + 1, la.host_abs_name, nlen);
    socklen_t hlen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);
    (void)bind(abs_srv, (struct sockaddr *)&ha, hlen);
    (void)listen(abs_srv, 4);
  }

  int flags = CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | SIGCHLD;
  pid_t pid = clone(layer1_child_fn, child_stack + sizeof(child_stack), flags,
                    &la);
  close(ready_p[0]);
  close(ready_p[1]);
  close(cascade_p[1]);

  int st = 0;
  int child_ok = (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
                  WEXITSTATUS(st) == 0);
  check(child_ok,
        "S4/S5/S6 CLONE_NEWUSER|NEWPID|NEWNET (pid=1,ppid=0,kill ESRCH,fork57 vpid=2,netns+abs-unix,chroot /proc/self/fdinfo/)");

  /* Verify PID-1 exit cascaded SIGKILL to sleeping grandchild (cascade_p EOF) */
  int fl = fcntl(cascade_p[0], F_GETFL, 0);
  if (fl >= 0) (void)fcntl(cascade_p[0], F_SETFL, fl | O_NONBLOCK);
  int got_eof = 0;
  for (int tries = 0; tries < 200; tries++) {
    char b = 0;
    ssize_t rr = read(cascade_p[0], &b, 1);
    if (rr == 0) {
      got_eof = 1;
      break;
    }
    if (rr < 0 && errno != EAGAIN && errno != EWOULDBLOCK) break;
    struct timespec ts = {0, 10000000}; /* 10ms */
    nanosleep(&ts, NULL);
  }
  close(cascade_p[0]);
  if (abs_srv >= 0) close(abs_srv);
  check(got_eof, "S4 NEG: PID-1 exit cascades SIGKILL to namespace grandchild (pipe EOF)");
}

static int drop_fs_helper_fn(void *arg) {
  (void)arg;
  if (chroot("/proc/self/fdinfo") != 0) _exit(2);
  if (chdir("/") != 0) _exit(3);
  _exit(0);
}

static int s6b_zygote_fn(void *arg) {
  (void)arg;
  int ok = 1;
  /* 1. /proc/self/ns/{user,pid,net} & /proc/self/task st_nlink >= 3 */
  if (access("/proc/self/ns/user", F_OK) != 0 ||
      access("/proc/self/ns/pid", F_OK) != 0 ||
      access("/proc/self/ns/net", F_OK) != 0)
    ok = 0;
  struct stat tst;
  if (stat("/proc/self/task", &tst) != 0 || tst.st_nlink < 3) ok = 0;

  /* 2. Open capability proc_fd before Credentials::DropFileSystemAccess */
  int proc_fd = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (proc_fd < 0) ok = 0;

  /* 3. Chrome Credentials::DropFileSystemAccess exact CLONE_FS vfork helper */
  static char hstack[32768];
  int hflags = CLONE_VM | CLONE_VFORK | CLONE_FS | CLONE_UNTRACED | SIGCHLD;
  pid_t hp = clone(drop_fs_helper_fn, hstack + sizeof(hstack), hflags, NULL);
  int hst = 0;
  if (!(hp > 0 && waitpid(hp, &hst, 0) == hp && WIFEXITED(hst) &&
        WEXITSTATUS(hst) == 0)) {
    ok = 0;
  }

  /* 4. Parent must now be chrooted in /proc/self/fdinfo with cwd "/" */
  char cwd[64] = {0};
  if (!getcwd(cwd, sizeof(cwd)) || strcmp(cwd, "/") != 0) ok = 0;
  errno = 0;
  if (!(access("/proc", F_OK) == -1 && (errno == ENOENT || errno == ESRCH)))
    ok = 0;

  /* 5. Chrome ProcUtil::CountOpenFds + HasOpenDirectory via pre-chroot proc_fd */
  if (proc_fd >= 0) {
    int sfd = openat(proc_fd, "self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (sfd < 0) {
      ok = 0;
    } else {
      char fdname[16];
      snprintf(fdname, sizeof(fdname), "%d", proc_fd);
      struct stat fst;
      if (fstatat(sfd, fdname, &fst, 0) != 0 || !S_ISDIR(fst.st_mode)) ok = 0;
      close(sfd);
    }
    /* NEGATIVE: absolute path via openat(proc_fd, "/etc/passwd") stays jailed
       on both real Linux 6.12 and HobbyOS. */
    errno = 0;
    int esc = openat(proc_fd, "/etc/passwd", O_RDONLY);
    if (esc >= 0) { close(esc); ok = 0; }
    else if (errno != ENOENT && errno != ESRCH) ok = 0;
    close(proc_fd);
    /* NEGATIVE: post-close open("/etc/passwd") stays jailed. */
    errno = 0;
    int esc2 = open("/etc/passwd", O_RDONLY);
    if (esc2 >= 0) { close(esc2); ok = 0; }
    else if (errno != ENOENT && errno != ESRCH) ok = 0;
  }
  _exit(ok ? 0 : 1);
}

static void test_s6b_chrome_zygote_drop_fs_and_proc_fd(void) {
  static char zstack[65536];
  int flags = CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | SIGCHLD;
  pid_t pid = clone(s6b_zygote_fn, zstack + sizeof(zstack), flags, NULL);
  int st = 0;
  int ok = (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);
  check(ok,
        "S6b Chrome Zygote CLONE_FS DropFileSystemAccess + /proc/self/ns/* + /proc/self/task nlink>=3 + cap proc_fd");
}

/* ---- S7: Seccomp-BPF probes, ERRNO, TRAP->SIGSYS rewrite, KILL, STRICT -- */

static volatile int g_sigsys_hits = 0;
static volatile int g_sigsys_signo = 0;
static volatile int g_sigsys_code = 0;
static volatile int g_sigsys_errno = 0;
static volatile int g_sigsys_syscall = 0;
static volatile uint32_t g_sigsys_arch = 0;
static volatile uintptr_t g_sigsys_call_addr = 0;

static void sigsys_handler(int sig, siginfo_t *info, void *uctx) {
  g_sigsys_hits++;
  g_sigsys_signo = sig;
  if (info) {
    g_sigsys_code = info->si_code;
    g_sigsys_errno = info->si_errno;
    g_sigsys_syscall = info->si_syscall;
    g_sigsys_arch = info->si_arch;
    g_sigsys_call_addr = (uintptr_t)info->si_call_addr;
  }
#if defined(__x86_64__)
  ucontext_t *uc = (ucontext_t *)uctx;
  /* Chrome TrapRegistry pattern: rewrite REG_RAX to synthetic return value 4242! */
  uc->uc_mcontext.gregs[REG_RAX] = 4242;
#elif defined(__aarch64__)
  ucontext_t *uc = (ucontext_t *)uctx;
  /* Chrome TrapRegistry pattern on AArch64: rewrite regs[0] (x0) to 4242! */
  uc->uc_mcontext.regs[0] = 4242;
#else
  (void)uctx;
#endif
}

struct tsync_arg {
  volatile int ready;
  volatile int go;
  volatile int ok;
};

static void *tsync_thr_fn(void *arg) {
  struct tsync_arg *a = (struct tsync_arg *)arg;
  int nnp0 = prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0);
  __atomic_store_n(&a->ready, 1, __ATOMIC_RELEASE);
  while (!__atomic_load_n(&a->go, __ATOMIC_ACQUIRE)) {
    sched_yield();
  }
  int nnp1 = prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0);
  errno = 0;
  long prio = syscall(SYS_getpriority, 0, 0);
  a->ok = (nnp0 == 0 && nnp1 == 1 && prio == -1 && errno == EACCES) ? 1 : -1;
  return NULL;
}

static void test_s7_seccomp_bpf(void) {
  /* 7a: Chrome's exact probe sequence (NULL filter MUST return -EFAULT!) */
  errno = 0;
  long p1 = prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, 0, 0, 0);
  check(p1 == -1 && errno == EFAULT,
        "S7a prctl(PR_SET_SECCOMP, FILTER, NULL) -> EFAULT");

  errno = 0;
  long p2 = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER,
                    SECCOMP_FILTER_FLAG_TSYNC, NULL);
  check(p2 == -1 && errno == EFAULT,
        "S7a seccomp(SET_MODE_FILTER, TSYNC, NULL) -> EFAULT");

  errno = 0;
  long p3 = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER,
                    SECCOMP_FILTER_FLAG_SPEC_ALLOW, NULL);
  check(p3 == -1 && errno == EFAULT,
        "S7a seccomp(SET_MODE_FILTER, SPEC_ALLOW, NULL) -> EFAULT");

  /* 7b: RET_ERRNO + RET_TRAP -> SIGSYS handler + ucontext REG_RAX rewrite */
  pid_t pid = fork();
  if (pid == 0) {
    int ok = 1;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    /* Use SA_SIGINFO | SA_ONSTACK with NO altstack configured: Linux must fall
       back to the normal user stack rather than dereferencing an unset altstack. */
    sa.sa_sigaction = sigsys_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    if (sigaction(SIGSYS, &sa, NULL) != 0) _exit(10);

    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) _exit(11);

    /* Filter:
       - getpriority(140) -> SECCOMP_RET_ERRNO | EACCES
       - getuid(102)      -> SECCOMP_RET_TRAP | 77
       - everything else  -> SECCOMP_RET_ALLOW */
    struct sb_sock_filter filt[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct sb_seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getpriority, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getuid, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | 77),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sb_sock_fprog prog = {
        .len = (unsigned short)(sizeof(filt) / sizeof(filt[0])),
        .filter = filt,
    };
    if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER,
                SECCOMP_FILTER_FLAG_SPEC_ALLOW, &prog) != 0)
      _exit(12);

    if (prctl(PR_GET_SECCOMP, 0, 0, 0, 0) != 2) ok = 0;

    /* Test RET_ERRNO */
    errno = 0;
    long r_prio = syscall(SYS_getpriority, 0, 0);
    if (!(r_prio == -1 && errno == EACCES)) ok = 0;

    /* Test RET_TRAP -> SIGSYS + REG_RAX rewrite to 4242 */
    long r_uid = syscall(SYS_getuid);
    if (r_uid != 4242) ok = 0;
    if (g_sigsys_hits != 1) ok = 0;
    if (g_sigsys_signo != SIGSYS) ok = 0;
    if (g_sigsys_code != SYS_SECCOMP) ok = 0;
    if (g_sigsys_errno != 77) ok = 0;
    if (g_sigsys_syscall != SYS_getuid) ok = 0;
#if defined(__x86_64__)
    if (g_sigsys_arch != AUDIT_ARCH_X86_64) ok = 0;
#elif defined(__aarch64__)
    if (g_sigsys_arch != AUDIT_ARCH_AARCH64) ok = 0;
#endif
    if (g_sigsys_call_addr == 0) ok = 0;

    _exit(ok ? 0 : 1);
  }
  int st = 0;
  check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0,
        "S7b seccomp RET_ERRNO + RET_TRAP SIGSYS _sigsys info & REG_RAX rewrite");

  /* 7c NEGATIVE: SECCOMP_RET_KILL_PROCESS terminates with WTERMSIG == SIGSYS */
  pid = fork();
  if (pid == 0) {
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    struct sb_sock_filter filt[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct sb_seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getuid, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sb_sock_fprog prog = {4, filt};
    if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog) != 0) _exit(99);
    (void)syscall(SYS_getuid); /* MUST BE KILLED BY SIGSYS! */
    _exit(0);
  }
  st = 0;
  check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) &&
            WTERMSIG(st) == SIGSYS,
        "S7c NEG: SECCOMP_RET_KILL_PROCESS kills with SIGSYS");

  /* 7d NEGATIVE: SECCOMP_MODE_STRICT kills disallowed syscall with SIGKILL */
  pid = fork();
  if (pid == 0) {
    if (syscall(SYS_seccomp, SECCOMP_SET_MODE_STRICT, 0, NULL) != 0) _exit(99);
    (void)syscall(SYS_getuid); /* disallowed in strict mode -> SIGKILL! */
    _exit(0);
  }
  st = 0;
  check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) &&
            WTERMSIG(st) == SIGKILL,
        "S7d NEG: SECCOMP_MODE_STRICT kills disallowed syscall with SIGKILL");

#if defined(__x86_64__)
  /* 7d2 NEGATIVE: syscall 255 (0xFF = inotify_rm_watch) MUST NOT bypass seccomp! */
  pid = fork();
  if (pid == 0) {
    if (syscall(SYS_seccomp, SECCOMP_SET_MODE_STRICT, 0, NULL) != 0) _exit(99);
    (void)syscall(255, 0, 0, 0); /* MUST be killed by SIGKILL, never yield! */
    _exit(0);
  }
  st = 0;
  check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) &&
            WTERMSIG(st) == SIGKILL,
        "S7d2 NEG: syscall 255 (0xFF) does not bypass SECCOMP_MODE_STRICT");
#elif defined(__aarch64__)
  /* 7d2 NEGATIVE: svc #0xff MUST NOT bypass seccomp on AArch64! */
  pid = fork();
  if (pid == 0) {
    if (syscall(SYS_seccomp, SECCOMP_SET_MODE_STRICT, 0, NULL) != 0) _exit(99);
    register long x8 __asm__("x8") = SYS_getuid;
    __asm__ volatile("svc #0xff" : : "r"(x8) : "x0", "memory");
    _exit(0);
  }
  st = 0;
  check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) &&
            WTERMSIG(st) == SIGKILL,
        "S7d2 NEG: svc #0xff does not bypass SECCOMP_MODE_STRICT on AArch64");
#endif

  /* 7e: SECCOMP_FILTER_FLAG_TSYNC atomically syncs filter + NNP to sibling thread */
  pid = fork();
  if (pid == 0) {
    int ok = 1;
    struct tsync_arg ta = {0, 0, 0};
    pthread_t thr;
    if (pthread_create(&thr, NULL, tsync_thr_fn, &ta) != 0) _exit(20);
    while (!__atomic_load_n(&ta.ready, __ATOMIC_ACQUIRE)) {
      sched_yield();
    }
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) _exit(21);
    struct sb_sock_filter filt[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct sb_seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getpriority, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sb_sock_fprog prog = {4, filt};
    if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC,
                &prog) != 0)
      _exit(22);
    __atomic_store_n(&ta.go, 1, __ATOMIC_RELEASE);
    if (pthread_join(thr, NULL) != 0) ok = 0;
    if (ta.ok != 1) ok = 0;
    errno = 0;
    long r_self = syscall(SYS_getpriority, 0, 0);
    if (!(r_self == -1 && errno == EACCES)) ok = 0;
    _exit(ok ? 0 : 1);
  }
  st = 0;
  check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0,
        "S7e SECCOMP_FILTER_FLAG_TSYNC syncs filter + NNP to sibling thread");
}

int main(void) {
  test_s1_s2_cred_and_status();
  test_s3_userns();
  test_s4_s5_s6_layer1_clone_and_chroot();
  test_s6b_chrome_zygote_drop_fs_and_proc_fd();
  test_s7_seccomp_bpf();

  int rc = (g_fail == 0) ? 0 : 1;
  printf("[LP] SUMMARY pass=%d fail=%d\n", g_pass, g_fail);
  printf("[LP] done rc=%d\n", rc);
  fflush(stdout);
  return rc;
}
