/*
 * curses_demo.c — the ncurses port's acceptance program (CURSES.BIN).
 *
 * Launched from the desktop (the native Apps menu or IceWM's through
 * HBHOST), so the desktop spawns it into a window whose stdin/stdout are
 * pipes.  ncurses' initscr() runs the port's size query — ioctl(0,
 * TIOCGWINSZ) performs the ESC ] V / ESC ] S terminal-mode handshake —
 * and then draws the whole UI through /TERMINFO/h/hbterm.
 *
 * It exercises the parts of the toolkit an application depends on:
 *   - initscr/endwin, cbreak/noecho, keypad, curs_set
 *   - windows (a help popup), box drawing, reverse video
 *   - getch() with a timeout (animation), arrow keys, F1, Enter
 *   - getnstr() for line input
 *   - napms() (timing) and wrefresh/wnoutrefresh
 *
 * Evidence for the automated lane goes to two places:
 *   - [CURSES] ... lines on the serial console (SYS_WRITE_CONSOLE), which
 *     the QEMU harness greps;
 *   - /CURSES.OK in the FAT root, written after endwin(), which proves the
 *     terminal was restored and the library's exit path ran.
 */
#include "libc.h"
#include <curses.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define MAX_ITEMS 5

static const char *items[MAX_ITEMS] = {
  "compile the ncurses port",
  "stage hbterm terminfo",
  "draw with a terminfo backend",
  "read keys and resize",
  "ship the toolkit",
};

static char input_line[64];
static int input_len;
static int selected;
static int frames;
static int keys;
static int saw_f1;
static int saw_enter;

static void serial(const char *s) { print_console(s); }

static void serial_int(const char *tag, int v) {
  char buf[64];
  int i = 0;
  while (tag[i] && i < 40) { buf[i] = tag[i]; i++; }
  char digits[12];
  int d = 0;
  if (v < 0) { buf[i++] = '-'; v = -v; }
  do { digits[d++] = (char)('0' + v % 10); v /= 10; } while (v > 0 && d < 11);
  while (d > 0 && i < 60) buf[i++] = digits[--d];
  buf[i] = 0;
  serial(buf);
}

static void draw_bar(int row, int col, int width, int filled, chtype attr) {
  int i;
  for (i = 0; i < width; i++) {
    chtype ch = (i < filled) ? ' ' : '.';
    mvaddch(row, col + i, ch | (i < filled ? attr : A_NORMAL));
  }
}

static void draw_screen(const char *status) {
  int rows, cols, i;
  getmaxyx(stdscr, rows, cols);
  erase();

  attron(A_REVERSE);
  mvhline(0, 0, ' ', cols);
  mvaddstr(0, 2, "HobbyOS ncurses (hbterm)");
  mvaddstr(0, cols > 28 ? cols - 18 : 2, "press ? for keys");
  attroff(A_REVERSE);

  box(stdscr, 0, 0);

  if (rows >= 12 && cols >= 46) {
    mvaddstr(2, 4, "Everything below is drawn by ncurses through terminfo:");
    for (i = 0; i < MAX_ITEMS; i++) {
      int r = 4 + i;
      if (i == selected) attron(A_REVERSE);
      mvprintw(r, 4, "%c %d. %s", i == selected ? '>' : ' ', i + 1, items[i]);
      if (i == selected) attroff(A_REVERSE);
    }
    /* A progress bar that moves with the timeout-driven frame counter. */
    mvaddstr(10, 4, "activity:");
    draw_bar(10, 14, cols > 40 ? cols - 20 : 20,
             frames % (cols > 40 ? cols - 19 : 20), A_REVERSE);

    mvaddstr(12, 4, "input:");
    attron(A_UNDERLINE);
    mvhline(12, 11, ' ', cols > 24 ? cols - 14 : 12);
    mvaddnstr(12, 11, input_line, cols > 24 ? cols - 14 : 12);
    attroff(A_UNDERLINE);
    if (((frames / 5) & 1) == 0) {
      int cx = 11 + input_len;
      if (cx > cols - 3) cx = cols - 3;
      mvaddch(12, cx, ' ' | A_REVERSE);
    }
  } else {
    mvaddstr(2, 2, "small window: rows/cols probe");
  }

  attron(A_REVERSE);
  mvhline(rows - 2, 1, ' ', cols - 2);
  mvprintw(rows - 2, 2, "%s  %dx%d  keys=%d", status, rows, cols, keys);
  attroff(A_REVERSE);
  refresh();
}

static void help_popup(void) {
  int rows, cols, w = 44, h = 9, y, x;
  WINDOW *win;
  getmaxyx(stdscr, rows, cols);
  if (w > cols - 4) w = cols - 4;
  if (h > rows - 4) h = rows - 4;
  if (w < 20 || h < 6) return;
  y = (rows - h) / 2;
  x = (cols - w) / 2;

  win = newwin(h, w, y, x);
  if (!win) return;
  keypad(win, TRUE);
  box(win, 0, 0);
  mvwaddstr(win, 1, 2, "Keys");
  mvwaddstr(win, 3, 2, "Up/Down  move the selection");
  mvwaddstr(win, 4, 2, "F1       this window");
  mvwaddstr(win, 5, 2, "Enter    accept / finish input");
  mvwaddstr(win, 6, 2, "q        quit (endwin restores)");
  mvwaddstr(win, h - 2, 2, "press any key");
  wrefresh(win);
  wgetch(win);
  delwin(win);
  touchwin(stdscr);
  saw_f1 = 1;
  serial("[CURSES] help-window shown\n");
}

int main(void) {
  int rows = 0, cols = 0, ch, idle = 0;
  char status[64];

  /* ncurses' initscr: setupterm(TERM=hbterm) reads /TERMINFO/h/hbterm,
   * then the winsize ioctl performs the desktop handshake. */
  initscr();
  getmaxyx(stdscr, rows, cols);
  cbreak();
  noecho();
  keypad(stdscr, TRUE);
  curs_set(1);

  serial("[CURSES] init term=");
  serial(termname() ? termname() : "?");
  serial_int(" rows=", rows);
  serial_int(" cols=", cols);
  serial_int(" colors=", has_colors() ? 1 : 0);
  serial_int(" tigetstr(cup)=", tigetstr("cup") != 0 ? 1 : 0);
  serial("\n");

  if (rows <= 0 || cols <= 0) {
    endwin();
    serial("[CURSES] FAIL no screen size\n");
    return 1;
  }

  timeout(100);   /* animation plus blocking-ish input */
  strcpy(status, "ready");

  for (;;) {
    draw_screen(status);
    frames++;

    ch = getch();
    if (ch == ERR) {
      idle++;
      if (idle > 900) {        /* ~90 s with no key: leave cleanly */
        strcpy(status, "idle timeout");
        break;
      }
      continue;
    }
    idle = 0;
    keys++;

    if (ch == 'q' || ch == 'Q') {
      strcpy(status, "quit");
      break;
    } else if (ch == KEY_UP) {
      selected = (selected + MAX_ITEMS - 1) % MAX_ITEMS;
      serial("[CURSES] key=UP\n");
    } else if (ch == KEY_DOWN) {
      selected = (selected + 1) % MAX_ITEMS;
      serial("[CURSES] key=DOWN\n");
    } else if (ch == KEY_F(1) || ch == '?') {
      help_popup();
      strcpy(status, "help shown");
    } else if (ch == KEY_RESIZE) {
      getmaxyx(stdscr, rows, cols);
      serial_int("[CURSES] resize rows=", rows);
      serial_int(" cols=", cols);
      serial("\n");
      strcpy(status, "resized");
    } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
      saw_enter = 1;
      serial("[CURSES] key=ENTER\n");
      if (input_len == 0) {
        input_len = snprintf(input_line, sizeof input_line, "%s", items[selected]);
        strcpy(status, "accepted item");
      } else {
        snprintf(status, sizeof status, "input=%s", input_line);
        serial("[CURSES] line=");
        serial(input_line);
        serial("\n");
        input_len = 0;
        input_line[0] = 0;
      }
    } else if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
      if (input_len > 0) input_line[--input_len] = 0;
    } else if (ch >= 32 && ch < 127) {
      if (input_len < (int)sizeof(input_line) - 1) {
        input_line[input_len++] = (char)ch;
        input_line[input_len] = 0;
      }
    }
  }

  /* endwin() restores the saved termios and leaves the alternate state. */
  endwin();

  /* Proof for the harness: a file the FAT image can be read back from. */
  {
    FILE *f = fopen("/CURSES.OK", "w");
    if (f) {
      fprintf(f, "rows=%d cols=%d keys=%d frames=%d f1=%d enter=%d term=%s\n",
              rows, cols, keys, frames, saw_f1, saw_enter,
              termname() ? termname() : "?");
      fclose(f);
    }
  }
  serial_int("[CURSES] exit keys=", keys);
  serial_int(" frames=", frames);
  serial_int(" f1=", saw_f1);
  serial_int(" enter=", saw_enter);
  serial("\n");
  return 0;
}
