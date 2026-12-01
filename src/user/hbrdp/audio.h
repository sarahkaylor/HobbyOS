/* src/user/hbrdp/audio.h — /dev/hbrdp audio capture, Opus/PCM encoding & streaming thread. */
#ifndef HBRDP_AUDIO_H
#define HBRDP_AUDIO_H

#include <stdint.h>

struct hbrdp_srv;
struct hbrdp_audio_ctx;
struct hbrdp_audio_enc;

#define HBRDP_AUDIO_OUT_RATE       48000u
#define HBRDP_AUDIO_OUT_CHANNELS   2u
#define HBRDP_AUDIO_FRAME_SAMPLES  480u  /* 10 ms @ 48 kHz (1:1 with ALSA period) */
#define HBRDP_AUDIO_DEFAULT_KBPS   128u

struct hbrdp_audio_cfg {
  int               enabled;
  int               mock_mode;
  uint32_t          mock_tone_hz; /* default 440 Hz when mock_mode != 0 */
  uint32_t          bitrate_kbps; /* Opus target bitrate (default 128) */
  struct hbrdp_srv *srv;
};

/* Returns 1 if libopus was statically linked, 0 for PCM-only build. */
int hbrdp_audio_has_opus(void);

/* Standalone encoder & resampler helpers (also used by hbrdp_test). */
struct hbrdp_audio_enc *hbrdp_audio_enc_create(uint32_t bitrate_kbps);
void hbrdp_audio_enc_destroy(struct hbrdp_audio_enc *enc);
void hbrdp_audio_enc_reset(struct hbrdp_audio_enc *enc);
int  hbrdp_audio_enc_opus(struct hbrdp_audio_enc *enc,
                          const int16_t *pcm48_stereo, int frame_samples,
                          uint8_t *out, int out_cap);

/* Linear resampler + mono-to-stereo upmixer -> interleaved 2-ch S16LE @ out_rate.
 * Returns number of output stereo frames written. */
int hbrdp_audio_resample_s16(const int16_t *in, int in_frames,
                             uint32_t in_rate, int in_ch,
                             int16_t *out, int out_cap_frames,
                             uint32_t out_rate);

/* Background audio capture/encode/broadcast thread (no-op if !cfg->enabled). */
struct hbrdp_audio_ctx *hbrdp_audio_start(const struct hbrdp_audio_cfg *cfg);
void hbrdp_audio_stop(struct hbrdp_audio_ctx *ctx);

#endif /* HBRDP_AUDIO_H */
