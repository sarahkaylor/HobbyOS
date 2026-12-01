/* src/user/hbrdp/http_ws.h — HTTP/HTTPS REST + RFC 6455 WebSocket streaming server. */
#ifndef HBRDP_HTTP_WS_H
#define HBRDP_HTTP_WS_H

#include <stdint.h>

struct hbrdp_cap_ctx;
struct hbrdp_tls_server;

struct hbrdp_srv_cfg {
  uint16_t             http_port;   /* 0 = disabled, default 8080 */
  uint16_t             https_port;  /* 0 = disabled, default 8443 */
  const char          *www_dir;     /* static web root */
  uint32_t             target_fps;
  uint32_t             bitrate_mbps;
  uint32_t             jpeg_quality;
  struct hbrdp_cap_ctx *cap;
  /* Audio streaming (Contract B) */
  int                  audio_enabled;
  int                  opus_available;
};

struct hbrdp_stats_snapshot {
  float    server_fps;
  float    encode_ms;
  float    capture_fps;
  float    bitrate_mbps;
  uint8_t  codec;
  uint16_t width;
  uint16_t height;
  uint64_t frames_sent;
  uint64_t bytes_sent;
  uint32_t clients;
  uint64_t input_events;
  uint32_t dropped_frames;
};

struct hbrdp_srv;

struct hbrdp_srv *hbrdp_srv_start(const struct hbrdp_srv_cfg *cfg);
void hbrdp_srv_stop(struct hbrdp_srv *srv);

/* Called by capture/encoder thread to broadcast encoded frames and update stats. */
int  hbrdp_srv_active_codecs(struct hbrdp_srv *srv, int *want_h264,
                             int *want_mjpeg, int *force_idr,
                             uint32_t *target_fps_out,
                             uint32_t *bitrate_mbps_out);
void hbrdp_srv_broadcast_frame(struct hbrdp_srv *srv, uint8_t codec,
                               uint8_t flags, uint32_t seq,
                               uint16_t width, uint16_t height,
                               uint64_t capture_ts_us,
                               const uint8_t *payload, uint32_t payload_len);
void hbrdp_srv_update_stats(struct hbrdp_srv *srv,
                            const struct hbrdp_stats_snapshot *st);

/* Blocks until at least 1 WS client is connected or stop is requested.
 * Returns 1 if clients > 0, 0 if stopping. */
int  hbrdp_srv_wait_for_clients(struct hbrdp_srv *srv, int timeout_ms);

/* Audio streaming broadcast & client tracking (Contract B). */
int  hbrdp_srv_active_audio(struct hbrdp_srv *srv, int *want_opus, int *want_pcm);
int  hbrdp_srv_wait_for_audio(struct hbrdp_srv *srv, int timeout_ms);
void hbrdp_srv_broadcast_audio(struct hbrdp_srv *srv, uint8_t audio_codec,
                               uint8_t flags, uint32_t seq,
                               uint32_t sample_rate, uint16_t frame_samples,
                               uint8_t channels, uint64_t capture_ts_us,
                               const uint8_t *payload, uint32_t payload_len);
void hbrdp_srv_update_audio_stats(struct hbrdp_srv *srv, float audio_kbps,
                                  uint8_t audio_codec);

#endif /* HBRDP_HTTP_WS_H */
