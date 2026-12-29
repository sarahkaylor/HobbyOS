/*
 * wmcore.c - the HobbyOS window-protocol core.
 *
 * IceWM is HobbyOS's only desktop environment; the native desktop manager
 * (DESKTOP.BIN) is retired.  Native HobbyOS applications still speak the
 * window protocol (src/user_include/graphics/window.h) and IceWM hosts
 * them as real X windows through HBHOST.BIN (src/user/hbhost/), which
 * compiles this file directly (hbhost_desk.c includes it) so every hosted
 * app window is decoded, painted and fed input by the same code the old
 * desktop used.  The host tests under src/host/ also include it.
 *
 * This file is the per-window protocol/engine layer only: the output
 * escape state machine (CSI/OSC dispatch), the terminal-mode grid driver,
 * the key/mouse/wheel/close message builders, and the pointer
 * drag/hover bookkeeping.  The desktop shell (taskbar, menus, wallpaper,
 * compositor, launcher and the event loop) is gone.
 */
#include "graphics.h"
#include "theme.h"
#include "libc.h"
#include "window.h"
#ifndef HOST_TEST
#include "syscall.h"
#endif

char keymap[128] = {0,    27,  '1', '2',  '3',  '4',  '5', '6', '7',  '8',
                    '9',  '0', '-', '=',  '\b', '\t', 'q', 'w', 'e',  'r',
                    't',  'y', 'u', 'i',  'o',  'p',  '[', ']', '\n', 0,
                    'a',  's', 'd', 'f',  'g',  'h',  'j', 'k', 'l',  ';',
                    '\'', '`', 0,   '\\', 'z',  'x',  'c', 'v', 'b',  'n',
                    'm',  ',', '.', '/',  0,    '*',  0,   ' ', 0};

char shift_keymap[128] = {0,    27,  '!', '@',  '#',  '$',  '%', '^', '&',  '*',
                          '(',  ')', '_', '+',  '\b', '\t', 'Q', 'W', 'E',  'R',
                          'T',  'Y', 'U', 'I',  'O',  'P',  '{', '}', '\n', 0,
                          'A',  'S', 'D', 'F',  'G',  'H',  'J', 'K', 'L',  ':',
                          '"',  '~', 0,   '|',  'Z',  'X',  'C', 'V', 'B',  'N',
                          'M',  '<', '>', '?',  0,    '*',  0,   ' ', 0};

static int shift_pressed = 0;

static inline long my_syscall(long sysno, long arg0, long arg1, long arg2, long arg3) {
#ifdef __x86_64__
  long ret;
  register long rdi __asm__("rdi") = arg0;
  register long rsi __asm__("rsi") = arg1;
  register long rdx __asm__("rdx") = arg2;
  register long r10 __asm__("r10") = arg3;
  __asm__ volatile("syscall\n"
                   : "=a"(ret)
                   : "a"(sysno), "r"(rdi), "r"(rsi), "r"(rdx), "r"(r10)
                   : "rcx", "r11", "memory");
  return ret;
#else
  register long x8 asm("x8") = sysno;
  register long x0 asm("x0") = arg0;
  register long x1 asm("x1") = arg1;
  register long x2 asm("x2") = arg2;
  register long x3 asm("x3") = arg3;
  asm volatile("svc #0"
               : "=r"(x0)
               : "r"(x8), "r"(x0), "r"(x1), "r"(x2), "r"(x3)
               : "memory");
  return x0;
#endif
}

__attribute__((weak)) void print_console(const char *s) {
  int len = 0;
  while (s[len]) len++;
  my_syscall(1, (long)s, len, 0, 0);
}

extern struct window windows[MAX_WINDOWS];
extern int num_windows;

/* Currently focused window id (-1 = none). HBHOST sets this to its one
 * hosted window so key forwarding has an owner. */
static int focused_window = -1;

/* ---- Pointer drag support (drag & drop) ------------------------------
 * A press in the content area of a window that opted into mouse events
 * (ESC ] P 1 ~) opens a "drag session" for that window. While the button is
 * held, pointer motion is forwarded as ESC [ G <col>;<row>;<btn> ~ and the
 * button release as ESC [ R <x>;<y>;<btn> ~, both clamped to the
 * window's content area (cells for text windows, pixels for pixel-mode
 * windows). Press, drag and release all go through
 * desktop_send_hook so host tests can capture them instead of writing to
 * the app's pipe. Windows that never see a press never get G/R events.
 * (Motion WITHOUT a press -- cursor tracking -- is the separate
 * ESC [ T report built and sent further down; see wm_hover_service.)
 *
 * The helper functions below are non-static so src/host/desktop_drag_test.c
 * can drive them directly. */

static int drag_win_id = -1;   /* window that received the press (-1 = none) */
static int drag_last_x = -1;   /* last cell/pixel reported to that window   */
static int drag_last_y = -1;

static void window_write_default(int win_id, const char *buf, int len) {
  for (int i = 0; i < num_windows; i++) {
    if (windows[i].id == win_id) {
      int wr = write(windows[i].stdin_fd, buf, len);
      (void)wr;
      return;
    }
  }
}

/* Where forwarded mouse events go. Host tests swap this for a capture. */
void (*desktop_send_hook)(int win_id, const char *buf, int len) = window_write_default;

/* ====================================================================== */
/* Keyboard input: modifiers, key payloads, software auto-repeat          */
/*                                                                        */
/* The desktop forwards the focused window's keys as the byte stream a     */
/* terminal would send: printable bytes (Shift picks the legend, Ctrl      */
/* turns a letter into its classic control byte), ESC sequences for the    */
/* special keys.  A held key keeps firing (auto-repeat) after a delay,     */
/* which also lets a held arrow scroll a list without the device having    */
/* to send repeat events.                                                  */
/*                                                                        */
/* src/host/desktop_input_test.c is the spec for this behavior:            */
/* map_key_char() / key_may_repeat() / key_repeat_tick() and the state     */
/* they read (ctrl_pressed, held_key_*) are exercised there directly.      */
/* ====================================================================== */

static struct window *find_window(int id);   /* window lookup, defined below */

static int ctrl_pressed = 0;
static int alt_pressed = 0;
static int caps_lock_on = 0;   /* toggled by KEY_CAPSLOCK (58) presses */

/* Modifier bits reported to pixel-mode windows (ESC [ K <mods> ~, the
 * F1.8 input-v2 addition -- see window.h): 1=Shift 2=Ctrl 4=Alt, OR-ed.
 * Shift and Ctrl also keep their classic byte mapping (map_key_char
 * above); the K message is additive and is what carries Alt, which has
 * no byte of its own. */
#define MOD_SHIFT 1
#define MOD_CTRL  2
#define MOD_ALT   4

static int current_mods(void) {
  return (shift_pressed ? MOD_SHIFT : 0) | (ctrl_pressed ? MOD_CTRL : 0) |
         (alt_pressed ? MOD_ALT : 0);
}

/* Auto-repeat timing: wait KEY_REPEAT_DELAY_MS before the first repeat,
 * then fire every KEY_REPEAT_PERIOD_MS.  held_key_last_ms == 0 means "no
 * repeat fired yet for this press". */
#define KEY_REPEAT_DELAY_MS 400
#define KEY_REPEAT_PERIOD_MS 50
static int held_key_code = -1;
static int held_key_since_ms = 0;
static int held_key_last_ms = 0;

/* Byte for a key press.  Shift selects the shifted legend; Ctrl turns a
 * letter into its control byte (Ctrl+C = 0x03, Ctrl+Q = 0x11) -- digits
 * and punctuation keep their plain legend, which is what nano binds them
 * to anyway (Ctrl+digit has no classic meaning). */
static char map_key_char(int code) {
  if (code < 0 || code >= 128) return 0;
  char c = shift_pressed ? shift_keymap[code] : keymap[code];
  /* Caps Lock inverts the case of letters only (Shift+letter with Caps Lock
   * on gives lowercase, as on every desktop). */
  if (caps_lock_on && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
    c = (char)(c ^ 0x20);
  if (ctrl_pressed && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
    c = (char)(c & 0x1f);
  return c;
}

/* Keys that may auto-repeat while held: the arrows and ordinary printable
 * keys.  Enter/Tab/Backspace do not repeat, the function keys do not, and
 * nothing repeats while Ctrl is held -- a held Ctrl+C must fire once. */
static int key_may_repeat(int code) {
  if (ctrl_pressed) return 0;
  if (code == 103 || code == 105 || code == 106 || code == 108) return 1; /* arrows */
  char c = map_key_char(code);
  return c >= 0x20 && c != 0x7f;
}

/* Bytes to forward for a key press.  `out` must hold 8 bytes; returns the
 * length, or 0 when there is nothing to forward (unknown key, or one the
 * desktop consumes itself such as F4). */
static int key_payload(int code, char *out) {
  /* Arrows are 103/105/106/108 only: 104 (PgUp) and 107 (End) sit inside
   * that range but are NOT arrows -- matching them here left out[2]
   * uninitialized and sent ESC [ <stack garbage>, so End and PgUp never
   * reached any window. */
  if (code == 103 || code == 105 || code == 106 || code == 108) { /* arrows */
    out[0] = 27; out[1] = '[';
    if (code == 103) out[2] = 'A';                   /* Up */
    if (code == 108) out[2] = 'B';                   /* Down */
    if (code == 106) out[2] = 'C';                   /* Right */
    if (code == 105) out[2] = 'D';                   /* Left */
    return 3;
  }
  if (code == 102) { out[0] = 27; out[1] = '['; out[2] = 'H'; return 3; }   /* Home */
  if (code == 107) { out[0] = 27; out[1] = '['; out[2] = 'F'; return 3; }   /* End */
  if (code == 104) { out[0]=27; out[1]='['; out[2]='5'; out[3]='~'; return 4; }/* PgUp */
  if (code == 109) { out[0]=27; out[1]='['; out[2]='6'; out[3]='~'; return 4; }/* PgDn */
  if (code == 110) { out[0]=27; out[1]='['; out[2]='2'; out[3]='~'; return 4; }/* Insert */
  if (code == 111) { out[0]=27; out[1]='['; out[2]='3'; out[3]='~'; return 4; }/* Delete */
  if (code == 15 && shift_pressed) {                                            /* Shift+Tab */
    out[0]=27; out[1]='['; out[2]='Z'; return 3;
  }
  if (code >= 59 && code <= 68) {                    /* F1-F10, xterm numbers */
    int n = (code <= 63) ? 11 + (code - 59) : 17 + (code - 64);
    out[0]=27; out[1]='['; out[2]=(char)('0'+n/10); out[3]=(char)('0'+n%10); out[4]='~';
    return 5;
  }
  if (code == 87 || code == 88) {                    /* F11/F12 */
    out[0]=27; out[1]='['; out[2]='2'; out[3]=(code == 87) ? '3' : '4'; out[4]='~';
    return 5;
  }
  char c = map_key_char(code);
  if (c) { out[0] = c; return 1; }
  return 0;
}

/* Build the modifier report for a pixel-mode keypress: ESC [ K <mods> ~.
 * mods is the OR of the MOD_* bits above (0..7, always one digit).
 * Wire bytes carry NO spaces -- the spaces in the protocol comments are
 * notation, exactly like ESC [ P <col>;<row>;<btn> ~ above (the mouse
 * builder writes none either).  Returns the byte count (excluding NUL).
 * Non-static so the host test asserts on it directly. */
int wm_build_mods_seq(char *out, int cap, int mods) {
  if (mods < 0) mods = 0;
  if (mods > 7) mods = 7;
  char body[8];
  int j = 0;
  body[j++] = 27; body[j++] = '['; body[j++] = 'K';
  body[j++] = (char)('0' + mods);
  body[j++] = '~';
  if (j > cap - 1) j = cap - 1;
  for (int i = 0; i < j; i++) out[i] = body[i];
  out[j] = '\0';
  return j;
}

/* Forward one key message stream to a window.  A pixel-mode window is
 * told the live modifier state first (ESC [ K <mods> ~, one write), then
 * the key payload (a second write) -- one write() per message, the wire
 * protocol's atomicity rule (window.h).  Every other window gets exactly
 * the payload it always got, byte for byte. */
static void forward_payload_to_window(int win_id, const char *seq, int n) {
  struct window *w = find_window(win_id);
  if (w && w->pixel_mode) {
    char mods_seq[8];
    int mn = wm_build_mods_seq(mods_seq, sizeof mods_seq, current_mods());
    desktop_send_hook(win_id, mods_seq, mn);
  }
  desktop_send_hook(win_id, seq, n);
}

/* GB-186: the desktop routes a key to exactly ONE owner.
 *
 *   WINDOWED owner   -- a focused desktop window (focused_window >= 0).  The
 *                       payload is written to that window's stdin pipe; every
 *                       app and every game the launcher tiles has one.
 *   NON-WINDOWED owner -- otherwise, the child the desktop last launched
 *                       (nonwindowed_key_fd).  A fullscreen game that maps the
 *                       framebuffer and draws straight into it has no window
 *                       to receive a forward; without this leg the desktop
 *                       still drains the kernel's (single) input ring, so the
 *                       key would be consumed and dropped on the floor.
 *
 * The owner is set at spawn time (the desktop owns the write end of the
 * child's stdin pipe) and cleared when that child's window is torn down.
 * -1 means "no owner", and the key is intentionally discarded.
 */
static int nonwindowed_key_fd = -1;    /* stdin write end of the last launch */
static int nonwindowed_key_pid = -1;

static void __attribute__((unused)) set_nonwindowed_key_owner(int pid, int fd) {
  nonwindowed_key_pid = pid;
  nonwindowed_key_fd = fd;
  /* A key held while the owner changes must not leak its auto-repeat into
   * the new owner: a fresh press is required to arm repeat again. */
  held_key_code = -1;
  held_key_last_ms = 0;
}

static void clear_nonwindowed_key_owner(int pid) {
  if (pid >= 0 && pid != nonwindowed_key_pid) return;
  nonwindowed_key_pid = -1;
  nonwindowed_key_fd = -1;
  held_key_code = -1;
  held_key_last_ms = 0;
}

/* Forward one key press to the owning process and arm auto-repeat (a fresh
 * press always re-arms; a non-repeatable key disarms a previous one). */
static void __attribute__((unused)) forward_key_to_focused(int code, int now_ms) {
  char seq[8];
  int n = key_payload(code, seq);
  if (n <= 0) return;
  if (focused_window >= 0) {
    forward_payload_to_window(focused_window, seq, n);
  } else if (nonwindowed_key_fd >= 0) {
    /* Non-windowed owner: the same terminal-shaped bytes a window would get,
     * on the child's stdin pipe (native games drain it with read(0)). */
    int wr = write(nonwindowed_key_fd, seq, n);
    (void)wr;
  } else {
    return;   /* no owner: drop the key, as before */
  }
  if (key_may_repeat(code)) {
    held_key_code = code;
    held_key_since_ms = now_ms;
    held_key_last_ms = 0;
  } else {
    held_key_code = -1;
  }
}

/* One auto-repeat turn: a key held past the delay keeps firing the same
 * payload through the focused window.  Quiet while nothing is focused. */
static void __attribute__((unused)) key_repeat_tick(int now_ms) {
  if (held_key_code < 0) return;
  if (!key_may_repeat(held_key_code)) return;
  if (focused_window < 0) return;
  if (now_ms - held_key_since_ms < KEY_REPEAT_DELAY_MS) return;
  if (held_key_last_ms != 0 && now_ms - held_key_last_ms < KEY_REPEAT_PERIOD_MS)
    return;

  char seq[8];
  int n = key_payload(held_key_code, seq);
  if (n <= 0) return;
  forward_payload_to_window(focused_window, seq, n);
  held_key_last_ms = now_ms;
}

static struct window *find_window(int id) {
  for (int i = 0; i < num_windows; i++) {
    if (windows[i].id == id) return &windows[i];
  }
  return 0;
}

/* Append the decimal digits of a non-negative value (no padding) and
 * return the new fill position.  Values are capped at 4 digits: the
 * desktop's coordinates (content cells or pixels) fit comfortably. */
static int seq_append_int(char *out, int j, int v) {
  if (v < 0) v = 0;
  if (v > 9999) v = 9999;
  char digits[8];
  int d = 0;
  if (v == 0) digits[d++] = '0';
  while (v > 0) { digits[d++] = (char)('0' + v % 10); v /= 10; }
  while (d > 0) out[j++] = digits[--d];
  return j;
}

/* Build one mouse escape sequence: ESC [ <kind> <x> ; <y> ; <btn> ~
 * kind: 'P' press, 'G' drag, 'R' release. x/y are content cells for a
 * text window and content pixels for a pixel-mode window (see window.h);
 * all parameters must be >= 0.
 * Returns the number of bytes written (excluding the NUL terminator). */
int wm_build_mouse_seq(char *out, int cap, char kind, int col, int row, int btn) {
  char body[24];
  int j = 0;
  body[j++] = 27; body[j++] = '[';
  body[j++] = kind;
  j = seq_append_int(body, j, col);
  body[j++] = ';';
  j = seq_append_int(body, j, row);
  body[j++] = ';';
  j = seq_append_int(body, j, btn);
  body[j++] = '~';
  if (j > cap - 1) j = cap - 1;
  for (int i = 0; i < j; i++) out[i] = body[i];
  out[j] = '\0';
  return j;
}

/* Build a pointer-tracking report: ESC [ T <x_root>;<y_root> ~
 * x/y are SCREEN coordinates (unlike the content-relative mouse trio
 * above).  Returns the byte count (excluding the NUL), like
 * wm_build_mouse_seq. */
int wm_build_hover_seq(char *out, int cap, int x, int y) {
  char body[24];
  int j = 0;
  body[j++] = 27; body[j++] = '[';
  body[j++] = 'T';
  j = seq_append_int(body, j, x);
  body[j++] = ';';
  j = seq_append_int(body, j, y);
  body[j++] = '~';
  if (j > cap - 1) j = cap - 1;
  for (int i = 0; i < j; i++) out[i] = body[i];
  out[j] = '\0';
  return j;
}

/* ---- Pointer tracking (hover) for pixel windows ----------------------
 * A pixel window that opted into pointer events (ESC ] P 1 ~) receives
 * the pointer's SCREEN position as ESC [ T <x_root>;<y_root> ~ while the
 * pointer moves, button held or not -- the equivalent of a client polling
 * XQueryPointer against the root window, which is what cursor-following
 * apps (the XANTFARM port's "poke the ants") need.  The press/drag/release
 * trio above only fires for the window the button went down in; tracking
 * fires for whoever asked, pointer anywhere on screen.
 *
 * Reports are throttled to one per HOVER_MIN_MS of movement: the app's
 * stdin pipe is small and a blocked pipe write would freeze the caller,
 * and a cursor-follower needs no more than ~30 Hz anyway.  The latest
 * position is delivered as soon as the interval has passed -- a fast
 * flick can be coalesced but never lost.  A window holding a drag session
 * is skipped: its motion already arrives as the content-relative drag 'G'
 * message.
 *
 * Non-static (like the drag helpers above) so desktop_pixel_test.c can
 * drive it directly and capture reports through desktop_send_hook. */

#define HOVER_MIN_MS 30
static int hover_sent_x = -1, hover_sent_y = -1;  /* pos the app has seen */
static int hover_sent_ms = 0;                     /* when sent (0 = never) */

void wm_hover_service(int mx, int my, int now_ms) {
  if (mx == hover_sent_x && my == hover_sent_y) return;   /* still */
  if (hover_sent_ms != 0 && now_ms - hover_sent_ms < HOVER_MIN_MS) return;
  hover_sent_ms = now_ms;
  hover_sent_x = mx;
  hover_sent_y = my;
  char seq[24];
  int n = wm_build_hover_seq(seq, sizeof seq, mx, my);
  for (int i = 0; i < num_windows; i++) {
    struct window *w = &windows[i];
    if (!w->pixel_mode || !w->mouse_events) continue;
    if (w->id == drag_win_id) continue;
    desktop_send_hook(w->id, seq, n);
  }
}

/* Map absolute pointer coordinates to the content cell (col,row) of window
 * w, clamped to its content grid. Cell (0,0) is the first print() cell at
 * (w->x + 10, w->y + 44); cells advance 8px right and 10px down. */
void wm_mouse_cell(const struct window *w, int mx, int my, int *col, int *row) {
  int c = (mx - (w->x + 10)) / 8;
  int r = (my - (w->y + 44)) / 10;
  int maxc = (w->w - 12) / 8 - 1;
  int maxr = (w->h - 48) / 10 - 1;
  if (c < 0) c = 0;
  if (r < 0) r = 0;
  if (maxc < 0) maxc = 0;
  if (maxr < 0) maxr = 0;
  if (c > maxc) c = maxc;
  if (r > maxr) r = maxr;
  *col = c; *row = r;
}

/* Map absolute pointer coordinates to the content PIXEL (x,y) of a
 * pixel-mode window w, clamped to its content rectangle.  Pixel (0,0) is
 * the content corner (w->x + 2, w->y + 34); cells differ only in their
 * origin (x+10, y+44) and 8x10 step. */
void wm_mouse_pixel(const struct window *w, int mx, int my, int *px, int *py) {
  int x = mx - (w->x + 2);
  int y = my - (w->y + 34);
  int maxx = w->w - 5;      /* content is w-4 wide: 0 .. w-5 */
  int maxy = w->h - 37;     /* content is h-36 tall: 0 .. h-37 */
  if (maxx < 0) maxx = 0;
  if (maxy < 0) maxy = 0;
  if (x < 0) x = 0;
  if (y < 0) y = 0;
  if (x > maxx) x = maxx;
  if (y > maxy) y = maxy;
  *px = x; *py = y;
}

/* Pointer position inside a window's content area: a text cell for a text
 * window, a content pixel for a pixel-mode window. */
void wm_mouse_local(const struct window *w, int mx, int my, int *x, int *y) {
  if (w->pixel_mode) wm_mouse_pixel(w, mx, my, x, y);
  else wm_mouse_cell(w, mx, my, x, y);
}

/* Start a drag session after a press was delivered at (x,y) -- a content
 * cell for a text window, content pixels for a pixel-mode window. */
void desktop_drag_begin(int win_id, int x, int y) {
  drag_win_id = win_id;
  drag_last_x = x;
  drag_last_y = y;
}

/* End a drag session without sending anything (window closed, etc). */
void desktop_drag_cancel(void) {
  drag_win_id = -1;
  drag_last_x = -1;
  drag_last_y = -1;
}

/* Window currently holding the drag session (-1 = none). */
int desktop_drag_window(void) { return drag_win_id; }

/* Forward pointer motion while the button is held. Only a change of cell
 * (text window) or pixel (pixel-mode window) is reported. */
void desktop_drag_move(int mx, int my) {
  if (drag_win_id < 0) return;
  struct window *w = find_window(drag_win_id);
  if (!w) { desktop_drag_cancel(); return; }
  int x, y;
  wm_mouse_local(w, mx, my, &x, &y);
  if (x == drag_last_x && y == drag_last_y) return;
  drag_last_x = x;
  drag_last_y = y;
  char seq[24];
  int n = wm_build_mouse_seq(seq, sizeof seq, 'G', x, y, 1);
  desktop_send_hook(drag_win_id, seq, n);
}

/* Deliver the button release at the (clamped) position and end the
 * session. */
void desktop_drag_end(int mx, int my) {
  if (drag_win_id < 0) return;
  struct window *w = find_window(drag_win_id);
  if (w) {
    int x, y;
    wm_mouse_local(w, mx, my, &x, &y);
    char seq[24];
    int n = wm_build_mouse_seq(seq, sizeof seq, 'R', x, y, 1);
    desktop_send_hook(drag_win_id, seq, n);
  }
  desktop_drag_cancel();
}

/* ---- Mouse wheel (pixel windows only, F1.8 input v2) -----------------
 * A wheel tick is forwarded as the existing press/release pair with btn=4
 * (up) / 5 (down) -- the X11 convention the protocol reuses (browser.md
 * A.2).  It goes to the pixel-mode window under the pointer that opted
 * into pointer events, exactly like a button press goes to the window it
 * landed in: the position is localised and clamped like every other mouse
 * message (wm_mouse_pixel) and ticks elsewhere on screen are dropped.
 * Each tick is its own pair of writes (P then R); |delta| ticks are
 * delivered, capped so a rogue axis value cannot flood the app's pipe.
 * QEMU's virtio input reports the wheel as EV_REL/REL_WHEEL (+1 per
 * detent up, -1 down); the ARM kernel passes EV_REL through untouched. */
#ifndef REL_WHEEL
#define REL_WHEEL 0x08
#endif

#define WHEEL_MAX_TICKS 8

void desktop_wheel(int mx, int my, int delta) {
  if (delta == 0) return;
  int ticks = delta > 0 ? delta : -delta;
  if (ticks > WHEEL_MAX_TICKS) ticks = WHEEL_MAX_TICKS;
  int btn = delta > 0 ? 4 : 5;

  int win_id = wm_get_window_at(mx, my);
  if (win_id < 0) return;
  struct window *w = find_window(win_id);
  if (!w || !w->pixel_mode || !w->mouse_events) return;

  /* The pointer must be over the content area, like a content press. */
  int cx, cy, cw, ch;
  wm_pixel_content_rect(w, &cx, &cy, &cw, &ch);
  if (mx < cx || mx >= cx + cw || my < cy || my >= cy + ch) return;

  int x, y;
  wm_mouse_pixel(w, mx, my, &x, &y);
  char pseq[24], rseq[24];
  int pn = wm_build_mouse_seq(pseq, sizeof pseq, 'P', x, y, btn);
  int rn = wm_build_mouse_seq(rseq, sizeof rseq, 'R', x, y, btn);
  for (int i = 0; i < ticks; i++) {
    desktop_send_hook(win_id, pseq, pn);
    desktop_send_hook(win_id, rseq, rn);
  }
}

/* ---- Graceful close for pixel-mode windows (F1.8 input v2) -----------
 * When the desktop closes a pixel-mode window (the F4 key or the
 * title-bar X button) it first asks the app to quit:
 *
 *     ESC [ D ~        one write; the X11 library's WM_DELETE_WINDOW
 *
 * The window then stays alive for up to CLOSE_GRACE_MS of desktop ticks
 * while the app exits on its own (its process exit closes the stdout pipe
 * and the frame loop -- which already treats that as "window gone" --
 * removes the window); if it is still there when the grace expires the
 * desktop falls back to today's behavior: kill(pid) + remove.  A text
 * window has no in-band close message and keeps the immediate kill.
 * Only one close is ever in flight: a second request forces the first
 * one's fallback.  The helpers are non-static so desktop_input_test.c
 * can drive them with a fake clock. */
#define CLOSE_GRACE_MS 250

static int close_pending_win = -1;   /* pixel window asked to quit (-1 none) */
static int close_pending_ms = 0;     /* when ESC [ D was sent */

/* Build the graceful-close message: ESC [ D ~ (four bytes, no spaces --
 * the comments' spacing is notation; this is what the decoder's one-byte
 * lookahead after 'D' expects).  Returns the byte count. */
int wm_build_close_seq(char *out, int cap) {
  static const char msg[] = { 27, '[', 'D', '~' };
  int j = (int)sizeof msg;
  if (j > cap - 1) j = cap - 1;
  for (int i = 0; i < j; i++) out[i] = msg[i];
  out[j] = '\0';
  return j;
}

/* Close a window now -- the pre-F1.8 path: kill the process, drop the
 * window, forget any focus/drag/close bookkeeping for it. */
static void close_window_now(int win_id) {
  struct window *w = find_window(win_id);
  if (!w) return;
  kill(w->pid, 9);
  clear_nonwindowed_key_owner(w->pid);   /* GB-186: the fd dies with the window */
  wm_remove_window(win_id);
  if (focused_window == win_id) focused_window = -1;
  if (drag_win_id == win_id) desktop_drag_cancel();
  if (close_pending_win == win_id) close_pending_win = -1;
}

/* Test-support: report a close transition as ONE console write, so the
 * serial line lands intact (print_dec() writes through fd 1, which does
 * not reach the console from the desktop, and per-fragment writes get an
 * interleaved "[CONSOLE]" prefix from the kernel's console). */
static void close_note(int win_id, const char *what) {
  char line[72];
  int i = 0;
  const char *pre = "[CLOSE] win=";
  for (int j = 0; pre[j] && i < 60; j++) line[i++] = pre[j];
  char digits[12];
  int d = 0;
  if (win_id == 0) {
    digits[d++] = '0';
  } else {
    int v = win_id < 0 ? -win_id : win_id;
    while (v > 0 && d < 10) { digits[d++] = (char)('0' + v % 10); v /= 10; }
  }
  while (d > 0 && i < 60) line[i++] = digits[--d];
  for (int j = 0; what[j] && i < 68; j++) line[i++] = what[j];
  line[i++] = '\n';
  line[i] = '\0';
  print_console(line);
}

/* Ask a window to close.  A pixel-mode window gets ESC [ D ~ and the
 * grace period (returns 1); anything else closes immediately (returns 0).
 * The caller repaints when the window actually goes away. */
int desktop_request_close(int win_id, int now_ms) {
  struct window *w = find_window(win_id);
  if (!w) return 0;
  if (!w->pixel_mode) {
    close_window_now(win_id);
    return 0;
  }
  if (close_pending_win >= 0 && close_pending_win != win_id)
    close_window_now(close_pending_win);   /* one close in flight */
  if (drag_win_id == win_id) desktop_drag_cancel();
  char seq[8];
  int n = wm_build_close_seq(seq, sizeof seq);
  desktop_send_hook(win_id, seq, n);
  close_pending_win = win_id;
  close_pending_ms = now_ms;
  close_note(win_id, ": ESC [ D sent");
  return 1;
}

/* One tick of the close grace timer: fires the kill fallback when the app
 * has not exited in time.  Returns 1 when it closed a window. */
int desktop_close_tick(int now_ms) {
  if (close_pending_win < 0) return 0;
  if (now_ms - close_pending_ms < CLOSE_GRACE_MS) return 0;
  int win_id = close_pending_win;
  close_pending_win = -1;
  close_note(win_id, ": grace expired, killing");
  close_window_now(win_id);
  return 1;
}

/* The app exited while its close was pending -- nothing left to kill. */
void desktop_close_note_gone(int win_id) {
  if (close_pending_win != win_id) return;
  close_pending_win = -1;
  close_note(win_id, ": exited within grace");
}

/* Parse an OSC "run in new window" request: seq[0]==']', seq[1]=='R',
 * then <bin>[;<args>] (the desktop's OSC collector hands the sequence over
 * with the leading ']' included). Fills bin and args and returns 1 when a
 * non-empty program name was found. */
int wm_parse_run_request(const char *seq, char *bin, int bincap, char *args, int argcap) {
  if (!seq || seq[0] != ']' || seq[1] != 'R') return 0;
  int i = 2, j = 0;
  while (seq[i] && seq[i] != ';' && j < bincap - 1) bin[j++] = seq[i++];
  bin[j] = '\0';
  while (seq[i] && seq[i] != ';') i++;     /* skip a truncated bin name */
  if (seq[i] == ';') i++;
  j = 0;
  while (seq[i] && j < argcap - 1) args[j++] = seq[i++];
  args[j] = '\0';
  return bin[0] != '\0';
}

static int csi_param(const char *s, int *i);   /* defined below */

void wm_handle_app_escape(int win_id, char* seq) {
  if (seq[0] == ']' && seq[1] == 'M') {
    int idx = seq[2] - '0';
    if (idx >= 0 && idx < 10) {
      char* ptr = seq + 4;
      struct window* win = 0;
      for(int i=0; i<num_windows; i++) if(windows[i].id == win_id) { win = &windows[i]; break; }
      if(!win) return;

      if (idx >= win->num_menus) win->num_menus = idx + 1;

      int n_len = 0;
      while(*ptr && *ptr != ';') {
        win->menus[idx].name[n_len++] = *ptr++;
      }
      win->menus[idx].name[n_len] = 0;
      if(*ptr == ';') ptr++;

      win->menus[idx].num_items = 0;
      while(*ptr) {
        int i_len = 0;
        while(*ptr && *ptr != ',') {
          win->menus[idx].items[win->menus[idx].num_items][i_len++] = *ptr++;
        }
        win->menus[idx].items[win->menus[idx].num_items][i_len] = 0;
        win->menus[idx].num_items++;
        if(*ptr == ',') ptr++;
      }
      /* The menu bar changed: repaint this window's chrome. */
      win->chrome_dirty = 1;
    }
  } else if (seq[0] == ']' && seq[1] == 'T') {
    /* Window title: ESC ] T <title> ~.  Spaces after the T are separators
     * (gui.c prints "ESC ] T Title~", the X11 library "ESC ] T Title~"
     * with a space); the title itself may contain spaces. */
    const char *p = seq + 2;
    while (*p == ' ') p++;
    wm_set_window_title(win_id, p);
  } else if (seq[0] == ']' && seq[1] == 'P') {
    /* Pointer events opt-in: ESC ] P 1 ~ (1 = enable, 0 = disable).  The
     * space is optional: gui.c prints "]P1~", the X11 library "]P 1~"
     * (window.h documents the spaced form), so skip separators like the
     * ]V and ]X handlers do -- reading seq[2] directly silently dropped
     * the X11 library's opt-in and its mouse clicks never arrived. */
    const char *p = seq + 2;
    while (*p == ' ') p++;
    for (int i = 0; i < num_windows; i++) {
      if (windows[i].id == win_id) {
        windows[i].mouse_events = (*p == '1') ? 1 : 0;
        break;
      }
    }
  } else if (seq[0] == ']' && seq[1] == 'V') {
    /* Terminal mode opt-in: ESC ] V 1 ~ (spaces allowed after the V -- the
     * curses shim prints "ESC ] V 1~").  The window becomes a character
     * grid (see wm_term_* in window.c) and the app is answered with its
     * size, ESC ] S <rows>;<cols> ~.  This is what full-screen "curses"
     * programs -- the ported nano -- use. */
    const char *p = seq + 2;
    while (*p == ' ') p++;
    if (*p == '1') {
      for (int i = 0; i < num_windows; i++) {
        if (windows[i].id == win_id) {
          /* The window's output drove us here, so the frame below will
           * repaint it: wm_term_begin marked the whole grid dirty. */
          wm_term_begin(&windows[i]);
          break;
        }
      }
    }
  } else if (seq[0] == ']' && seq[1] == 'X') {
    /* Pixel-mode opt-in: ESC ] X <w>;<h> ~ -- the app wants to own its
     * content pixels (an X11 client; see window.h).  It is answered with
     * the content rectangle (ESC ] G) and a full repair request; the
     * window output that carried this message already drives the frame
     * that flushes them. */
    const char *p = seq + 2;
    while (*p == ' ') p++;
    int i = 0;
    int pw = csi_param(p, &i);
    if (p[i] == ';') i++;
    int ph = csi_param(p, &i);
    for (int j = 0; j < num_windows; j++) {
      if (windows[j].id == win_id) {
        windows[j].pixel_mode = 1;
        windows[j].pix_pref_w = pw < 0 ? 0 : pw;
        windows[j].pix_pref_h = ph < 0 ? 0 : ph;
        /* L62: with /WMSIZE staged the request is honoured here (the window is
         * its content rect + chrome); without it this is a no-op and the
         * window keeps its tile, which is the shipped behaviour. */
        wm_pixel_apply_pref(&windows[j]);
        windows[j].rendered_valid = 0;  /* the WM no longer paints it */
        wm_pixel_send_geometry(&windows[j]);
        wm_pixel_queue_expose_all(&windows[j]);
        break;
      }
    }
  } else if (seq[0] == ']' && seq[1] == 'F') {
    /* "Frame flushed": the app just painted framebuffer pixels; the
     * pointer sprite may need re-stamping (see window.h).
     *
     * Optional parameters name the dirty CONTENT rectangle:
     *   ESC ] F <x>;<y>;<w>;<h> ~
     * A native app presents itself (SYS_FLUSH_FB right after its blit), so it
     * sends the bare form.  A compat app (src/user/xcompat) has no HobbyOS
     * syscall to present with, so it sends the rect and the desktop pushes it
     * to the display in wm_pixel_service_frame(). */
    int rx = 0, ry = 0, rw = 0, rh = 0;
    {
      const char *p = seq + 2;
      while (*p == ' ') p++;
      int i = 0;
      rx = csi_param(p, &i);
      if (p[i] == ';') i++;
      ry = csi_param(p, &i);
      if (p[i] == ';') i++;
      rw = csi_param(p, &i);
      if (p[i] == ';') i++;
      rh = csi_param(p, &i);
    }
    for (int j = 0; j < num_windows; j++) {
      if (windows[j].id == win_id) {
        windows[j].pix_restamp = 1;
        if (rw > 0 && rh > 0) {
          int px = rx < 0 ? 0 : rx;
          int py = ry < 0 ? 0 : ry;
          if (windows[j].pix_present_n) {
            /* L88: two presents can land between two services of this window
             * (the host's loop, or a frame that presents twice).  Replacing
             * the pending rect would leave the first frame's pixels stale --
             * a host that blits "the rect the app named" must be given the
             * union of everything named since the last service. */
            struct wm_rect *pp = &windows[j].pix_present;
            int x0 = px < pp->x ? px : pp->x;
            int y0 = py < pp->y ? py : pp->y;
            int x1 = px + rw, y1 = py + rh;
            if (pp->x + pp->w > x1) x1 = pp->x + pp->w;
            if (pp->y + pp->h > y1) y1 = pp->y + pp->h;
            pp->x = x0; pp->y = y0;
            pp->w = x1 - x0; pp->h = y1 - y0;
          } else {
            windows[j].pix_present.x = px;
            windows[j].pix_present.y = py;
            windows[j].pix_present.w = rw;
            windows[j].pix_present.h = rh;
            windows[j].pix_present_n = 1;
          }
        }
        break;
      }
    }
  }
}

/* ====================================================================== */
/* Window output: escape state machine and terminal-mode dispatch         */
/*                                                                        */
/* Every captured output byte of a window goes through                    */
/* desktop_process_output_byte(): escape sequences are collected (CSI /   */
/* OSC) and handed to the handlers, plain bytes go to the text tail ---   */
/* or, for a terminal-mode window, to the character grid.  Non-static so  */
/* host tests can feed a window's byte stream directly                    */
/* (src/host/desktop_term_test.c).                                        */
/* ====================================================================== */

/* Plain byte for a terminal-mode window. */
static void term_put_byte(struct window *win, char c) {
  if (c >= 0x20 && c != 0x7f) wm_term_putc(win, c);
  else if (c == '\n') wm_term_newline(win);
  else if (c == '\r') wm_term_cr(win);
  else if (c == '\b') wm_term_bs(win);
  else if (c == '\t') wm_term_tab(win);
  else if (c == '\f') wm_term_erase_display(win, 2);   /* form feed = clear */
  /* other control bytes (BEL and friends) are dropped */
}

/* Read one decimal parameter; advances *i; -1 when there is none. */
static int csi_param(const char *s, int *i) {
  int v = -1;
  while (s[*i] >= '0' && s[*i] <= '9') {
    if (v < 0) v = 0;
    v = v * 10 + (s[*i] - '0');
    (*i)++;
  }
  return v;
}

/* CSI sequence for a terminal-mode window.  The collected buffer starts at
 * '[' and ends with the final byte.  The curses shim emits exactly:
 *   ESC [ <row> ; <col> H    cursor position
 *   ESC [ 2J                 clear
 *   ESC [ <n>m               SGR (0, 1, 4, 7)
 *   ESC [ ?25h / ?25l        caret on / off
 * Anything else is parsed leniently and ignored, so a future app's extra
 * sequences cannot corrupt the grid. */
static void term_handle_csi(struct window *win, const char *seq) {
  const char *p = seq;
  if (*p != '[') return;
  p++;
  int len = 0;
  while (p[len]) len++;
  if (len == 0) return;
  char final = p[len - 1];
  int i = 0;
  int priv = 0;
  if (p[0] == '?') { priv = 1; i = 1; }

  switch (final) {
  case 'H': case 'f': {                    /* cursor position (1-based) */
      int row = csi_param(p, &i);
      if (p[i] == ';') i++;
      int col = csi_param(p, &i);
      wm_term_cup(win, row < 0 ? 1 : row, col < 0 ? 1 : col);
      break;
    }
  case 'A': case 'B': case 'C': case 'D': { /* relative cursor moves */
      int n = csi_param(p, &i);
      if (n < 1) n = 1;
      int row = win->term_cur_row, col = win->term_cur_col;
      if (final == 'A') row -= n;
      if (final == 'B') row += n;
      if (final == 'C') col += n;
      if (final == 'D') col -= n;
      wm_term_cup(win, row + 1, col + 1);
      break;
    }
  case 'J': {
      int mode = csi_param(p, &i);
      wm_term_erase_display(win, mode < 0 ? 0 : mode);
      break;
    }
  case 'K': {
      int mode = csi_param(p, &i);
      wm_term_erase_line(win, mode < 0 ? 0 : mode);
      break;
    }
  case 'h': case 'l': {                    /* DEC private modes */
      if (priv) {
        int m = csi_param(p, &i);
        if (m == 25) wm_term_set_cursor_visible(win, final == 'h');
      }
      break;
    }
  case 'm': {                              /* SGR: apply each parameter */
      for (;;) {
        int v = csi_param(p, &i);
        if (v >= 0) wm_term_sgr(win, v);
        if (p[i] != ';') break;
        i++;
      }
      break;
    }
  default: break;
  }
}

/* Feed one output byte of a window: escape state machine + dispatch.
 * Non-static (host tests drive a window's byte stream through this). */
void desktop_process_output_byte(struct window *win, char c) {
  if (win->escape_state == 1) {
    if (win->escape_len < (int)sizeof(win->escape_buf) - 1)
      win->escape_buf[win->escape_len++] = c;
    if (c == '[') win->escape_state = 2;       // CSI sequence
    else if (c == ']') win->escape_state = 3;  // OSC sequence
    else {
      win->escape_state = 0;
      win->escape_len = 0;
    }
    return;
  }

  if (win->escape_state == 2) {
    if (win->escape_len < (int)sizeof(win->escape_buf) - 1)
      win->escape_buf[win->escape_len++] = c;
    if ((c >= 0x40 && c <= 0x7E) ||
        win->escape_len >= (int)sizeof(win->escape_buf) - 1) {
      win->escape_buf[win->escape_len] = '\0';
      if (win->term_mode) term_handle_csi(win, win->escape_buf);
      else if (c == 'J') wm_text_clear(win);
      win->escape_state = 0;
      win->escape_len = 0;
    }
    return;
  }

  if (win->escape_state == 3) {
    if (c == '\a' || c == '~' ||
        win->escape_len >= (int)sizeof(win->escape_buf) - 1) {
      win->escape_buf[win->escape_len] = '\0';
      wm_handle_app_escape(win->id, win->escape_buf);
      win->escape_state = 0;
      win->escape_len = 0;
    } else {
      win->escape_buf[win->escape_len++] = c;
    }
    return;
  }

  if (c == '\033') {
    win->escape_state = 1;
    win->escape_len = 0;
    return;
  }

  if (win->term_mode) {
    term_put_byte(win, c);
    return;
  }

  if (c == '\f') wm_text_clear(win);
  else if (c == '\b') wm_text_backspace(win);
  else wm_text_putc(win, c);
}
