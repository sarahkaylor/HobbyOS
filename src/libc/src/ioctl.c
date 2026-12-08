/*
 * HobbyOS selfhost W2-4: ioctl.
 *
 * No SYS_IOCTL-class call exists in the frozen syscall table (checked
 * against src/include/syscall.h — SYS_FCNTL/SYS_GETSOCKOPT/SYS_SETSOCKOPT
 * are the only fd-option rows), so most requests are ENOTTY.  The
 * variadic shape matches glibc so ported code compiles; the extra
 * arguments are never examined.
 *
 * Three classes are real:
 *   - FIONREAD/FIONBIO map onto SYS_AVAILABLE and fcntl (IceWM M1).
 *   - TIOCGWINSZ performs the desktop terminal-mode handshake: it emits
 *     the opt-in ESC ] V 1 ~ on stdout, then reads the desktop's
 *     ESC ] S <rows>;<cols> ~ reply from stdin and reports it as a
 *     winsize.  That is the HobbyOS equivalent of asking a tty for its
 *     size, and it is what ncurses/readline call during initscr.  When
 *     no desktop answers (a plain console program, a host test) the
 *     request times out once and every later call is ENOTTY.
 *
 * Under HOST_TEST the symbol is renamed hb_*.
 */
#include <stdarg.h>
#include <errno.h>
#include <sys/ioctl.h>

#ifdef HOST_TEST
#define HB_NAME(name) hb_##name
#else
#define HB_NAME(name) name
#endif

#ifndef HOST_TEST
/* IceWM M1: the two socket ioctls X transports use, mapped onto existing
 * rows: FIONREAD -> SYS_AVAILABLE (14), FIONBIO -> fcntl(F_SETFL). */
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include "syscall.h"
extern int available(int fd);
extern long syscall(long number, ...);

/* ---- terminal size: the ESC ] V / ESC ] S desktop handshake -----------
 *
 * The desktop answers a terminal-mode opt-in with a single OSC message on
 * the app's stdin pipe (see wm_term_send_size in src/user/graphics/window.c):
 *
 *     ESC ] S <rows>;<cols> ~
 *
 * We read it byte-at-a-time so a keystroke that arrives after the reply
 * cannot be swallowed by a bulk read, and we cache the answer.  A window
 * reflow re-sends the message to the running program; ncurses' input path
 * surfaces that as KEY_RESIZE through the port's resize patch.
 */
static int hbterm_rows;      /* 0 = not yet known */
static int hbterm_cols;
static int hbterm_state;     /* 0 = untried, 1 = ok, 2 = unavailable */

int hbterm_size(int *rows, int *cols) {
  if (hbterm_state != 1) return -1;
  if (rows) *rows = hbterm_rows;
  if (cols) *cols = hbterm_cols;
  return 0;
}

/* Parser over the reply byte stream: ESC ] S [ ] digits ; digits ~ */
static void hbterm_parse_byte(int *row, int *col, int *have_rows, int *state,
                              char c) {
  switch (*state) {
  case 0: if (c == 27) *state = 1; break;
  case 1: *state = (c == ']') ? 2 : (c == 27 ? 1 : 0); break;
  case 2: *state = (c == 'S') ? 3 : (c == 27 ? 1 : 0); break;
  case 3:
    if (c == ' ') break;                    /* "S <rows>" form */
    if (c >= '0' && c <= '9') {
      if (!*have_rows) *row = *row * 10 + (c - '0');
      else *col = *col * 10 + (c - '0');
      if (*row > 9999) *row = 9999;
      if (*col > 9999) *col = 9999;
      break;
    }
    if (c == ';') { *have_rows = 1; break; }
    if (c == '~' && *have_rows) { *state = 4; break; }
    *state = 0;
    break;
  default: *state = 0; break;
  }
}

static int hbterm_query(int fd_out, int fd_in, struct winsize *ws) {
  static const char req[] = "\033]V1~";
  int row = 0, col = 0, have_rows = 0, state = 0;
  int got_reply = 0;
  struct pollfd pfd;
  struct stat st;
  long wr;
  int i;

  if (!ws) return -1;
  /* Only a desktop-spawned program talks this protocol: its stdout is the
   * window's pipe.  On the serial console (or a redirected file) answer
   * ENOTTY immediately instead of printing the request into the output. */
  if (fstat(fd_out, &st) != 0 || !S_ISFIFO(st.st_mode)) return -1;
  wr = write(fd_out, req, sizeof req - 1);
  if (wr != (long)sizeof req - 1) return -1;

  pfd.fd = fd_in;
  pfd.events = POLLIN;
  /* Bound the wait: a desktop answers in one frame (~16 ms).  A console
   * program gets no reply and pays this once, then caches "no tty". */
  for (i = 0; i < 800; i++) {
    char c;
    int pr = poll(&pfd, 1, 1);   /* 1 ms per turn, <= 800 ms total */
    if (pr < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (pr == 0) continue;
    if (read(fd_in, &c, 1) != 1) return -1;
    hbterm_parse_byte(&row, &col, &have_rows, &state, c);
    if (have_rows && state == 4) {
      /* Only a complete ESC ] S <rows>;<cols> ~ counts: accepting digits
       * before the '~' once read a partially-delivered "53;9" (of "53;98")
       * as a 9-column terminal. */
      got_reply = (col > 0);
      if (!got_reply) state = 3;   /* malformed: keep scanning */
      if (got_reply) break;
    }
  }
  if (!got_reply || row <= 0 || col <= 0) return -1;
  ws->ws_row = (unsigned short)row;
  ws->ws_col = (unsigned short)col;
  ws->ws_xpixel = 0;
  ws->ws_ypixel = 0;
  hbterm_rows = row;
  hbterm_cols = col;
  return 0;
}
#endif /* !HOST_TEST */

int HB_NAME(ioctl)(int fd, unsigned long request, ...) {
  va_list ap;
  void *arg;

  va_start(ap, request);
  arg = va_arg(ap, void *);
  va_end(ap);

#ifndef HOST_TEST
  if (request == FIONREAD || request == FIONBIO) {
    int *iarg = (int *)arg;
    if (!iarg) {
      errno = EFAULT;
      return -1;
    }
    if (request == FIONREAD) {
      int n = available(fd);
      if (n < 0) {
        errno = (n == -1) ? ENOTTY : -n;
        return -1;
      }
      *iarg = n;
      return 0;
    }
    {
      int fl = fcntl(fd, F_GETFL);
      if (fl < 0) return -1;
      fl = *iarg ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
      return fcntl(fd, F_SETFL, fl) < 0 ? -1 : 0;
    }
  }
  if (request == TIOCGWINSZ) {
    struct winsize *ws = (struct winsize *)arg;
    if (!ws) {
      errno = EFAULT;
      return -1;
    }
    if (hbterm_state == 0) {
      /* The request goes to the window's output (stdout) and the desktop's
       * size reply arrives on the app's stdin.  ncurses calls this with
       * cur_term->Filedes, which is the OUTPUT fd (1) — reading the reply
       * from there would read our own pipe.  Input is always fd 0 for a
       * desktop-spawned program. */
      if (hbterm_query(1, 0, ws) == 0) {
        hbterm_state = 1;
        return 0;
      }
      hbterm_state = 2;
    } else if (hbterm_state == 1) {
      ws->ws_row = (unsigned short)hbterm_rows;
      ws->ws_col = (unsigned short)hbterm_cols;
      ws->ws_xpixel = 0;
      ws->ws_ypixel = 0;
      return 0;
    }
    errno = ENOTTY;
    return -1;
  }
  if ((uint32_t)request == (uint32_t)BLKSSZGET ||
      (uint32_t)request == (uint32_t)BLKGETSIZE64 ||
      (uint32_t)request == (uint32_t)BLKRRPART) {
    long r = syscall(SYS_IOCTL, (long)fd, (long)request, (long)arg);
    if (r < 0) {
      errno = (int)(-r);
      return -1;
    }
    return (int)r;
  }
#endif
  (void)fd;
  (void)request;
  errno = ENOTTY;
  return -1;
}
