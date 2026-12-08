#include "fbcon_host.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef HOST_TEST
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "display_mode.h"
#include "graphics/font.h"
#include "libc.h"
#include "linux_fb.h"
#else
#include "../../user_include/graphics/font.h"
#endif

/* 16-color VGA/Tango ANSI palette in B8G8R8A8 (0xFFRRGGBB). */
static const uint32_t g_ansi_palette[16] = {
    0xFF0C1018u, /* 0: Black */
    0xFFCC241Du, /* 1: Red */
    0xFF26A269u, /* 2: Green */
    0xFFE5A50Au, /* 3: Yellow / Brown */
    0xFF1A4B8Cu, /* 4: Blue */
    0xFFA347BAu, /* 5: Magenta */
    0xFF2AA1B3u, /* 6: Cyan */
    0xFFD3D7CFu, /* 7: White / Light Gray */
    0xFF555753u, /* 8: Bright Black (Dark Gray) */
    0xFFF66151u, /* 9: Bright Red */
    0xFF33D17Au, /* 10: Bright Green */
    0xFFF6D32Du, /* 11: Bright Yellow */
    0xFF3584E4u, /* 12: Bright Blue */
    0xFFC061CBu, /* 13: Bright Magenta */
    0xFF33C7DEu, /* 14: Bright Cyan */
    0xFFFFFFFFu  /* 15: Bright White */
};

#define FBCON_DEFAULT_FG 7
#define FBCON_DEFAULT_BG 0

/* Synthetic internal codepoints for ACS / Unicode box drawing */
enum {
  CP_BOX_HLINE = 0x2500,
  CP_BOX_VLINE = 0x2502,
  CP_BOX_ULCORNER = 0x250C,
  CP_BOX_URCORNER = 0x2510,
  CP_BOX_LLCORNER = 0x2514,
  CP_BOX_LRCORNER = 0x2518,
  CP_BOX_LTEE = 0x251C,
  CP_BOX_RTEE = 0x2524,
  CP_BOX_TTEE = 0x252C,
  CP_BOX_BTEE = 0x2534,
  CP_BOX_PLUS = 0x253C,
  CP_BLOCK = 0x2588,
  CP_CKBOARD = 0x2592,
  CP_DIAMOND = 0x25C6,
  CP_BULLET = 0x2022,
  CP_DEGREE = 0x00B0,
  CP_PLMINUS = 0x00B1,
  CP_LARROW = 0x2190,
  CP_UARROW = 0x2191,
  CP_RARROW = 0x2192,
  CP_DARROW = 0x2193
};

static uint32_t map_acs_char(unsigned char c) {
  switch (c) {
  case 'q': return CP_BOX_HLINE;
  case 'x': return CP_BOX_VLINE;
  case 'l': return CP_BOX_ULCORNER;
  case 'k': return CP_BOX_URCORNER;
  case 'm': return CP_BOX_LLCORNER;
  case 'j': return CP_BOX_LRCORNER;
  case 't': return CP_BOX_LTEE;
  case 'u': return CP_BOX_RTEE;
  case 'w': return CP_BOX_TTEE;
  case 'v': return CP_BOX_BTEE;
  case 'n': return CP_BOX_PLUS;
  case '0': return CP_BLOCK;
  case 'a': return CP_CKBOARD;
  case '`': return CP_DIAMOND;
  case '~': return CP_BULLET;
  case 'f': return CP_DEGREE;
  case 'g': return CP_PLMINUS;
  case ',': return CP_LARROW;
  case '-': return CP_UARROW;
  case '+': return CP_RARROW;
  case '.': return CP_DARROW;
  default: return c;
  }
}

static void term_clear_row(fbcon_term_t *t, int r, int c0, int c1) {
  if (r < 0 || r >= t->rows) return;
  if (c0 < 0) c0 = 0;
  if (c1 >= t->cols) c1 = t->cols - 1;
  for (int c = c0; c <= c1; c++) {
    fbcon_cell_t *cell = &t->cells[r * t->cols + c];
    cell->ch = ' ';
    cell->fg = t->cur_fg;
    cell->bg = t->cur_bg;
    cell->attr = 0;
  }
  t->dirty[r] = 1;
}

static void term_clear_all(fbcon_term_t *t) {
  for (int r = 0; r < t->rows; r++) {
    term_clear_row(t, r, 0, t->cols - 1);
  }
}

static void term_scroll_up(fbcon_term_t *t) {
  for (int r = 0; r + 1 < t->rows; r++) {
    memcpy(&t->cells[r * t->cols], &t->cells[(r + 1) * t->cols],
           (size_t)t->cols * sizeof(fbcon_cell_t));
    t->dirty[r] = 1;
  }
  term_clear_row(t, t->rows - 1, 0, t->cols - 1);
}

static void term_clamp_cursor(fbcon_term_t *t) {
  if (t->cur_row < 0) t->cur_row = 0;
  if (t->cur_row >= t->rows) t->cur_row = t->rows - 1;
  if (t->cur_col < 0) t->cur_col = 0;
  if (t->cur_col >= t->cols) t->cur_col = t->cols - 1;
}

static void term_mark_caret_dirty(fbcon_term_t *t) {
  if (t->prev_caret_row >= 0 && t->prev_caret_row < t->rows) {
    t->dirty[t->prev_caret_row] = 1;
  }
  if (t->cur_row >= 0 && t->cur_row < t->rows) {
    t->dirty[t->cur_row] = 1;
  }
}

void fbcon_term_init(fbcon_term_t *t, int rows, int cols,
                     fbcon_reply_fn reply_cb, void *reply_ctx) {
  memset(t, 0, sizeof(*t));
  if (rows < 1) rows = 24;
  if (cols < 1) cols = 80;
  if (rows > FBCON_MAX_ROWS) rows = FBCON_MAX_ROWS;
  if (cols > FBCON_MAX_COLS) cols = FBCON_MAX_COLS;
  t->rows = rows;
  t->cols = cols;
  t->cursor_visible = 1;
  t->cur_fg = FBCON_DEFAULT_FG;
  t->cur_bg = FBCON_DEFAULT_BG;
  t->prev_caret_row = -1;
  t->prev_caret_col = -1;
  t->reply_cb = reply_cb;
  t->reply_ctx = reply_ctx;
  term_clear_all(t);
}

static void term_put_cp(fbcon_term_t *t, uint32_t cp) {
  term_mark_caret_dirty(t);
  if (t->wrap_pending) {
    t->wrap_pending = 0;
    t->cur_col = 0;
    if (t->cur_row + 1 >= t->rows) term_scroll_up(t);
    else t->cur_row++;
  }
  int acs = t->active_gl ? t->use_acs_g1 : t->use_acs_g0;
  if (acs && cp < 128) {
    cp = map_acs_char((unsigned char)cp);
  }
  fbcon_cell_t *cell = &t->cells[t->cur_row * t->cols + t->cur_col];
  cell->ch = cp;
  cell->fg = t->cur_fg;
  cell->bg = t->cur_bg;
  cell->attr = t->cur_attr;
  t->last_cp = cp;
  t->dirty[t->cur_row] = 1;
  if (t->cur_col + 1 >= t->cols) {
    t->wrap_pending = 1;
  } else {
    t->cur_col++;
  }
}

static void term_handle_sgr(fbcon_term_t *t) {
  if (t->csi_nparams == 0) {
    t->cur_fg = FBCON_DEFAULT_FG;
    t->cur_bg = FBCON_DEFAULT_BG;
    t->cur_attr = 0;
    return;
  }
  for (int i = 0; i < t->csi_nparams; i++) {
    int p = t->csi_params[i];
    if (p == 0) {
      t->cur_fg = FBCON_DEFAULT_FG;
      t->cur_bg = FBCON_DEFAULT_BG;
      t->cur_attr = 0;
    } else if (p == 1) {
      t->cur_attr |= FBCON_ATTR_BOLD;
    } else if (p == 4) {
      t->cur_attr |= FBCON_ATTR_UNDERLINE;
    } else if (p == 7) {
      t->cur_attr |= FBCON_ATTR_REVERSE;
    } else if (p == 22) {
      t->cur_attr &= (uint8_t)~FBCON_ATTR_BOLD;
    } else if (p == 24) {
      t->cur_attr &= (uint8_t)~FBCON_ATTR_UNDERLINE;
    } else if (p == 27) {
      t->cur_attr &= (uint8_t)~FBCON_ATTR_REVERSE;
    } else if (p >= 30 && p <= 37) {
      t->cur_fg = (uint8_t)(p - 30);
    } else if (p == 39) {
      t->cur_fg = FBCON_DEFAULT_FG;
    } else if (p >= 40 && p <= 47) {
      t->cur_bg = (uint8_t)(p - 40);
    } else if (p == 49) {
      t->cur_bg = FBCON_DEFAULT_BG;
    } else if (p >= 90 && p <= 97) {
      t->cur_fg = (uint8_t)(8 + (p - 90));
    } else if (p >= 100 && p <= 107) {
      t->cur_bg = (uint8_t)(8 + (p - 100));
    } else if ((p == 38 || p == 48) && i + 2 < t->csi_nparams &&
               t->csi_params[i + 1] == 5) {
      int idx = t->csi_params[i + 2];
      if (idx >= 0 && idx < 16) {
        if (p == 38) t->cur_fg = (uint8_t)idx;
        else t->cur_bg = (uint8_t)idx;
      }
      i += 2;
    }
  }
}

static void term_handle_csi(fbcon_term_t *t, char final_ch) {
  int p0 = (t->csi_nparams >= 1) ? t->csi_params[0] : 0;
  int p1 = (t->csi_nparams >= 2) ? t->csi_params[1] : 0;

  if (t->csi_private) {
    if (final_ch == 'h' || final_ch == 'l') {
      int set = (final_ch == 'h');
      for (int i = 0; i < t->csi_nparams; i++) {
        int m = t->csi_params[i];
        if (m == 25) {
          term_mark_caret_dirty(t);
          t->cursor_visible = set;
        } else if (m == 1) {
          t->app_cursor_keys = set;
        } else if (m == 1049 || m == 47) {
          t->wrap_pending = 0;
          t->cur_row = 0;
          t->cur_col = 0;
          term_clear_all(t);
        }
      }
    }
    return;
  }

  term_mark_caret_dirty(t);
  switch (final_ch) {
  case 'H':
  case 'f':
    t->wrap_pending = 0;
    t->cur_row = (p0 > 0) ? (p0 - 1) : 0;
    t->cur_col = (p1 > 0) ? (p1 - 1) : 0;
    term_clamp_cursor(t);
    break;
  case 'A':
    t->wrap_pending = 0;
    t->cur_row -= (p0 > 0) ? p0 : 1;
    term_clamp_cursor(t);
    break;
  case 'B':
    t->wrap_pending = 0;
    t->cur_row += (p0 > 0) ? p0 : 1;
    term_clamp_cursor(t);
    break;
  case 'C':
    t->wrap_pending = 0;
    t->cur_col += (p0 > 0) ? p0 : 1;
    term_clamp_cursor(t);
    break;
  case 'D':
    t->wrap_pending = 0;
    t->cur_col -= (p0 > 0) ? p0 : 1;
    term_clamp_cursor(t);
    break;
  case 'E': /* CNL: cursor next line */
    t->wrap_pending = 0;
    t->cur_row += (p0 > 0) ? p0 : 1;
    t->cur_col = 0;
    term_clamp_cursor(t);
    break;
  case 'F': /* CPL: cursor preceding line */
    t->wrap_pending = 0;
    t->cur_row -= (p0 > 0) ? p0 : 1;
    t->cur_col = 0;
    term_clamp_cursor(t);
    break;
  case 'I': { /* CHT: cursor horizontal forward tab */
    int n = (p0 > 0) ? p0 : 1;
    t->wrap_pending = 0;
    while (n-- > 0) {
      t->cur_col = (t->cur_col / 8 + 1) * 8;
      if (t->cur_col >= t->cols) { t->cur_col = t->cols - 1; break; }
    }
    break;
  }
  case 'Z': { /* CBT: cursor backward tab */
    int n = (p0 > 0) ? p0 : 1;
    t->wrap_pending = 0;
    while (n-- > 0) {
      if (t->cur_col <= 0) { t->cur_col = 0; break; }
      t->cur_col = ((t->cur_col - 1) / 8) * 8;
    }
    break;
  }
  case 'G':
    t->wrap_pending = 0;
    t->cur_col = (p0 > 0) ? (p0 - 1) : 0;
    term_clamp_cursor(t);
    break;
  case 'd':
    t->wrap_pending = 0;
    t->cur_row = (p0 > 0) ? (p0 - 1) : 0;
    term_clamp_cursor(t);
    break;
  case 'J':
    t->wrap_pending = 0;
    if (p0 == 2) {
      term_clear_all(t);
    } else if (p0 == 1) {
      for (int r = 0; r < t->cur_row; r++) term_clear_row(t, r, 0, t->cols - 1);
      term_clear_row(t, t->cur_row, 0, t->cur_col);
    } else {
      term_clear_row(t, t->cur_row, t->cur_col, t->cols - 1);
      for (int r = t->cur_row + 1; r < t->rows; r++)
        term_clear_row(t, r, 0, t->cols - 1);
    }
    break;
  case 'K':
    t->wrap_pending = 0;
    if (p0 == 2) term_clear_row(t, t->cur_row, 0, t->cols - 1);
    else if (p0 == 1) term_clear_row(t, t->cur_row, 0, t->cur_col);
    else term_clear_row(t, t->cur_row, t->cur_col, t->cols - 1);
    break;
  case 'X': {
    int n = (p0 > 0) ? p0 : 1;
    t->wrap_pending = 0;
    term_clear_row(t, t->cur_row, t->cur_col, t->cur_col + n - 1);
    break;
  }
  case 'b': {
    int n = (p0 > 0) ? p0 : 1;
    uint32_t cp = t->last_cp ? t->last_cp : ' ';
    for (int k = 0; k < n && k < t->cols; k++) term_put_cp(t, cp);
    break;
  }
  case 'P': { /* DCH: delete n chars */
    int n = (p0 > 0) ? p0 : 1;
    int r = t->cur_row;
    if (n > t->cols - t->cur_col) n = t->cols - t->cur_col;
    for (int c = t->cur_col; c + n < t->cols; c++) {
      t->cells[r * t->cols + c] = t->cells[r * t->cols + c + n];
    }
    term_clear_row(t, r, t->cols - n, t->cols - 1);
    break;
  }
  case '@': { /* ICH: insert n blanks */
    int n = (p0 > 0) ? p0 : 1;
    int r = t->cur_row;
    if (n > t->cols - t->cur_col) n = t->cols - t->cur_col;
    for (int c = t->cols - 1; c >= t->cur_col + n; c--) {
      t->cells[r * t->cols + c] = t->cells[r * t->cols + c - n];
    }
    term_clear_row(t, r, t->cur_col, t->cur_col + n - 1);
    break;
  }
  case 'L': { /* IL: insert n lines */
    int n = (p0 > 0) ? p0 : 1;
    if (n > t->rows - t->cur_row) n = t->rows - t->cur_row;
    for (int r = t->rows - 1; r >= t->cur_row + n; r--) {
      memcpy(&t->cells[r * t->cols], &t->cells[(r - n) * t->cols],
             (size_t)t->cols * sizeof(fbcon_cell_t));
      t->dirty[r] = 1;
    }
    for (int r = t->cur_row; r < t->cur_row + n; r++) {
      term_clear_row(t, r, 0, t->cols - 1);
    }
    break;
  }
  case 'M': { /* DL: delete n lines */
    int n = (p0 > 0) ? p0 : 1;
    if (n > t->rows - t->cur_row) n = t->rows - t->cur_row;
    for (int r = t->cur_row; r + n < t->rows; r++) {
      memcpy(&t->cells[r * t->cols], &t->cells[(r + n) * t->cols],
             (size_t)t->cols * sizeof(fbcon_cell_t));
      t->dirty[r] = 1;
    }
    for (int r = t->rows - n; r < t->rows; r++) {
      term_clear_row(t, r, 0, t->cols - 1);
    }
    break;
  }
  case 'm':
    term_handle_sgr(t);
    break;
  default:
    break;
  }
}

static void term_handle_osc(fbcon_term_t *t) {
  t->osc_buf[t->osc_len] = '\0';
  if (t->osc_buf[0] == 'V') {
    const char *p = t->osc_buf + 1;
    while (*p == ' ') p++;
    if (*p == '1' && t->reply_cb) {
      char reply[48];
      int n = snprintf(reply, sizeof(reply), "\033]S %d;%d~", t->rows, t->cols);
      if (n > 0) t->reply_cb(reply, (size_t)n, t->reply_ctx);
    }
  }
}

void fbcon_term_feed(fbcon_term_t *t, const char *data, size_t len) {
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)data[i];

    if (t->parse_state == 1) { /* ESC */
      if (c == '[') {
        t->parse_state = 2;
        t->csi_nparams = 0;
        t->csi_cur = 0;
        t->csi_has_digit = 0;
        t->csi_private = 0;
      } else if (c == ']') {
        t->parse_state = 3;
        t->osc_len = 0;
      } else if (c == '(' || c == ')') {
        t->parse_state = (c == '(') ? 4 : 5;
      } else if (c == '7') {
        t->saved_row = t->cur_row;
        t->saved_col = t->cur_col;
        t->parse_state = 0;
      } else if (c == '8') {
        term_mark_caret_dirty(t);
        t->cur_row = t->saved_row;
        t->cur_col = t->saved_col;
        term_clamp_cursor(t);
        t->parse_state = 0;
      } else {
        t->parse_state = 0;
      }
      continue;
    }

    if (t->parse_state == 2) { /* CSI */
      if (c == '?') {
        t->csi_private = 1;
      } else if (c >= '0' && c <= '9') {
        t->csi_cur = t->csi_cur * 10 + (c - '0');
        if (t->csi_cur > 9999) t->csi_cur = 9999;
        t->csi_has_digit = 1;
      } else if (c == ';') {
        if (t->csi_nparams < 16) {
          t->csi_params[t->csi_nparams++] = t->csi_has_digit ? t->csi_cur : 0;
        }
        t->csi_cur = 0;
        t->csi_has_digit = 0;
      } else if (c >= 0x40 && c <= 0x7E) {
        if ((t->csi_has_digit || t->csi_nparams > 0) && t->csi_nparams < 16) {
          t->csi_params[t->csi_nparams++] = t->csi_has_digit ? t->csi_cur : 0;
        }
        term_handle_csi(t, (char)c);
        t->parse_state = 0;
      } else if (c == 27) {
        t->parse_state = 1;
      }
      continue;
    }

    if (t->parse_state == 3) { /* OSC */
      if (c == '~' || c == '\a') {
        term_handle_osc(t);
        t->parse_state = 0;
      } else if (c == 27) {
        term_handle_osc(t);
        t->parse_state = 1;
      } else if (t->osc_len + 1 < (int)sizeof(t->osc_buf)) {
        t->osc_buf[t->osc_len++] = (char)c;
      }
      continue;
    }

    if (t->parse_state == 4 || t->parse_state == 5) { /* ESC ( X or ESC ) X */
      int acs = (c == '0');
      if (t->parse_state == 4) t->use_acs_g0 = acs;
      else t->use_acs_g1 = acs;
      t->parse_state = 0;
      continue;
    }

    /* UTF-8 continuation bytes */
    if (t->utf8_rem > 0) {
      if ((c & 0xC0) == 0x80) {
        t->utf8_cp = (t->utf8_cp << 6) | (c & 0x3Fu);
        t->utf8_rem--;
        if (t->utf8_rem == 0) term_put_cp(t, t->utf8_cp);
        continue;
      }
      t->utf8_rem = 0;
    }

    if (c == 27) {
      t->parse_state = 1;
    } else if (c == '\r') {
      term_mark_caret_dirty(t);
      t->wrap_pending = 0;
      t->cur_col = 0;
    } else if (c == '\n') {
      term_mark_caret_dirty(t);
      t->wrap_pending = 0;
      if (t->cur_row + 1 >= t->rows) term_scroll_up(t);
      else t->cur_row++;
    } else if (c == '\b') {
      term_mark_caret_dirty(t);
      t->wrap_pending = 0;
      if (t->cur_col > 0) t->cur_col--;
    } else if (c == '\t') {
      term_mark_caret_dirty(t);
      t->wrap_pending = 0;
      int next = (t->cur_col / 8 + 1) * 8;
      if (next >= t->cols) next = t->cols - 1;
      t->cur_col = next;
    } else if (c == '\016') { /* SO */
      t->active_gl = 1;
    } else if (c == '\017') { /* SI */
      t->active_gl = 0;
    } else if (c >= 32 && c < 127) {
      term_put_cp(t, c);
    } else if ((c & 0xE0) == 0xC0) {
      t->utf8_cp = c & 0x1Fu;
      t->utf8_rem = 1;
    } else if ((c & 0xF0) == 0xE0) {
      t->utf8_cp = c & 0x0Fu;
      t->utf8_rem = 2;
    } else if ((c & 0xF8) == 0xF0) {
      t->utf8_cp = c & 0x07u;
      t->utf8_rem = 3;
    }
  }
}

static uint8_t glyph_row_bits(uint32_t cp, int row16) {
  if (cp >= 32 && cp <= 127) {
    /* Scale 8x8 bitmap font smoothly to 8x16 */
    int r8 = row16 >> 1;
    if (r8 < 0) r8 = 0;
    if (r8 > 7) r8 = 7;
    return font8x8[cp - 32][r8];
  }
  switch (cp) {
  case CP_BOX_HLINE:
    return (row16 == 7 || row16 == 8) ? 0xFF : 0x00;
  case CP_BOX_VLINE:
    return 0x18;
  case CP_BOX_ULCORNER:
    if (row16 < 7) return 0x00;
    if (row16 == 7 || row16 == 8) return 0x1F;
    return 0x18;
  case CP_BOX_URCORNER:
    if (row16 < 7) return 0x00;
    if (row16 == 7 || row16 == 8) return 0xF8;
    return 0x18;
  case CP_BOX_LLCORNER:
    if (row16 < 7) return 0x18;
    if (row16 == 7 || row16 == 8) return 0x1F;
    return 0x00;
  case CP_BOX_LRCORNER:
    if (row16 < 7) return 0x18;
    if (row16 == 7 || row16 == 8) return 0xF8;
    return 0x00;
  case CP_BOX_LTEE:
    return (row16 == 7 || row16 == 8) ? 0x1F : 0x18;
  case CP_BOX_RTEE:
    return (row16 == 7 || row16 == 8) ? 0xF8 : 0x18;
  case CP_BOX_TTEE:
    if (row16 < 7) return 0x00;
    if (row16 == 7 || row16 == 8) return 0xFF;
    return 0x18;
  case CP_BOX_BTEE:
    if (row16 < 7) return 0x18;
    if (row16 == 7 || row16 == 8) return 0xFF;
    return 0x00;
  case CP_BOX_PLUS:
    return (row16 == 7 || row16 == 8) ? 0xFF : 0x18;
  case CP_BLOCK:
    return 0xFF;
  case CP_CKBOARD:
    return (row16 & 1) ? 0x55 : 0xAA;
  case CP_BULLET:
    return (row16 >= 6 && row16 <= 9) ? 0x3C : 0x00;
  case CP_DIAMOND:
    if (row16 == 4 || row16 == 11) return 0x18;
    if (row16 == 5 || row16 == 10) return 0x3C;
    if (row16 >= 6 && row16 <= 9) return 0x7E;
    return 0x00;
  case CP_UARROW:
    if (row16 == 3) return 0x18;
    if (row16 == 4) return 0x3C;
    if (row16 == 5) return 0x7E;
    if (row16 >= 6 && row16 <= 12) return 0x18;
    return 0x00;
  case CP_DARROW:
    if (row16 >= 3 && row16 <= 9) return 0x18;
    if (row16 == 10) return 0x7E;
    if (row16 == 11) return 0x3C;
    if (row16 == 12) return 0x18;
    return 0x00;
  case CP_LARROW:
    if (row16 == 7 || row16 == 8) return 0xFF;
    if (row16 == 6 || row16 == 9) return 0x30;
    if (row16 == 5 || row16 == 10) return 0x18;
    return 0x00;
  case CP_RARROW:
    if (row16 == 7 || row16 == 8) return 0xFF;
    if (row16 == 6 || row16 == 9) return 0x0C;
    if (row16 == 5 || row16 == 10) return 0x18;
    return 0x00;
  default:
    return font8x8['?' - 32][row16 >> 1];
  }
}

void fbcon_term_render(fbcon_term_t *t, uint32_t *fb, uint32_t stride_bytes,
                       int fb_w, int fb_h, int *dirty_y0, int *dirty_y1) {
  int y_min = fb_h, y_max = 0;
  if (!fb) {
    if (dirty_y0) *dirty_y0 = 0;
    if (dirty_y1) *dirty_y1 = 0;
    return;
  }
  uint32_t stride_px = stride_bytes / 4u;
  if (t->cursor_visible && t->cur_row >= 0 && t->cur_row < t->rows) {
    t->dirty[t->cur_row] = 1;
  }

  for (int r = 0; r < t->rows; r++) {
    if (!t->dirty[r]) continue;
    int py0 = r * FBCON_CELL_H;
    if (py0 + FBCON_CELL_H > fb_h) break;
    if (py0 < y_min) y_min = py0;
    if (py0 + FBCON_CELL_H > y_max) y_max = py0 + FBCON_CELL_H;

    for (int c = 0; c < t->cols; c++) {
      int px0 = c * FBCON_CELL_W;
      if (px0 + FBCON_CELL_W > fb_w) break;
      const fbcon_cell_t *cell = &t->cells[r * t->cols + c];
      uint8_t fg_idx = cell->fg;
      uint8_t bg_idx = cell->bg;
      if ((cell->attr & FBCON_ATTR_BOLD) && fg_idx < 8) fg_idx += 8;
      if (cell->attr & FBCON_ATTR_REVERSE) {
        uint8_t tmp = fg_idx;
        fg_idx = bg_idx;
        bg_idx = tmp;
      }
      uint32_t fg = g_ansi_palette[fg_idx & 15];
      uint32_t bg = g_ansi_palette[bg_idx & 15];
      int is_cur = (t->cursor_visible && r == t->cur_row && c == t->cur_col);

      for (int yr = 0; yr < FBCON_CELL_H; yr++) {
        uint8_t bits = (cell->ch == ' ') ? 0 : glyph_row_bits(cell->ch, yr);
        if ((cell->attr & FBCON_ATTR_UNDERLINE) && yr == 14) bits = 0xFF;
        if (is_cur && yr >= 13) bits ^= 0xFF;
        uint32_t *dst = fb + (size_t)(py0 + yr) * stride_px + px0;
        for (int xc = 0; xc < FBCON_CELL_W; xc++) {
          dst[xc] = (bits & (1u << (7 - xc))) ? fg : bg;
        }
      }
    }
    t->dirty[r] = 0;
  }

  if (t->cursor_visible) {
    t->prev_caret_row = t->cur_row;
    t->prev_caret_col = t->cur_col;
  } else {
    t->prev_caret_row = -1;
    t->prev_caret_col = -1;
  }

  if (dirty_y0) *dirty_y0 = (y_min < y_max) ? y_min : 0;
  if (dirty_y1) *dirty_y1 = (y_min < y_max) ? y_max : 0;
}

static const char g_keymap_plain[128] = {
    0,   27,  '1', '2',  '3',  '4', '5', '6',  '7', '8', '9', '0', '-', '=',  '\b', '\t',
    'q', 'w', 'e', 'r',  't',  'y', 'u', 'i',  'o', 'p', '[', ']', '\n', 0,   'a',  's',
    'd', 'f', 'g', 'h',  'j',  'k', 'l', ';',  '\'', '`', 0,  '\\', 'z', 'x', 'c',  'v',
    'b', 'n', 'm', ',',  '.',  '/', 0,   '*',  0,   ' ', 0};

static const char g_keymap_shift[128] = {
    0,   27,  '!', '@',  '#',  '$', '%', '^',  '&', '*', '(', ')', '_', '+',  '\b', '\t',
    'Q', 'W', 'E', 'R',  'T',  'Y', 'U', 'I',  'O', 'P', '{', '}', '\n', 0,   'A',  'S',
    'D', 'F', 'G', 'H',  'J',  'K', 'L', ':',  '"', '~', 0,   '|', 'Z', 'X',  'C',  'V',
    'B', 'N', 'M', '<',  '>',  '?', 0,   '*',  0,   ' ', 0};

int fbcon_translate_key(fbcon_kbd_state_t *kbd, const fbcon_term_t *t,
                        uint16_t code, int32_t value, char *out, int cap) {
  if (!kbd || !out || cap < 8) return 0;

  if (code == 42 || code == 54) {
    kbd->shift = (value != 0);
    return 0;
  }
  if (code == 29 || code == 97) {
    kbd->ctrl = (value != 0);
    return 0;
  }
  if (code == 56 || code == 100) {
    kbd->alt = (value != 0);
    return 0;
  }
  if (code == 58) {
    if (value == 1) kbd->caps_lock = !kbd->caps_lock;
    return 0;
  }
  if (value == 0) return 0; /* ignore key release */

  char ss_ch = (t && t->app_cursor_keys) ? 'O' : '[';
  switch (code) {
  case 103: out[0] = 27; out[1] = ss_ch; out[2] = 'A'; return 3; /* Up */
  case 108: out[0] = 27; out[1] = ss_ch; out[2] = 'B'; return 3; /* Down */
  case 106: out[0] = 27; out[1] = ss_ch; out[2] = 'C'; return 3; /* Right */
  case 105: out[0] = 27; out[1] = ss_ch; out[2] = 'D'; return 3; /* Left */
  case 102: out[0] = 27; out[1] = '['; out[2] = 'H'; return 3;   /* Home */
  case 107: out[0] = 27; out[1] = '['; out[2] = 'F'; return 3;   /* End */
  case 104: out[0] = 27; out[1] = '['; out[2] = '5'; out[3] = '~'; return 4; /* PgUp */
  case 109: out[0] = 27; out[1] = '['; out[2] = '6'; out[3] = '~'; return 4; /* PgDn */
  case 110: out[0] = 27; out[1] = '['; out[2] = '2'; out[3] = '~'; return 4; /* Ins */
  case 111: out[0] = 27; out[1] = '['; out[2] = '3'; out[3] = '~'; return 4; /* Del */
  case 15:
    if (kbd->shift) { out[0] = 27; out[1] = '['; out[2] = 'Z'; return 3; }
    break;
  default:
    break;
  }

  if (code >= 59 && code <= 68) {
    int n = (code <= 63) ? (11 + (code - 59)) : (17 + (code - 64));
    out[0] = 27; out[1] = '[';
    out[2] = (char)('0' + n / 10);
    out[3] = (char)('0' + n % 10);
    out[4] = '~';
    return 5;
  }
  if (code == 87 || code == 88) {
    out[0] = 27; out[1] = '['; out[2] = '2';
    out[3] = (code == 87) ? '3' : '4';
    out[4] = '~';
    return 5;
  }

  if (code < 128) {
    char c = kbd->shift ? g_keymap_shift[code] : g_keymap_plain[code];
    if (kbd->caps_lock && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
      c = (char)(c ^ 0x20);
    }
    if (kbd->ctrl && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
      c = (char)(c & 0x1F);
    }
    if (c) {
      out[0] = c;
      return 1;
    }
  }
  return 0;
}

#ifndef FBCON_NO_MAIN
#ifndef HOST_TEST
static void pipe_reply_cb(const char *data, size_t len, void *ctx) {
  int fd = *(int *)ctx;
  size_t off = 0;
  while (off < len) {
    ssize_t w = write(fd, data + off, len - off);
    if (w <= 0) break;
    off += (size_t)w;
  }
}

int main(int argc, char **argv) {
  uint32_t fb_w = DISPLAY_WIDTH;
  uint32_t fb_h = DISPLAY_HEIGHT;
  uint32_t fb_stride = DISPLAY_WIDTH * 4u;
  uint32_t *fb = NULL;

  int fb_fd = open("/dev/fb0", O_RDWR);
  if (fb_fd >= 0) {
    struct hb_fb_var_screeninfo v;
    struct hb_fb_fix_screeninfo f;
    memset(&v, 0, sizeof(v));
    memset(&f, 0, sizeof(f));
    if (fb_ioctl(FBIOGET_VSCREENINFO, &v) == 0 &&
        fb_ioctl(FBIOGET_FSCREENINFO, &f) == 0 && v.xres > 0 && v.yres > 0) {
      void *m = mmap(NULL, f.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
      if (m != MAP_FAILED && m != NULL) {
        fb = (uint32_t *)m;
        fb_w = v.xres;
        fb_h = v.yres;
        fb_stride = f.line_length ? f.line_length : (fb_w * 4u);
      }
    }
  }
  if (!fb) {
    fb = (uint32_t *)map_fb();
    if (!fb || fb == (uint32_t *)(uintptr_t)-1) {
      fprintf(stderr, "FBCON: failed to map framebuffer\n");
      return 1;
    }
  }

  /* Clear whole screen to default background */
  for (uint32_t y = 0; y < fb_h; y++) {
    uint32_t *row = (uint32_t *)((uint8_t *)fb + (size_t)y * fb_stride);
    for (uint32_t x = 0; x < fb_w; x++) row[x] = g_ansi_palette[FBCON_DEFAULT_BG];
  }
  flush_fb();

  int rows = (int)(fb_h / FBCON_CELL_H);
  int cols = (int)(fb_w / FBCON_CELL_W);

  int in_pipe[2], out_pipe[2];
  if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) {
    fprintf(stderr, "FBCON: pipe failed\n");
    return 1;
  }

  const char *child_bin = (argc > 1 && argv[1][0]) ? argv[1] : "/INSTALL.BIN";
  char *child_argv[16];
  int ca = 0;
  child_argv[ca++] = (char *)child_bin;
  for (int i = 2; i < argc && ca < 15; i++) {
    child_argv[ca++] = argv[i];
  }
  child_argv[ca] = NULL;

  const char *term_env = "TERM=hbterm";
  if (access("/TERMINFO/h/hbterm-color", R_OK) == 0) {
    term_env = "TERM=hbterm-color";
  }
  char *child_env[3] = {(char *)term_env, "TERMINFO=/TERMINFO", NULL};
  int fdmap[3][2] = {
      {in_pipe[0], 0},
      {out_pipe[1], 1},
      {out_pipe[1], 2},
  };

  int child_pid = spawn_ex(child_bin, child_argv, child_env, fdmap, 3);
  close(in_pipe[0]);
  close(out_pipe[1]);
  if (child_pid < 0) {
    fprintf(stderr, "FBCON: failed to spawn %s\n", child_bin);
    close(in_pipe[1]);
    close(out_pipe[0]);
    return 1;
  }

  static fbcon_term_t term;
  fbcon_term_init(&term, rows, cols, pipe_reply_cb, &in_pipe[1]);

  fbcon_kbd_state_t kbd;
  memset(&kbd, 0, sizeof(kbd));

  for (;;) {
    int had_io = 0;

    int pipe_eof = 0;
    /* Drain child stdout/stderr */
    int total_read = 0;
    for (;;) {
      int avail = available(out_pipe[0]);
      if (avail < 0) {
        pipe_eof = 1;
        break;
      }
      if (avail == 0) break;
      char buf[512];
      int want = avail > (int)sizeof(buf) ? (int)sizeof(buf) : avail;
      int r = (int)read(out_pipe[0], buf, (size_t)want);
      if (r <= 0) break;
      fbcon_term_feed(&term, buf, (size_t)r);
      total_read += r;
      had_io = 1;
      if (total_read >= 8192) break;
    }

    /* Drain keyboard input events */
    struct virtio_input_event evs[16];
    int nev = get_events(evs, 16);
    for (int i = 0; i < nev; i++) {
      if (evs[i].type != EV_KEY) continue;
      char seq[8];
      int sn = fbcon_translate_key(&kbd, &term, evs[i].code,
                                   (int32_t)evs[i].value, seq, sizeof(seq));
      if (sn > 0) {
        pipe_reply_cb(seq, (size_t)sn, &in_pipe[1]);
        had_io = 1;
      }
    }

    int dy0 = 0, dy1 = 0;
    fbcon_term_render(&term, fb, fb_stride, (int)fb_w, (int)fb_h, &dy0, &dy1);
    if (dy1 > dy0) {
      flush_fb_rect(0, dy0, (int)fb_w, dy1 - dy0);
    }

    int status = 0;
    int wp = waitpid(child_pid, &status, WNOHANG);
    if (wp == child_pid || wp < 0 || pipe_eof) {
      /* Drain any trailing output before exiting */
      while (available(out_pipe[0]) > 0) {
        char buf[512];
        int r = (int)read(out_pipe[0], buf, sizeof(buf));
        if (r <= 0) break;
        fbcon_term_feed(&term, buf, (size_t)r);
      }
      fbcon_term_render(&term, fb, fb_stride, (int)fb_w, (int)fb_h, &dy0, &dy1);
      if (dy1 > dy0) flush_fb_rect(0, dy0, (int)fb_w, dy1 - dy0);
      break;
    }

    if (!had_io) {
      usleep(10000);
    }
  }

  close(in_pipe[1]);
  close(out_pipe[0]);
  if (fb_fd >= 0) close(fb_fd);
  return 0;
}
#endif
#endif /* FBCON_NO_MAIN */
