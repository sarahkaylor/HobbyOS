#include "tui.h"

#include <curses.h>
#include <ctype.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_use_color = 0;
static char g_arch_label[24] = "";
static int g_last_chrome_step = -1;
static char g_last_chrome_title[64] = "";

void tui_set_arch(const char *arch) {
  if (arch && arch[0]) {
    snprintf(g_arch_label, sizeof(g_arch_label), "%s", arch);
  } else {
    g_arch_label[0] = '\0';
  }
}

static attr_t pair_attr(int pair, attr_t color_extra, attr_t mono_attr) {
  if (g_use_color) {
    return (attr_t)COLOR_PAIR(pair) | color_extra;
  }
  return mono_attr;
}

void tui_init(void) {
  setlocale(LC_ALL, "");
  setenv("ESCDELAY", "25", 1);
  initscr();
  cbreak();
  noecho();
  keypad(stdscr, TRUE);
  curs_set(0);

  g_use_color = has_colors() ? 1 : 0;
  if (g_use_color) {
    start_color();
    /* Classic Debian d-i / Void / FreeBSD bsdinstall palette */
    init_pair(TUI_PAIR_BACKDROP, COLOR_WHITE, COLOR_BLUE);
    init_pair(TUI_PAIR_BANNER, COLOR_WHITE, COLOR_BLUE);
    init_pair(TUI_PAIR_PANEL, COLOR_BLACK, COLOR_WHITE);
    init_pair(TUI_PAIR_TITLE, COLOR_BLUE, COLOR_WHITE);
    init_pair(TUI_PAIR_SELECT, COLOR_WHITE, COLOR_BLUE);
    init_pair(TUI_PAIR_FIELD, COLOR_WHITE, COLOR_BLUE);
    init_pair(TUI_PAIR_SHADOW, COLOR_BLACK, COLOR_BLACK);
    init_pair(TUI_PAIR_FOOTER, COLOR_BLACK, COLOR_CYAN);
    init_pair(TUI_PAIR_WARN, COLOR_WHITE, COLOR_RED);
    init_pair(TUI_PAIR_WARN_BTN, COLOR_BLACK, COLOR_YELLOW);
    init_pair(TUI_PAIR_OK, COLOR_GREEN, COLOR_WHITE);
    init_pair(TUI_PAIR_MUTED, COLOR_RED, COLOR_WHITE);
    init_pair(TUI_PAIR_PROGRESS, COLOR_BLACK, COLOR_CYAN);
    init_pair(TUI_PAIR_ACCENT, COLOR_CYAN, COLOR_BLUE);
  }
}

void tui_shutdown(void) {
  curs_set(1);
  endwin();
}

int tui_has_color(void) {
  return g_use_color;
}

static void fill_rect(int y, int x, int h, int w, attr_t attr, char ch) {
  int rows, cols;
  getmaxyx(stdscr, rows, cols);
  attrset(attr);
  for (int r = 0; r < h; r++) {
    int ry = y + r;
    if (ry < 0 || ry >= rows) continue;
    for (int c = 0; c < w; c++) {
      int cx = x + c;
      if (cx < 0 || cx >= cols) continue;
      mvaddch(ry, cx, (unsigned char)ch);
    }
  }
  attrset(A_NORMAL);
}

static void draw_box_frame(int y, int x, int h, int w, attr_t attr) {
  int rows, cols;
  getmaxyx(stdscr, rows, cols);
  if (h < 2 || w < 2) return;
  attrset(attr);
  for (int c = 1; c < w - 1; c++) {
    if (y >= 0 && y < rows && x + c >= 0 && x + c < cols)
      mvaddch(y, x + c, ACS_HLINE);
    if (y + h - 1 >= 0 && y + h - 1 < rows && x + c >= 0 && x + c < cols)
      mvaddch(y + h - 1, x + c, ACS_HLINE);
  }
  for (int r = 1; r < h - 1; r++) {
    if (y + r >= 0 && y + r < rows && x >= 0 && x < cols)
      mvaddch(y + r, x, ACS_VLINE);
    if (y + r >= 0 && y + r < rows && x + w - 1 >= 0 && x + w - 1 < cols)
      mvaddch(y + r, x + w - 1, ACS_VLINE);
  }
  if (y >= 0 && y < rows && x >= 0 && x < cols)
    mvaddch(y, x, ACS_ULCORNER);
  if (y >= 0 && y < rows && x + w - 1 >= 0 && x + w - 1 < cols)
    mvaddch(y, x + w - 1, ACS_URCORNER);
  if (y + h - 1 >= 0 && y + h - 1 < rows && x >= 0 && x < cols)
    mvaddch(y + h - 1, x, ACS_LLCORNER);
  if (y + h - 1 >= 0 && y + h - 1 < rows && x + w - 1 >= 0 && x + w - 1 < cols)
    mvaddch(y + h - 1, x + w - 1, ACS_LRCORNER);
  attrset(A_NORMAL);
}

static void print_clipped(int y, int x, int max_w, attr_t attr, const char *s) {
  if (!s || max_w <= 0) return;
  int rows, cols;
  getmaxyx(stdscr, rows, cols);
  if (y < 0 || y >= rows || x >= cols) return;
  int avail = max_w;
  if (x + avail > cols) avail = cols - x;
  if (avail <= 0) return;
  attrset(attr);
  mvaddnstr(y, x, s, avail);
  attrset(A_NORMAL);
}

void tui_draw_chrome(int step, int total_steps, const char *step_title,
                     const char *arch_label, const char *footer_hint) {
  int rows, cols;
  getmaxyx(stdscr, rows, cols);
  const char *st = step_title ? step_title : "";
  if (step != g_last_chrome_step || strcmp(st, g_last_chrome_title) != 0) {
    g_last_chrome_step = step;
    snprintf(g_last_chrome_title, sizeof(g_last_chrome_title), "%s", st);
    clearok(stdscr, TRUE);
  }
  erase();

  /* Deep blue backdrop across workspace */
  fill_rect(0, 0, rows, cols, pair_attr(TUI_PAIR_BACKDROP, 0, A_NORMAL), ' ');

  /* Top header banner */
  attr_t ban = pair_attr(TUI_PAIR_BANNER, A_BOLD, A_REVERSE);
  fill_rect(0, 0, 1, cols, ban, ' ');
  char left[128];
  if (step > 0 && total_steps > 0) {
    snprintf(left, sizeof(left), " HobbyOS Installer -- Step %d of %d%s%s",
             step, total_steps,
             (step_title && step_title[0]) ? ": " : "",
             (step_title && step_title[0]) ? step_title : "");
  } else {
    snprintf(left, sizeof(left), " HobbyOS Installer");
  }
  print_clipped(0, 0, cols - 1, ban, left);

  const char *eff_arch = (arch_label && arch_label[0]) ? arch_label
                         : (g_arch_label[0] ? g_arch_label : NULL);
  if (eff_arch && eff_arch[0] && cols > 36) {
    char right[48];
    snprintf(right, sizeof(right), "[%s] ", eff_arch);
    int rlen = (int)strlen(right);
    if (cols - rlen > (int)strlen(left) + 2) {
      print_clipped(0, cols - rlen, rlen, ban, right);
    }
  }

  /* Subtle separator line under header */
  if (rows > 3) {
    attrset(pair_attr(TUI_PAIR_ACCENT, 0, A_NORMAL));
    for (int c = 1; c < cols - 1; c++) {
      mvaddch(1, c, ACS_HLINE);
    }
    attrset(A_NORMAL);
  }

  /* Bottom keybinding bar */
  if (rows >= 2) {
    attr_t foot = pair_attr(TUI_PAIR_FOOTER, 0, A_REVERSE);
    fill_rect(rows - 1, 0, 1, cols, foot, ' ');
    const char *hint = (footer_hint && footer_hint[0])
                           ? footer_hint
                           : " Up/Down Navigate  Tab Next Field  Enter Select  Esc Back  F1 Help";
    print_clipped(rows - 1, 0, cols, foot, hint);
  }
}

void tui_draw_panel(int y, int x, int h, int w, const char *title, int warn_style) {
  int rows, cols;
  getmaxyx(stdscr, rows, cols);

  /* Drop shadow (+2 cols right, +1 row down) */
  if (y + h < rows - 1 && x + w + 1 < cols) {
    fill_rect(y + 1, x + w, h, 2, pair_attr(TUI_PAIR_SHADOW, A_DIM, A_DIM), ' ');
    fill_rect(y + h, x + 2, 1, w, pair_attr(TUI_PAIR_SHADOW, A_DIM, A_DIM), ' ');
  }

  attr_t body_attr = warn_style
                         ? pair_attr(TUI_PAIR_WARN, A_BOLD, A_REVERSE)
                         : pair_attr(TUI_PAIR_PANEL, 0, A_NORMAL);
  attr_t title_attr = warn_style
                          ? pair_attr(TUI_PAIR_WARN, A_BOLD, A_REVERSE)
                          : pair_attr(TUI_PAIR_TITLE, A_BOLD, A_BOLD);

  fill_rect(y, x, h, w, body_attr, ' ');
  draw_box_frame(y, x, h, w, body_attr);

  if (title && title[0] && w > 6) {
    char tbuf[96];
    snprintf(tbuf, sizeof(tbuf), " %s ", title);
    int tlen = (int)strlen(tbuf);
    if (tlen > w - 4) tlen = w - 4;
    int tx = x + (w - tlen) / 2;
    print_clipped(y, tx, tlen, title_attr, tbuf);
  }
}

static void calc_panel_geom(int max_h, int max_w, int *py, int *px, int *ph, int *pw) {
  int rows, cols;
  getmaxyx(stdscr, rows, cols);
  int avail_h = rows - 4;
  int avail_w = cols - 4;
  if (avail_h < 14) avail_h = rows - 2;
  if (avail_w < 40) avail_w = cols;
  int h = max_h < avail_h ? max_h : avail_h;
  int w = max_w < avail_w ? max_w : avail_w;
  if (h < 10) h = 10;
  if (w < 32) w = 32;
  if (h > rows - 2) h = rows - 2;
  if (w > cols) w = cols;
  *ph = h;
  *pw = w;
  *py = 2 + ((rows - 3) - h) / 2;
  if (*py < 1) *py = 1;
  *px = (cols - w) / 2;
  if (*px < 0) *px = 0;
}

static void draw_button_row(int y, int x, int w, const char **labels, int count,
                            int focused_idx, int warn_style) {
  if (count <= 0) return;
  int total_w = 0;
  for (int i = 0; i < count; i++) {
    total_w += (int)strlen(labels[i]) + 4;
    if (i > 0) total_w += 2;
  }
  int cx = x + (w - total_w) / 2;
  if (cx < x + 1) cx = x + 1;
  for (int i = 0; i < count; i++) {
    char bbuf[48];
    snprintf(bbuf, sizeof(bbuf), "[ %s ]", labels[i]);
    attr_t a;
    if (i == focused_idx) {
      a = warn_style ? pair_attr(TUI_PAIR_WARN_BTN, A_BOLD, A_REVERSE)
                     : pair_attr(TUI_PAIR_SELECT, A_BOLD, A_REVERSE);
    } else {
      a = warn_style ? pair_attr(TUI_PAIR_WARN, 0, A_NORMAL)
                     : pair_attr(TUI_PAIR_PANEL, A_BOLD, A_NORMAL);
    }
    print_clipped(y, cx, x + w - 1 - cx, a, bbuf);
    cx += (int)strlen(bbuf) + 2;
  }
}

void tui_message_modal(const char *title, const char *body, int is_error) {
  for (;;) {
    int rows, cols;
    getmaxyx(stdscr, rows, cols);
    int w = 64;
    if (w > cols - 6) w = cols - 6;
    if (w < 30) w = cols;
    int h = 11;
    if (h > rows - 4) h = rows - 4;
    int y = (rows - h) / 2;
    int x = (cols - w) / 2;

    tui_draw_panel(y, x, h, w, title ? title : (is_error ? "Error" : "Notice"),
                   is_error);
    attr_t txt_a = is_error ? pair_attr(TUI_PAIR_WARN, 0, A_REVERSE)
                            : pair_attr(TUI_PAIR_PANEL, 0, A_NORMAL);

    /* Word-wrap body lines inside panel */
    int inner_w = w - 6;
    int ry = y + 2;
    const char *p = body ? body : "";
    while (*p && ry < y + h - 3) {
      char line[128];
      int len = 0;
      int last_sp = -1;
      while (p[len] && p[len] != '\n' && len < inner_w && len < (int)sizeof(line) - 1) {
        line[len] = p[len];
        if (p[len] == ' ') last_sp = len;
        len++;
      }
      if (p[len] && p[len] != '\n' && last_sp > 0) {
        len = last_sp;
      }
      line[len] = '\0';
      print_clipped(ry++, x + 3, inner_w, txt_a, line);
      p += len;
      while (*p == ' ' || *p == '\n') {
        if (*p == '\n') { p++; break; }
        p++;
      }
    }

    const char *btn[1] = {"OK"};
    draw_button_row(y + h - 2, x, w, btn, 1, 0, is_error);
    refresh();

    int ch = getch();
    if (ch == KEY_RESIZE) continue;
    if (ch == '\n' || ch == '\r' || ch == KEY_ENTER || ch == 27 || ch == ' ') {
      clearok(stdscr, TRUE);
      break;
    }
  }
}

void tui_help_modal(const char *title, const char *body) {
  tui_message_modal(title ? title : "Installer Help",
                    body ? body
                         : "Use Up/Down or Tab to move between items, Space to "
                           "toggle options, Enter to confirm, Esc to go back.",
                    0);
}

/* ---- Menu widget -------------------------------------------------------- */
int tui_menu(int step, int total, const char *step_title, const char *box_title,
             const char *subtitle, const tui_menu_item_t *items, int count,
             int *selected, int allow_back, const char *help_text) {
  int sel = (selected && *selected >= 0 && *selected < count) ? *selected : 0;
  int focus_btn = 0; /* 0 = list, 1 = Next/Select button, 2 = Back button */
  int btn_sel = 0;

  for (;;) {
    int py, px, ph, pw;
    calc_panel_geom(12 + count * 2, 82, &py, &px, &ph, &pw);
    tui_draw_chrome(step, total, step_title, NULL,
                    allow_back
                        ? " Up/Down Select  Tab Buttons  Enter Continue  Esc Back  F1 Help"
                        : " Up/Down Select  Tab Buttons  Enter Continue  F1 Help");
    tui_draw_panel(py, px, ph, pw, box_title, 0);

    attr_t pa = pair_attr(TUI_PAIR_PANEL, 0, A_NORMAL);
    int cur_y = py + 2;
    if (subtitle && subtitle[0]) {
      print_clipped(cur_y, px + 3, pw - 6, pa, subtitle);
      cur_y += 2;
    }

    int list_h = (py + ph - 3) - cur_y;
    if (list_h < 1) list_h = 1;
    int top_idx = 0;
    if (sel >= list_h) top_idx = sel - list_h + 1;

    for (int i = 0; i < list_h && (top_idx + i) < count; i++) {
      int idx = top_idx + i;
      int active = (!focus_btn && idx == sel);
      attr_t row_a = items[idx].disabled
                         ? pair_attr(TUI_PAIR_MUTED, A_DIM, A_DIM)
                         : (active ? pair_attr(TUI_PAIR_SELECT, A_BOLD, A_REVERSE) : pa);
      fill_rect(cur_y + i, px + 3, 1, pw - 6, row_a, ' ');
      char line[128];
      if (items[idx].desc && items[idx].desc[0]) {
        snprintf(line, sizeof(line), " %c %-26s  %s", active ? '>' : ' ',
                 items[idx].label, items[idx].desc);
      } else {
        snprintf(line, sizeof(line), " %c %s", active ? '>' : ' ', items[idx].label);
      }
      print_clipped(cur_y + i, px + 3, pw - 6, row_a, line);
    }

    if (allow_back) {
      const char *btns[2] = {"Continue", "Back"};
      draw_button_row(py + ph - 2, px, pw, btns, 2, focus_btn ? btn_sel : -1, 0);
    } else {
      const char *btns[1] = {"Continue"};
      draw_button_row(py + ph - 2, px, pw, btns, 1, focus_btn ? 0 : -1, 0);
    }
    refresh();

    int ch = getch();
    if (ch == KEY_RESIZE) continue;
    if (ch == KEY_F(1) || ch == '?') {
      tui_help_modal(box_title, help_text);
      continue;
    }
    if (ch == 27 && allow_back) {
      if (selected) *selected = sel;
      return TUI_ACT_BACK;
    }
    if (ch == '\t') {
      if (!focus_btn) {
        focus_btn = 1;
        btn_sel = 0;
      } else if (allow_back && btn_sel == 0) {
        btn_sel = 1;
      } else {
        focus_btn = 0;
      }
      continue;
    }
    if (ch == KEY_BTAB) {
      if (focus_btn && allow_back && btn_sel == 1) {
        btn_sel = 0;
      } else if (focus_btn) {
        focus_btn = 0;
      } else {
        focus_btn = 1;
        btn_sel = allow_back ? 1 : 0;
      }
      continue;
    }
    if (!focus_btn) {
      if (ch == KEY_UP && count > 0) {
        sel = (sel + count - 1) % count;
      } else if (ch == KEY_DOWN && count > 0) {
        sel = (sel + 1) % count;
      } else if (ch == KEY_HOME && count > 0) {
        sel = 0;
      } else if (ch == KEY_END && count > 0) {
        sel = count - 1;
      } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
        if (count > 0 && !items[sel].disabled) {
          if (selected) *selected = sel;
          return sel;
        }
      }
    } else {
      if (allow_back && (ch == KEY_LEFT || ch == KEY_RIGHT)) {
        btn_sel = 1 - btn_sel;
      } else if (ch == KEY_UP) {
        focus_btn = 0;
      } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
        if (allow_back && btn_sel == 1) {
          if (selected) *selected = sel;
          return TUI_ACT_BACK;
        }
        if (count > 0 && !items[sel].disabled) {
          if (selected) *selected = sel;
          return sel;
        }
      }
    }
  }
}

/* ---- Form widget -------------------------------------------------------- */
int tui_form(int step, int total, const char *step_title, const char *box_title,
             const char *subtitle, tui_form_field_t *fields, int count,
             const char *next_label, const char *back_label,
             const char *help_text) {
  int focus = 0; /* 0..count-1 = fields, count = Next, count+1 = Back */
  int total_stops = count + (back_label ? 2 : 1);
  int scroll = 0;

  for (;;) {
    int py, px, ph, pw;
    calc_panel_geom(10 + count * 2, 86, &py, &px, &ph, &pw);
    tui_draw_chrome(step, total, step_title, NULL,
                    " Up/Down/Tab Move  Space Toggle  Left/Right Choice  Enter Next  Esc Back  F1 Help");
    tui_draw_panel(py, px, ph, pw, box_title, 0);

    attr_t pa = pair_attr(TUI_PAIR_PANEL, 0, A_NORMAL);
    int cur_y = py + 2;
    if (subtitle && subtitle[0]) {
      print_clipped(cur_y, px + 3, pw - 6, pa, subtitle);
      cur_y += 2;
    }

    int avail_rows = (py + ph - 3) - cur_y;
    int per_field = (avail_rows >= count * 2) ? 2 : 1;
    int vis_fields = avail_rows / per_field;
    if (vis_fields < 1) vis_fields = 1;
    if (focus < count) {
      if (focus < scroll) scroll = focus;
      if (focus >= scroll + vis_fields) scroll = focus - vis_fields + 1;
    }

    int label_w = 24;
    if (pw < 60) label_w = 18;
    int val_x = px + 4 + label_w;
    int val_w = (px + pw - 3) - val_x;
    if (val_w < 12) val_w = 12;

    for (int i = 0; i < vis_fields && (scroll + i) < count; i++) {
      int idx = scroll + i;
      int ry = cur_y + i * per_field;
      int is_foc = (focus == idx);
      tui_form_field_t *f = &fields[idx];

      attr_t la = f->disabled ? pair_attr(TUI_PAIR_MUTED, A_DIM, A_DIM)
                              : (is_foc ? pair_attr(TUI_PAIR_TITLE, A_BOLD, A_BOLD) : pa);
      print_clipped(ry, px + 3, label_w, la, f->label);

      if (f->kind == TUI_FIELD_TEXT || f->kind == TUI_FIELD_PASSWORD ||
          f->kind == TUI_FIELD_NUMBER) {
        attr_t fa = f->disabled
                        ? pair_attr(TUI_PAIR_MUTED, A_DIM, A_DIM)
                        : (is_foc ? pair_attr(TUI_PAIR_FIELD, A_BOLD, A_REVERSE)
                                  : pair_attr(TUI_PAIR_PANEL, A_UNDERLINE, A_UNDERLINE));
        fill_rect(ry, val_x, 1, val_w, fa, ' ');
        char disp[128];
        size_t len = f->buf ? strlen(f->buf) : 0;
        if (f->kind == TUI_FIELD_PASSWORD) {
          size_t m = len < sizeof(disp) - 1 ? len : sizeof(disp) - 1;
          for (size_t k = 0; k < m; k++) disp[k] = '*';
          disp[m] = '\0';
        } else {
          snprintf(disp, sizeof(disp), "%s", f->buf ? f->buf : "");
        }
        int dlen = (int)strlen(disp);
        int start = 0;
        if (dlen > val_w - 2) start = dlen - (val_w - 2);
        print_clipped(ry, val_x + 1, val_w - 2, fa, disp + start);
        if (is_foc && !f->disabled) {
          int cx = val_x + 1 + (dlen - start);
          if (cx < val_x + val_w) {
            attrset(fa | A_REVERSE);
            mvaddch(ry, cx, ' ');
            attrset(A_NORMAL);
          }
        }
      } else if (f->kind == TUI_FIELD_TOGGLE) {
        int on = (f->toggle_val && *f->toggle_val) ? 1 : 0;
        attr_t ta = is_foc ? pair_attr(TUI_PAIR_SELECT, A_BOLD, A_REVERSE) : pa;
        char tbuf[32];
        snprintf(tbuf, sizeof(tbuf), " [%c] %s ", on ? 'X' : ' ',
                 on ? "Enabled" : "Disabled");
        print_clipped(ry, val_x, val_w, ta, tbuf);
      } else if (f->kind == TUI_FIELD_CHOICE) {
        int cidx = (f->choice_idx) ? *f->choice_idx : 0;
        const char *cname = (f->choices && cidx >= 0 && cidx < f->choice_count)
                                ? f->choices[cidx]
                                : "";
        attr_t ca = is_foc ? pair_attr(TUI_PAIR_SELECT, A_BOLD, A_REVERSE) : pa;
        char cbuf[96];
        snprintf(cbuf, sizeof(cbuf), " < %s > ", cname);
        print_clipped(ry, val_x, val_w, ca, cbuf);
      }
    }

    int btn_focus = (focus >= count) ? (focus - count) : -1;
    if (back_label) {
      const char *btns[2] = {next_label ? next_label : "Next", back_label};
      draw_button_row(py + ph - 2, px, pw, btns, 2, btn_focus, 0);
    } else {
      const char *btns[1] = {next_label ? next_label : "Next"};
      draw_button_row(py + ph - 2, px, pw, btns, 1, btn_focus, 0);
    }
    refresh();

    int ch = getch();
    if (ch == KEY_RESIZE) continue;
    if (ch == KEY_F(1)) {
      tui_help_modal(box_title, help_text);
      continue;
    }
    if (ch == 27) {
      return TUI_ACT_BACK;
    }
    if (ch == '\t' || ch == KEY_DOWN) {
      if (ch == KEY_DOWN && focus >= count) continue;
      focus = (focus + 1) % total_stops;
      continue;
    }
    if (ch == KEY_BTAB || ch == KEY_UP) {
      if (ch == KEY_UP && focus == 0) continue;
      focus = (focus + total_stops - 1) % total_stops;
      continue;
    }

    if (focus >= count) {
      int bi = focus - count;
      if (back_label && (ch == KEY_LEFT || ch == KEY_RIGHT)) {
        focus = count + (1 - bi);
      } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER || ch == ' ') {
        return (back_label && bi == 1) ? TUI_ACT_BACK : TUI_ACT_NEXT;
      }
      continue;
    }

    tui_form_field_t *f = &fields[focus];
    if (f->disabled) continue;

    if (f->kind == TUI_FIELD_TOGGLE) {
      if (ch == ' ' || ch == KEY_LEFT || ch == KEY_RIGHT) {
        if (f->toggle_val) *f->toggle_val = !(*f->toggle_val);
      } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
        focus++;
      }
    } else if (f->kind == TUI_FIELD_CHOICE) {
      if ((ch == KEY_LEFT || ch == KEY_RIGHT || ch == ' ') && f->choice_count > 0 &&
          f->choice_idx) {
        if (ch == KEY_LEFT)
          *f->choice_idx = (*f->choice_idx + f->choice_count - 1) % f->choice_count;
        else
          *f->choice_idx = (*f->choice_idx + 1) % f->choice_count;
      } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
        focus++;
      }
    } else {
      if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
        focus++;
      } else if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
        if (f->buf) {
          size_t len = strlen(f->buf);
          if (len > 0) f->buf[len - 1] = '\0';
        }
      } else if (ch == 21) { /* Ctrl-U clears field */
        if (f->buf && f->buf_sz > 0) f->buf[0] = '\0';
      } else if (ch >= 32 && ch < 127) {
        if (f->kind == TUI_FIELD_NUMBER && !isdigit(ch)) continue;
        if (f->buf && f->buf_sz > 1) {
          size_t len = strlen(f->buf);
          if (len + 1 < f->buf_sz) {
            f->buf[len] = (char)ch;
            f->buf[len + 1] = '\0';
          }
        }
      }
    }
  }
}

/* ---- Disk picker widget ------------------------------------------------- */
static void format_disk_size(uint64_t sectors, uint32_t sector_size, char *out,
                             size_t sz) {
  uint32_t ss = sector_size ? sector_size : 512u;
  uint64_t bytes = sectors * (uint64_t)ss;
  uint64_t mib = bytes / (1024ULL * 1024ULL);
  if (mib >= 1024ULL) {
    uint64_t gib10 = (mib * 10ULL) / 1024ULL;
    snprintf(out, sz, "%llu.%llu GiB",
             (unsigned long long)(gib10 / 10ULL),
             (unsigned long long)(gib10 % 10ULL));
  } else {
    snprintf(out, sz, "%llu MiB", (unsigned long long)mib);
  }
}

int tui_disk_picker(int step, int total, const char *step_title,
                    const install_disk_info_t *disks, int disk_count,
                    int *selected_idx, const char *help_text) {
  int sel = (selected_idx && *selected_idx >= 0 && *selected_idx < disk_count)
                ? *selected_idx
                : 0;
  /* Prefer landing on first non-boot writable disk initially */
  if (disk_count > 0 && (disks[sel].is_boot || disks[sel].is_readonly)) {
    for (int i = 0; i < disk_count; i++) {
      if (!disks[i].is_boot && !disks[i].is_readonly) {
        sel = i;
        break;
      }
    }
  }
  int focus_btn = 0; /* 0 = list, 1 = buttons */
  int btn_sel = 0;   /* 0=Select, 1=Rescan Disks, 2=Back */

  for (;;) {
    int py, px, ph, pw;
    calc_panel_geom(18, 94, &py, &px, &ph, &pw);
    tui_draw_chrome(step, total, step_title, NULL,
                    " Up/Down Disk  Tab Buttons  R Rescan  Enter Select  Esc Back  F1 Help");
    tui_draw_panel(py, px, ph, pw, "Select Target Disk", 0);

    attr_t pa = pair_attr(TUI_PAIR_PANEL, 0, A_NORMAL);
    print_clipped(py + 2, px + 3, pw - 6, pa,
                  "Choose the destination disk for HobbyOS. Boot media is protected.");

    /* Column header */
    attr_t ha = pair_attr(TUI_PAIR_TITLE, A_BOLD, A_BOLD | A_UNDERLINE);
    char hdr[128];
    snprintf(hdr, sizeof(hdr), " %-12s %-7s %-10s %-20s %s",
             "Device", "Bus", "Size", "Model", "Status / Partitions");
    print_clipped(py + 4, px + 3, pw - 6, ha, hdr);

    int list_h = (py + ph - 4) - (py + 5);
    if (list_h < 1) list_h = 1;

    if (disk_count == 0) {
      print_clipped(py + 6, px + 5, pw - 10, pair_attr(TUI_PAIR_MUTED, A_BOLD, A_BOLD),
                    "No disks detected. Connect a drive and press [Rescan Disks].");
    } else {
      int top_idx = 0;
      if (sel >= list_h) top_idx = sel - list_h + 1;
      for (int i = 0; i < list_h && (top_idx + i) < disk_count; i++) {
        int idx = top_idx + i;
        const install_disk_info_t *d = &disks[idx];
        int prot = (d->is_boot || d->is_readonly);
        int active = (!focus_btn && idx == sel);
        attr_t ra;
        if (active) {
          ra = prot ? pair_attr(TUI_PAIR_WARN, A_BOLD, A_REVERSE)
                    : pair_attr(TUI_PAIR_SELECT, A_BOLD, A_REVERSE);
        } else if (prot) {
          ra = pair_attr(TUI_PAIR_MUTED, A_BOLD, A_DIM);
        } else {
          ra = pa;
        }
        fill_rect(py + 5 + i, px + 3, 1, pw - 6, ra, ' ');

        char szbuf[24];
        format_disk_size(d->sectors, d->sector_size, szbuf, sizeof(szbuf));

        char status[96];
        if (d->is_boot) {
          snprintf(status, sizeof(status), "[BOOT MEDIA] %s",
                   d->existing_summary[0] ? d->existing_summary : "Live System");
        } else if (d->is_readonly) {
          snprintf(status, sizeof(status), "[READ-ONLY] %s", d->existing_summary);
        } else if (d->existing_summary[0]) {
          snprintf(status, sizeof(status), "%s", d->existing_summary);
        } else if (d->existing_scheme == 2) {
          snprintf(status, sizeof(status), "GPT partitioned");
        } else if (d->existing_scheme == 1) {
          snprintf(status, sizeof(status), "MBR partitioned");
        } else {
          snprintf(status, sizeof(status), "Empty / Uninitialized");
        }

        char row[180];
        snprintf(row, sizeof(row), "%c%-12s %-7s %-10s %-20.20s %s",
                 active ? '>' : ' ',
                 d->dev_path, d->bus[0] ? d->bus : "blk",
                 szbuf, d->model[0] ? d->model : "Disk", status);
        print_clipped(py + 5 + i, px + 3, pw - 6, ra, row);
      }
    }

    const char *btns[3] = {"Select Target", "Rescan Disks", "Back"};
    draw_button_row(py + ph - 2, px, pw, btns, 3, focus_btn ? btn_sel : -1, 0);
    refresh();

    int ch = getch();
    if (ch == KEY_RESIZE) continue;
    if (ch == KEY_F(1) || ch == '?') {
      tui_help_modal("Target Disk Selection", help_text);
      continue;
    }
    if (ch == 27) return TUI_ACT_BACK;
    if (ch == 'r' || ch == 'R') return TUI_ACT_RESCAN;
    if (ch == '\t') {
      if (!focus_btn) {
        focus_btn = 1;
        btn_sel = 0;
      } else if (btn_sel < 2) {
        btn_sel++;
      } else {
        focus_btn = 0;
      }
      continue;
    }
    if (ch == KEY_BTAB) {
      if (focus_btn && btn_sel > 0) btn_sel--;
      else if (focus_btn) focus_btn = 0;
      else { focus_btn = 1; btn_sel = 2; }
      continue;
    }

    if (!focus_btn) {
      if (ch == KEY_UP && disk_count > 0) {
        sel = (sel + disk_count - 1) % disk_count;
      } else if (ch == KEY_DOWN && disk_count > 0) {
        sel = (sel + 1) % disk_count;
      } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
        if (disk_count == 0) {
          tui_message_modal("No Disks", "No disks available. Rescan or attach a disk.", 1);
          continue;
        }
        if (disks[sel].is_boot) {
          tui_message_modal(
              "Protected Boot Media",
              "The selected device is marked [BOOT MEDIA] and cannot be used as the installation target.",
              1);
          continue;
        }
        if (disks[sel].is_readonly) {
          tui_message_modal("Read-Only Media",
                            "The selected device is read-only and cannot be formatted.", 1);
          continue;
        }
        if (selected_idx) *selected_idx = sel;
        return TUI_ACT_NEXT;
      }
    } else {
      if (ch == KEY_LEFT) btn_sel = (btn_sel + 2) % 3;
      else if (ch == KEY_RIGHT) btn_sel = (btn_sel + 1) % 3;
      else if (ch == KEY_UP) focus_btn = 0;
      else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
        if (btn_sel == 1) return TUI_ACT_RESCAN;
        if (btn_sel == 2) return TUI_ACT_BACK;
        if (disk_count == 0) {
          tui_message_modal("No Disks", "No disks available.", 1);
          continue;
        }
        if (disks[sel].is_boot || disks[sel].is_readonly) {
          tui_message_modal(
              "Protected Device",
              "Selected disk is boot media or read-only. Choose another disk.",
              1);
          continue;
        }
        if (selected_idx) *selected_idx = sel;
        return TUI_ACT_NEXT;
      }
    }
  }
}

/* ---- Partition editor widget -------------------------------------------- */
static uint32_t parse_u32(const char *s, uint32_t fallback) {
  if (!s || !s[0]) return fallback;
  unsigned long v = strtoul(s, NULL, 10);
  if (v > 10000000UL) v = 10000000UL;
  return (uint32_t)v;
}

int tui_partition_editor(int step, int total, const char *step_title,
                         uint64_t disk_mb, install_config_t *cfg,
                         int *guided_mode, const char *help_text) {
  int guided = (guided_mode) ? *guided_mode : 1;
  char esp_buf[16];
  char root_buf[16];
  char swap_buf[16];
  snprintf(esp_buf, sizeof(esp_buf), "%u", cfg->esp_mb ? cfg->esp_mb : 64u);
  snprintf(root_buf, sizeof(root_buf), "%u", cfg->root_mb);
  snprintf(swap_buf, sizeof(swap_buf), "%u", cfg->swap_mb);

  /* Focus items:
   * 0 = Scheme (< Guided (Entire Disk) | Custom Sizes >)
   * 1 = Swap Mode ([X] Swap Partition / [ ] Swapfile)
   * 2 = ESP MiB
   * 3 = Root MiB (0 = remaining)
   * 4 = Swap MiB
   * 5 = Continue button
   * 6 = Back button
   */
  int focus = 0;

  for (;;) {
    uint32_t esp_mb = guided ? (disk_mb >= 512 ? 64u : 32u) : parse_u32(esp_buf, 64u);
    uint32_t swap_mb = guided
                           ? (cfg->use_swap_partition
                                  ? (disk_mb >= 1024 ? 128u : 64u)
                                  : 256u)
                           : parse_u32(swap_buf,
                                       cfg->use_swap_partition ? 64u : 256u);
    uint32_t avail_root = (disk_mb > (uint64_t)esp_mb + (uint64_t)swap_mb + 4u)
                              ? (uint32_t)(disk_mb - esp_mb - swap_mb - 2u)
                              : 0u;
    uint32_t req_root = guided ? 0u : parse_u32(root_buf, 0u);
    uint32_t eff_root = (req_root == 0u || req_root > avail_root) ? avail_root : req_root;

    int py, px, ph, pw;
    calc_panel_geom(22, 88, &py, &px, &ph, &pw);
    tui_draw_chrome(step, total, step_title, NULL,
                    " Up/Down/Tab Move  Left/Right Mode  Space Toggle  Enter Continue  Esc Back  F1 Help");
    tui_draw_panel(py, px, ph, pw, "Disk Partitioning & Layout", 0);

    attr_t pa = pair_attr(TUI_PAIR_PANEL, 0, A_NORMAL);
    char hdr[128];
    snprintf(hdr, sizeof(hdr), "Target: %s   Total Capacity: %llu MiB   Boot: UEFI%s",
             cfg->target_dev[0] ? cfg->target_dev : "(unselected)",
             (unsigned long long)disk_mb,
             cfg->install_bios_limine ? " + BIOS Limine" : "");
    print_clipped(py + 2, px + 3, pw - 6, pa, hdr);

    /* Proportional ASCII partition bar */
    int bar_w = pw - 8;
    if (bar_w < 20) bar_w = 20;
    uint64_t denom = disk_mb > 0 ? disk_mb : 1;
    int esp_c = (int)((uint64_t)esp_mb * (uint64_t)(bar_w - 2) / denom);
    int swp_c = (int)((uint64_t)swap_mb * (uint64_t)(bar_w - 2) / denom);
    int rt_c = (int)((uint64_t)eff_root * (uint64_t)(bar_w - 2) / denom);
    if (esp_mb > 0 && esp_c < 3) esp_c = 3;
    if (swap_mb > 0 && swp_c < 3) swp_c = 3;
    if (eff_root > 0 && rt_c < 6) rt_c = 6;
    while (esp_c + rt_c + swp_c > bar_w - 2 && rt_c > 4) rt_c--;

    char bar[128];
    int bi = 0;
    bar[bi++] = '[';
    for (int i = 0; i < esp_c && bi < bar_w - 1; i++) {
      bar[bi++] = (i == esp_c / 2) ? 'E' : '#';
    }
    if (bi < bar_w - 1) bar[bi++] = '|';
    for (int i = 0; i < rt_c && bi < bar_w - 1; i++) {
      bar[bi++] = (i == rt_c / 2) ? 'R' : '=';
    }
    if (swap_mb > 0 && bi < bar_w - 1) {
      bar[bi++] = '|';
      for (int i = 0; i < swp_c && bi < bar_w - 1; i++) {
        bar[bi++] = (i == swp_c / 2) ? 'S' : '+';
      }
    }
    while (bi < bar_w - 1) bar[bi++] = '.';
    bar[bi++] = ']';
    bar[bi] = '\0';

    print_clipped(py + 4, px + 4, pw - 8,
                  pair_attr(TUI_PAIR_TITLE, A_BOLD, A_BOLD), bar);
    char legend[128];
    if (cfg->use_swap_partition && swap_mb > 0) {
      snprintf(legend, sizeof(legend),
               "Layout: [E] ESP %u MiB (FAT) | [R] Root %u MiB (ext4) | [S] Swap %u MiB",
               esp_mb, eff_root, swap_mb);
    } else {
      snprintf(legend, sizeof(legend),
               "Layout: [E] ESP %u MiB (FAT) | [R] Root %u MiB (ext4) | Swapfile %u MiB on root",
               esp_mb, eff_root, swap_mb);
    }
    print_clipped(py + 5, px + 4, pw - 8, pa, legend);

    int fy = py + 7;
    int lx = px + 4;
    int vx = px + 30;
    int vw = pw - 34;
    if (vw < 12) vw = 12;

    /* Row 0: Mode */
    print_clipped(fy, lx, 24,
                  focus == 0 ? pair_attr(TUI_PAIR_TITLE, A_BOLD, A_BOLD) : pa,
                  "Partitioning Mode:");
    print_clipped(fy, vx, vw,
                  focus == 0 ? pair_attr(TUI_PAIR_SELECT, A_BOLD, A_REVERSE) : pa,
                  guided ? " < Guided (Entire Disk) > " : " < Custom Sizes > ");

    /* Row 1: Swap mode */
    print_clipped(fy + 2, lx, 24,
                  focus == 1 ? pair_attr(TUI_PAIR_TITLE, A_BOLD, A_BOLD) : pa,
                  "Swap Strategy:");
    print_clipped(fy + 2, vx, vw,
                  focus == 1 ? pair_attr(TUI_PAIR_SELECT, A_BOLD, A_REVERSE) : pa,
                  cfg->use_swap_partition ? " [X] Swap Partition  " : " [ ] Swapfile (/swap) ");

    /* Row 2: ESP */
    print_clipped(fy + 4, lx, 24,
                  guided ? pair_attr(TUI_PAIR_MUTED, A_DIM, A_DIM)
                         : (focus == 2 ? pair_attr(TUI_PAIR_TITLE, A_BOLD, A_BOLD) : pa),
                  "ESP Size (MiB):");
    {
      char vtxt[32];
      snprintf(vtxt, sizeof(vtxt), "%u", esp_mb);
      attr_t fa = guided
                      ? pair_attr(TUI_PAIR_MUTED, A_DIM, A_DIM)
                      : (focus == 2 ? pair_attr(TUI_PAIR_FIELD, A_BOLD, A_REVERSE)
                                    : pair_attr(TUI_PAIR_PANEL, A_UNDERLINE, A_UNDERLINE));
      fill_rect(fy + 4, vx, 1, 16, fa, ' ');
      print_clipped(fy + 4, vx + 1, 14, fa, guided ? vtxt : esp_buf);
    }

    /* Row 3: Root */
    print_clipped(fy + 6, lx, 24,
                  guided ? pair_attr(TUI_PAIR_MUTED, A_DIM, A_DIM)
                         : (focus == 3 ? pair_attr(TUI_PAIR_TITLE, A_BOLD, A_BOLD) : pa),
                  "Root Size (MiB, 0=max):");
    {
      char vtxt[32];
      snprintf(vtxt, sizeof(vtxt), "%u (auto)", eff_root);
      attr_t fa = guided
                      ? pair_attr(TUI_PAIR_MUTED, A_DIM, A_DIM)
                      : (focus == 3 ? pair_attr(TUI_PAIR_FIELD, A_BOLD, A_REVERSE)
                                    : pair_attr(TUI_PAIR_PANEL, A_UNDERLINE, A_UNDERLINE));
      fill_rect(fy + 6, vx, 1, 16, fa, ' ');
      print_clipped(fy + 6, vx + 1, 14, fa, guided ? vtxt : root_buf);
    }

    /* Row 4: Swap */
    int swp_dis = guided;
    print_clipped(fy + 8, lx, 24,
                  swp_dis ? pair_attr(TUI_PAIR_MUTED, A_DIM, A_DIM)
                          : (focus == 4 ? pair_attr(TUI_PAIR_TITLE, A_BOLD, A_BOLD) : pa),
                  "Swap Size (MiB):");
    {
      char vtxt[32];
      snprintf(vtxt, sizeof(vtxt), "%u", swap_mb);
      attr_t fa = swp_dis
                      ? pair_attr(TUI_PAIR_MUTED, A_DIM, A_DIM)
                      : (focus == 4 ? pair_attr(TUI_PAIR_FIELD, A_BOLD, A_REVERSE)
                                    : pair_attr(TUI_PAIR_PANEL, A_UNDERLINE, A_UNDERLINE));
      fill_rect(fy + 8, vx, 1, 16, fa, ' ');
      print_clipped(fy + 8, vx + 1, 14, fa, swp_dis ? vtxt : swap_buf);
    }

    const char *btns[2] = {"Continue", "Back"};
    draw_button_row(py + ph - 2, px, pw, btns, 2,
                    focus >= 5 ? (focus - 5) : -1, 0);
    refresh();

    int ch = getch();
    if (ch == KEY_RESIZE) continue;
    if (ch == KEY_F(1)) {
      tui_help_modal("Partitioning Scheme", help_text);
      continue;
    }
    if (ch == 27) return TUI_ACT_BACK;

    if (ch == '\t' || ch == KEY_DOWN) {
      if (ch == KEY_DOWN && focus >= 5) continue;
      focus = (focus + 1) % 7;
      continue;
    }
    if (ch == KEY_BTAB || ch == KEY_UP) {
      if (ch == KEY_UP && focus == 0) continue;
      focus = (focus + 6) % 7;
      continue;
    }

    if (focus == 0) {
      if (ch == KEY_LEFT || ch == KEY_RIGHT || ch == ' ') {
        guided = !guided;
      } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
        focus = 5;
      }
    } else if (focus == 1) {
      if (ch == KEY_LEFT || ch == KEY_RIGHT || ch == ' ') {
        cfg->use_swap_partition = !cfg->use_swap_partition;
      } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
        focus++;
      }
    } else if (focus >= 2 && focus <= 4) {
      char *target = (focus == 2) ? esp_buf : (focus == 3 ? root_buf : swap_buf);
      int disabled = guided;
      if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
        focus++;
      } else if (!disabled) {
        if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
          size_t len = strlen(target);
          if (len > 0) target[len - 1] = '\0';
        } else if (isdigit(ch)) {
          size_t len = strlen(target);
          if (len < 10) {
            target[len] = (char)ch;
            target[len + 1] = '\0';
          }
        }
      }
    } else {
      if (ch == KEY_LEFT || ch == KEY_RIGHT) {
        focus = (focus == 5) ? 6 : 5;
      } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER || ch == ' ') {
        if (focus == 6) return TUI_ACT_BACK;
        if (esp_mb < 16) {
          tui_message_modal("Invalid ESP Size",
                            "EFI System Partition must be at least 16 MiB.", 1);
          continue;
        }
        if (swap_mb > INSTALL_SWAP_MAX_MB) {
          tui_message_modal("Invalid Swap Size",
                            "Swap size cannot exceed 32768 MiB (32 GiB).", 1);
          continue;
        }
        if ((uint64_t)esp_mb + (uint64_t)swap_mb + 16ULL > disk_mb) {
          tui_message_modal("Disk Too Small",
                            "ESP + Swap exceed available disk space for Root.", 1);
          continue;
        }
        cfg->esp_mb = esp_mb;
        cfg->root_mb = guided ? 0u : parse_u32(root_buf, 0u);
        cfg->swap_mb = swap_mb;
        if (guided_mode) *guided_mode = guided;
        return TUI_ACT_NEXT;
      }
    }
  }
}

/* ---- Destructive confirmation modal ------------------------------------- */
int tui_confirm_destructive(int step, int total, const char *step_title,
                            const char *box_title, const char **summary_lines,
                            int line_count, const char *target_dev,
                            const char *help_text) {
  char confirm_buf[16] = "";
  int focus = 0; /* 0 = text input, 1 = Back, 2 = Install Now */

  for (;;) {
    int py, px, ph, pw;
    calc_panel_geom(13 + line_count, 84, &py, &px, &ph, &pw);
    tui_draw_chrome(step, total, step_title, NULL,
                    " Type YES to confirm  Tab Switch Button  Enter Confirm  Esc Cancel  F1 Help");
    tui_draw_panel(py, px, ph, pw, box_title ? box_title : "WARNING: Destructive Operation", 1);

    attr_t wa = pair_attr(TUI_PAIR_WARN, A_BOLD, A_REVERSE);
    char warn_hdr[128];
    snprintf(warn_hdr, sizeof(warn_hdr),
             "ALL DATA ON %s WILL BE PERMANENTLY DESTROYED!",
             target_dev ? target_dev : "(unknown)");
    print_clipped(py + 2, px + 3, pw - 6, wa, warn_hdr);

    int max_lines = ph - 8;
    for (int i = 0; i < line_count && i < max_lines; i++) {
      print_clipped(py + 4 + i, px + 4, pw - 8, wa, summary_lines[i]);
    }

    int iy = py + ph - 4;
    print_clipped(iy, px + 4, 28, wa, "Type YES to wipe & install:");
    attr_t ia = (focus == 0)
                    ? pair_attr(TUI_PAIR_WARN_BTN, A_BOLD, A_REVERSE)
                    : pair_attr(TUI_PAIR_PANEL, A_BOLD, A_UNDERLINE);
    fill_rect(iy, px + 33, 1, 14, ia, ' ');
    print_clipped(iy, px + 34, 12, ia, confirm_buf);
    if (focus == 0) {
      int cx = px + 34 + (int)strlen(confirm_buf);
      if (cx < px + 46) {
        attrset(ia | A_REVERSE);
        mvaddch(iy, cx, ' ');
        attrset(A_NORMAL);
      }
    }

    const char *btns[2] = {"Cancel / Back", "Install Now"};
    draw_button_row(py + ph - 2, px, pw, btns, 2,
                    focus >= 1 ? (focus - 1) : -1, 1);
    refresh();

    int ch = getch();
    if (ch == KEY_RESIZE) continue;
    if (ch == KEY_F(1)) {
      tui_help_modal("Confirm Installation", help_text);
      continue;
    }
    if (ch == 27) return 0;

    if (ch == '\t') {
      focus = (focus + 1) % 3;
      continue;
    }
    if (ch == KEY_BTAB) {
      focus = (focus + 2) % 3;
      continue;
    }

    if (focus == 0) {
      if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
        if (strcmp(confirm_buf, "YES") == 0) return 1;
        focus = 2;
      } else if (ch == KEY_DOWN) {
        focus = 2;
      } else if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
        size_t len = strlen(confirm_buf);
        if (len > 0) confirm_buf[len - 1] = '\0';
      } else if (ch >= 32 && ch < 127) {
        size_t len = strlen(confirm_buf);
        if (len + 1 < sizeof(confirm_buf)) {
          confirm_buf[len] = (char)ch;
          confirm_buf[len + 1] = '\0';
        }
      }
    } else {
      if (ch == KEY_LEFT || ch == KEY_RIGHT) {
        focus = (focus == 1) ? 2 : 1;
      } else if (ch == KEY_UP) {
        focus = 0;
      } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER || ch == ' ') {
        if (focus == 1) return 0;
        if (strcmp(confirm_buf, "YES") == 0) return 1;
        tui_message_modal("Confirmation Required",
                          "Type YES (exact uppercase) before pressing Install Now.", 1);
        focus = 0;
      }
    }
  }
}

/* ---- Live install progress view ----------------------------------------- */
void tui_progress_init(tui_progress_state_t *st, const char **phases, int count) {
  memset(st, 0, sizeof(*st));
  if (count > TUI_PROG_MAX_PHASES) count = TUI_PROG_MAX_PHASES;
  st->phase_count = count;
  for (int i = 0; i < count; i++) {
    st->phases[i] = phases[i];
  }
  st->active_phase = 0;
  snprintf(st->current_phase, sizeof(st->current_phase), "%s",
           count > 0 ? phases[0] : "Starting");
  snprintf(st->detail, sizeof(st->detail), "Preparing installation...");
}

void tui_progress_update(tui_progress_state_t *st, int pct, const char *phase,
                         const char *detail) {
  if (!st) return;
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  st->pct = pct;
  if (phase && phase[0]) {
    snprintf(st->current_phase, sizeof(st->current_phase), "%s", phase);
    for (int i = 0; i < st->phase_count; i++) {
      if (strcasecmp(st->phases[i], phase) == 0 ||
          strstr(phase, st->phases[i]) != NULL ||
          strstr(st->phases[i], phase) != NULL) {
        for (int j = 0; j < i; j++) st->phase_done[j] = 1;
        st->active_phase = i;
        break;
      }
    }
  }
  if (pct >= 100) {
    for (int j = 0; j < st->phase_count; j++) st->phase_done[j] = 1;
    st->active_phase = st->phase_count;
  }
  if (detail && detail[0]) {
    snprintf(st->detail, sizeof(st->detail), "%s", detail);
  }
  char line[TUI_PROG_LOG_LEN];
  snprintf(line, sizeof(line), "[%3d%%] %-16.16s %s", st->pct,
           st->current_phase, st->detail);
  if (st->log_count < TUI_PROG_MAX_LOGS) {
    snprintf(st->logs[st->log_count++], TUI_PROG_LOG_LEN, "%s", line);
  } else {
    for (int i = 0; i + 1 < TUI_PROG_MAX_LOGS; i++) {
      memcpy(st->logs[i], st->logs[i + 1], TUI_PROG_LOG_LEN);
    }
    snprintf(st->logs[TUI_PROG_MAX_LOGS - 1], TUI_PROG_LOG_LEN, "%s", line);
  }
}

void tui_progress_draw(const tui_progress_state_t *st, int step, int total,
                       const char *step_title, const char *target_dev) {
  int py, px, ph, pw;
  calc_panel_geom(23, 88, &py, &px, &ph, &pw);
  tui_draw_chrome(step, total, step_title, NULL,
                  " Installing HobbyOS -- Please wait, do not power off...");
  tui_draw_panel(py, px, ph, pw, "Installing HobbyOS", 0);

  attr_t pa = pair_attr(TUI_PAIR_PANEL, 0, A_NORMAL);
  char hdr[128];
  snprintf(hdr, sizeof(hdr), "Target: %s   Current Phase: %s",
           target_dev ? target_dev : "", st->current_phase);
  print_clipped(py + 2, px + 3, pw - 6, pair_attr(TUI_PAIR_TITLE, A_BOLD, A_BOLD), hdr);

  /* Phase checklist (2 columns if enough phases) */
  int col_w = (pw - 8) / 2;
  int checklist_rows = (st->phase_count + 1) / 2;
  for (int i = 0; i < st->phase_count; i++) {
    int col = i / checklist_rows;
    int row = i % checklist_rows;
    int rx = px + 4 + col * col_w;
    int ry = py + 4 + row;
    const char *mark = st->phase_done[i] ? "[x]"
                       : (i == st->active_phase ? "[>]" : "[ ]");
    attr_t ca = st->phase_done[i]
                    ? pair_attr(TUI_PAIR_OK, A_BOLD, A_BOLD)
                    : (i == st->active_phase
                           ? pair_attr(TUI_PAIR_SELECT, A_BOLD, A_REVERSE)
                           : pa);
    char pbuf[64];
    snprintf(pbuf, sizeof(pbuf), "%s %s", mark, st->phases[i]);
    print_clipped(ry, rx, col_w - 2, ca, pbuf);
  }

  /* Percentage progress bar */
  int bar_y = py + 5 + checklist_rows;
  int bar_w = pw - 14;
  if (bar_w < 16) bar_w = 16;
  int filled = (bar_w * st->pct) / 100;
  print_clipped(bar_y, px + 3, 1, pa, "[");
  for (int c = 0; c < bar_w; c++) {
    if (c < filled) {
      attrset(pair_attr(TUI_PAIR_PROGRESS, A_BOLD, A_REVERSE));
      mvaddch(bar_y, px + 4 + c, g_use_color ? ' ' : '#');
    } else {
      attrset(pa);
      mvaddch(bar_y, px + 4 + c, '.');
    }
  }
  attrset(A_NORMAL);
  char pct_buf[16];
  snprintf(pct_buf, sizeof(pct_buf), "] %3d%%", st->pct);
  print_clipped(bar_y, px + 4 + bar_w, 8, pair_attr(TUI_PAIR_TITLE, A_BOLD, A_BOLD), pct_buf);

  print_clipped(bar_y + 1, px + 3, pw - 6, pa, st->detail);

  /* Scrolling log box */
  int log_top = bar_y + 3;
  int log_h = (py + ph - 2) - log_top;
  if (log_h >= 3) {
    draw_box_frame(log_top, px + 3, log_h, pw - 6, pa);
    print_clipped(log_top, px + 5, 16, pair_attr(TUI_PAIR_TITLE, A_BOLD, A_BOLD), " Install Log ");
    int inner_h = log_h - 2;
    int start = st->log_count > inner_h ? st->log_count - inner_h : 0;
    for (int i = 0; i < inner_h && (start + i) < st->log_count; i++) {
      print_clipped(log_top + 1 + i, px + 5, pw - 10, pa, st->logs[start + i]);
    }
  }
  refresh();
}

/* ---- Summary / completion view ------------------------------------------ */
int tui_summary_view(int step, int total, const char *step_title,
                     const char *box_title, const char **lines, int line_count,
                     const char **buttons, int btn_count, int *btn_sel,
                     int is_success_badge, const char *help_text) {
  int sel = (btn_sel && *btn_sel >= 0 && *btn_sel < btn_count) ? *btn_sel : 0;

  for (;;) {
    int py, px, ph, pw;
    calc_panel_geom(10 + line_count + (is_success_badge ? 2 : 0), 86, &py, &px, &ph, &pw);
    tui_draw_chrome(step, total, step_title, NULL,
                    " Left/Right/Tab Choose Action  Enter Activate  Esc Back  F1 Help");
    tui_draw_panel(py, px, ph, pw, box_title, 0);

    attr_t pa = pair_attr(TUI_PAIR_PANEL, 0, A_NORMAL);
    int cur_y = py + 2;
    if (is_success_badge) {
      print_clipped(cur_y, px + 4, pw - 8,
                    pair_attr(TUI_PAIR_OK, A_BOLD, A_REVERSE),
                    " [VERIFIED] Installation Completed Successfully! ");
      cur_y += 2;
    }

    int max_lines = (py + ph - 3) - cur_y;
    for (int i = 0; i < line_count && i < max_lines; i++) {
      print_clipped(cur_y + i, px + 4, pw - 8, pa, lines[i]);
    }

    draw_button_row(py + ph - 2, px, pw, buttons, btn_count, sel, 0);
    refresh();

    int ch = getch();
    if (ch == KEY_RESIZE) continue;
    if (ch == KEY_F(1) || ch == '?') {
      tui_help_modal(box_title, help_text);
      continue;
    }
    if (ch == 27) return TUI_ACT_BACK;
    if (ch == KEY_LEFT || ch == KEY_BTAB) {
      sel = (sel + btn_count - 1) % btn_count;
    } else if (ch == KEY_RIGHT || ch == '\t') {
      sel = (sel + 1) % btn_count;
    } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER || ch == ' ') {
      if (btn_sel) *btn_sel = sel;
      return sel;
    }
  }
}
