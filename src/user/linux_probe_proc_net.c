/*
 * linux_probe_proc_net.c — live Linux-ABI guest verification for Wave 2
 * kernel-proc-net features (child subreaper, sysfs PCI/cpufreq, sched_getattr/
 * setattr, socket options, and XHOBBY.BIN pathname + abstract AF_UNIX X11).
 *
 * Designed to run under XSESSION -> XHOBBY.BIN (/XSTART.TXT) via
 * tools/doom_elf/run_doom_elf_test.py so :0 is live during the X11 checks.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef PR_SET_CHILD_SUBREAPER
#define PR_SET_CHILD_SUBREAPER 36
#endif
#ifndef PR_GET_CHILD_SUBREAPER
#define PR_GET_CHILD_SUBREAPER 37
#endif
#ifndef SYS_sched_setattr
#define SYS_sched_setattr 314
#endif
#ifndef SYS_sched_getattr
#define SYS_sched_getattr 315
#endif
#ifndef SO_PRIORITY
#define SO_PRIORITY 12
#endif
#ifndef SO_ATTACH_FILTER
#define SO_ATTACH_FILTER 26
#endif
#ifndef SO_DETACH_FILTER
#define SO_DETACH_FILTER 27
#endif
#ifndef SO_RCVBUFFORCE
#define SO_RCVBUFFORCE 33
#endif
#ifndef IP_RECVERR
#define IP_RECVERR 11
#endif
#ifndef AF_NETLINK
#define AF_NETLINK 16
#endif
#ifndef NETLINK_KOBJECT_UEVENT
#define NETLINK_KOBJECT_UEVENT 15
#endif

struct k_sock_filter {
  uint16_t code;
  uint8_t jt;
  uint8_t jf;
  uint32_t k;
};

struct k_sock_fprog {
  uint16_t len;
  struct k_sock_filter *filter;
};

struct k_sched_attr {
  uint32_t size;
  uint32_t sched_policy;
  uint64_t sched_flags;
  int32_t sched_nice;
  uint32_t sched_priority;
  uint64_t sched_runtime;
  uint64_t sched_deadline;
  uint64_t sched_period;
  uint32_t sched_util_min;
  uint32_t sched_util_max;
};

static int g_fails = 0;

static void check(int cond, const char *name) {
  if (cond) {
    printf("[LP] PASS %s\n", name);
  } else {
    printf("[LP] FAIL %s (errno=%d %s)\n", name, errno, strerror(errno));
    g_fails++;
  }
  fflush(stdout);
}

static void test_subreaper(void) {
  int val = -1;
  check(prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) == 0,
        "prctl(PR_SET_CHILD_SUBREAPER, 1)");
  check(prctl(PR_GET_CHILD_SUBREAPER, &val, 0, 0, 0) == 0 && val == 1,
        "prctl(PR_GET_CHILD_SUBREAPER) == 1");

  int wait_pipe[2], res_pipe[2];
  if (pipe(wait_pipe) != 0 || pipe(res_pipe) != 0) {
    check(0, "subreaper pipes");
    return;
  }

  pid_t sr_pid = getpid();
  pid_t child = fork();
  if (child == 0) {
    close(res_pipe[0]);
    pid_t grand = fork();
    if (grand == 0) {
      close(wait_pipe[1]);
      char ch = 0;
      /* Block until both sr and middle child close wait_pipe[1] (child exits) */
      while (read(wait_pipe[0], &ch, 1) > 0) {
      }
      close(wait_pipe[0]);
      pid_t new_ppid = getppid();
      (void)write(res_pipe[1], &new_ppid, sizeof(new_ppid));
      close(res_pipe[1]);
      _exit(42);
    }
    close(wait_pipe[0]);
    close(res_pipe[1]);
    _exit(grand > 0 ? 0 : 1);
  }
  close(wait_pipe[0]);
  close(wait_pipe[1]);
  close(res_pipe[1]);

  int st1 = 0, st2 = 0;
  pid_t r1 = waitpid(child, &st1, 0);
  check(r1 == child && WIFEXITED(st1) && WEXITSTATUS(st1) == 0,
        "subreaper reaped direct child");

  pid_t reported_ppid = -1;
  ssize_t nr = read(res_pipe[0], &reported_ppid, sizeof(reported_ppid));
  close(res_pipe[0]);
  check(nr == (ssize_t)sizeof(reported_ppid) && reported_ppid == sr_pid,
        "orphan grandchild reparented to subreaper");

  pid_t r2 = waitpid(-1, &st2, 0);
  check(r2 > 0 && r2 != child && WIFEXITED(st2) && WEXITSTATUS(st2) == 42,
        "subreaper reaped reparented grandchild");
}

static int read_small_file(const char *path, char *buf, size_t sz) {
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return -1;
  ssize_t n = read(fd, buf, sz - 1);
  close(fd);
  if (n < 0)
    return -1;
  buf[n] = '\0';
  return (int)n;
}

static void test_sysfs(void) {
  DIR *d = opendir("/sys/bus/pci/devices");
  check(d != NULL, "opendir /sys/bus/pci/devices");
  int devs = 0;
  if (d) {
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
      if (de->d_name[0] == '.')
        continue;
      char p[512], vb[64], db[64], cb[64];
      uint8_t cfg[64];
      snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/vendor", de->d_name);
      int nv = read_small_file(p, vb, sizeof(vb));
      snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/device", de->d_name);
      int nd = read_small_file(p, db, sizeof(db));
      snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/class", de->d_name);
      int nc = read_small_file(p, cb, sizeof(cb));
      snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/config", de->d_name);
      int cfd = open(p, O_RDONLY);
      ssize_t ng = cfd >= 0 ? read(cfd, cfg, sizeof(cfg)) : -1;
      if (cfd >= 0)
        close(cfd);
      if (nv > 0 && nd > 0 && nc > 0 && ng == 64) {
        devs++;
        if (devs == 1) {
          uint16_t cfg_v = (uint16_t)cfg[0] | ((uint16_t)cfg[1] << 8);
          unsigned long text_v = strtoul(vb, NULL, 16);
          check(cfg_v == text_v && cfg_v != 0xffff,
                "pci config vendor matches vendor sysfs");
        }
      }
    }
    closedir(d);
  }
  printf("[LP] pci_devices_found=%d\n", devs);
  check(devs >= 1, "at least one PCI device enumerated");

  char freq[64] = {0}, cap[64] = {0};
  int nf = read_small_file(
      "/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", freq,
      sizeof(freq));
  int nc = read_small_file("/sys/devices/system/cpu/cpu0/cpu_capacity", cap,
                           sizeof(cap));
  check(nf > 0 && strtol(freq, NULL, 10) > 0, "cpuinfo_max_freq readable");
  check(nc > 0 && strtol(cap, NULL, 10) > 0, "cpu_capacity readable");
}

static void test_sched_and_sockopts(void) {
  struct k_sched_attr sa;
  memset(&sa, 0, sizeof(sa));
  long rc = syscall(SYS_sched_getattr, 0, &sa, sizeof(sa), 0);
  check(rc == 0 && sa.size == 56 && sa.sched_policy == 0,
        "sched_getattr(315)");
  sa.sched_nice = 2;
  sa.sched_runtime = 2800000ULL;
  rc = syscall(SYS_sched_setattr, 0, &sa, 0);
  check(rc == 0, "sched_setattr(314)");
  memset(&sa, 0, sizeof(sa));
  rc = syscall(SYS_sched_getattr, 0, &sa, sizeof(sa), 0);
  check(rc == 0 && sa.sched_nice == 2 && sa.sched_runtime == 2800000ULL,
        "sched_getattr reflects nice + runtime");

  int ufd = socket(AF_UNIX, SOCK_DGRAM, 0);
  int prio = 6, got = -1;
  socklen_t gl = sizeof(got);
  check(ufd >= 0 && setsockopt(ufd, SOL_SOCKET, SO_PRIORITY, &prio, 4) == 0 &&
            getsockopt(ufd, SOL_SOCKET, SO_PRIORITY, &got, &gl) == 0 && got == 6,
        "AF_UNIX SO_PRIORITY round-trip");
  if (ufd >= 0)
    close(ufd);

  int ifd = socket(AF_INET, SOCK_DGRAM, 0);
  int huge = 134217728, one = 1;
  struct k_sock_filter insns[1] = {{0x06, 0, 0, 0x00040000}};
  struct k_sock_fprog fp = {1, insns};
  got = 0;
  gl = sizeof(got);
  check(ifd >= 0 &&
            setsockopt(ifd, SOL_SOCKET, SO_RCVBUFFORCE, &huge, 4) == 0 &&
            setsockopt(ifd, IPPROTO_IP, IP_RECVERR, &one, 4) == 0 &&
            getsockopt(ifd, IPPROTO_IP, IP_RECVERR, &got, &gl) == 0 && got == 1,
        "AF_INET SO_RCVBUFFORCE + IP_RECVERR");
  check(ifd >= 0 &&
            setsockopt(ifd, SOL_SOCKET, SO_ATTACH_FILTER, &fp, sizeof(fp)) == 0 &&
            setsockopt(ifd, SOL_SOCKET, SO_DETACH_FILTER, NULL, 0) == 0,
        "AF_INET SO_ATTACH_FILTER + SO_DETACH_FILTER");
  if (ifd >= 0)
    close(ifd);

  int nfd = socket(AF_NETLINK, SOCK_RAW, NETLINK_KOBJECT_UEVENT);
  check(nfd >= 0 &&
            setsockopt(nfd, SOL_SOCKET, SO_RCVBUFFORCE, &huge, 4) == 0 &&
            setsockopt(nfd, SOL_SOCKET, SO_ATTACH_FILTER, &fp, sizeof(fp)) == 0,
        "AF_NETLINK SO_RCVBUFFORCE + SO_ATTACH_FILTER");
  if (nfd >= 0)
    close(nfd);
}

static int probe_x11_conn(int abstract, const char *label) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    printf("[LP] X11 %s socket failed errno=%d\n", label, errno);
    return -1;
  }
  struct sockaddr_un sa;
  memset(&sa, 0, sizeof(sa));
  sa.sun_family = AF_UNIX;
  const char *p = "/tmp/.X11-unix/X0";
  socklen_t slen;
  if (abstract) {
    sa.sun_path[0] = '\0';
    memcpy(sa.sun_path + 1, p, strlen(p));
    slen = (socklen_t)(__builtin_offsetof(struct sockaddr_un, sun_path) + 1 +
                       strlen(p));
  } else {
    memcpy(sa.sun_path, p, strlen(p) + 1);
    slen = (socklen_t)(__builtin_offsetof(struct sockaddr_un, sun_path) +
                       strlen(p) + 1);
  }
  if (connect(fd, (struct sockaddr *)&sa, slen) != 0) {
    printf("[LP] X11 %s connect failed errno=%d (%s)\n", label, errno,
           strerror(errno));
    close(fd);
    return -1;
  }
  uint8_t req[12];
  memset(req, 0, sizeof(req));
  req[0] = 'l';
  req[2] = 11;
  if (write(fd, req, sizeof(req)) != sizeof(req)) {
    printf("[LP] X11 %s write failed errno=%d\n", label, errno);
    close(fd);
    return -1;
  }
  uint8_t hdr[8];
  ssize_t nr = 0;
  while (nr < (ssize_t)sizeof(hdr)) {
    ssize_t r = read(fd, hdr + nr, sizeof(hdr) - (size_t)nr);
    if (r <= 0)
      break;
    nr += r;
  }
  close(fd);
  printf("[LP] X11 %s reply nr=%zd status=%u major=%u minor=%u\n", label, nr,
         nr >= 1 ? hdr[0] : 255,
         nr >= 4 ? (unsigned)(hdr[2] | (hdr[3] << 8)) : 0,
         nr >= 6 ? (unsigned)(hdr[4] | (hdr[5] << 8)) : 0);
  return (nr == 8 && hdr[0] == 1) ? 0 : -1;
}

static void test_x11_sockets(void) {
  check(probe_x11_conn(0, "pathname") == 0,
        "XHOBBY.BIN pathname /tmp/.X11-unix/X0 connect+setup");
  check(probe_x11_conn(1, "abstract") == 0,
        "XHOBBY.BIN abstract @/tmp/.X11-unix/X0 connect+setup");
}

static int g_pdeath_res_fd = -1;
static void pdeath_sigterm_handler(int sig) {
  if (sig == SIGTERM && g_pdeath_res_fd >= 0) {
    char ok = 'S';
    (void)write(g_pdeath_res_fd, &ok, 1);
  }
  _exit(0);
}

static void test_pdeathsig_live(const char *self_path) {
  check(prctl(PR_SET_PDEATHSIG, 65, 0, 0, 0) == -1 && errno == EINVAL,
        "prctl(PR_SET_PDEATHSIG, 65) -> EINVAL");

  int ready_p[2], res_p[2];
  if (pipe(ready_p) != 0 || pipe(res_p) != 0) {
    check(0, "pdeathsig pipes");
    return;
  }
  pid_t mid = fork();
  if (mid == 0) {
    close(res_p[0]);
    pid_t ch = fork();
    if (ch == 0) {
      close(ready_p[0]);
      if (prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0) != 0)
        _exit(10);
      /* Verify fork clears pdeathsig in grandchild. */
      pid_t gf = fork();
      if (gf == 0) {
        int gv = -1;
        int rc = prctl(PR_GET_PDEATHSIG, &gv, 0, 0, 0);
        _exit((rc == 0 && gv == 0) ? 0 : 1);
      }
      int gst = 0;
      if (waitpid(gf, &gst, 0) != gf || !WIFEXITED(gst) || WEXITSTATUS(gst) != 0)
        _exit(11);
      char rbuf[16], wbuf[16];
      snprintf(rbuf, sizeof(rbuf), "%d", ready_p[1]);
      snprintf(wbuf, sizeof(wbuf), "%d", res_p[1]);
      char *argv_exec[5] = {
        (char *)self_path, (char *)"--pdeath-child", rbuf, wbuf, NULL
      };
      extern char **environ;
      execve(self_path, argv_exec, environ);
      _exit(12);
    }
    close(ready_p[1]);
    close(res_p[1]);
    char rdy = 0;
    ssize_t rn = read(ready_p[0], &rdy, 1);
    close(ready_p[0]);
    _exit((ch > 0 && rn == 1 && rdy == 'R') ? 0 : 1);
  }
  close(ready_p[0]);
  close(ready_p[1]);
  close(res_p[1]);
  int mst = 0;
  check(waitpid(mid, &mst, 0) == mid && WIFEXITED(mst) && WEXITSTATUS(mst) == 0,
        "pdeathsig middle parent waited for execve child and exited");
  char res = 0;
  ssize_t n = read(res_p[0], &res, 1);
  close(res_p[0]);
  check(n == 1 && res == 'S',
        "pdeathsig across execve delivered SIGTERM on parent exit");
  int cst = 0;
  (void)waitpid(-1, &cst, 0);
}

static void test_pipe2_direct_live(void) {
  int fds[2] = {-1, -1};
  int rc = pipe2(fds, O_CLOEXEC | O_DIRECT);
  check(rc == 0 && fds[0] >= 0 && fds[1] >= 0,
        "pipe2(O_CLOEXEC | O_DIRECT) succeeds (0x84000)");
  if (rc != 0) return;

  check(fcntl(fds[0], F_GETFD) == FD_CLOEXEC &&
        fcntl(fds[1], F_GETFD) == FD_CLOEXEC,
        "pipe2 O_CLOEXEC sets FD_CLOEXEC on both ends");
  int rfl = fcntl(fds[0], F_GETFL);
  int wfl = fcntl(fds[1], F_GETFL);
  check(rfl == O_RDONLY && (wfl & O_DIRECT) == O_DIRECT,
        "pipe2 O_DIRECT F_GETFL matches Linux (read=0, write has O_DIRECT)");

  check(fcntl(fds[1], F_SETFL, wfl | O_NONBLOCK) == 0 &&
        (fcntl(fds[1], F_GETFL) & (O_DIRECT | O_NONBLOCK)) ==
            (O_DIRECT | O_NONBLOCK),
        "F_SETFL(fl | O_NONBLOCK) preserves O_DIRECT");
  check(fcntl(fds[1], F_SETFL, O_NONBLOCK) == 0 &&
        (fcntl(fds[1], F_GETFL) & (O_DIRECT | O_NONBLOCK)) == O_NONBLOCK,
        "F_SETFL(O_NONBLOCK) clears O_DIRECT");
  check(fcntl(fds[1], F_SETFL, O_DIRECT | O_NONBLOCK) == 0 &&
        (fcntl(fds[1], F_GETFL) & (O_DIRECT | O_NONBLOCK)) ==
            (O_DIRECT | O_NONBLOCK),
        "F_SETFL(O_DIRECT | O_NONBLOCK) restores O_DIRECT");
  check(fcntl(fds[0], F_SETFL, O_NONBLOCK) == 0, "F_SETFL O_NONBLOCK on read end");

  check(write(fds[1], "HELLO", 5) == 5, "pipe2 O_DIRECT write pkt 1");
  check(write(fds[1], "WORLD!!", 7) == 7, "pipe2 O_DIRECT write pkt 2");
  int avail = 0;
  check(ioctl(fds[0], FIONREAD, &avail) == 0 && avail == 12,
        "pipe2 O_DIRECT FIONREAD reports total queued bytes (12)");

  char buf[16];
  memset(buf, 0, sizeof(buf));
  check(read(fds[0], buf, 2) == 2 && memcmp(buf, "HE", 2) == 0,
        "pipe2 O_DIRECT short read(2) returns 2 and discards remainder");
  memset(buf, 0, sizeof(buf));
  check(read(fds[0], buf, sizeof(buf)) == 7 && memcmp(buf, "WORLD!!", 7) == 0,
        "pipe2 O_DIRECT second read gets exact second packet");
  check(read(fds[0], buf, sizeof(buf)) == -1 && errno == EAGAIN,
        "pipe2 O_DIRECT empty pipe returns EAGAIN");

  /* controllerxinput_linux.cpp exact wakeup pattern: 1-byte write + poll + 1-byte read */
  uint8_t sigb = 1, outb = 0;
  check(write(fds[1], &sigb, 1) == 1, "pipe2 O_DIRECT 1-byte wakeup write");
  struct pollfd pfd = { .fd = fds[0], .events = POLLIN, .revents = 0 };
  check(poll(&pfd, 1, 1000) == 1 && (pfd.revents & POLLIN) != 0,
        "pipe2 O_DIRECT poll(POLLIN) reports ready");
  check(read(fds[0], &outb, 1) == 1 && outb == 1,
        "pipe2 O_DIRECT 1-byte wakeup read == 1");
  check(write(fds[1], &sigb, 0) == 0 &&
        read(fds[0], buf, sizeof(buf)) == -1 && errno == EAGAIN,
        "pipe2 O_DIRECT 0-byte write is a no-op");

  close(fds[0]);
  close(fds[1]);
}

int main(int argc, char **argv) {
  if (argc == 4 && strcmp(argv[1], "--pdeath-child") == 0) {
    int ready_fd = atoi(argv[2]);
    g_pdeath_res_fd = atoi(argv[3]);
    int pd = -1;
    char rch = (prctl(PR_GET_PDEATHSIG, &pd, 0, 0, 0) == 0 && pd == SIGTERM)
                   ? 'R'
                   : 'F';
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = pdeath_sigterm_handler;
    sigaction(SIGTERM, &sa, NULL);
    (void)write(ready_fd, &rch, 1);
    close(ready_fd);
    for (int i = 0; i < 40; i++)
      usleep(100000);
    char to = 'T';
    (void)write(g_pdeath_res_fd, &to, 1);
    _exit(2);
  }
  printf("[LP] linux_probe_proc_net start\n");
  fflush(stdout);
  test_subreaper();
  test_pdeathsig_live((argc > 0 && argv[0]) ? argv[0] : "/PROBE.ELF");
  test_pipe2_direct_live();
  test_sysfs();
  test_sched_and_sockopts();
  test_x11_sockets();
  printf("[LP] done rc=%d\n", g_fails);
  fflush(stdout);
  if (g_fails == 0 && argc >= 2 && strcmp(argv[1], "--poweroff") == 0) {
    sync();
    reboot(RB_POWER_OFF);
  }
  return g_fails ? 1 : 0;
}
