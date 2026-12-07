/* src/user/hbrdp/capture.h — /dev/hbrdp capture & input injection + --mock-capture. */
#ifndef HBRDP_CAPTURE_H
#define HBRDP_CAPTURE_H

#include <stdint.h>
#include "dirty_rect.h"

struct hbrdp_cap_ctx;

struct hbrdp_cap_frame {
  const uint8_t         *bgra;
  uint32_t               width;
  uint32_t               height;
  uint32_t               stride;
  uint64_t               seq;
  uint64_t               timestamp_us;
  int                    slot_idx;     /* >= 0 for /dev/hbrdp mmap slot, -1 for mock/ZC */
  int                    is_3d;
  /* Dirty-rect & zero-copy extensions */
  uint32_t               frame_flags;  /* HBRDP_FFLAG_* */
  int                    is_rgba;      /* 1 if source pixels are RGBA/RGBX byte order */
  int                    is_zero_copy; /* 1 if mapped directly from GPU PRIME BO */
  int                    is_gpu_ce;    /* 1 if copied via RTX Copy Engine DMA */
  uint64_t               zc_bo_id;     /* non-zero when is_zero_copy == 1 */
  struct hbrdp_dirty_set dirty;
};

struct hbrdp_cap_cfg {
  int      mock_mode;
  uint32_t mock_width;
  uint32_t mock_height;
  uint32_t mock_fps;
  int      log_input;
  int      mock_desktop; /* 1 = simulate partial dirty-rect + idle desktop in mock mode */
  int      prefer_ce;    /* 1 = request RTX Copy Engine DMA (--gpu-ce-copy) */
  int      disable_zc;   /* 1 = disable zero-copy BO export (--no-zero-copy) */
};

struct hbrdp_cap_ctx *hbrdp_cap_open(const struct hbrdp_cap_cfg *cfg);
void hbrdp_cap_close(struct hbrdp_cap_ctx *ctx);

void     hbrdp_cap_get_dims(struct hbrdp_cap_ctx *ctx, uint32_t *w, uint32_t *h);
void     hbrdp_cap_get_max_dims(struct hbrdp_cap_ctx *ctx, uint32_t *max_w, uint32_t *max_h);
int      hbrdp_cap_is_mock(struct hbrdp_cap_ctx *ctx);
int      hbrdp_cap_set_content_size(struct hbrdp_cap_ctx *ctx, uint32_t w, uint32_t h);
uint32_t hbrdp_cap_get_kcaps(struct hbrdp_cap_ctx *ctx);
uint32_t hbrdp_cap_select_wait_flags(uint32_t kcaps, int prefer_ce,
                                     int disable_zc, int force_cur);
int      hbrdp_cap_start(struct hbrdp_cap_ctx *ctx);
void     hbrdp_cap_stop(struct hbrdp_cap_ctx *ctx);

/* Wait for next frame. Returns 1 if frame obtained, 0 on timeout, -1 on error. */
int  hbrdp_cap_wait_frame(struct hbrdp_cap_ctx *ctx, uint64_t last_seq,
                          uint32_t timeout_ms, struct hbrdp_cap_frame *out);
int  hbrdp_cap_wait_frame_ex(struct hbrdp_cap_ctx *ctx, uint64_t last_seq,
                             uint32_t timeout_ms, int force_cur,
                             struct hbrdp_cap_frame *out);

/* Release frame slot back to kernel (no-op for mock mode). */
void hbrdp_cap_release_frame(struct hbrdp_cap_ctx *ctx,
                             const struct hbrdp_cap_frame *frame);

/* Input injection helpers (called from WS client handler, thread-safe). */
void hbrdp_cap_inject_key(struct hbrdp_cap_ctx *ctx, uint16_t linux_keycode,
                          uint8_t pressed);
void hbrdp_cap_inject_mouse_abs(struct hbrdp_cap_ctx *ctx, uint16_t x_norm,
                                uint16_t y_norm, uint8_t buttons_mask,
                                int8_t wheel, uint8_t *prev_buttons_mask);
void hbrdp_cap_inject_mouse_rel(struct hbrdp_cap_ctx *ctx, int16_t dx,
                                int16_t dy, uint8_t buttons_mask,
                                int8_t wheel, uint8_t *prev_buttons_mask);
void hbrdp_cap_inject_mouse_btn(struct hbrdp_cap_ctx *ctx, uint16_t btn_code,
                                uint8_t pressed);

uint64_t hbrdp_cap_input_count(struct hbrdp_cap_ctx *ctx);

#endif /* HBRDP_CAPTURE_H */
