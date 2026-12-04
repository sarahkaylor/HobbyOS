/* src/user/hbrdp/http_ws.h — HTTP/HTTPS REST + RFC 6455 WebSocket streaming server. */
#ifndef HBRDP_HTTP_WS_H
#define HBRDP_HTTP_WS_H

#include <stddef.h>
#include <stdint.h>

#include "tls_prov.h"

struct hbrdp_cap_ctx;
struct hbrdp_tls_server;
struct hbrdp_x11_bridge;

struct hbrdp_srv_cfg {
  uint16_t                 http_port;   /* 0 = disabled, default 8080 */
  uint16_t                 https_port;  /* 0 = disabled, default 8443 */
  const char              *www_dir;     /* static web root */
  uint32_t                 target_fps;
  uint32_t                 bitrate_mbps;
  uint32_t                 jpeg_quality;
  struct hbrdp_cap_ctx    *cap;
  struct hbrdp_tls_cfg     tls_cfg;
  struct hbrdp_x11_bridge *x11;
  /* Audio streaming (Contract B) */
  int                      audio_enabled;
  int                      opus_available;
  /* Optional connection/liveness timeouts (0 = defaults: 10s/15s/45s/20s) */
  uint32_t                 http_hdr_timeout_ms;
  uint32_t                 ws_ping_idle_ms;
  uint32_t                 ws_rx_timeout_ms;
  uint32_t                 ws_tx_stall_ms;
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
  /* Dirty-rect & zero-copy telemetry */
  uint64_t skipped_frames;
  uint64_t partial_frames;
  uint64_t zc_frames;
  uint64_t ce_frames;
  float    dirty_pct;
};

struct hbrdp_srv;

struct hbrdp_srv *hbrdp_srv_start(const struct hbrdp_srv_cfg *cfg);
void hbrdp_srv_stop(struct hbrdp_srv *srv);

/* Called by capture/encoder thread to broadcast encoded frames and update stats. */
int  hbrdp_srv_active_codecs(struct hbrdp_srv *srv, int *want_h264,
                             int *want_mjpeg, int *force_idr,
                             uint32_t *target_fps_out,
                             uint32_t *bitrate_mbps_out);
/* Query whether all active MJPEG clients support partial dirty-rect frames
 * and whether any MJPEG client currently requires a full refresh frame. */
void hbrdp_srv_mjpeg_dirty_mode(struct hbrdp_srv *srv, int *all_partial_ok,
                                int *need_full_mjpeg);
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

/* TX backpressure pacing: blocks until at least one active WS client has an
 * empty pending_video slot (or a keyframe/full-refresh/stop is pending), so
 * encoding frame N+1 overlaps cleanly with TCP transmitting frame N without
 * overwriting queued partial-MJPEG or H.264 P-frames.
 * Returns 1 if ready, 0 if stopping, -1 on timeout. */
int  hbrdp_srv_wait_video_ready(struct hbrdp_srv *srv, int timeout_ms);

/* QoL control broadcasts (thread-safe; called from X11 bridge or handlers). */
void hbrdp_srv_broadcast_clipboard(struct hbrdp_srv *srv, uint8_t selection,
                                   const char *utf8, size_t len);
void hbrdp_srv_broadcast_resize(struct hbrdp_srv *srv, uint16_t req_id,
                                uint8_t status, uint16_t width, uint16_t height,
                                uint16_t max_w, uint16_t max_h);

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

/* Diagnostic / test inspection helpers. */
int  hbrdp_srv_num_clients(struct hbrdp_srv *srv);
int  hbrdp_srv_active_conns(struct hbrdp_srv *srv);

#endif /* HBRDP_HTTP_WS_H */
