/*
 * XSESSION.BIN — the IceWM session launcher (icewm.md §2, §4.3, §4.5; M5).
 *
 * Launched by the kernel INSTEAD of DESKTOP.BIN when the kernel is built
 * with DESKTOP=icewm (-DKERNEL_DESKTOP_ICEWM, src/kernel/main.c).  It:
 *
 *   1. builds the session environment (DISPLAY=:0, HOME, FONTCONFIG_FILE,
 *      PATH, ...; optional extra KEY=VALUE lines from /X11/XSESSION.ENV),
 *   2. makes sure /tmp and /tmp/.X11-unix exist (xtrans mkdir()s the
 *      latter; on FAT ".X11-unix" is a VFAT long name),
 *   3. spawns the X server XHOBBY.BIN with the args in kServerArgs,
 *   4. waits — bounded — until connect() to "/tmp/.X11-unix/X0" succeeds
 *      (xsess_probe.c; builds without named AF_UNIX use a fixed grace
 *      period instead and say so on the serial log),
 *   5. spawns ICEWMBG.BIN (optional), ICEWM.BIN (required) and an optional
 *      demo client,
 *   6. reaps children; when the server or the window manager goes away the
 *      session ends: the rest is terminated and XSESSION execs DESKTOP.BIN,
 *      so a broken X stack never strands the user on a black screen.
 *
 * Every serial line is prefixed "[XSESS]" (run_icewm_test.py greps them).
 * Nothing here blocks unboundedly except the final reap wait, which is the
 * session itself (it returns as soon as any child exits).
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "libc.h"
#include "hobbyos_path.h"
#include "syscall.h"
#include "xsess_probe.h"
#include "xsess_services.h"
#include <poll.h>

/* Console output.  XSESSION's own fds 1/2 become the children's log pipe
 * (setup_stdio below), so its own lines go straight to SYS_WRITE_CONSOLE
 * through print_console(), never through write(1). */
static void xs_print_dec(long v) {
  char buf[24];
  int i = (int)sizeof(buf) - 1;
  int neg = v < 0;
  unsigned long u = neg ? (unsigned long)(-(v + 1)) + 1 : (unsigned long)v;
  buf[i] = 0;
  do {
    buf[--i] = (char)('0' + u % 10);
    u /= 10;
  } while (u && i > 1);
  if (neg) buf[--i] = '-';
  print_console(buf + i);
}
#define print print_console
#define print_dec xs_print_dec

/* The x86_64 waitpid rbx clobber this file once worked around is fixed in
 * the kernel (sys_waitpid/sys_wait4 no longer rewrite the user frame). */
#define xs_waitpid waitpid

/* ---- tables (edit here; coordinate server args with lane xserver) ---- */

#define XSESS_DISPLAY ":0"
#define XSESS_SOCKET "/tmp/.X11-unix/X0"
#define XSESS_ENV_FILE "/X11/XSESSION.ENV"
/* Autostart list (harness + user hook): one program per line, e.g.
     /DOOM.ELF -iwad /DOOM1.WAD
   Lines starting '#' are comments.  This exists because proving a full-screen
   X client runs must not depend on simulating a menu click, and because a
   Linux-ABI game is launched by path, not hosted inside HBHOST. */
#define XSESS_START_FILE "/XSTART.TXT"
#define XSESS_MAX_ARGV 32
/* Session switches read from the environment built below (so they can be set
   per disk-image build through /X11/XSESSION.ENV, never recompiled):
     XSESS_NO_WM=1   run the server without IceWM (a depth-8 or full-screen
                     game session: no WM decorations, no WM colormap fights) */
#define XSESS_OPT_NO_WM "XSESS_NO_WM"

static const char *const kServerPath = "/XHOBBY.BIN";
/* X.Org server args.  -noreset: the readiness probe's connect+close would
 * otherwise make the server reset after its "last client" leaves.
 * -dumbSched: no SIGALRM/setitimer scheduler (icewm.md §6). */
static char *const kServerArgs[] = {
  "XHOBBY.BIN", XSESS_DISPLAY, "-nolisten", "tcp", "-noreset", "-dumbSched",
  "-s", "0",
  NULL};

static const char *const kBgPath = "/ICEWMBG.BIN";
static char *const kBgArgs[] = {"ICEWMBG.BIN", NULL};

static const char *const kWmPath = "/ICEWM.BIN";
static char *const kWmArgs[] = {"ICEWM.BIN", NULL};

/* Optional demo client (real-Xlib xeyes rebuild, icewm.md §4.3). */
static const char *const kDemoPath = "/XEYESR.BIN";
static char *const kDemoArgs[] = {"XEYESR.BIN", NULL};

/* GTK 3 acceptance client: proves gtk_init + cairo + the widget stack work
 * under IceWM (the binary self-quits after a few seconds). */
static const char *const kGtkDemoPath = "/GTK.BIN";
static char *const kGtkDemoArgs[] = {"GTK.BIN", NULL};

static const char *const kFallbackPath = "/DESKTOP.BIN";

static const char *const kBaseEnv[] = {
  "DISPLAY=" XSESS_DISPLAY,
  "HOME=/home",
  "USER=hobby",
  "LOGNAME=hobby",
  "SHELL=/SH.BIN",
  "PATH=" HOBBYOS_DEFAULT_PATH,
  "TMPDIR=/tmp",
  "TERM=hbterm",
  "FONTCONFIG_FILE=/X11/FONTS.CNF",
  "XDG_CACHE_HOME=/tmp",
  "ICEWM_PRIVCFG=/home/.icewm",
  NULL};

/* Readiness wait: poll every XSESS_POLL_MS for at most XSESS_READY_MS. */
#define XSESS_POLL_MS 100
#define XSESS_READY_MS 20000
/* Without named AF_UNIX: server must survive this long to count as up. */
#define XSESS_GRACE_MS 2000
/* SIGTERM -> SIGKILL escalation per child. */
#define XSESS_TERM_MS 2000

/* ---- logging ---- */

static void log_s(const char *a) {
  print("[XSESS] ");
  print(a);
  print("\n");
}

static void log_ss(const char *a, const char *b) {
  print("[XSESS] ");
  print(a);
  print(b);
  print("\n");
}

static void log_sd(const char *a, long v, const char *b) {
  print("[XSESS] ");
  print(a);
  print_dec(v);
  print(b);
  print("\n");
}

/* ---- environment ---- */

#define XSESS_MAX_ENV 96
static char *g_env[XSESS_MAX_ENV + 1];
static int g_nenv;
static char g_env_file[4096];
static char g_env_file_orig[4096];
static int g_env_file_len;
static char g_svc_env_file[4096];

static void env_add(char *kv) {
  /* A later KEY= replaces an earlier one (the file overrides the table). */
  int klen = 0;
  while (kv[klen] && kv[klen] != '=') klen++;
  if (kv[klen] != '=' || klen == 0) return;
  for (int i = 0; i < g_nenv; i++) {
    if (strncmp(g_env[i], kv, (size_t)klen + 1) == 0) {
      g_env[i] = kv;
      return;
    }
  }
  if (g_nenv < XSESS_MAX_ENV) g_env[g_nenv++] = kv;
  g_env[g_nenv] = NULL;
}

static void env_build(void) {
  for (int i = 0; kBaseEnv[i]; i++) env_add((char *)kBaseEnv[i]);
  int fd = open(XSESS_ENV_FILE, O_RDONLY);
  if (fd < 0) return;
  int n = (int)read(fd, g_env_file_orig, sizeof(g_env_file_orig) - 1);
  close(fd);
  if (n <= 0) return;
  g_env_file_orig[n] = '\0';
  g_env_file_len = n;
  memcpy(g_env_file, g_env_file_orig, (size_t)n + 1);
  int added = xs_parse_env_buf(g_env_file, env_add);
  log_sd("env: ", added, " line(s) from " XSESS_ENV_FILE);
}

/* Re-apply /X11/XSESSION.ENV overrides after loading service env so explicit
 * disk-image overrides (e.g. XSESS_NO_WM, VK_ADD_DRIVER_FILES) always win. */
static void env_reapply_user_file(void) {
  if (g_env_file_len <= 0) return;
  memcpy(g_env_file, g_env_file_orig, (size_t)g_env_file_len + 1);
  (void)xs_parse_env_buf(g_env_file, env_add);
}

static int env_load_services_file(void) {
  int fd = open(XSESS_SERVICES_ENV_FILE, O_RDONLY);
  if (fd < 0) return -1;
  int n = (int)read(fd, g_svc_env_file, sizeof(g_svc_env_file) - 1);
  close(fd);
  if (n <= 0) return -1;
  g_svc_env_file[n] = '\0';
  int added = xs_parse_env_buf(g_svc_env_file, env_add);
  env_reapply_user_file();
  log_sd("services env: ", added, " line(s) from " XSESS_SERVICES_ENV_FILE);
  return added;
}

/* ---- stdio for the session's children ----
 *
 * The kernel starts XSESSION with NO fds; an unset fd 1/2 means "console"
 * to HobbyOS libc, but POSIX open()/socket()/pipe() return the lowest free
 * fd.  Children inherit the empty table, so their first descriptors landed
 * on 0-2: ICEWM.BIN's X connection became fd 2, and every IceWM warning on
 * stderr was written INTO the X protocol stream (the server then waited for
 * the rest of a garbage "request" -- IceWM froze mid-move with the server
 * grabbed).  So before spawning anything: fd 0 = /dev/null, fds 1 and 2 =
 * the write end of a pipe whose read end (close-on-exec) XSESSION drains to
 * the serial console as "[X] ..." lines. */
static int g_relay_fd = -1;

/* libc.a's dup2() is a deliberate ENOSYS stub (src/libc/src/file.c); the
 * kernel's SYS_DUP2 is real, so call it directly. */
static int xs_dup2(int oldfd, int newfd) {
  long r = syscall(SYS_DUP2, (long)oldfd, (long)newfd);
  if (r < 0) {
    errno = (int)-r;
    return -1;
  }
  return (int)r;
}

static void setup_stdio(void) {
  int fd = open("/dev/null", O_RDWR);
  if (fd != 0) {
    log_sd("WARN /dev/null did not land on fd 0 (got ", fd, ")");
    if (fd > 0) {
      xs_dup2(fd, 0);
      close(fd);
    }
  }
  int p[2];
  if (pipe(p) != 0) {
    log_sd("WARN pipe() failed errno=", errno, "; children's stdio -> /dev/null");
    for (int i = 1; i <= 2; i++) xs_dup2(0, i);
    return;
  }
  /* Move the read end to a fixed fd above 2 (libc has no dup),
     then make 1 and 2 the write end. */
  const int rd = 9;
  if (xs_dup2(p[0], rd) != rd) {
    log_sd("WARN xs_dup2(relay) failed errno=", errno, "; children's stdio -> /dev/null");
    close(p[0]);
    close(p[1]);
    for (int i = 1; i <= 2; i++) xs_dup2(0, i);
    return;
  }
  if (p[0] > 2) close(p[0]);
  for (int i = 1; i <= 2; i++)
    if (p[1] != i) xs_dup2(p[1], i);
  if (p[1] > 2) close(p[1]);
  fcntl(rd, F_SETFD, FD_CLOEXEC);
  g_relay_fd = rd;
  log_sd("children's stdout/stderr relayed to the console (pipe fd ", rd, ")");
}

/* Drain the relay pipe for up to timeout_ms; emits whole lines as "[X] ". */
static char g_relay_line[512];
static int g_relay_len;
static void relay_pump(int timeout_ms) {
  if (g_relay_fd < 0) {
    if (timeout_ms > 0) usleep(timeout_ms * 1000);
    return;
  }
  /* Pipes ignore O_NONBLOCK on HobbyOS (F_SETFL is socket-only), so read
     exactly once per readable poll: a second read on a drained pipe would
     block XSESSION until some child writes again. */
  char buf[256];
  for (int rounds = 0; rounds < 64; rounds++) {
    struct pollfd pfd = {g_relay_fd, POLLIN, 0};
    if (poll(&pfd, 1, rounds == 0 ? timeout_ms : 0) <= 0) return;
    if (!(pfd.revents & POLLIN)) {
      if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
        close(g_relay_fd);   /* no writer left: stop relaying */
        g_relay_fd = -1;
      }
      return;
    }
    int n = (int)read(g_relay_fd, buf, sizeof(buf));
    if (n <= 0) return;
    for (int i = 0; i < n; i++) {
      char c = buf[i];
      if (c == '\n' || g_relay_len == (int)sizeof(g_relay_line) - 1) {
        g_relay_line[g_relay_len] = 0;
        print("[X] ");
        print(g_relay_line);
        print("\n");
        g_relay_len = 0;
        if (c == '\n') continue;
      }
      g_relay_line[g_relay_len++] = c;
    }
  }
}

/* ---- filesystem prep ---- */

static void ensure_dir(const char *path) {
  struct stat st;
  if (stat(path, &st) == 0) {
    log_ss("dir ok: ", path);
    return;
  }
  if (mkdir(path, 0777) == 0) {
    log_ss("dir created: ", path);
    return;
  }
  /* Non-fatal: the server reports its own bind failure.  Logged because
     ".X11-unix" exercises the FAT VFAT long-name create path. */
  print("[XSESS] WARN mkdir failed: ");
  print(path);
  print(" errno=");
  print_dec(errno);
  print("\n");
}

/* ---- children ---- */

static int start(const char *path, char *const argv[], int required) {
  int pid = spawn_ex(path, argv, g_env, 0, 0);
  if (pid < 0) {
    print("[XSESS] ");
    print(required ? "ERROR" : "note");
    print(": cannot spawn ");
    print(path);
    print(" errno=");
    print_dec(errno);
    print(required ? "\n" : " (optional, skipped)\n");
    return -1;
  }
  print("[XSESS] spawned ");
  print(path);
  print(" pid=");
  print_dec(pid);
  print("\n");
  return pid;
}

/* ---- autostart (/XSTART.TXT) ---- */

static int env_has(const char *key, const char *val) {
  int klen = 0;
  while (key[klen]) klen++;
  for (int i = 0; i < g_nenv; i++) {
    if (strncmp(g_env[i], key, (size_t)klen) != 0 || g_env[i][klen] != '=')
      continue;
    const char *v = g_env[i] + klen + 1;
    return strncmp(v, val, 64) == 0;
  }
  return 0;
}

static void stop_child(const char *what, int pid);
static void describe_exit(const char *what, int pid, int status);

static int path_exists(const char *path) {
  struct stat st;
  return stat(path, &st) == 0;
}

static int xs_stat_exists_cb(const char *path, void *ctx) {
  (void)ctx;
  return path_exists(path);
}

static void write_pid_file(const char *path, int pid) {
  char buf[24];
  int i = (int)sizeof(buf) - 1;
  unsigned long u = (pid > 0) ? (unsigned long)pid : 0;
  buf[i] = '\0';
  buf[--i] = '\n';
  do {
    buf[--i] = (char)('0' + (u % 10));
    u /= 10;
  } while (u && i > 0);
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return;
  (void)write(fd, buf + i, (size_t)((int)sizeof(buf) - 1 - i));
  close(fd);
}

/* Best-effort OOM-killer protection for critical session daemons (Linux /
 * HobbyOS procfs).  Silently ignored when /proc/<pid>/oom_score_adj is absent. */
static void set_pid_oom_adj(int pid, const char *val) {
  if (pid <= 0 || !val) return;
  char path[48];
  char num[24];
  int i = (int)sizeof(num) - 1;
  unsigned long u = (unsigned long)pid;
  num[i] = '\0';
  do {
    num[--i] = (char)('0' + (u % 10));
    u /= 10;
  } while (u && i > 0);
  const char *p1 = "/proc/";
  const char *p2 = "/oom_score_adj";
  size_t l1 = strlen(p1);
  size_t ln = strlen(num + i);
  size_t l2 = strlen(p2);
  if (l1 + ln + l2 >= sizeof(path)) return;
  memcpy(path, p1, l1);
  memcpy(path + l1, num + i, ln);
  memcpy(path + l1 + ln, p2, l2 + 1);
  int fd = open(path, O_WRONLY);
  if (fd < 0) return;
  (void)write(fd, val, strlen(val));
  close(fd);
}

/* Direct fallback launcher for hbrdpd when hobbyos-session-services.sh is not
 * present (or did not start hbrdpd).  Skips if XSESS_NO_HBRDP=1 or if
 * /run/hbrdpd.pid already exists. */
static int start_hbrdp_fallback(void) {
  int no_hbrdp = env_has(XSESS_OPT_NO_HBRDP, "1");
  if (no_hbrdp) {
    log_s("hbrdpd disabled (" XSESS_OPT_NO_HBRDP "=1)");
    return -1;
  }
  int pid_exists = path_exists(XSESS_HBRDP_PID_FILE);
  if (pid_exists) {
    log_s("hbrdpd already managed (" XSESS_HBRDP_PID_FILE " present)");
    return -1;
  }

  xs_hbrdp_spec_t spec;
  if (!xs_hbrdp_select(no_hbrdp, pid_exists, xs_stat_exists_cb, NULL, &spec)) {
    return -1;
  }

  char *argv[12];
  if (xs_hbrdp_build_argv(&spec, argv, 12) <= 0) return -1;

  /* Build a child environment with HOME=<spec.home_path> so hbrdpd finds
   * <dir>/certs automatically without altering g_env for other apps. */
  static char hbrdp_home_kv[64];
  const char *pfx = "HOME=";
  size_t plen = strlen(pfx);
  size_t hlen = strlen(spec.home_path);
  if (plen + hlen >= sizeof(hbrdp_home_kv)) return -1;
  memcpy(hbrdp_home_kv, pfx, plen);
  memcpy(hbrdp_home_kv + plen, spec.home_path, hlen + 1);

  char *child_env[XSESS_MAX_ENV + 2];
  int nenv = 0;
  int replaced_home = 0;
  for (int i = 0; i < g_nenv && nenv < XSESS_MAX_ENV; i++) {
    if (strncmp(g_env[i], "HOME=", 5) == 0) {
      child_env[nenv++] = hbrdp_home_kv;
      replaced_home = 1;
    } else {
      child_env[nenv++] = g_env[i];
    }
  }
  if (!replaced_home && nenv < XSESS_MAX_ENV + 1) {
    child_env[nenv++] = hbrdp_home_kv;
  }
  child_env[nenv] = NULL;

  ensure_dir("/run");
  int pid = spawn_ex(spec.bin_path, argv, child_env, 0, 0);
  if (pid < 0) {
    print("[XSESS] note: cannot spawn hbrdpd ");
    print(spec.bin_path);
    print(" errno=");
    print_dec(errno);
    print("\n");
    return -1;
  }
  set_pid_oom_adj(pid, "-900\n");
  write_pid_file(XSESS_HBRDP_PID_FILE, pid);
  print("[XSESS] spawned hbrdpd ");
  print(spec.bin_path);
  print(" pid=");
  print_dec(pid);
  print(" (http=" XSESS_HBRDP_HTTP_PORT " https=" XSESS_HBRDP_HTTPS_PORT ")\n");
  return pid;
}

static const char *pick_shell_bin(void) {
  if (path_exists(XSESS_SHELL_BIN)) return XSESS_SHELL_BIN;
  return XSESS_SHELL_FALLBACK;
}

static int probe_sock_or_stat(const char *path) {
  if (xsess_probe_available()) return xsess_probe_connect(path) == 0;
  return path_exists(path);
}

/* Launch Debian 13 desktop services (system+session dbus-daemon,
 * gnome-keyring-daemon, pulseaudio, dunst, cupsd, cron) when installed on
 * the ext2 rootfs.  Returns supervisor pid, -1 if skipped/failed, or -2 if
 * the X server exited while waiting for services (status in *srv_status). */
static int start_desktop_services(int server, int *srv_status) {
  if (env_has(XSESS_OPT_NO_SERVICES, "1")) {
    log_s("desktop services disabled (" XSESS_OPT_NO_SERVICES "=1)");
    return -1;
  }
  if (!path_exists(XSESS_SERVICES_SCRIPT)) {
    return -1; /* native-only HobbyOS disk: preserve legacy behavior */
  }
  const char *sh = pick_shell_bin();
  if (!path_exists(sh)) {
    log_ss("WARN desktop services present but shell missing: ", sh);
    return -1;
  }
  ensure_dir("/dev/shm");
  ensure_dir("/run");
  ensure_dir("/run/dbus");
  ensure_dir("/run/user");
  ensure_dir("/run/user/1000");
  (void)unlink(XSESS_SERVICES_ENV_FILE);

  char *svc_argv[3];
  svc_argv[0] = (char *)sh;
  svc_argv[1] = (char *)XSESS_SERVICES_SCRIPT;
  svc_argv[2] = NULL;
  log_s("starting desktop services (dbus, gnome-keyring, pulseaudio, dunst, cupsd)");
  int svc = start(sh, svc_argv, 0);
  if (svc < 0) return -1;

  int svc_alive = 1;
  int env_ready = 0;
  for (int t = 0; t < XSESS_SERVICES_READY_MS; t += XSESS_POLL_MS) {
    if (xs_waitpid(server, srv_status, WNOHANG) == server) {
      stop_child("desktop services", svc);
      return -2;
    }
    int st = 0;
    if (svc_alive && xs_waitpid(svc, &st, WNOHANG) == svc) {
      describe_exit("desktop services", svc, st);
      svc_alive = 0;
      svc = -1;
      if (path_exists(XSESS_SERVICES_ENV_FILE)) env_ready = 1;
      break;
    }
    if (path_exists(XSESS_SERVICES_ENV_FILE)) {
      env_ready = 1;
      log_sd("desktop services ready after ~", t, " ms");
      break;
    }
    relay_pump(XSESS_POLL_MS);
  }

  if (env_ready) {
    (void)env_load_services_file();
  } else {
    log_sd("WARN desktop services env did not appear within ",
           XSESS_SERVICES_READY_MS, " ms (continuing)");
  }

  int sys_dbus = probe_sock_or_stat(XSESS_DBUS_SYSTEM_SOCK);
  int ses_dbus = probe_sock_or_stat(XSESS_DBUS_SESSION_SOCK);
  int pulse_ok = probe_sock_or_stat(XSESS_PULSE_SOCK);
  print("[XSESS] services status: dbus-system=");
  print(sys_dbus ? "ok" : "absent");
  print(" dbus-session=");
  print(ses_dbus ? "ok" : "absent");
  print(" pulse=");
  print(pulse_ok ? "ok" : "absent");
  print("\n");
  return svc;
}

static void start_requested(void) {
  static char buf[4096];
  int fd = open(XSESS_START_FILE, O_RDONLY);
  if (fd < 0) return;
  int n = (int)read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) {
    log_s("XSTART: empty");
    return;
  }
  buf[n] = '\0';
  const char *sh = pick_shell_bin();
  int have_hobby_helper = path_exists(XSESS_RUN_AS_HOBBY) && path_exists(sh);
  int drop_disabled = env_has(XSESS_OPT_NO_DROP_PRIVS, "1");
  char *p = buf;
  int spawned = 0;
  while (*p) {
    char *line = p;
    while (*p && *p != '\n' && *p != '\r') p++;
    if (*p) *p++ = '\0';
    while (*line == ' ' || *line == '\t') line++;
    if (!*line || *line == '#') continue;
    char *argv[XSESS_MAX_ARGV + 1];
    const char *exec_path = NULL;
    int argc = xs_prepare_start_argv(line, have_hobby_helper, drop_disabled,
                                     sh, &exec_path, argv, XSESS_MAX_ARGV + 1);
    if (argc <= 0 || !exec_path) continue;
    print("[XSESS] XSTART: ");
    print(exec_path);
    if (argc > 1) {
      print(" ");
      print(argv[1]);
    }
    print("\n");
    if (start(exec_path, argv, 0) >= 0) spawned++;
  }
  log_sd("XSTART: spawned ", spawned, " program(s)");
}

static void describe_exit(const char *what, int pid, int status) {
  print("[XSESS] ");
  print(what);
  print(" pid=");
  print_dec(pid);
  if (WIFEXITED(status)) {
    print(" exited status=");
    print_dec(WEXITSTATUS(status));
  } else {
    print(" killed signal=");
    print_dec(WTERMSIG(status));
  }
  print("\n");
}

/* Terminate one child: SIGTERM, bounded wait, SIGKILL, bounded wait. */
static void stop_child(const char *what, int pid) {
  if (pid <= 0) return;
  int status = 0;
  if (xs_waitpid(pid, &status, WNOHANG) == pid) {
    describe_exit(what, pid, status);
    return;
  }
  kill(pid, SIGTERM);
  for (int t = 0; t < XSESS_TERM_MS; t += XSESS_POLL_MS) {
    if (xs_waitpid(pid, &status, WNOHANG) == pid) {
      describe_exit(what, pid, status);
      return;
    }
    relay_pump(XSESS_POLL_MS);
  }
  kill(pid, SIGKILL);
  for (int t = 0; t < XSESS_TERM_MS; t += XSESS_POLL_MS) {
    if (xs_waitpid(pid, &status, WNOHANG) == pid) {
      describe_exit(what, pid, status);
      return;
    }
    relay_pump(XSESS_POLL_MS);
  }
  log_sd("WARN child did not die after SIGKILL pid=", pid, " (abandoned)");
}

/* Bounded readiness wait.  Returns 1 = ready, 0 = server died (status in
   *status), -1 = timed out with the server still alive. */
static int wait_server(int server, int *status) {
  int have_probe = xsess_probe_available();
  if (have_probe) {
    log_s("waiting for " XSESS_SOCKET " (named AF_UNIX connect probe)");
  } else {
    log_sd("named AF_UNIX not available in this build: assuming the server "
           "is ready if it survives ", XSESS_GRACE_MS, " ms");
  }
  int limit = have_probe ? XSESS_READY_MS : XSESS_GRACE_MS;
  for (int t = 0; t < limit; t += XSESS_POLL_MS) {
    if (xs_waitpid(server, status, WNOHANG) == server) return 0;
    if (have_probe && xsess_probe_connect(XSESS_SOCKET) == 0) {
      log_sd("server ready after ~", t, " ms");
      return 1;
    }
    relay_pump(XSESS_POLL_MS);
  }
  if (xs_waitpid(server, status, WNOHANG) == server) return 0;
  if (!have_probe) {
    log_s("server alive after grace period: proceeding");
    return 1;
  }
  return -1;
}

static void fallback(const char *why) {
  log_ss("session over: ", why);
  log_s("FALLBACK: launching " "/DESKTOP.BIN");
  char *const argv[] = {"DESKTOP.BIN", NULL};
  /* Give the desktop the kernel's start state: no fds (unset 1/2 = the
     console).  An inherited log pipe nobody drains would block its writes. */
  relay_pump(0);
  for (int fd = 0; fd <= 2; fd++) close(fd);
  if (g_relay_fd >= 0) close(g_relay_fd);
  g_relay_fd = -1;
  /* Replace this process: the HobbyOS desktop takes over the framebuffer
     exactly as when the kernel launches it directly.  The desktop gets the
     kernel's (empty) environment, not the X session's. */
  execve(kFallbackPath, argv, NULL);
  log_sd("ERROR execve(/DESKTOP.BIN) failed errno=", errno,
         "; trying spawn");
  int pid = spawn_ex(kFallbackPath, argv, NULL, 0, 0);
  if (pid < 0) {
    log_s("ERROR cannot start /DESKTOP.BIN either; giving up");
    exit(1);
  }
  int status;
  xs_waitpid(pid, &status, 0);
  exit(0);
}

int main(void) {
  log_s("IceWM session launcher starting");
  setup_stdio();
  env_build();
  ensure_dir("/tmp");
  ensure_dir("/tmp/.X11-unix");

  int server = start(kServerPath, kServerArgs, 1);
  if (server < 0) fallback("X server could not be started");

  int status = 0;
  int ready = wait_server(server, &status);
  if (ready == 0) {
    describe_exit("X server died during startup:", server, status);
    fallback("X server died before it was ready");
  }
  if (ready < 0) {
    log_sd("ERROR server not accepting on " XSESS_SOCKET " after ",
           XSESS_READY_MS, " ms");
    stop_child("X server", server);
    fallback("X server never became ready");
  }

  int services = start_desktop_services(server, &status);
  if (services == -2) {
    describe_exit("X server died during services startup:", server, status);
    fallback("X server died while starting desktop services");
  }

  int hbrdp = start_hbrdp_fallback();
  int hbrdp_managed = (hbrdp > 0);
  int hbrdp_backoff_ms = 2000;
  int hbrdp_restart_wait_ms = 0;
  int hbrdp_uptime_ms = 0;

  int no_wm = env_has(XSESS_OPT_NO_WM, "1");
  int bg = -1, wm = -1, demo = -1;
  if (no_wm) {
    /* Depth-8 / full-screen session: the client is the only window, and a WM
       that allocates its own colors (or refuses an 8-bit screen) would take
       the session down.  X itself maps the window. */
    log_s("no-WM mode (" XSESS_OPT_NO_WM "=1): server + autostart only");
  } else {
    bg = start(kBgPath, kBgArgs, 0);
    wm = start(kWmPath, kWmArgs, 1);
    if (wm < 0) {
      stop_child("background", bg);
      if (hbrdp > 0) {
        stop_child("hbrdpd", hbrdp);
        (void)unlink(XSESS_HBRDP_PID_FILE);
      }
      stop_child("desktop services", services);
      stop_child("X server", server);
      fallback("window manager could not be started");
    }
    demo = start(kDemoPath, kDemoArgs, 0);
    (void)start(kGtkDemoPath, kGtkDemoArgs, 0);
  }
  start_requested();
  log_s("session running");

  /* Reap until the server or the WM goes; others just get logged. */
  const char *why = "reap loop ended";
  for (;;) {
    int pid = xs_waitpid(-1, &status, WNOHANG);
    if (pid == 0) {
      relay_pump(250);   /* bounded: the reap check runs >= 4x a second */
      if (hbrdp_managed) {
        if (hbrdp > 0) {
          if (hbrdp_uptime_ms < 60000) hbrdp_uptime_ms += 250;
        } else if (hbrdp_restart_wait_ms > 0) {
          hbrdp_restart_wait_ms -= 250;
          if (hbrdp_restart_wait_ms <= 0) {
            hbrdp_restart_wait_ms = 0;
            hbrdp = start_hbrdp_fallback();
            if (hbrdp > 0) {
              hbrdp_uptime_ms = 0;
            } else {
              hbrdp_restart_wait_ms = hbrdp_backoff_ms;
              if (hbrdp_backoff_ms < 5000) hbrdp_backoff_ms = 5000;
              else if (hbrdp_backoff_ms < 10000) hbrdp_backoff_ms = 10000;
            }
          }
        }
      }
      continue;
    }
    if (pid < 0) {
      if (errno == EINTR) continue;
      log_sd("ERROR waitpid failed errno=", errno, "");
      break;
    }
    if (pid == server) {
      describe_exit("X server", pid, status);
      server = -1;
      why = "X server exited";
      break;
    }
    if (pid == wm) {
      describe_exit("window manager", pid, status);
      wm = -1;
      why = "window manager exited";
      break;
    }
    if (pid == bg) {
      describe_exit("background", pid, status);
      bg = -1;
    } else if (pid == demo) {
      describe_exit("demo client", pid, status);
      demo = -1;
    } else if (pid == hbrdp) {
      describe_exit("hbrdpd", pid, status);
      hbrdp = -1;
      (void)unlink(XSESS_HBRDP_PID_FILE);
      if (hbrdp_managed) {
        if (hbrdp_uptime_ms >= 60000) hbrdp_backoff_ms = 2000;
        hbrdp_restart_wait_ms = hbrdp_backoff_ms;
        log_sd("scheduling hbrdpd restart in ", hbrdp_restart_wait_ms, " ms");
        if (hbrdp_backoff_ms < 5000) hbrdp_backoff_ms = 5000;
        else if (hbrdp_backoff_ms < 10000) hbrdp_backoff_ms = 10000;
        hbrdp_uptime_ms = 0;
      }
    } else if (pid == services) {
      describe_exit("desktop services", pid, status);
      services = -1;
    } else {
      describe_exit("child", pid, status);
    }
  }

  stop_child("demo client", demo);
  stop_child("window manager", wm);
  stop_child("background", bg);
  if (hbrdp > 0) {
    stop_child("hbrdpd", hbrdp);
    (void)unlink(XSESS_HBRDP_PID_FILE);
  }
  stop_child("desktop services", services);
  stop_child("X server", server);
  fallback(why);
  return 0;
}
