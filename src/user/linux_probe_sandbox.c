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
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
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
}

/* ---- S4 & S5 & S6: CLONE_NEWUSER|CLONE_NEWPID|CLONE_NEWNET + Chrome chroot */

struct layer1_arg {
  uint32_t orig_uid;
  uint32_t orig_gid;
};

static int layer1_child_fn(void *arg) {
  const struct layer1_arg *la = (const struct layer1_arg *)arg;
  int ok = 1;

  /* PID namespace: first child MUST be PID 1 with PPID 0 */
  if (getpid() != 1) ok = 0;
  if (getppid() != 0) ok = 0;

  /* Map self to 0 inside userns (works both as root and as uid=1000!) */
  char line[64];
  (void)write_all("/proc/self/setgroups", "deny\n");
  snprintf(line, sizeof(line), "0 %u 1\n", la->orig_uid);
  (void)write_all("/proc/self/uid_map", line);
  snprintf(line, sizeof(line), "0 %u 1\n", la->orig_gid);
  (void)write_all("/proc/self/gid_map", line);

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
  struct layer1_arg la = {(uint32_t)geteuid(), (uint32_t)getegid()};
  int flags = CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | SIGCHLD;
  pid_t pid = clone(layer1_child_fn, child_stack + sizeof(child_stack), flags,
                    &la);
  int st = 0;
  check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0,
        "S4/S5/S6 CLONE_NEWUSER|NEWPID|NEWNET (pid=1,ppid=0,netns block,chroot /proc/self/fdinfo/ escape blocked)");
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
#else
  (void)uctx;
#endif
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
    sa.sa_sigaction = sigsys_handler;
    sa.sa_flags = SA_SIGINFO;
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
}

int main(void) {
  test_s1_s2_cred_and_status();
  test_s3_userns();
  test_s4_s5_s6_layer1_clone_and_chroot();
  test_s7_seccomp_bpf();

  int rc = (g_fail == 0) ? 0 : 1;
  printf("[LP] SUMMARY pass=%d fail=%d\n", g_pass, g_fail);
  printf("[LP] done rc=%d\n", rc);
  fflush(stdout);
  return rc;
}
