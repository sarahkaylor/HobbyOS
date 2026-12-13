/*
 * steamlaunch.c — start the real Steam client (steamrt64, x86-64 Linux) on
 * HobbyOS from the boot wave.
 *
 * Why a native launcher instead of a WAVE.CFG line naming the binary:
 *   - the Steam tree lives on the ext2 data disk (/EXT), and a compat process
 *     needs HOME to be writable (it creates ~/.steam, package/, logs/), which
 *     only a writable volume gives it;
 *   - ld.so does not search the glibc pin's directory by default, so
 *     LD_LIBRARY_PATH must name /LIB64;
 *   - Steam writes its evidence to logs/ *.txt, not to stdout, so the launcher
 *     reads those back and prints them to the serial console after exit.
 *
 * Every row goes through print_console() (SYS_WRITE_CONSOLE), never fd 1:
 * under MODE=desktop fd 1 may be a window-protocol pipe.
 *
 * The child is started with spawn_ex(path, argv, envp) so argv[0] is the real
 * path (glibc uses it for $ORIGIN, and Steam resolves its install root from
 * it) and so the environment is explicit.
 */
#include <fcntl.h>
#include <errno.h>
#include "libc.h"

/* Where the launcher expects things.  Overridable at compile time so the same
 * source can drive a second layout without a fork. */
#ifndef STEAM_EXE
/* Valve's own layout, LOWERCASE: the updater commits its files with
 * rename(3) into $ROOT/steamrt64/..., so that directory must already exist and
 * be spelled exactly this way.  Measured: with the binary in an uppercase
 * /EXT/STEAM/STEAMRT64, the commit step answered
 * "failed to rename package/tmp/./steamrt64/chrome_100_percent.pak_ ->
 * ./steamrt64/chrome_100_percent.pak (error 2)" for every file of that
 * directory — the destination dir simply was not there — and the whole update
 * was reverted. */
#define STEAM_EXE "/EXT/STEAM/steamrt64/steam"
#endif
#ifndef STEAM_ROOT
#define STEAM_ROOT "/EXT/STEAM"
#endif
#ifndef STEAM_HOME
#define STEAM_HOME "/EXT/HOME"
#endif
#ifndef STEAM_LIBDIR
#define STEAM_LIBDIR "/lib64:/lib/x86_64-linux-gnu:/LIB64"
#endif

static void pc(const char *s) { print_console(s); }

static void pd(long v) {
  char b[24];
  int n = 0;
  unsigned long u;
  if (v < 0) { pc("-"); u = (unsigned long)(-v); } else { u = (unsigned long)v; }
  do { b[n++] = (char)('0' + (u % 10)); u /= 10; } while (u && n < 23);
  while (n > 0) { char c[2]; c[0] = b[--n]; c[1] = 0; pc(c); }
}

/* Echo one file to the console, one physical line per row, prefixed.  Bounded
 * (Steam's logs run to thousands of lines): `limit` lines, `maxcol` columns. */
static void echo_file(const char *path, const char *tag, int limit, int maxcol) {
  int fd = open(path, O_RDONLY);
  pc(tag);
  pc(" open ");
  pc(path);
  pc(" fd=");
  pd(fd);
  if (fd < 0) {
    pc(" errno=");
    pd(errno);
    pc("\n");
    return;
  }
  pc("\n");
  char buf[1024];
  int n, line = 0, col = 0, printed = 0;
  while ((n = (int)read(fd, buf, sizeof buf)) > 0 && printed < limit) {
    for (int i = 0; i < n && printed < limit; i++) {
      char c = buf[i];
      if (c == '\r') continue;
      if (c == '\n') {
        pc("\n");
        line++;
        col = 0;
        /* Steam's bootstrap log separates sessions with blank lines; keep the
         * last session readable but do not flood the serial console. */
        printed++;
        continue;
      }
      if (col < maxcol) {
        char s[2];
        s[0] = c;
        s[1] = 0;
        pc(s);
        col++;
      }
    }
  }
  close(fd);
  if (col) pc("\n");
}

int main(int argc, char **argv) {
  (void)argc;
  pc("[STEAM] steamlaunch: starting\n");

  /* The install root must exist before Steam probes it; HOME must be a real
   * writable directory (Steam creates ~/.steam/{steam,root,...} symlinks). */
  mkdir(STEAM_ROOT);
  mkdir(STEAM_HOME);
  int t = open(STEAM_HOME "/.write-probe", O_CREAT | O_WRONLY, 0644);
  pc("[STEAM] home write-probe fd=");
  pd(t);
  pc(" errno=");
  pd(t < 0 ? errno : 0);
  pc("\n");
  if (t >= 0) { close(t); unlink(STEAM_HOME "/.write-probe"); }

  /* Clear the single-instance rendezvous.  Steam decides "an instance is
   * already running" from ~/.steam/steam.pid + ~/.steam/steam.pipe; a stale
   * pair from a killed run makes the new process forward its command line and
   * exit 0 in silence (measured: every run after the installer completed
   * exited immediately with no rows at all).  steam.sh's is_steam_running()
   * does the same cleanup by validating /proc/<pid>/fd, which this kernel does
   * not expose, so the files are removed here instead.
   * NB: mkfifo is a regular-file placeholder on HobbyOS, so the pipe cannot
   * outlive a run in a meaningful way either. */
  unlink(STEAM_HOME "/.steam/steam.pipe");
  unlink(STEAM_HOME "/.steam/steam.pid");

  /* Opt in to the 64-bit (steamrt64) client.  Without this marker the
   * bootstrapper prints "ReexecToLauncher: not opted into steamrt3 client" and
   * exits 42 asking to be restarted in the 32-bit scout environment — which is
   * the one thing HobbyOS's x86_64 compat track cannot run.  steam.sh checks
   * the same file before exec'ing steamrt64/steam, so this is exactly the
   * distro's own opt-in, not a private hack. */
  int opt = open(STEAM_ROOT "/.steam-enable-steamrt64-client",
                 O_CREAT | O_WRONLY, 0644);
  if (opt >= 0) close(opt);
  pc("[STEAM] steamrt64 opt-in marker fd=");
  pd(opt);
  pc("\n");

  char *cargv[] = {
      (char *)STEAM_EXE,
      0,
  };
  char *envp[] = {
      (char *)"HOME=" STEAM_HOME,
      (char *)"LD_LIBRARY_PATH=" STEAM_LIBDIR,
      (char *)"TMPDIR=" STEAM_HOME,
      (char *)"PATH=/:/BIN",
      (char *)"LANG=C",
      (char *)"LC_ALL=C",
      (char *)"TERM=dumb",
      (char *)"SHELL=/SH.BIN",
      /* Steam's own knobs that keep it on the plain path we can support:
       *   STEAM_RUNTIME=0        - no SteamRT container (no bwrap/namespaces);
       *   -no-cef-sandbox        - no setuid/user namespaces for the webhelper;
       *   STEAM_DISABLE_... : keep hardware probes off during bring-up. */
      /* Steam's bootstrapper (its own OpenSSL) greps a fixed list of system
       * bundle paths and then honours SSL_CERT_FILE; /CERTS/CA.PEM is the
       * bundle every HobbyOS image already ships (Makefile STG_PUT), so name
       * it here instead of trusting a distro layout that does not exist.
       * Without it: "opensslconnection.cpp: unable to load trusted SSL root
       * certificates" and the CDN request dies as "http error 0". */
#ifdef STEAM_DISPLAY
      /* Desktop (IceWM) session: the compat libX11 speaks the window protocol
       * on fd 0/1, which HBHOST.BIN plays — but Steam's own UI layer decides
       * "is there a display" from DISPLAY before it asks for a window.
       * Only defined for tools/steam/steam_boot.sh --desktop: in MODE=test
       * there is no window host, and a DISPLAY there would park the client in
       * a protocol read on the console instead of failing the way it does now. */
      (char *)"DISPLAY=" STEAM_DISPLAY,
#endif
      (char *)"SSL_CERT_FILE=/CERTS/CA.PEM",
      (char *)"STEAM_RUNTIME=0",
      (char *)"STEAM_NO_PIPE_SERVER=0",
      0,
  };

  /* fd 2 -> /dev/console so the compat loader's rows and the client's stderr
   * reach the serial log (fd 1 may be a window-protocol pipe). */
  int cfd = open("/dev/console", O_RDWR);
  int fdmap[1][2];
  fdmap[0][0] = cfd;
  fdmap[0][1] = 2;

  pc("[STEAM] exec ");
  pc(STEAM_EXE);
  pc(" HOME=" STEAM_HOME " LD_LIBRARY_PATH=" STEAM_LIBDIR "\n");

  /* Steam's launcher protocol: MAGIC_RESTART_EXITCODE (42) means "run me
   * again" — steam.sh does `exec "$0" "$@"` on it, and the bootstrapper uses it
   * after installing an update so the new binary runs.  Exit status 42 lands in
   * the low byte of a wait status, hence the & 0x7f / 42 test. */
  for (int attempt = 1; attempt <= 3; attempt++) {
    int pid = spawn_ex(STEAM_EXE, cargv, envp, (const int (*)[2])fdmap,
                       cfd >= 0 ? 1 : 0);
    pc("[STEAM] spawn_ex pid=");
    pd(pid);
    if (pid < 0) {
      pc(" errno=");
      pd(errno);
      pc(errno == 2 ? " (ENOENT: target or interpreter missing)" : "");
      pc("\n");
      break;
    }
    pc("\n");
    int st = 0;
    int rc = waitpid(pid, &st, 0);
    int code = (st >> 8) & 0xFF;
    pc("[STEAM] child reaped waitpid=");
    pd(rc);
    pc(" status=");
    pd(st);
    pc(" exit=");
    pd(code);
    pc("\n");
    if (code != 42) break;
    pc("[STEAM] exit 42 = MAGIC_RESTART_EXITCODE, re-running the launcher\n");
    /* The child may have replaced the tree we are about to exec; nothing to do
     * but try again — that is the same thing steam.sh does. */
  }
  if (cfd >= 0) close(cfd);

  echo_file(STEAM_ROOT "/logs/bootstrap_log.txt", "[STEAMLOG]", 120, 220);
  echo_file(STEAM_ROOT "/logs/console-linux.txt", "[STEAMCON]", 80, 220);
  echo_file(STEAM_ROOT "/logs/updateui_child.txt", "[STEAMUI]", 40, 220);
  pc("[STEAM] steamlaunch: done\n");
  return 0;
}
