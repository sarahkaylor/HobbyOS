/* src/user/hbrdp/x11_bridge.h — Zero-dependency raw X11 wire bridge for Clipboard + RandR.
 *
 * Connects directly to XHOBBY (or Xvfb/Xorg on Linux) over AF_UNIX (/tmp/.X11-unix/X<n>)
 * or TCP without linking libX11, running a single poll()-driven event thread:
 *   - Bidirectional Clipboard via XFIXES SelectSelectionInput + ICCCM Selections
 *   - Dynamic Resolution Resize via RANDR 1.5 (built-in & custom modes)
 *   - Graceful reconnect if X11 starts later or restarts
 */
#ifndef HBRDP_X11_BRIDGE_H
#define HBRDP_X11_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

struct hbrdp_x11_bridge;

typedef void (*hbrdp_x11_clip_cb)(void *user, uint8_t selection,
                                  const char *utf8, size_t len);
typedef void (*hbrdp_x11_resize_cb)(void *user, uint16_t width, uint16_t height,
                                    uint16_t max_w, uint16_t max_h);

struct hbrdp_x11_cfg {
  const char          *display;      /* NULL/"" -> getenv("DISPLAY") or ":0" */
  int                  disabled;     /* 1 = no X11 socket (mock/headless mode) */
  uint16_t             max_width;    /* upper clamp (e.g. 1920) */
  uint16_t             max_height;   /* upper clamp (e.g. 1080) */
  hbrdp_x11_clip_cb    on_clipboard; /* guest X11 -> hbrdpd callback */
  hbrdp_x11_resize_cb  on_resize;    /* guest X11 RandR change -> hbrdpd callback */
  void                *cb_user;
};

struct hbrdp_x11_bridge *hbrdp_x11_start(const struct hbrdp_x11_cfg *cfg);
void hbrdp_x11_stop(struct hbrdp_x11_bridge *b);

/* Browser -> Guest: store UTF-8 clipboard text & take X11 CLIPBOARD ownership.
 * Returns 1 if content changed, 0 if identical (echo-suppressed), -1 on invalid args. */
int hbrdp_x11_set_clipboard(struct hbrdp_x11_bridge *b, uint8_t selection,
                            const char *utf8, size_t len);

/* Browser -> Guest: apply RandR resolution change on X11.
 * Returns HBRDP_RESIZE_OK / CLAMPED / UNSUPPORTED / FAILED. */
int hbrdp_x11_request_resize(struct hbrdp_x11_bridge *b,
                             uint16_t req_w, uint16_t req_h,
                             uint16_t *out_w, uint16_t *out_h,
                             uint16_t *out_max_w, uint16_t *out_max_h);

/* Query current connection, dimensions, and X11 extension availability. */
int hbrdp_x11_get_state(struct hbrdp_x11_bridge *b,
                        uint16_t *cur_w, uint16_t *cur_h,
                        uint16_t *max_w, uint16_t *max_h,
                        int *have_randr_out, int *have_xfixes_out);

/* Read cached clipboard text (returns bytes copied, NUL-terminated if cap > 0). */
size_t hbrdp_x11_get_clipboard(struct hbrdp_x11_bridge *b,
                               char *out, size_t cap, uint64_t *hash_out);

/* FNV-1a 64-bit hash used for clipboard echo-loop suppression. */
uint64_t hbrdp_clip_hash64(const void *data, size_t len);

/* Compute bounded positive poll wait (ms) before next X11 reconnect attempt. */
int hbrdp_x11_calc_retry_wait_ms(uint64_t next_retry_ms, uint64_t now_ms);

/* Self-test verifying 16-bit X11 request sequence wraparound through 0.
 * Returns 0 on success, -1 on failure. */
int hbrdp_x11_selftest_seq_wrap(void);

#endif /* HBRDP_X11_BRIDGE_H */
