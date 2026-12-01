/* src/user/hbrdp/audio.c — /dev/hbrdp audio capture, libopus low-delay encoding,
 * S16LE PCM fallback, and --mock-audio tone generator.
 */
#define _GNU_SOURCE
#include "audio.h"
#include "hbrdp_dev.h"
#include "http_ws.h"
#include "proto.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#ifdef HBRDP_HAVE_OPUS
#include <opus/opus.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define AUDIO_MAX_OPUS_PKT   1500
#define AUDIO_READ_BUF_BYTES 7680 /* 40 ms @ 48 kHz stereo S16LE */
#define AUDIO_ACC_CAP_FRAMES (HBRDP_AUDIO_FRAME_SAMPLES * 16u)

struct hbrdp_audio_enc {
#ifdef HBRDP_HAVE_OPUS
  OpusEncoder *opus;
#else
  int dummy;
#endif
  uint32_t bitrate_kbps;
};

struct hbrdp_audio_ctx {
  struct hbrdp_audio_cfg cfg;
  atomic_int             stopping;
  pthread_t              thr;
  int                    thr_started;
};

static uint64_t audio_now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

int hbrdp_audio_has_opus(void) {
#ifdef HBRDP_HAVE_OPUS
  return 1;
#else
  return 0;
#endif
}

struct hbrdp_audio_enc *hbrdp_audio_enc_create(uint32_t bitrate_kbps) {
  if (bitrate_kbps < 32u) bitrate_kbps = 32u;
  if (bitrate_kbps > 256u) bitrate_kbps = 256u;

  struct hbrdp_audio_enc *enc = calloc(1, sizeof(*enc));
  if (!enc) return NULL;
  enc->bitrate_kbps = bitrate_kbps;

#ifdef HBRDP_HAVE_OPUS
  int err = 0;
  enc->opus = opus_encoder_create((opus_int32)HBRDP_AUDIO_OUT_RATE,
                                  (int)HBRDP_AUDIO_OUT_CHANNELS,
                                  OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
  if (err != OPUS_OK || !enc->opus) {
    fprintf(stderr, "[hbrdpd:audio] opus_encoder_create failed: %d\n", err);
    free(enc);
    return NULL;
  }
  (void)opus_encoder_ctl(enc->opus, OPUS_SET_BITRATE((opus_int32)(bitrate_kbps * 1000u)));
  (void)opus_encoder_ctl(enc->opus, OPUS_SET_VBR(1));
  (void)opus_encoder_ctl(enc->opus, OPUS_SET_COMPLEXITY(5));
  (void)opus_encoder_ctl(enc->opus, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
#endif
  return enc;
}

void hbrdp_audio_enc_destroy(struct hbrdp_audio_enc *enc) {
  if (!enc) return;
#ifdef HBRDP_HAVE_OPUS
  if (enc->opus)
    opus_encoder_destroy(enc->opus);
#endif
  free(enc);
}

void hbrdp_audio_enc_reset(struct hbrdp_audio_enc *enc) {
  if (!enc) return;
#ifdef HBRDP_HAVE_OPUS
  if (enc->opus)
    (void)opus_encoder_ctl(enc->opus, OPUS_RESET_STATE);
#endif
}

int hbrdp_audio_enc_opus(struct hbrdp_audio_enc *enc,
                         const int16_t *pcm48_stereo, int frame_samples,
                         uint8_t *out, int out_cap) {
#ifdef HBRDP_HAVE_OPUS
  if (!enc || !enc->opus || !pcm48_stereo || !out || out_cap <= 0 || frame_samples <= 0)
    return -1;
  opus_int32 n = opus_encode(enc->opus, pcm48_stereo, frame_samples, out, out_cap);
  return n > 0 ? (int)n : -1;
#else
  (void)enc; (void)pcm48_stereo; (void)frame_samples; (void)out; (void)out_cap;
  return -1;
#endif
}

int hbrdp_audio_resample_s16(const int16_t *in, int in_frames,
                             uint32_t in_rate, int in_ch,
                             int16_t *out, int out_cap_frames,
                             uint32_t out_rate) {
  if (!in || !out || in_frames <= 0 || out_cap_frames <= 0 ||
      in_rate == 0 || out_rate == 0 || in_ch <= 0)
    return 0;

  if (in_rate == out_rate && in_ch == 2) {
    int n = in_frames < out_cap_frames ? in_frames : out_cap_frames;
    memcpy(out, in, (size_t)n * 2u * sizeof(int16_t));
    return n;
  }

  if (in_rate == out_rate && in_ch == 1) {
    int n = in_frames < out_cap_frames ? in_frames : out_cap_frames;
    for (int i = 0; i < n; i++) {
      out[2 * i] = in[i];
      out[2 * i + 1] = in[i];
    }
    return n;
  }

  int out_frames = (int)(((uint64_t)in_frames * out_rate + in_rate / 2u) / in_rate);
  if (out_frames > out_cap_frames) out_frames = out_cap_frames;
  if (out_frames <= 0) return 0;

  double step = (double)in_rate / (double)out_rate;
  for (int i = 0; i < out_frames; i++) {
    double pos = (double)i * step;
    int idx0 = (int)pos;
    int idx1 = idx0 + 1;
    double frac = pos - (double)idx0;
    if (idx0 >= in_frames) idx0 = in_frames - 1;
    if (idx1 >= in_frames) idx1 = in_frames - 1;

    int16_t l0 = in[idx0 * in_ch];
    int16_t r0 = (in_ch >= 2) ? in[idx0 * in_ch + 1] : l0;
    int16_t l1 = in[idx1 * in_ch];
    int16_t r1 = (in_ch >= 2) ? in[idx1 * in_ch + 1] : l1;

    double lv = (double)l0 + ((double)l1 - (double)l0) * frac;
    double rv = (double)r0 + ((double)r1 - (double)r0) * frac;
    if (lv > 32767.0) lv = 32767.0;
    if (lv < -32768.0) lv = -32768.0;
    if (rv > 32767.0) rv = 32767.0;
    if (rv < -32768.0) rv = -32768.0;
    out[2 * i] = (int16_t)lv;
    out[2 * i + 1] = (int16_t)rv;
  }
  return out_frames;
}

static void emit_audio_frame(struct hbrdp_srv *srv, struct hbrdp_audio_enc *enc,
                             int want_opus, int want_pcm, uint8_t flags,
                             uint32_t *seq_io, uint64_t ts_us,
                             const int16_t *pcm48_stereo, uint32_t frame_samples,
                             uint64_t *win_bytes_io, uint8_t *last_codec_io) {
  uint32_t seq = ++(*seq_io);
  if (want_opus && enc && hbrdp_audio_has_opus()) {
    uint8_t opus_buf[AUDIO_MAX_OPUS_PKT];
    int n = hbrdp_audio_enc_opus(enc, pcm48_stereo, (int)frame_samples,
                                 opus_buf, (int)sizeof(opus_buf));
    if (n > 0) {
      hbrdp_srv_broadcast_audio(srv, HBRDP_ACODEC_OPUS, flags, seq,
                                HBRDP_AUDIO_OUT_RATE, (uint16_t)frame_samples,
                                (uint8_t)HBRDP_AUDIO_OUT_CHANNELS, ts_us,
                                opus_buf, (uint32_t)n);
      *win_bytes_io += (uint64_t)n + sizeof(struct hbrdp_ws_hdr) + sizeof(struct hbrdp_audio_hdr);
      *last_codec_io = HBRDP_ACODEC_OPUS;
    }
  }
  if (want_pcm) {
    uint32_t pcm_bytes = frame_samples * HBRDP_AUDIO_OUT_CHANNELS * (uint32_t)sizeof(int16_t);
    hbrdp_srv_broadcast_audio(srv, HBRDP_ACODEC_PCM_S16LE, flags, seq,
                              HBRDP_AUDIO_OUT_RATE, (uint16_t)frame_samples,
                              (uint8_t)HBRDP_AUDIO_OUT_CHANNELS, ts_us,
                              (const uint8_t *)pcm48_stereo, pcm_bytes);
    if (!want_opus || !hbrdp_audio_has_opus()) {
      *win_bytes_io += (uint64_t)pcm_bytes + sizeof(struct hbrdp_ws_hdr) + sizeof(struct hbrdp_audio_hdr);
      *last_codec_io = HBRDP_ACODEC_PCM_S16LE;
    }
  }
}

static void close_audio_dev(int *fd_io, int *started_io) {
  if (*fd_io >= 0) {
    if (*started_io) {
      (void)ioctl(*fd_io, HBRDP_IOC_AUDIO_STOP);
      *started_io = 0;
    }
    close(*fd_io);
    *fd_io = -1;
  }
}

static void *audio_thread_fn(void *arg) {
  struct hbrdp_audio_ctx *ctx = (struct hbrdp_audio_ctx *)arg;
  struct hbrdp_srv *srv = ctx->cfg.srv;
  struct hbrdp_audio_enc *enc = hbrdp_audio_enc_create(ctx->cfg.bitrate_kbps);

  int fd = -1;
  int dev_started = 0;
  uint32_t seq = 0;
  uint8_t next_flags = HBRDP_AFLAG_DISCONT;

  int16_t raw_buf[AUDIO_READ_BUF_BYTES / 2];
  int16_t resamp_buf[HBRDP_AUDIO_FRAME_SAMPLES * 8u * 2u];
  int16_t acc_pcm[AUDIO_ACC_CAP_FRAMES * 2u];
  uint32_t acc_frames = 0;
  uint64_t acc_base_ts_us = 0;

  /* Mock tone generator state */
  double mock_phase = 0.0;
  uint64_t mock_next_us = 0;
  uint32_t mock_hz = ctx->cfg.mock_tone_hz ? ctx->cfg.mock_tone_hz : 440u;

  /* 500 ms bitrate telemetry window */
  uint64_t win_start_us = audio_now_us();
  uint64_t win_bytes = 0;
  uint8_t last_codec = HBRDP_ACODEC_NONE;

  while (!atomic_load(&ctx->stopping)) {
    int want_opus = 0, want_pcm = 0;
    int n_aud = hbrdp_srv_active_audio(srv, &want_opus, &want_pcm);
    if (n_aud == 0) {
      if (dev_started) {
        close_audio_dev(&fd, &dev_started);
        hbrdp_audio_enc_reset(enc);
        acc_frames = 0;
        next_flags = HBRDP_AFLAG_DISCONT;
      }
      mock_next_us = 0;
      if (win_bytes > 0 || last_codec != HBRDP_ACODEC_NONE) {
        hbrdp_srv_update_audio_stats(srv, 0.0f, HBRDP_ACODEC_NONE);
        win_bytes = 0;
        last_codec = HBRDP_ACODEC_NONE;
      }
      (void)hbrdp_srv_wait_for_audio(srv, 250);
      win_start_us = audio_now_us();
      continue;
    }

    if (ctx->cfg.mock_mode) {
      uint64_t now = audio_now_us();
      if (mock_next_us == 0) {
        mock_next_us = now;
        next_flags = HBRDP_AFLAG_DISCONT;
      }
      if (now < mock_next_us) {
        uint64_t wait_us = mock_next_us - now;
        if (wait_us > 20000ull) wait_us = 20000ull;
        struct timespec ts = {
          .tv_sec = (time_t)(wait_us / 1000000ull),
          .tv_nsec = (long)((wait_us % 1000000ull) * 1000ull),
        };
        nanosleep(&ts, NULL);
        continue;
      }
      int16_t tone[HBRDP_AUDIO_FRAME_SAMPLES * 2u];
      double dphi = (2.0 * M_PI * (double)mock_hz) / (double)HBRDP_AUDIO_OUT_RATE;
      for (uint32_t i = 0; i < HBRDP_AUDIO_FRAME_SAMPLES; i++) {
        int16_t s = (int16_t)(16000.0 * sin(mock_phase));
        tone[2 * i] = s;
        tone[2 * i + 1] = s;
        mock_phase += dphi;
        if (mock_phase >= 2.0 * M_PI) mock_phase -= 2.0 * M_PI;
      }
      emit_audio_frame(srv, enc, want_opus, want_pcm, next_flags, &seq,
                       mock_next_us, tone, HBRDP_AUDIO_FRAME_SAMPLES,
                       &win_bytes, &last_codec);
      next_flags = 0;
      mock_next_us += 10000ull; /* 10 ms */
      if (mock_next_us + 50000ull < now)
        mock_next_us = now + 10000ull;
    } else {
      if (!dev_started) {
        fd = open(HBRDP_DEV_PATH, O_RDWR);
        if (fd < 0) {
          usleep(200000);
          continue;
        }
        if (ioctl(fd, HBRDP_IOC_AUDIO_START) != 0) {
          close(fd);
          fd = -1;
          usleep(200000);
          continue;
        }
        dev_started = 1;
        acc_frames = 0;
        next_flags = HBRDP_AFLAG_DISCONT;
        hbrdp_audio_enc_reset(enc);
      }

      struct hbrdp_audio_read rd;
      memset(&rd, 0, sizeof(rd));
      rd.buf_ptr = (uint64_t)(uintptr_t)raw_buf;
      rd.buf_bytes = sizeof(raw_buf);
      rd.min_bytes = HBRDP_AUDIO_FRAME_SAMPLES * HBRDP_AUDIO_OUT_CHANNELS * (uint32_t)sizeof(int16_t);
      rd.timeout_ms = 25;

      int rc = ioctl(fd, HBRDP_IOC_AUDIO_READ, &rd);
      if (rc != 0) {
        if (errno == EAGAIN || errno == ETIMEDOUT || errno == EINTR) {
          /* Idle ALSA stream: zero packets sent. */
        } else {
          close_audio_dev(&fd, &dev_started);
          usleep(50000);
        }
      } else if (rd.bytes_read > 0) {
        uint32_t in_rate = rd.sample_rate ? rd.sample_rate : HBRDP_AUDIO_OUT_RATE;
        int in_ch = rd.channels ? (int)rd.channels : 2;
        uint32_t bps = (rd.format == HBRDP_AUDIO_FMT_F32LE) ? 4u : 2u;
        uint32_t fb = (uint32_t)in_ch * bps;
        int in_frames = (int)(rd.bytes_read / (fb ? fb : 4u));

        if (rd.out_flags & (HBRDP_AUDIO_FLAG_DISCONT | HBRDP_AUDIO_FLAG_FMT_CHANGE)) {
          acc_frames = 0;
          hbrdp_audio_enc_reset(enc);
          next_flags |= HBRDP_AFLAG_DISCONT;
        }

        if (in_frames > 0 && rd.format != HBRDP_AUDIO_FMT_F32LE) {
          int out_fr = hbrdp_audio_resample_s16(
              raw_buf, in_frames, in_rate, in_ch,
              resamp_buf, (int)(sizeof(resamp_buf) / (2u * sizeof(int16_t))),
              HBRDP_AUDIO_OUT_RATE);
          if (out_fr > 0) {
            if (acc_frames == 0)
              acc_base_ts_us = rd.timestamp_ns / 1000ull;
            if (acc_frames + (uint32_t)out_fr > AUDIO_ACC_CAP_FRAMES) {
              acc_frames = 0;
              acc_base_ts_us = rd.timestamp_ns / 1000ull;
              next_flags |= HBRDP_AFLAG_DISCONT;
            }
            memcpy(acc_pcm + (size_t)acc_frames * 2u, resamp_buf,
                   (size_t)out_fr * 2u * sizeof(int16_t));
            acc_frames += (uint32_t)out_fr;

            uint32_t consumed = 0;
            while (acc_frames - consumed >= HBRDP_AUDIO_FRAME_SAMPLES) {
              uint64_t pkt_ts = acc_base_ts_us +
                                ((uint64_t)consumed * 1000000ull) / HBRDP_AUDIO_OUT_RATE;
              emit_audio_frame(srv, enc, want_opus, want_pcm, next_flags, &seq,
                               pkt_ts, acc_pcm + (size_t)consumed * 2u,
                               HBRDP_AUDIO_FRAME_SAMPLES, &win_bytes, &last_codec);
              next_flags = 0;
              consumed += HBRDP_AUDIO_FRAME_SAMPLES;
            }
            if (consumed > 0) {
              uint32_t rem = acc_frames - consumed;
              if (rem > 0) {
                memmove(acc_pcm, acc_pcm + (size_t)consumed * 2u,
                        (size_t)rem * 2u * sizeof(int16_t));
                acc_base_ts_us += ((uint64_t)consumed * 1000000ull) / HBRDP_AUDIO_OUT_RATE;
              }
              acc_frames = rem;
            }
          }
        }
      }
    }

    uint64_t now = audio_now_us();
    if (now - win_start_us >= 500000ull) {
      double dt = (double)(now - win_start_us) / 1e6;
      float kbps = dt > 0.0 ? (float)(((double)win_bytes * 8.0) / (dt * 1000.0)) : 0.0f;
      hbrdp_srv_update_audio_stats(srv, kbps, win_bytes > 0 ? last_codec : HBRDP_ACODEC_NONE);
      win_start_us = now;
      win_bytes = 0;
    }
  }

  close_audio_dev(&fd, &dev_started);
  hbrdp_audio_enc_destroy(enc);
  return NULL;
}

struct hbrdp_audio_ctx *hbrdp_audio_start(const struct hbrdp_audio_cfg *cfg) {
  if (!cfg || !cfg->enabled || !cfg->srv)
    return NULL;
  struct hbrdp_audio_ctx *ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;
  ctx->cfg = *cfg;
  if (ctx->cfg.bitrate_kbps == 0)
    ctx->cfg.bitrate_kbps = HBRDP_AUDIO_DEFAULT_KBPS;
  atomic_init(&ctx->stopping, 0);

  if (pthread_create(&ctx->thr, NULL, audio_thread_fn, ctx) != 0) {
    free(ctx);
    return NULL;
  }
  ctx->thr_started = 1;
  return ctx;
}

void hbrdp_audio_stop(struct hbrdp_audio_ctx *ctx) {
  if (!ctx) return;
  atomic_store(&ctx->stopping, 1);
  if (ctx->thr_started)
    pthread_join(ctx->thr, NULL);
  free(ctx);
}
