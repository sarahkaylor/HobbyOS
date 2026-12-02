/* src/user/hbrdp/enc.h — AVX2 BGRA->I420, libx264 H.264 Annex-B, and MJPEG-Slices encoders. */
#ifndef HBRDP_ENC_H
#define HBRDP_ENC_H

#include <stddef.h>
#include <stdint.h>
#include "dirty_rect.h"

struct hbrdp_encoder;

struct hbrdp_enc_cfg {
  uint32_t width;
  uint32_t height;
  uint32_t fps;           /* target fps, default 90 */
  uint32_t bitrate_mbps;  /* target bitrate in Mbps, default 20 (15..25) */
  uint32_t jpeg_quality;  /* 1..100, default 80 */
  uint32_t mjpeg_slices;  /* default 4 */
};

struct hbrdp_enc_out {
  const uint8_t *data;
  size_t         len;
  int            is_keyframe;
};

struct hbrdp_load_result {
  int      any_changed;   /* 0 = pixel-identical to previous staged frame (skip!) */
  int      used_partial;  /* 1 = partial dirty-rect CSC/copy path executed */
  uint32_t dirty_mbs;     /* count of changed 16x16 macroblocks */
  uint32_t total_mbs;     /* total 16x16 macroblocks */
  uint64_t csc_pixels;    /* pixels converted in this frame */
};

/* Scalar reference & AVX2 BGRA8888 (B,G,R,X in memory) -> I420 planar conversion.
 * width and height must be even. */
void hbrdp_bgra_to_i420_scalar(const uint8_t *bgra, int bgra_stride,
                               uint8_t *y, int y_stride,
                               uint8_t *u, int u_stride,
                               uint8_t *v, int v_stride,
                               int width, int height);

void hbrdp_bgra_to_i420_avx2(const uint8_t *bgra, int bgra_stride,
                             uint8_t *y, int y_stride,
                             uint8_t *u, int u_stride,
                             uint8_t *v, int v_stride,
                             int width, int height);

/* Zero-cost AVX2 RGBA8888 (R,G,B,X in memory) -> I420 planar conversion. */
void hbrdp_rgba_to_i420_avx2(const uint8_t *rgba, int rgba_stride,
                             uint8_t *y, int y_stride,
                             uint8_t *u, int u_stride,
                             uint8_t *v, int v_stride,
                             int width, int height);

struct hbrdp_encoder *hbrdp_enc_create(const struct hbrdp_enc_cfg *cfg);
void hbrdp_enc_destroy(struct hbrdp_encoder *enc);

/* Reconfigure target fps/bitrate dynamically (or recreate if dimensions change). */
int hbrdp_enc_reconfigure(struct hbrdp_encoder *enc, uint32_t width, uint32_t height,
                          uint32_t fps, uint32_t bitrate_mbps);

/* Legacy full-frame loader (backward-compatible). */
int hbrdp_enc_load_bgra(struct hbrdp_encoder *enc, const uint8_t *bgra,
                        int bgra_stride, uint32_t width, uint32_t height,
                        int need_i420, int need_bgra);

/* Dirty-rect + zero-copy/RGBA-aware loader with inline AVX2 diff & MB tracking.
 * Call while holding the capture slot/BO, then release immediately before encode. */
int hbrdp_enc_load_dirty(struct hbrdp_encoder *enc, const uint8_t *pixels,
                         int stride, uint32_t width, uint32_t height,
                         int is_rgba, int is_3d,
                         const struct hbrdp_dirty_set *dirty,
                         int need_i420, int need_bgra,
                         struct hbrdp_load_result *res_out);

/* Returns 1 if encoder has a valid staged BGRA/RGBA frame ready for MJPEG. */
int hbrdp_enc_has_bgra(const struct hbrdp_encoder *enc);

/* Encode the loaded I420 frame to H.264 Annex-B (valid until next encode call). */
int hbrdp_enc_encode_h264(struct hbrdp_encoder *enc, uint64_t pts_us,
                          int force_keyframe, struct hbrdp_enc_out *out);

/* Encode the loaded frame to full MJPEG_SLICES container (backward-compatible). */
int hbrdp_enc_encode_mjpeg(struct hbrdp_encoder *enc, struct hbrdp_enc_out *out);

/* Encode either partial dirty-rect MJPEG (when allow_partial && partial desktop)
 * or full MJPEG_SLICES. Sets *out_is_partial = 1 when HBRDP_FLAG_PARTIAL applies. */
int hbrdp_enc_encode_mjpeg_dirty(struct hbrdp_encoder *enc, int allow_partial,
                                 struct hbrdp_enc_out *out,
                                 int *out_is_partial);

/* Adaptive MJPEG quality helpers: returns current dynamic JPEG quality,
 * checks whether an idle crisp refresh is due after full-motion throttling,
 * and resets dynamic quality back to cfg.jpeg_quality. */
uint32_t hbrdp_enc_mjpeg_quality(const struct hbrdp_encoder *enc);
int      hbrdp_enc_mjpeg_needs_sharp_refresh(const struct hbrdp_encoder *enc,
                                             uint64_t now_us);
void     hbrdp_enc_mjpeg_reset_quality(struct hbrdp_encoder *enc);

#endif /* HBRDP_ENC_H */
