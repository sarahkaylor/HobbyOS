#ifndef HOBBYOS_FBCON_HOST_H
#define HOBBYOS_FBCON_HOST_H

#include <stddef.h>
#include <stdint.h>

#define FBCON_CELL_W 8
#define FBCON_CELL_H 16
#define FBCON_MAX_ROWS 80
#define FBCON_MAX_COLS 256

#define FBCON_ATTR_BOLD      0x01
#define FBCON_ATTR_UNDERLINE 0x02
#define FBCON_ATTR_REVERSE   0x04
#define FBCON_ATTR_ACS       0x08

typedef struct fbcon_cell {
  uint32_t ch;
  uint8_t fg;
  uint8_t bg;
  uint8_t attr;
} fbcon_cell_t;

typedef void (*fbcon_reply_fn)(const char *data, size_t len, void *ctx);

typedef struct fbcon_term {
  int rows;
  int cols;
  int cur_row;
  int cur_col;
  int saved_row;
  int saved_col;
  int cursor_visible;
  int app_cursor_keys;
  int use_acs_g0;
  int use_acs_g1;
  int active_gl; /* 0 = G0, 1 = G1 */
  uint8_t cur_fg;
  uint8_t cur_bg;
  uint8_t cur_attr;
  int wrap_pending;

  /* Parser state */
  int parse_state; /* 0=normal, 1=ESC, 2=CSI, 3=OSC, 4=charset */
  int csi_params[16];
  int csi_nparams;
  int csi_cur;
  int csi_has_digit;
  int csi_private;
  char osc_buf[128];
  int osc_len;
  uint32_t utf8_cp;
  int utf8_rem;
  uint32_t last_cp;

  fbcon_cell_t cells[FBCON_MAX_ROWS * FBCON_MAX_COLS];
  uint8_t dirty[FBCON_MAX_ROWS];
  int prev_caret_row;
  int prev_caret_col;

  fbcon_reply_fn reply_cb;
  void *reply_ctx;
} fbcon_term_t;

typedef struct fbcon_kbd_state {
  int shift;
  int ctrl;
  int alt;
  int caps_lock;
} fbcon_kbd_state_t;

void fbcon_term_init(fbcon_term_t *t, int rows, int cols,
                     fbcon_reply_fn reply_cb, void *reply_ctx);
void fbcon_term_feed(fbcon_term_t *t, const char *data, size_t len);
void fbcon_term_render(fbcon_term_t *t, uint32_t *fb, uint32_t stride_bytes,
                       int fb_w, int fb_h, int *dirty_y0, int *dirty_y1);

/* Translate an evdev keycode (press value=1/2) into VT100 escape bytes. */
int fbcon_translate_key(fbcon_kbd_state_t *kbd, const fbcon_term_t *t,
                        uint16_t code, int32_t value, char *out, int cap);

#endif /* HOBBYOS_FBCON_HOST_H */
