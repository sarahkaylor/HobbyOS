/* src/user/hbrdp/enc.h — AVX2 BGRA->I420, libx264 H.264 Annex-B, and MJPEG-Slices encoders. */
#ifndef HBRDP_ENC_H
#define HBRDP_ENC_H

#include <stddef.h>
#include <stdint.h>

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

struct hbrdp_encoder *hbrdp_enc_create(const struct hbrdp_enc_cfg *cfg);
void hbrdp_enc_destroy(struct hbrdp_encoder *enc);

/* Reconfigure target fps/bitrate dynamically (or recreate if dimensions change). */
int hbrdp_enc_reconfigure(struct hbrdp_encoder *enc, uint32_t width, uint32_t height,
                          uint32_t fps, uint32_t bitrate_mbps);

/* Convert/stage one BGRA frame into internal aligned buffers (I420 for H.264,
 * BGRA copy for full-range JFIF MJPEG). Call while holding the capture slot,
 * then release the slot immediately before encoding. */
int hbrdp_enc_load_bgra(struct hbrdp_encoder *enc, const uint8_t *bgra,
                        int bgra_stride, uint32_t width, uint32_t height,
                        int need_i420, int need_bgra);

/* Encode the loaded I420 frame to H.264 Annex-B (valid until next encode call). */
int hbrdp_enc_encode_h264(struct hbrdp_encoder *enc, uint64_t pts_us,
                          int force_keyframe, struct hbrdp_enc_out *out);

/* Encode the loaded I420 frame to MJPEG_SLICES container (valid until next call). */
int hbrdp_enc_encode_mjpeg(struct hbrdp_encoder *enc, struct hbrdp_enc_out *out);

#endif /* HBRDP_ENC_H */
