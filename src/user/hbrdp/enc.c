/* src/user/hbrdp/enc.c — AVX2 BGRA8888->I420 + libx264 + parallel libjpeg-turbo slices. */
#include "enc.h"
#include "proto.h"

#include <immintrin.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <turbojpeg.h>
#include <x264.h>

#define HBRDP_MJPEG_WORKERS  4
#define HBRDP_MJPEG_MAX_JOBS 16

struct mjpeg_job {
  const uint8_t *src_px;
  int            width;
  int            stride;
  int            height;
  int            tjpf;
  int            quality;
  uint16_t       x;
  uint16_t       y;
  uint8_t       *out_buf;
  size_t         out_cap;
  size_t         out_len;
  int            rc;
};

struct mjpeg_worker_arg {
  struct hbrdp_encoder *enc;
  int                   wid;
};

struct hbrdp_encoder {
  struct hbrdp_enc_cfg cfg;

  /* Aligned I420 staging buffers (owned by encoder). */
  uint8_t *y_buf;
  uint8_t *u_buf;
  uint8_t *v_buf;
  int      y_stride;
  int      u_stride;
  int      v_stride;
  size_t   yuv_alloc;

  /* Staged BGRA/RGBA copy for full-range JFIF MJPEG slices/rects. */
  uint8_t *bgra_buf;
  int      bgra_stride;
  size_t   bgra_alloc;
  int      bgra_is_rgba;
  int      have_prev_i420;
  int      have_prev_bgra;

  /* Dirty-rect & per-16x16-MB change tracking for x264 & partial MJPEG. */
  uint32_t mb_cols;
  uint32_t mb_rows;
  uint32_t total_mbs;
  uint8_t *mb_changed;
  uint8_t *mb_info;
  size_t   mb_alloc;
  int      use_mb_info;
  int      last_is_3d;
  struct hbrdp_dirty_set last_dirty;

  /* x264 state */
  x264_t       *x264;
  x264_param_t  x264_param;
  x264_picture_t pic_in;
  int64_t       pts_counter;
  uint8_t      *h264_buf;
  size_t        h264_cap;

  /* Parallel libjpeg-turbo worker pool (caller = worker 0 + 3 helper threads). */
  tjhandle                tj_w[HBRDP_MJPEG_WORKERS];
  uint8_t                *mjpeg_buf;
  size_t                  mjpeg_cap;
  uint8_t                *job_buf[HBRDP_MJPEG_MAX_JOBS];
  size_t                  job_cap[HBRDP_MJPEG_MAX_JOBS];
  struct mjpeg_job        mjpeg_jobs[HBRDP_MJPEG_MAX_JOBS];
  struct mjpeg_worker_arg mjpeg_args[HBRDP_MJPEG_WORKERS - 1];
  pthread_t               mjpeg_thr[HBRDP_MJPEG_WORKERS - 1];
  int                     mjpeg_thr_started[HBRDP_MJPEG_WORKERS - 1];
  pthread_mutex_t         mjpeg_mu;
  pthread_cond_t          mjpeg_go_cv;
  pthread_cond_t          mjpeg_done_cv;
  int                     mjpeg_sync_inited;
  int                     mjpeg_stop;
  uint64_t                mjpeg_gen;
  int                     mjpeg_njobs;
  int                     mjpeg_busy_workers;
  atomic_int              mjpeg_next_job;
  atomic_int              mjpeg_remaining;

  /* Adaptive MJPEG quality rate control (caps full-motion bandwidth while
   * keeping crisp cfg.jpeg_quality on text, idle & small partial updates). */
  uint32_t                mjpeg_dyn_q;
  double                  mjpeg_ewma_mbps;
  uint64_t                mjpeg_last_us;
  int                     mjpeg_last_reduced;
};

static uint64_t enc_mono_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static inline uint8_t clamp_u8(int v) {
  if (v < 0) return 0;
  if (v > 255) return 255;
  return (uint8_t)v;
}

void hbrdp_bgra_to_i420_scalar(const uint8_t *bgra, int bgra_stride,
                               uint8_t *y, int y_stride,
                               uint8_t *u, int u_stride,
                               uint8_t *v, int v_stride,
                               int width, int height) {
  for (int row = 0; row < height; row += 2) {
    const uint8_t *s0 = bgra + (size_t)row * (size_t)bgra_stride;
    const uint8_t *s1 = s0 + bgra_stride;
    uint8_t *y0 = y + (size_t)row * (size_t)y_stride;
    uint8_t *y1 = y0 + y_stride;
    uint8_t *up = u + (size_t)(row >> 1) * (size_t)u_stride;
    uint8_t *vp = v + (size_t)(row >> 1) * (size_t)v_stride;

    for (int col = 0; col < width; col += 2) {
      const uint8_t *p00 = s0 + col * 4;
      const uint8_t *p01 = p00 + 4;
      const uint8_t *p10 = s1 + col * 4;
      const uint8_t *p11 = p10 + 4;

      int b00 = p00[0], g00 = p00[1], r00 = p00[2];
      int b01 = p01[0], g01 = p01[1], r01 = p01[2];
      int b10 = p10[0], g10 = p10[1], r10 = p10[2];
      int b11 = p11[0], g11 = p11[1], r11 = p11[2];

      y0[col]     = clamp_u8(((66 * r00 + 129 * g00 + 25 * b00 + 128) >> 8) + 16);
      y0[col + 1] = clamp_u8(((66 * r01 + 129 * g01 + 25 * b01 + 128) >> 8) + 16);
      y1[col]     = clamp_u8(((66 * r10 + 129 * g10 + 25 * b10 + 128) >> 8) + 16);
      y1[col + 1] = clamp_u8(((66 * r11 + 129 * g11 + 25 * b11 + 128) >> 8) + 16);

      int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;
      int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
      int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;

      up[col >> 1] = clamp_u8(((-38 * r_avg - 74 * g_avg + 112 * b_avg + 128) >> 8) + 128);
      vp[col >> 1] = clamp_u8(((112 * r_avg - 94 * g_avg - 18 * b_avg + 128) >> 8) + 128);
    }
  }
}

/* Compute 8 Y values from 8 BGRA pixels (32 bytes) using exact BT.601 weights. */
static inline __m128i avx2_bgra8_to_y8(__m256i px_bgra,
                                        __m256i coeff_bgra,
                                        __m256i c128,
                                        __m256i c16) {
  __m128i lo128 = _mm256_castsi256_si128(px_bgra);
  __m128i hi128 = _mm256_extracti128_si256(px_bgra, 1);

  /* Expand 4 pixels per __m256i into 16-bit integers: [B G R A B G R A ...] */
  __m256i p_lo = _mm256_cvtepu8_epi16(lo128);
  __m256i p_hi = _mm256_cvtepu8_epi16(hi128);

  /* [25*B + 129*G, 66*R + 0, ...] in 32-bit lanes (no overflow). */
  __m256i m_lo = _mm256_madd_epi16(p_lo, coeff_bgra);
  __m256i m_hi = _mm256_madd_epi16(p_hi, coeff_bgra);

  /* Horizontal sum of adjacent 32-bit pairs:
   * hadd(m_lo, m_hi) -> lane0=[y0, y1, y4, y5], lane1=[y2, y3, y6, y7] */
  __m256i sum = _mm256_hadd_epi32(m_lo, m_hi);
  sum = _mm256_add_epi32(sum, c128);
  sum = _mm256_srai_epi32(sum, 8);
  sum = _mm256_add_epi32(sum, c16);

  /* Pack 32->16 across [sum, zero] -> lane0=[y0,y1,y4,y5, 0,0,0,0],
   * lane1=[y2,y3,y6,y7, 0,0,0,0] */
  __m256i p16 = _mm256_packus_epi32(sum, _mm256_setzero_si256());
  p16 = _mm256_permute4x64_epi64(p16, 0xD8); /* [y0,y1,y4,y5, y2,y3,y6,y7] */
  __m128i y16 = _mm_shuffle_epi32(_mm256_castsi256_si128(p16), 0xD8); /* [y0..y7] */
  __m128i y8  = _mm_packus_epi16(y16, y16);
  return y8; /* lower 8 bytes hold y0..y7 */
}

__attribute__((target("avx2")))
static void rgbx_to_i420_rect_avx2(const uint8_t *src, int src_stride,
                                   uint8_t *y, int y_stride,
                                   uint8_t *u, int u_stride,
                                   uint8_t *v, int v_stride,
                                   int rx, int ry, int rw, int rh,
                                   int is_rgba,
                                   uint8_t *mb_changed, uint32_t mb_cols) {
  /* BGRA: [B,G,R,A], RGBA: [R,G,B,A] -> zero-cost coefficient swap. */
  const __m256i coeff_y = is_rgba
      ? _mm256_setr_epi16(66, 129, 25, 0, 66, 129, 25, 0,
                          66, 129, 25, 0, 66, 129, 25, 0)
      : _mm256_setr_epi16(25, 129, 66, 0, 25, 129, 66, 0,
                          25, 129, 66, 0, 25, 129, 66, 0);
  const __m256i coeff_u = is_rgba
      ? _mm256_setr_epi16(-38, -74, 112, 0, -38, -74, 112, 0,
                          -38, -74, 112, 0, -38, -74, 112, 0)
      : _mm256_setr_epi16(112, -74, -38, 0, 112, -74, -38, 0,
                          112, -74, -38, 0, 112, -74, -38, 0);
  const __m256i coeff_v = is_rgba
      ? _mm256_setr_epi16(112, -94, -18, 0, 112, -94, -18, 0,
                          112, -94, -18, 0, 112, -94, -18, 0)
      : _mm256_setr_epi16(-18, -94, 112, 0, -18, -94, 112, 0,
                          -18, -94, 112, 0, -18, -94, 112, 0);
  const __m256i c128 = _mm256_set1_epi32(128);
  const __m256i c16  = _mm256_set1_epi32(16);
  const __m256i c2   = _mm256_set1_epi16(2);

  int y_end = ry + rh;
  int x_end = rx + rw;

  for (int row = ry; row < y_end; row += 2) {
    const uint8_t *s0 = src + (size_t)row * (size_t)src_stride;
    const uint8_t *s1 = s0 + src_stride;
    uint8_t *y0 = y + (size_t)row * (size_t)y_stride;
    uint8_t *y1 = y0 + y_stride;
    uint8_t *up = u + (size_t)(row >> 1) * (size_t)u_stride;
    uint8_t *vp = v + (size_t)(row >> 1) * (size_t)v_stride;
    uint8_t *mb_row = mb_changed ? (mb_changed + (size_t)(row >> 4) * mb_cols) : NULL;

    int col = rx;
    for (; col + 8 <= x_end; col += 8) {
      __m256i r0_px = _mm256_loadu_si256((const __m256i *)(s0 + col * 4));
      __m256i r1_px = _mm256_loadu_si256((const __m256i *)(s1 + col * 4));

      __m128i y0_8 = avx2_bgra8_to_y8(r0_px, coeff_y, c128, c16);
      __m128i y1_8 = avx2_bgra8_to_y8(r1_px, coeff_y, c128, c16);

      __m128i r0_lo = _mm256_castsi256_si128(r0_px);
      __m128i r0_hi = _mm256_extracti128_si256(r0_px, 1);
      __m128i r1_lo = _mm256_castsi256_si128(r1_px);
      __m128i r1_hi = _mm256_extracti128_si256(r1_px, 1);

      __m256i sum_lo = _mm256_add_epi16(_mm256_cvtepu8_epi16(r0_lo),
                                        _mm256_cvtepu8_epi16(r1_lo));
      __m256i sum_hi = _mm256_add_epi16(_mm256_cvtepu8_epi16(r0_hi),
                                        _mm256_cvtepu8_epi16(r1_hi));

      __m256i sh_lo = _mm256_shuffle_epi32(sum_lo, 0x4E);
      __m256i sh_hi = _mm256_shuffle_epi32(sum_hi, 0x4E);
      __m256i s4_lo = _mm256_add_epi16(sum_lo, sh_lo);
      __m256i s4_hi = _mm256_add_epi16(sum_hi, sh_hi);

      __m256i c_02 = _mm256_unpacklo_epi64(s4_lo, s4_hi);
      __m256i c_blk = _mm256_permute4x64_epi64(c_02, 0xD8);
      __m256i avg = _mm256_srai_epi16(_mm256_add_epi16(c_blk, c2), 2);

      __m256i u32 = _mm256_madd_epi16(avg, coeff_u);
      __m256i v32 = _mm256_madd_epi16(avg, coeff_v);
      __m256i uv32 = _mm256_hadd_epi32(u32, v32);
      uv32 = _mm256_add_epi32(uv32, c128);
      uv32 = _mm256_srai_epi32(uv32, 8);
      uv32 = _mm256_add_epi32(uv32, c128);

      __m256i uv16 = _mm256_packus_epi32(uv32, _mm256_setzero_si256());
      uv16 = _mm256_permute4x64_epi64(uv16, 0xD8);
      __m128i uv16_lo = _mm_shuffle_epi32(_mm256_castsi256_si128(uv16), 0xD8);
      __m128i uv8 = _mm_packus_epi16(uv16_lo, uv16_lo);
      uint32_t u4 = (uint32_t)_mm_cvtsi128_si32(uv8);
      uint32_t v4 = (uint32_t)_mm_extract_epi32(uv8, 1);

      if (mb_row) {
        uint64_t new_y0 = (uint64_t)_mm_cvtsi128_si64(y0_8);
        uint64_t new_y1 = (uint64_t)_mm_cvtsi128_si64(y1_8);
        uint64_t old_y0, old_y1;
        uint32_t old_u4, old_v4;
        memcpy(&old_y0, y0 + col, 8);
        memcpy(&old_y1, y1 + col, 8);
        memcpy(&old_u4, up + (col >> 1), 4);
        memcpy(&old_v4, vp + (col >> 1), 4);
        uint64_t diff = (old_y0 ^ new_y0) | (old_y1 ^ new_y1) |
                        (uint64_t)(old_u4 ^ u4) | (uint64_t)(old_v4 ^ v4);
        if (diff == 0ull)
          continue;
        mb_row[col >> 4] = 1;
      }

      _mm_storel_epi64((__m128i *)(y0 + col), y0_8);
      _mm_storel_epi64((__m128i *)(y1 + col), y1_8);
      memcpy(up + (col >> 1), &u4, 4);
      memcpy(vp + (col >> 1), &v4, 4);
    }

    /* Scalar tail if rect width is not a multiple of 8. */
    for (; col < x_end; col += 2) {
      const uint8_t *p00 = s0 + col * 4;
      const uint8_t *p01 = p00 + 4;
      const uint8_t *p10 = s1 + col * 4;
      const uint8_t *p11 = p10 + 4;

      int c0_idx = is_rgba ? 2 : 0; /* B */
      int c2_idx = is_rgba ? 0 : 2; /* R */
      int b00 = p00[c0_idx], g00 = p00[1], r00 = p00[c2_idx];
      int b01 = p01[c0_idx], g01 = p01[1], r01 = p01[c2_idx];
      int b10 = p10[c0_idx], g10 = p10[1], r10 = p10[c2_idx];
      int b11 = p11[c0_idx], g11 = p11[1], r11 = p11[c2_idx];

      uint8_t ny00 = clamp_u8(((66 * r00 + 129 * g00 + 25 * b00 + 128) >> 8) + 16);
      uint8_t ny01 = clamp_u8(((66 * r01 + 129 * g01 + 25 * b01 + 128) >> 8) + 16);
      uint8_t ny10 = clamp_u8(((66 * r10 + 129 * g10 + 25 * b10 + 128) >> 8) + 16);
      uint8_t ny11 = clamp_u8(((66 * r11 + 129 * g11 + 25 * b11 + 128) >> 8) + 16);

      int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;
      int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
      int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;

      uint8_t nu = clamp_u8(((-38 * r_avg - 74 * g_avg + 112 * b_avg + 128) >> 8) + 128);
      uint8_t nv = clamp_u8(((112 * r_avg - 94 * g_avg - 18 * b_avg + 128) >> 8) + 128);

      if (mb_row) {
        if (y0[col] != ny00 || y0[col + 1] != ny01 ||
            y1[col] != ny10 || y1[col + 1] != ny11 ||
            up[col >> 1] != nu || vp[col >> 1] != nv) {
          mb_row[col >> 4] = 1;
        }
      }
      y0[col] = ny00;
      y0[col + 1] = ny01;
      y1[col] = ny10;
      y1[col + 1] = ny11;
      up[col >> 1] = nu;
      vp[col >> 1] = nv;
    }
  }
}

__attribute__((target("avx2")))
void hbrdp_bgra_to_i420_avx2(const uint8_t *bgra, int bgra_stride,
                             uint8_t *y, int y_stride,
                             uint8_t *u, int u_stride,
                             uint8_t *v, int v_stride,
                             int width, int height) {
  rgbx_to_i420_rect_avx2(bgra, bgra_stride, y, y_stride, u, u_stride,
                         v, v_stride, 0, 0, width, height, 0, NULL, 0);
}

__attribute__((target("avx2")))
void hbrdp_rgba_to_i420_avx2(const uint8_t *rgba, int rgba_stride,
                             uint8_t *y, int y_stride,
                             uint8_t *u, int u_stride,
                             uint8_t *v, int v_stride,
                             int width, int height) {
  rgbx_to_i420_rect_avx2(rgba, rgba_stride, y, y_stride, u, u_stride,
                         v, v_stride, 0, 0, width, height, 1, NULL, 0);
}

static int open_x264(struct hbrdp_encoder *enc) {
  if (enc->x264) {
    x264_encoder_close(enc->x264);
    enc->x264 = NULL;
  }

  x264_param_t *p = &enc->x264_param;
  if (x264_param_default_preset(p, "ultrafast", "zerolatency") != 0)
    return -1;

  p->i_width  = (int)enc->cfg.width;
  p->i_height = (int)enc->cfg.height;
  p->i_csp    = X264_CSP_I420;
  p->i_fps_num = enc->cfg.fps;
  p->i_fps_den = 1;
  p->i_timebase_num = 1;
  p->i_timebase_den = 1000000;
  p->b_vfr_input = 0;
  p->b_repeat_headers = 1;
  p->b_annexb = 1;
  p->i_keyint_max = (int)(enc->cfg.fps * 2);
  p->i_keyint_min = (int)enc->cfg.fps;
  p->b_intra_refresh = 0;
  p->i_threads = 4;
  p->b_sliced_threads = 1;
  p->i_lookahead_threads = 0;
  p->i_sync_lookahead = 0;
  p->i_bframe = 0;
  p->b_cabac = 0;
  p->analyse.b_mb_info = 1;
  p->i_log_level = X264_LOG_WARNING;

  int kbps = (int)(enc->cfg.bitrate_mbps * 1000);
  if (kbps < 1000) kbps = 1000;
  int vbv_buf = kbps / 20; /* ~50 ms window to prevent IDR spikes stalling TCP TX */
  if (vbv_buf < 500) vbv_buf = 500;
  if (vbv_buf > 1500) vbv_buf = 1500;
  p->rc.i_rc_method = X264_RC_ABR;
  p->rc.i_bitrate = kbps;
  p->rc.i_vbv_max_bitrate = kbps;
  p->rc.i_vbv_buffer_size = vbv_buf;
  p->rc.i_lookahead = 0;

  p->vui.i_colorprim = 5;  /* bt470bg */
  p->vui.i_transfer  = 6;  /* smpte170m */
  p->vui.i_colmatrix = 5;  /* smpte170m */
  p->vui.b_fullrange = 0;

  if (x264_param_apply_profile(p, "baseline") != 0)
    return -1;

  enc->x264 = x264_encoder_open(p);
  if (!enc->x264)
    return -1;

  x264_picture_init(&enc->pic_in);
  enc->pic_in.img.i_csp = X264_CSP_I420;
  enc->pic_in.img.i_plane = 3;
  enc->pic_in.img.i_stride[0] = enc->y_stride;
  enc->pic_in.img.i_stride[1] = enc->u_stride;
  enc->pic_in.img.i_stride[2] = enc->v_stride;
  enc->pic_in.img.plane[0] = enc->y_buf;
  enc->pic_in.img.plane[1] = enc->u_buf;
  enc->pic_in.img.plane[2] = enc->v_buf;
  enc->pts_counter = 0;
  return 0;
}

static int alloc_yuv_buffers(struct hbrdp_encoder *enc, uint32_t w, uint32_t h) {
  int ys = (int)((w + 63u) & ~63u);
  int uvs = (int)(((w / 2u) + 63u) & ~63u);
  size_t y_sz = (size_t)ys * (size_t)h;
  size_t u_sz = (size_t)uvs * (size_t)(h / 2u);
  size_t total = y_sz + u_sz * 2u + 64u;

  if (total > enc->yuv_alloc) {
    free(enc->y_buf);
    enc->y_buf = aligned_alloc(64, total);
    if (!enc->y_buf) {
      enc->yuv_alloc = 0;
      return -1;
    }
    enc->yuv_alloc = total;
  }
  enc->y_stride = ys;
  enc->u_stride = uvs;
  enc->v_stride = uvs;
  enc->u_buf = enc->y_buf + y_sz;
  enc->v_buf = enc->u_buf + u_sz;

  int bs = (int)(((w * 4u) + 63u) & ~63u);
  size_t b_sz = (size_t)bs * (size_t)h + 64u;
  if (b_sz > enc->bgra_alloc) {
    free(enc->bgra_buf);
    enc->bgra_buf = aligned_alloc(64, b_sz);
    if (!enc->bgra_buf) {
      enc->bgra_alloc = 0;
      return -1;
    }
    enc->bgra_alloc = b_sz;
  }
  enc->bgra_stride = bs;

  enc->mb_cols = (w + 15u) >> 4;
  enc->mb_rows = (h + 15u) >> 4;
  enc->total_mbs = enc->mb_cols * enc->mb_rows;
  size_t need_mb = (size_t)enc->total_mbs + 64u;
  if (need_mb > enc->mb_alloc) {
    free(enc->mb_changed);
    free(enc->mb_info);
    enc->mb_changed = calloc(1, need_mb);
    enc->mb_info = calloc(1, need_mb);
    if (!enc->mb_changed || !enc->mb_info) {
      free(enc->mb_changed);
      free(enc->mb_info);
      enc->mb_changed = NULL;
      enc->mb_info = NULL;
      enc->mb_alloc = 0;
      return -1;
    }
    enc->mb_alloc = need_mb;
  }
  enc->have_prev_i420 = 0;
  enc->have_prev_bgra = 0;
  enc->use_mb_info = 0;
  hbrdp_dirty_set_full(&enc->last_dirty, w, h);
  return 0;
}

static void mjpeg_execute_loop(struct hbrdp_encoder *enc, int wid, int njobs) {
  tjhandle tj = enc->tj_w[wid];
  for (;;) {
    int idx = atomic_fetch_add(&enc->mjpeg_next_job, 1);
    if (idx >= njobs)
      break;
    struct mjpeg_job *j = &enc->mjpeg_jobs[idx];
    unsigned char *dst = j->out_buf;
    unsigned long jpeg_sz = (unsigned long)j->out_cap;
    int rc = tjCompress2(tj, j->src_px, j->width, j->stride, j->height,
                         j->tjpf, &dst, &jpeg_sz, TJSAMP_420,
                         j->quality, TJFLAG_FASTDCT | TJFLAG_NOREALLOC);
    j->rc = rc;
    j->out_len = (rc == 0) ? (size_t)jpeg_sz : 0;
    atomic_fetch_sub(&enc->mjpeg_remaining, 1);
  }
}

static void *mjpeg_worker_fn(void *arg) {
  struct mjpeg_worker_arg *wa = (struct mjpeg_worker_arg *)arg;
  struct hbrdp_encoder *enc = wa->enc;
  int wid = wa->wid;
  uint64_t seen_gen = 0;

  for (;;) {
    pthread_mutex_lock(&enc->mjpeg_mu);
    while (!enc->mjpeg_stop && enc->mjpeg_gen == seen_gen)
      pthread_cond_wait(&enc->mjpeg_go_cv, &enc->mjpeg_mu);
    int stop = enc->mjpeg_stop;
    seen_gen = enc->mjpeg_gen;
    int njobs = enc->mjpeg_njobs;
    if (stop) {
      pthread_mutex_unlock(&enc->mjpeg_mu);
      break;
    }
    if (atomic_load(&enc->mjpeg_next_job) >= njobs) {
      pthread_mutex_unlock(&enc->mjpeg_mu);
      continue;
    }
    enc->mjpeg_busy_workers++;
    pthread_mutex_unlock(&enc->mjpeg_mu);

    mjpeg_execute_loop(enc, wid, njobs);

    pthread_mutex_lock(&enc->mjpeg_mu);
    enc->mjpeg_busy_workers--;
    if (enc->mjpeg_busy_workers == 0 && atomic_load(&enc->mjpeg_remaining) == 0)
      pthread_cond_signal(&enc->mjpeg_done_cv);
    pthread_mutex_unlock(&enc->mjpeg_mu);
  }
  return NULL;
}

static int mjpeg_ensure_job_buf(struct hbrdp_encoder *enc, int idx,
                                int width, int height) {
  unsigned long bound = tjBufSize(width, height, TJSAMP_420);
  size_t need = (bound > 0) ? (size_t)bound : ((size_t)width * (size_t)height * 2u + 65536u);
  if (need < 65536u) need = 65536u;
  if (need > enc->job_cap[idx]) {
    uint8_t *nb = realloc(enc->job_buf[idx], need);
    if (!nb) return -1;
    enc->job_buf[idx] = nb;
    enc->job_cap[idx] = need;
  }
  enc->mjpeg_jobs[idx].out_buf = enc->job_buf[idx];
  enc->mjpeg_jobs[idx].out_cap = enc->job_cap[idx];
  enc->mjpeg_jobs[idx].out_len = 0;
  enc->mjpeg_jobs[idx].rc = -1;
  return 0;
}

static int mjpeg_run_jobs(struct hbrdp_encoder *enc, int njobs) {
  if (njobs <= 0) return 0;
  if (njobs == 1 || !enc->mjpeg_sync_inited) {
    for (int i = 0; i < njobs; i++) {
      struct mjpeg_job *j = &enc->mjpeg_jobs[i];
      unsigned char *dst = j->out_buf;
      unsigned long jpeg_sz = (unsigned long)j->out_cap;
      int rc = tjCompress2(enc->tj_w[0], j->src_px, j->width, j->stride, j->height,
                           j->tjpf, &dst, &jpeg_sz, TJSAMP_420,
                           j->quality, TJFLAG_FASTDCT | TJFLAG_NOREALLOC);
      j->rc = rc;
      j->out_len = (rc == 0) ? (size_t)jpeg_sz : 0;
      if (rc != 0) return -1;
    }
    return 0;
  }

  pthread_mutex_lock(&enc->mjpeg_mu);
  enc->mjpeg_njobs = njobs;
  atomic_store(&enc->mjpeg_next_job, 0);
  atomic_store(&enc->mjpeg_remaining, njobs);
  enc->mjpeg_gen++;
  pthread_cond_broadcast(&enc->mjpeg_go_cv);
  pthread_mutex_unlock(&enc->mjpeg_mu);

  mjpeg_execute_loop(enc, 0, njobs);

  pthread_mutex_lock(&enc->mjpeg_mu);
  while (atomic_load(&enc->mjpeg_remaining) > 0 || enc->mjpeg_busy_workers > 0)
    pthread_cond_wait(&enc->mjpeg_done_cv, &enc->mjpeg_mu);
  enc->mjpeg_njobs = 0;
  pthread_mutex_unlock(&enc->mjpeg_mu);

  for (int i = 0; i < njobs; i++) {
    if (enc->mjpeg_jobs[i].rc != 0 || enc->mjpeg_jobs[i].out_len == 0)
      return -1;
  }
  return 0;
}

struct hbrdp_encoder *hbrdp_enc_create(const struct hbrdp_enc_cfg *cfg) {
  if (!cfg || cfg->width < 16 || cfg->height < 16 ||
      (cfg->width & 1u) || (cfg->height & 1u))
    return NULL;

  struct hbrdp_encoder *enc = calloc(1, sizeof(*enc));
  if (!enc) return NULL;
  enc->cfg = *cfg;
  if (enc->cfg.fps == 0) enc->cfg.fps = 90;
  if (enc->cfg.bitrate_mbps == 0) enc->cfg.bitrate_mbps = 20;
  if (enc->cfg.jpeg_quality == 0 || enc->cfg.jpeg_quality > 100)
    enc->cfg.jpeg_quality = 80;
  enc->mjpeg_dyn_q = enc->cfg.jpeg_quality;
  if (enc->cfg.mjpeg_slices == 0 || enc->cfg.mjpeg_slices > 16)
    enc->cfg.mjpeg_slices = 4;

  if (alloc_yuv_buffers(enc, enc->cfg.width, enc->cfg.height) != 0) {
    hbrdp_enc_destroy(enc);
    return NULL;
  }

  enc->h264_cap = 2 * 1024 * 1024;
  enc->h264_buf = malloc(enc->h264_cap);
  enc->mjpeg_cap = 4 * 1024 * 1024;
  enc->mjpeg_buf = malloc(enc->mjpeg_cap);
  if (!enc->h264_buf || !enc->mjpeg_buf) {
    hbrdp_enc_destroy(enc);
    return NULL;
  }

  if (open_x264(enc) != 0) {
    hbrdp_enc_destroy(enc);
    return NULL;
  }

  for (int i = 0; i < HBRDP_MJPEG_WORKERS; i++) {
    enc->tj_w[i] = tjInitCompress();
    if (!enc->tj_w[i]) {
      hbrdp_enc_destroy(enc);
      return NULL;
    }
  }

  pthread_mutex_init(&enc->mjpeg_mu, NULL);
  pthread_cond_init(&enc->mjpeg_go_cv, NULL);
  pthread_cond_init(&enc->mjpeg_done_cv, NULL);
  atomic_init(&enc->mjpeg_next_job, 0);
  atomic_init(&enc->mjpeg_remaining, 0);
  enc->mjpeg_sync_inited = 1;

  for (int i = 0; i < HBRDP_MJPEG_WORKERS - 1; i++) {
    enc->mjpeg_args[i].enc = enc;
    enc->mjpeg_args[i].wid = i + 1;
    if (pthread_create(&enc->mjpeg_thr[i], NULL, mjpeg_worker_fn,
                       &enc->mjpeg_args[i]) == 0) {
      enc->mjpeg_thr_started[i] = 1;
    }
  }
  return enc;
}

void hbrdp_enc_destroy(struct hbrdp_encoder *enc) {
  if (!enc) return;
  if (enc->mjpeg_sync_inited) {
    pthread_mutex_lock(&enc->mjpeg_mu);
    enc->mjpeg_stop = 1;
    pthread_cond_broadcast(&enc->mjpeg_go_cv);
    pthread_mutex_unlock(&enc->mjpeg_mu);
    for (int i = 0; i < HBRDP_MJPEG_WORKERS - 1; i++) {
      if (enc->mjpeg_thr_started[i])
        pthread_join(enc->mjpeg_thr[i], NULL);
    }
    pthread_cond_destroy(&enc->mjpeg_done_cv);
    pthread_cond_destroy(&enc->mjpeg_go_cv);
    pthread_mutex_destroy(&enc->mjpeg_mu);
  }
  if (enc->x264) x264_encoder_close(enc->x264);
  for (int i = 0; i < HBRDP_MJPEG_WORKERS; i++) {
    if (enc->tj_w[i]) tjDestroy(enc->tj_w[i]);
  }
  for (int i = 0; i < HBRDP_MJPEG_MAX_JOBS; i++)
    free(enc->job_buf[i]);
  free(enc->y_buf);
  free(enc->bgra_buf);
  free(enc->mb_changed);
  free(enc->mb_info);
  free(enc->h264_buf);
  free(enc->mjpeg_buf);
  free(enc);
}

int hbrdp_enc_reconfigure(struct hbrdp_encoder *enc, uint32_t width, uint32_t height,
                          uint32_t fps, uint32_t bitrate_mbps) {
  if (!enc || width < 16 || height < 16 || (width & 1u) || (height & 1u))
    return -1;
  if (fps == 0) fps = enc->cfg.fps;
  if (bitrate_mbps == 0) bitrate_mbps = enc->cfg.bitrate_mbps;

  int dims_changed = (width != enc->cfg.width || height != enc->cfg.height);
  if (!dims_changed && fps == enc->cfg.fps && bitrate_mbps == enc->cfg.bitrate_mbps) {
    return 0;
  }

  enc->cfg.width = width;
  enc->cfg.height = height;
  enc->cfg.fps = fps;
  enc->cfg.bitrate_mbps = bitrate_mbps;
  enc->mjpeg_dyn_q = enc->cfg.jpeg_quality;
  enc->mjpeg_ewma_mbps = 0.0;
  enc->mjpeg_last_us = 0;
  enc->mjpeg_last_reduced = 0;

  if (dims_changed) {
    if (alloc_yuv_buffers(enc, width, height) != 0)
      return -1;
  }
  return open_x264(enc);
}

__attribute__((target("avx2")))
static void copy_bgra_rect_diff_avx2(uint8_t *dst, int dst_stride,
                                     const uint8_t *src, int src_stride,
                                     uint32_t rx, uint32_t ry,
                                     uint32_t rw, uint32_t rh,
                                     uint8_t *mb_changed, uint32_t mb_cols,
                                     int do_diff) {
  size_t row_bytes = (size_t)rw * 4u;
  if (!do_diff) {
    if (rx == 0 && dst_stride == src_stride && (size_t)dst_stride == row_bytes) {
      memcpy(dst + (size_t)ry * (size_t)dst_stride,
             src + (size_t)ry * (size_t)src_stride,
             row_bytes * (size_t)rh);
      return;
    }
    for (uint32_t y = ry; y < ry + rh; y++) {
      memcpy(dst + (size_t)y * (size_t)dst_stride + (size_t)rx * 4u,
             src + (size_t)y * (size_t)src_stride + (size_t)rx * 4u,
             row_bytes);
    }
    return;
  }

  for (uint32_t y = ry; y < ry + rh; y++) {
    uint8_t *d = dst + (size_t)y * (size_t)dst_stride + (size_t)rx * 4u;
    const uint8_t *s = src + (size_t)y * (size_t)src_stride + (size_t)rx * 4u;
    uint8_t *mb_row = mb_changed ? (mb_changed + (size_t)(y >> 4) * mb_cols) : NULL;
    uint32_t x = 0;

    /* Leading partial MB if rx is not 16-pixel aligned. */
    uint32_t lead_off = rx & 15u;
    if (lead_off != 0u) {
      uint32_t chunk = 16u - lead_off;
      if (chunk > rw) chunk = rw;
      size_t cbytes = (size_t)chunk * 4u;
      if (memcmp(d, s, cbytes) != 0) {
        memcpy(d, s, cbytes);
        if (mb_row) mb_row[rx >> 4] = 1;
      }
      x += chunk;
    }

    /* Main AVX2 loop: 16 pixels (64 bytes = 1 cache line = 1 MB col) per step.
     * Unchanged cache lines perform zero stores (no writeback/RFO traffic). */
    while (x + 16u <= rw) {
      size_t off = (size_t)x * 4u;
      __m256i s0 = _mm256_loadu_si256((const __m256i *)(s + off));
      __m256i s1 = _mm256_loadu_si256((const __m256i *)(s + off + 32));
      __m256i d0 = _mm256_loadu_si256((const __m256i *)(d + off));
      __m256i d1 = _mm256_loadu_si256((const __m256i *)(d + off + 32));
      __m256i diff = _mm256_or_si256(_mm256_xor_si256(s0, d0),
                                     _mm256_xor_si256(s1, d1));
      if (!_mm256_testz_si256(diff, diff)) {
        _mm256_storeu_si256((__m256i *)(d + off), s0);
        _mm256_storeu_si256((__m256i *)(d + off + 32), s1);
        if (mb_row) mb_row[(rx + x) >> 4] = 1;
      }
      x += 16u;
    }

    /* Trailing < 16 pixels (when width is not a multiple of 16). */
    if (x < rw) {
      size_t off = (size_t)x * 4u;
      size_t cbytes = (size_t)(rw - x) * 4u;
      if (memcmp(d + off, s + off, cbytes) != 0) {
        memcpy(d + off, s + off, cbytes);
        if (mb_row) mb_row[(rx + x) >> 4] = 1;
      }
    }
  }
}

int hbrdp_enc_has_bgra(const struct hbrdp_encoder *enc) {
  return enc ? enc->have_prev_bgra : 0;
}

int hbrdp_enc_load_dirty(struct hbrdp_encoder *enc, const uint8_t *pixels,
                         int stride, uint32_t width, uint32_t height,
                         int is_rgba, int is_3d,
                         const struct hbrdp_dirty_set *dirty,
                         int need_i420, int need_bgra,
                         struct hbrdp_load_result *res_out) {
  if (!enc || !pixels) return -1;
  if (width != enc->cfg.width || height != enc->cfg.height) {
    if (hbrdp_enc_reconfigure(enc, width, height, enc->cfg.fps,
                              enc->cfg.bitrate_mbps) != 0)
      return -1;
  }

  struct hbrdp_load_result res;
  memset(&res, 0, sizeof(res));
  res.total_mbs = enc->total_mbs;

  struct hbrdp_dirty_set norm;
  if (dirty && !dirty->is_full && dirty->count > 0 && !is_3d) {
    norm = *dirty;
    hbrdp_dirty_normalize(&norm, width, height, 16u, 75u);
  } else {
    hbrdp_dirty_set_full(&norm, width, height);
  }

  /* Warm 2D frames can always run AVX2 pixel diff even when the compositor
   * reported a full-window damage rect (e.g. Chrome DRI3 PresentPixmap). */
  int can_diff_i420 = (enc->have_prev_i420 && !is_3d);
  int can_diff_bgra = (enc->have_prev_bgra && !is_3d &&
                       enc->bgra_is_rgba == (is_rgba ? 1 : 0));

  enc->last_is_3d = is_3d ? 1 : 0;

  if (is_3d || (need_i420 && !can_diff_i420) ||
      (need_bgra && !need_i420 && !can_diff_bgra)) {
    /* Fast full-frame path: zero diff overhead on 3D or cold baseline frame. */
    if (need_i420) {
      rgbx_to_i420_rect_avx2(pixels, stride,
                             enc->y_buf, enc->y_stride,
                             enc->u_buf, enc->u_stride,
                             enc->v_buf, enc->v_stride,
                             0, 0, (int)width, (int)height,
                             is_rgba, NULL, 0);
      enc->have_prev_i420 = 1;
      res.csc_pixels = (uint64_t)width * (uint64_t)height;
    }
    if (need_bgra) {
      copy_bgra_rect_diff_avx2(enc->bgra_buf, enc->bgra_stride,
                               pixels, stride, 0, 0, width, height,
                               NULL, 0, 0);
      enc->bgra_is_rgba = is_rgba ? 1 : 0;
      enc->have_prev_bgra = 1;
    }
    enc->use_mb_info = 0;
    hbrdp_dirty_set_full(&enc->last_dirty, width, height);
    res.any_changed = 1;
    res.used_partial = 0;
    res.dirty_mbs = enc->total_mbs;
    if (res_out) *res_out = res;
    return 0;
  }

  /* Warm 2D desktop path with inline AVX2 pixel diff (both partial & full damage). */
  memset(enc->mb_changed, 0, enc->total_mbs);
  int input_was_full = norm.is_full ? 1 : 0;
  int seeded_bgra = 0;

  if (input_was_full) {
    /* Chrome/DRI3 full-window damage: diff entire frame in AVX2 to recover
     * exact changed macroblocks, idle skips, and surgical partial MJPEG rects. */
    if (need_bgra && can_diff_bgra) {
      copy_bgra_rect_diff_avx2(enc->bgra_buf, enc->bgra_stride,
                               pixels, stride, 0, 0, width, height,
                               enc->mb_changed, enc->mb_cols, 1);
      uint32_t dirty_mbs = hbrdp_dirty_build_mb_info(enc->mb_info, enc->mb_changed,
                                                     enc->total_mbs);
      if (dirty_mbs == 0) {
        norm.count = 0;
        norm.is_full = 0;
        enc->last_dirty = norm;
        enc->use_mb_info = 0;
        res.any_changed = 0;
        res.used_partial = 1;
        res.dirty_mbs = 0;
        if (res_out) *res_out = res;
        return 0;
      }
      hbrdp_dirty_from_mb_mask(&norm, enc->mb_changed, enc->mb_cols, enc->mb_rows,
                               width, height, 65u);
      if (need_i420) {
        if (norm.is_full) {
          rgbx_to_i420_rect_avx2(pixels, stride,
                                 enc->y_buf, enc->y_stride,
                                 enc->u_buf, enc->u_stride,
                                 enc->v_buf, enc->v_stride,
                                 0, 0, (int)width, (int)height,
                                 is_rgba, NULL, 0);
          res.csc_pixels = (uint64_t)width * (uint64_t)height;
        } else {
          for (uint32_t i = 0; i < norm.count; i++) {
            const struct hbrdp_dirty_rect *r = &norm.rects[i];
            rgbx_to_i420_rect_avx2(pixels, stride,
                                   enc->y_buf, enc->y_stride,
                                   enc->u_buf, enc->u_stride,
                                   enc->v_buf, enc->v_stride,
                                   r->x, r->y, r->w, r->h,
                                   is_rgba, NULL, 0);
            res.csc_pixels += (uint64_t)r->w * (uint64_t)r->h;
          }
        }
      }
      enc->last_dirty = norm;
      enc->use_mb_info = (dirty_mbs > 0 && dirty_mbs * 100u < enc->total_mbs * 60u) ? 1 : 0;
      res.any_changed = 1;
      res.used_partial = norm.is_full ? 0 : 1;
      res.dirty_mbs = dirty_mbs;
      if (res_out) *res_out = res;
      return 0;
    }

    /* H.264-only (or first frame after live switch to MJPEG): diff in I420. */
    if (need_i420) {
      rgbx_to_i420_rect_avx2(pixels, stride,
                             enc->y_buf, enc->y_stride,
                             enc->u_buf, enc->u_stride,
                             enc->v_buf, enc->v_stride,
                             0, 0, (int)width, (int)height,
                             is_rgba, enc->mb_changed, enc->mb_cols);
      res.csc_pixels = (uint64_t)width * (uint64_t)height;
    }
    if (need_bgra && !can_diff_bgra) {
      copy_bgra_rect_diff_avx2(enc->bgra_buf, enc->bgra_stride,
                               pixels, stride, 0, 0, width, height,
                               NULL, 0, 0);
      enc->bgra_is_rgba = is_rgba ? 1 : 0;
      enc->have_prev_bgra = 1;
      seeded_bgra = 1;
    }
  } else {
    /* Kernel/compositor supplied surgical partial rects. */
    if (need_i420) {
      for (uint32_t i = 0; i < norm.count; i++) {
        const struct hbrdp_dirty_rect *r = &norm.rects[i];
        rgbx_to_i420_rect_avx2(pixels, stride,
                               enc->y_buf, enc->y_stride,
                               enc->u_buf, enc->u_stride,
                               enc->v_buf, enc->v_stride,
                               r->x, r->y, r->w, r->h,
                               is_rgba, enc->mb_changed, enc->mb_cols);
        res.csc_pixels += (uint64_t)r->w * (uint64_t)r->h;
      }
    }

    if (need_bgra) {
      if (!can_diff_bgra) {
        /* Codec switched to MJPEG on live session: seed full BGRA buffer once. */
        copy_bgra_rect_diff_avx2(enc->bgra_buf, enc->bgra_stride,
                                 pixels, stride, 0, 0, width, height,
                                 NULL, 0, 0);
        enc->bgra_is_rgba = is_rgba ? 1 : 0;
        enc->have_prev_bgra = 1;
        hbrdp_dirty_set_full(&norm, width, height);
        seeded_bgra = 1;
      } else {
        for (uint32_t i = 0; i < norm.count; i++) {
          const struct hbrdp_dirty_rect *r = &norm.rects[i];
          copy_bgra_rect_diff_avx2(enc->bgra_buf, enc->bgra_stride,
                                   pixels, stride, r->x, r->y, r->w, r->h,
                                   need_i420 ? NULL : enc->mb_changed,
                                   enc->mb_cols, 1);
        }
      }
    }
  }

  uint32_t dirty_mbs = hbrdp_dirty_build_mb_info(enc->mb_info, enc->mb_changed,
                                                 enc->total_mbs);
  if (input_was_full) {
    if (seeded_bgra) {
      hbrdp_dirty_set_full(&norm, width, height);
    } else if (dirty_mbs == 0) {
      norm.count = 0;
      norm.is_full = 0;
    } else {
      hbrdp_dirty_from_mb_mask(&norm, enc->mb_changed, enc->mb_cols, enc->mb_rows,
                               width, height, 65u);
    }
  } else if (!norm.is_full) {
    hbrdp_dirty_filter_by_mb(&norm, enc->mb_changed, enc->mb_cols, enc->mb_rows,
                             width, height);
  }
  enc->last_dirty = norm;
  enc->use_mb_info = (dirty_mbs > 0 && dirty_mbs * 100u < enc->total_mbs * 60u) ? 1 : 0;

  res.any_changed = (dirty_mbs > 0 || seeded_bgra) ? 1 : 0;
  res.used_partial = (!norm.is_full) ? 1 : 0;
  res.dirty_mbs = dirty_mbs;
  if (res_out) *res_out = res;
  return 0;
}

int hbrdp_enc_load_bgra(struct hbrdp_encoder *enc, const uint8_t *bgra,
                        int bgra_stride, uint32_t width, uint32_t height,
                        int need_i420, int need_bgra) {
  return hbrdp_enc_load_dirty(enc, bgra, bgra_stride, width, height,
                              0, 1, NULL, need_i420, need_bgra, NULL);
}

int hbrdp_enc_encode_h264(struct hbrdp_encoder *enc, uint64_t pts_us,
                          int force_keyframe, struct hbrdp_enc_out *out) {
  (void)pts_us;
  if (!enc || !enc->x264 || !out) return -1;

  enc->pic_in.i_pts = enc->pts_counter++;
  enc->pic_in.i_type = force_keyframe ? X264_TYPE_IDR : X264_TYPE_AUTO;
  if (!force_keyframe && enc->use_mb_info && enc->mb_info && !enc->last_is_3d) {
    enc->pic_in.prop.mb_info = enc->mb_info;
    enc->pic_in.prop.mb_info_free = NULL;
  } else {
    enc->pic_in.prop.mb_info = NULL;
    enc->pic_in.prop.mb_info_free = NULL;
  }

  x264_nal_t *nals = NULL;
  int i_nals = 0;
  x264_picture_t pic_out;
  int frame_size = x264_encoder_encode(enc->x264, &nals, &i_nals,
                                       &enc->pic_in, &pic_out);
  if (frame_size < 0)
    return -1;

  size_t total = 0;
  for (int i = 0; i < i_nals; i++)
    total += (size_t)nals[i].i_payload;

  if (total > enc->h264_cap) {
    uint8_t *nb = realloc(enc->h264_buf, total);
    if (!nb) return -1;
    enc->h264_buf = nb;
    enc->h264_cap = total;
  }

  size_t off = 0;
  for (int i = 0; i < i_nals; i++) {
    memcpy(enc->h264_buf + off, nals[i].p_payload, (size_t)nals[i].i_payload);
    off += (size_t)nals[i].i_payload;
  }

  out->data = enc->h264_buf;
  out->len = off;
  out->is_keyframe = pic_out.b_keyframe ? 1 : 0;
  return 0;
}

uint32_t hbrdp_enc_mjpeg_quality(const struct hbrdp_encoder *enc) {
  return enc ? enc->mjpeg_dyn_q : 80u;
}

int hbrdp_enc_mjpeg_needs_sharp_refresh(const struct hbrdp_encoder *enc,
                                        uint64_t now_us) {
  if (!enc || !enc->mjpeg_last_reduced || enc->mjpeg_last_us == 0)
    return 0;
  return (now_us >= enc->mjpeg_last_us + 150000ull) ? 1 : 0;
}

void hbrdp_enc_mjpeg_reset_quality(struct hbrdp_encoder *enc) {
  if (!enc) return;
  enc->mjpeg_dyn_q = enc->cfg.jpeg_quality;
  enc->mjpeg_ewma_mbps = 0.0;
  enc->mjpeg_last_us = 0;
  enc->mjpeg_last_reduced = 0;
}

static uint32_t mjpeg_pick_quality(struct hbrdp_encoder *enc, int is_partial,
                                   uint64_t now_us) {
  uint32_t base_q = enc->cfg.jpeg_quality;
  if (enc->mjpeg_last_us == 0 ||
      (now_us > enc->mjpeg_last_us && (now_us - enc->mjpeg_last_us) >= 250000ull)) {
    enc->mjpeg_dyn_q = base_q;
    enc->mjpeg_ewma_mbps = 0.0;
    enc->mjpeg_last_reduced = 0;
    return base_q;
  }
  if (is_partial && !enc->last_dirty.is_full && enc->last_dirty.count > 0) {
    uint64_t dirty_px = 0;
    for (uint32_t i = 0; i < enc->last_dirty.count; i++) {
      dirty_px += (uint64_t)enc->last_dirty.rects[i].w *
                  (uint64_t)enc->last_dirty.rects[i].h;
    }
    uint64_t total_px = (uint64_t)enc->cfg.width * (uint64_t)enc->cfg.height;
    /* Keep crisp full jpeg_quality on small/medium UI updates (<25% area). */
    if (total_px > 0 && dirty_px * 100ull < total_px * 25ull)
      return base_q;
  }
  return enc->mjpeg_dyn_q;
}

static void mjpeg_update_rate_ctrl(struct hbrdp_encoder *enc, size_t frame_bytes,
                                   uint32_t used_q, uint64_t now_us) {
  if (enc->mjpeg_last_us > 0 && now_us > enc->mjpeg_last_us) {
    uint64_t dt_us = now_us - enc->mjpeg_last_us;
    if (dt_us < 10000ull) dt_us = 10000ull;
    if (dt_us > 500000ull) dt_us = 500000ull;
    double inst_mbps = ((double)frame_bytes * 8.0) / (double)dt_us;
    if (enc->mjpeg_ewma_mbps <= 0.0)
      enc->mjpeg_ewma_mbps = inst_mbps;
    else
      enc->mjpeg_ewma_mbps = 0.75 * enc->mjpeg_ewma_mbps + 0.25 * inst_mbps;

    /* Target ~1.25x negotiated max_bitrate_mbps (25..31 Mbps @ 20..25 Mbps cfg)
     * during sustained full-screen motion, slashing 115 Mbps spikes ~3x while
     * keeping floor >= Q35 for clean motion. */
    double target_mbps = (double)(enc->cfg.bitrate_mbps ? enc->cfg.bitrate_mbps : 25u) * 1.25;
    uint32_t q_min = (enc->cfg.jpeg_quality > 35u) ? 35u : enc->cfg.jpeg_quality;
    if (enc->mjpeg_ewma_mbps > target_mbps * 1.15) {
      uint32_t step = (enc->mjpeg_ewma_mbps > target_mbps * 2.0) ? 10u :
                      ((enc->mjpeg_ewma_mbps > target_mbps * 1.45) ? 6u : 3u);
      enc->mjpeg_dyn_q = (enc->mjpeg_dyn_q > q_min + step)
                             ? (enc->mjpeg_dyn_q - step)
                             : q_min;
    } else if (enc->mjpeg_ewma_mbps < target_mbps * 0.80 &&
               enc->mjpeg_dyn_q < enc->cfg.jpeg_quality) {
      enc->mjpeg_dyn_q += 2u;
      if (enc->mjpeg_dyn_q > enc->cfg.jpeg_quality)
        enc->mjpeg_dyn_q = enc->cfg.jpeg_quality;
    }
  }
  enc->mjpeg_last_us = now_us;
  enc->mjpeg_last_reduced = (used_q < enc->cfg.jpeg_quality) ? 1 : 0;
}

int hbrdp_enc_encode_mjpeg(struct hbrdp_encoder *enc, struct hbrdp_enc_out *out) {
  if (!enc || !enc->tj_w[0] || !out) return -1;

  uint64_t now_us = enc_mono_us();
  uint32_t q_use = mjpeg_pick_quality(enc, 0, now_us);

  uint32_t w = enc->cfg.width;
  uint32_t h = enc->cfg.height;
  uint32_t slices = enc->cfg.mjpeg_slices;
  if (slices < 1) slices = 1;
  if (slices > HBRDP_MJPEG_MAX_JOBS) slices = HBRDP_MJPEG_MAX_JOBS;

  int tjpf = enc->bgra_is_rgba ? TJPF_RGBA : TJPF_BGRA;

  /* Align slice height to 16px MCU boundary so I420 chroma plane offsets align cleanly. */
  uint32_t slice_h = (((h + slices - 1u) / slices) + 15u) & ~15u;
  if (slice_h < 16) slice_h = 16;
  uint32_t actual_slices = (h + slice_h - 1u) / slice_h;
  if (actual_slices > HBRDP_MJPEG_MAX_JOBS) actual_slices = HBRDP_MJPEG_MAX_JOBS;

  for (uint32_t s = 0; s < actual_slices; s++) {
    uint32_t y_off = s * slice_h;
    uint32_t cur_h = h - y_off;
    if (cur_h > slice_h) cur_h = slice_h;

    if (mjpeg_ensure_job_buf(enc, (int)s, (int)w, (int)cur_h) != 0)
      return -1;
    struct mjpeg_job *j = &enc->mjpeg_jobs[s];
    j->src_px  = enc->bgra_buf + (size_t)y_off * (size_t)enc->bgra_stride;
    j->width   = (int)w;
    j->stride  = enc->bgra_stride;
    j->height  = (int)cur_h;
    j->tjpf    = tjpf;
    j->quality = (int)q_use;
    j->x       = 0;
    j->y       = (uint16_t)y_off;
  }

  if (mjpeg_run_jobs(enc, (int)actual_slices) != 0)
    return -1;

  size_t hdr_bytes = sizeof(struct hbrdp_mjpeg_slices_hdr) +
                     actual_slices * sizeof(uint32_t);
  size_t total_len = hdr_bytes;
  uint32_t slice_lens[HBRDP_MJPEG_MAX_JOBS];
  memset(slice_lens, 0, sizeof(slice_lens));

  for (uint32_t s = 0; s < actual_slices; s++) {
    slice_lens[s] = (uint32_t)enc->mjpeg_jobs[s].out_len;
    total_len += enc->mjpeg_jobs[s].out_len;
  }

  if (total_len > enc->mjpeg_cap) {
    size_t ncap = total_len * 2u;
    uint8_t *nb = realloc(enc->mjpeg_buf, ncap);
    if (!nb) return -1;
    enc->mjpeg_buf = nb;
    enc->mjpeg_cap = ncap;
  }

  struct hbrdp_mjpeg_slices_hdr hdr;
  hdr.num_slices = (uint16_t)actual_slices;
  hdr.slice_h = (uint16_t)slice_h;
  memcpy(enc->mjpeg_buf, &hdr, sizeof(hdr));
  memcpy(enc->mjpeg_buf + sizeof(hdr), slice_lens,
         actual_slices * sizeof(uint32_t));

  size_t data_off = hdr_bytes;
  for (uint32_t s = 0; s < actual_slices; s++) {
    size_t slen = enc->mjpeg_jobs[s].out_len;
    memcpy(enc->mjpeg_buf + data_off, enc->mjpeg_jobs[s].out_buf, slen);
    data_off += slen;
  }

  mjpeg_update_rate_ctrl(enc, data_off, q_use, now_us);

  out->data = enc->mjpeg_buf;
  out->len = data_off;
  out->is_keyframe = 1;
  return 0;
}

int hbrdp_enc_encode_mjpeg_dirty(struct hbrdp_encoder *enc, int allow_partial,
                                 struct hbrdp_enc_out *out,
                                 int *out_is_partial) {
  if (out_is_partial) *out_is_partial = 0;
  if (!enc || !enc->tj_w[0] || !out) return -1;

  if (!allow_partial || enc->last_dirty.is_full ||
      enc->last_dirty.count == 0 || enc->last_is_3d) {
    return hbrdp_enc_encode_mjpeg(enc, out);
  }

  uint32_t n = enc->last_dirty.count;
  if (n > HBRDP_DIRTY_MAX_RECTS)
    return hbrdp_enc_encode_mjpeg(enc, out);

  uint64_t now_us = enc_mono_us();
  uint32_t q_use = mjpeg_pick_quality(enc, 1, now_us);

  int tjpf = enc->bgra_is_rgba ? TJPF_RGBA : TJPF_BGRA;
  int extra_slots = HBRDP_MJPEG_MAX_JOBS - (int)n;
  int njobs = 0;

  for (uint32_t i = 0; i < n; i++) {
    const struct hbrdp_dirty_rect *r = &enc->last_dirty.rects[i];
    if (r->w == 0 || r->h == 0) continue;

    /* Split tall, large partial rects into 16px-aligned horizontal strips so
     * single-region Chrome repaints fan out across all 4 libjpeg-turbo workers. */
    uint32_t want = 1u;
    uint64_t area = (uint64_t)r->w * (uint64_t)r->h;
    if (extra_slots > 0 && r->h >= 128u && area >= 131072ull) {
      want = (r->h >= 256u && area >= 262144ull) ? 4u : 2u;
      uint32_t max_by_h = r->h / 64u;
      if (want > max_by_h) want = max_by_h;
      if (want > (uint32_t)extra_slots + 1u) want = (uint32_t)extra_slots + 1u;
      if (want < 1u) want = 1u;
    }

    if (want <= 1u) {
      if (njobs >= HBRDP_MJPEG_MAX_JOBS) break;
      if (mjpeg_ensure_job_buf(enc, njobs, (int)r->w, (int)r->h) != 0)
        return -1;
      struct mjpeg_job *j = &enc->mjpeg_jobs[njobs++];
      j->src_px  = enc->bgra_buf + (size_t)r->y * (size_t)enc->bgra_stride + (size_t)r->x * 4u;
      j->width   = (int)r->w;
      j->stride  = enc->bgra_stride;
      j->height  = (int)r->h;
      j->tjpf    = tjpf;
      j->quality = (int)q_use;
      j->x       = r->x;
      j->y       = r->y;
    } else {
      uint32_t sh = (((r->h + want - 1u) / want) + 15u) & ~15u;
      if (sh < 16u) sh = 16u;
      int emitted = 0;
      for (uint32_t y_rel = 0; y_rel < r->h && njobs < HBRDP_MJPEG_MAX_JOBS; y_rel += sh) {
        uint32_t cur_h = r->h - y_rel;
        if (cur_h > sh) cur_h = sh;
        if (mjpeg_ensure_job_buf(enc, njobs, (int)r->w, (int)cur_h) != 0)
          return -1;
        struct mjpeg_job *j = &enc->mjpeg_jobs[njobs++];
        j->src_px  = enc->bgra_buf + (size_t)(r->y + y_rel) * (size_t)enc->bgra_stride +
                     (size_t)r->x * 4u;
        j->width   = (int)r->w;
        j->stride  = enc->bgra_stride;
        j->height  = (int)cur_h;
        j->tjpf    = tjpf;
        j->quality = (int)q_use;
        j->x       = r->x;
        j->y       = (uint16_t)(r->y + y_rel);
        emitted++;
      }
      if (emitted > 1) extra_slots -= (emitted - 1);
    }
  }

  if (njobs <= 0)
    return hbrdp_enc_encode_mjpeg(enc, out);

  if (mjpeg_run_jobs(enc, njobs) != 0)
    return -1;

  size_t hdr_bytes = sizeof(struct hbrdp_mjpeg_rects_hdr) +
                     (size_t)njobs * sizeof(struct hbrdp_mjpeg_rect_entry);
  size_t total_len = hdr_bytes;
  struct hbrdp_mjpeg_rect_entry entries[HBRDP_MJPEG_MAX_JOBS];
  memset(entries, 0, sizeof(entries));

  for (int i = 0; i < njobs; i++) {
    entries[i].x        = enc->mjpeg_jobs[i].x;
    entries[i].y        = enc->mjpeg_jobs[i].y;
    entries[i].w        = (uint16_t)enc->mjpeg_jobs[i].width;
    entries[i].h        = (uint16_t)enc->mjpeg_jobs[i].height;
    entries[i].jpeg_len = (uint32_t)enc->mjpeg_jobs[i].out_len;
    total_len += enc->mjpeg_jobs[i].out_len;
  }

  if (total_len > enc->mjpeg_cap) {
    size_t ncap = total_len * 2u;
    uint8_t *nb = realloc(enc->mjpeg_buf, ncap);
    if (!nb) return -1;
    enc->mjpeg_buf = nb;
    enc->mjpeg_cap = ncap;
  }

  struct hbrdp_mjpeg_rects_hdr hdr = {
    .num_rects = (uint16_t)njobs,
    .reserved = 0,
  };
  memcpy(enc->mjpeg_buf, &hdr, sizeof(hdr));
  memcpy(enc->mjpeg_buf + sizeof(hdr), entries,
         (size_t)njobs * sizeof(struct hbrdp_mjpeg_rect_entry));

  size_t data_off = hdr_bytes;
  for (int i = 0; i < njobs; i++) {
    size_t slen = enc->mjpeg_jobs[i].out_len;
    memcpy(enc->mjpeg_buf + data_off, enc->mjpeg_jobs[i].out_buf, slen);
    data_off += slen;
  }

  mjpeg_update_rate_ctrl(enc, data_off, q_use, now_us);

  out->data = enc->mjpeg_buf;
  out->len = data_off;
  out->is_keyframe = 0;
  if (out_is_partial) *out_is_partial = 1;
  return 0;
}
