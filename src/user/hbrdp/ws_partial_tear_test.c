/*
 * src/user/hbrdp/ws_partial_tear_test.c — Standalone AF_UNIX socketpair
 * WebSocket tear regression test compiling production src/user/hbrdp/http_ws.c
 * and src/user/hbrdp/capture.c.
 *
 * Reproduces Root Cause C: when hbrdp_srv_broadcast_frame() overwrites an
 * unsent c->pending_video MJPEG frame (partial OR full) with a newer partial
 * MJPEG delta, installing the orphaned partial causes the client's persistent
 * canvas to apply Frame N+1's dirty rects over Frame N-1 -> torn / ghosted bar!
 *
 * Build & run (macOS or Linux, zero external deps, zero TCP sockets):
 *   tools/host/host-cc.sh -O2 -Wall -Wextra -Werror -pthread \
 *     -Isrc/user/hbrdp -Isrc/user/hbrdp/test_stubs \
 *     src/user/hbrdp/capture.c src/user/hbrdp/dirty_rect.c \
 *     src/user/hbrdp/ws_partial_tear_test.c \
 *     -o /tmp/ws_partial_tear_test && /tmp/ws_partial_tear_test
 */
#define _GNU_SOURCE
#include <assert.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Include the exact production WebSocket server translation unit directly so
 * we can drive ws_client_loop() over an AF_UNIX socketpair (sandbox-safe,
 * zero TCP port binding). */
#include "http_ws.c"

/* ---- Minimal stubs for auth / tls / x11 used only by HTTP/WS srv ---- */
int hbrdp_auth_check_cookie(const char *c, char *u, size_t cap) {
  (void)c;
  if (u && cap > 0)
    snprintf(u, cap, "tester");
  return 1;
}
int hbrdp_auth_is_initialized(void) { return 1; }
int hbrdp_auth_setup(const char *u, const char *p, char *s, size_t c) {
  (void)u; (void)p; (void)s; (void)c; return HBRDP_AUTH_ERR_EXISTS;
}
int hbrdp_auth_login(const char *u, const char *p, const char *k, char *s,
                     size_t c, int *r) {
  (void)u; (void)p; (void)k; (void)s; (void)c; (void)r;
  return HBRDP_AUTH_ERR_DENIED;
}
void hbrdp_auth_logout_cookie(const char *c) { (void)c; }

int hbrdp_tls_init(struct hbrdp_tls_server *s, const struct hbrdp_tls_cfg *c) {
  (void)s; (void)c; return -1;
}
void hbrdp_tls_free(struct hbrdp_tls_server *s) { (void)s; }
const char *hbrdp_tls_get_ca_pem(const struct hbrdp_tls_server *s, size_t *l) {
  (void)s; if (l) *l = 0; return NULL;
}
const char *hbrdp_tls_get_info_json(const struct hbrdp_tls_server *s) {
  (void)s; return "{}";
}
int hbrdp_tls_bio_send(void *ctx, const unsigned char *b, size_t l) {
  (void)ctx; (void)b; (void)l; return -1;
}
int hbrdp_tls_bio_recv(void *ctx, unsigned char *b, size_t l) {
  (void)ctx; (void)b; (void)l; return -1;
}

int hbrdp_x11_get_state(struct hbrdp_x11_bridge *b, uint16_t *cw, uint16_t *ch,
                        uint16_t *mw, uint16_t *mh, int *rr, int *xf) {
  (void)b; (void)cw; (void)ch; (void)mw; (void)mh;
  if (rr) *rr = 0; if (xf) *xf = 0;
  return 0;
}
size_t hbrdp_x11_get_clipboard(struct hbrdp_x11_bridge *b, char *o, size_t c,
                               uint64_t *h) {
  (void)b; (void)o; (void)c; if (h) *h = 0; return 0;
}
int hbrdp_x11_set_clipboard(struct hbrdp_x11_bridge *b, uint8_t s,
                            const char *u, size_t l) {
  (void)b; (void)s; (void)u; (void)l; return 0;
}
int hbrdp_x11_request_resize(struct hbrdp_x11_bridge *b, uint16_t rw,
                             uint16_t rh, uint16_t *ow, uint16_t *oh,
                             uint16_t *omw, uint16_t *omh) {
  (void)b; (void)rw; (void)rh; (void)ow; (void)oh; (void)omw; (void)omh;
  return HBRDP_RESIZE_UNSUPPORTED;
}

static void *ws_server_thread(void *arg) {
  struct conn_ctx *c = (struct conn_ctx *)arg;
  ws_client_loop(c, NULL, 0);
  close(c->fd);
  return NULL;
}

static int send_all(int fd, const void *buf, size_t len) {
  const uint8_t *p = (const uint8_t *)buf;
  while (len > 0) {
    ssize_t w = send(fd, p, len, 0);
    if (w <= 0)
      return -1;
    p += (size_t)w;
    len -= (size_t)w;
  }
  return 0;
}

static int ws_send_bin(int fd, const void *payload, size_t len) {
  uint8_t out[256];
  size_t hlen = 0;
  out[hlen++] = 0x82; /* FIN | binary */
  assert(len < 126);
  out[hlen++] = (uint8_t)(0x80u | len);
  uint8_t mask[4] = { 0x11, 0x22, 0x33, 0x44 };
  memcpy(out + hlen, mask, 4);
  hlen += 4;
  assert(hlen + len <= sizeof(out));
  const uint8_t *p = (const uint8_t *)payload;
  for (size_t i = 0; i < len; i++)
    out[hlen + i] = p[i] ^ mask[i & 3];
  return send_all(fd, out, hlen + len);
}

/*
 * Synthetic 32-column moving vertical-bar payload for verifying delta coherence:
 *   - Full frame:    kind=1, frame_id=N, new_x=N%32, cols[0..31] (1 col == 1)
 *   - Partial frame: kind=2, frame_id=N, base_id=N-1, old_x=(N-1)%32 -> 0,
 *                    new_x=N%32 -> 1 (exact dirty-rect delta).
 * Padded to 32 KiB so small socket buffers reliably cause pending_video
 * overwrites during bursts just like real 60Hz MJPEG under jitter.
 */
#define CANVAS_COLS 32u
#define TEST_PAYLOAD_BYTES 32768u

struct __attribute__((packed)) bar_payload {
  uint8_t  kind;     /* 1 = full, 2 = partial delta */
  uint8_t  old_x;
  uint8_t  new_x;
  uint8_t  pad0;
  uint32_t frame_id;
  uint32_t base_id;
  uint8_t  cols[CANVAS_COLS];
};

struct client_canvas {
  uint8_t  cols[CANVAS_COLS];
  uint32_t canvas_frame_id;
  uint32_t full_rx;
  uint32_t partial_rx;
  uint32_t torn_frames;
  uint32_t total_video_rx;
};

static void apply_video_frame(struct client_canvas *cc,
                              const struct hbrdp_ws_hdr *wh,
                              const uint8_t *pl, size_t pl_len) {
  assert(pl_len >= sizeof(struct bar_payload));
  struct bar_payload bp;
  memcpy(&bp, pl, sizeof(bp));

  int is_partial = (wh->flags & HBRDP_FLAG_PARTIAL) != 0;
  if (!is_partial) {
    assert(bp.kind == 1);
    memcpy(cc->cols, bp.cols, CANVAS_COLS);
    cc->canvas_frame_id = bp.frame_id;
    cc->full_rx++;
  } else {
    assert(bp.kind == 2);
    if (bp.base_id != cc->canvas_frame_id) {
      cc->torn_frames++;
    }
    cc->cols[bp.old_x % CANVAS_COLS] = 0;
    cc->cols[bp.new_x % CANVAS_COLS] = 1;
    cc->canvas_frame_id = bp.frame_id;
    cc->partial_rx++;
  }
  cc->total_video_rx++;

  uint32_t pop = 0;
  for (uint32_t i = 0; i < CANVAS_COLS; i++)
    pop += (cc->cols[i] != 0) ? 1u : 0u;
  if (pop != 1u || cc->cols[bp.new_x % CANVAS_COLS] != 1u) {
    cc->torn_frames++;
  }
}

static int drain_ws_frames(int fd, uint8_t **rbuf, size_t *rcap, size_t *rlen,
                           struct client_canvas *cc, int timeout_ms) {
  struct pollfd pfd = { .fd = fd, .events = POLLIN };
  int got_any = 0;
  while (poll(&pfd, 1, got_any ? 0 : timeout_ms) > 0) {
    if (*rlen + 65536u > *rcap) {
      size_t ncap = (*rcap ? *rcap * 2u : 131072u);
      while (ncap < *rlen + 65536u) ncap *= 2u;
      *rbuf = (uint8_t *)realloc(*rbuf, ncap);
      assert(*rbuf != NULL);
      *rcap = ncap;
    }
    ssize_t r = recv(fd, *rbuf + *rlen, *rcap - *rlen, 0);
    if (r <= 0) return -1;
    *rlen += (size_t)r;
    got_any = 1;

    size_t pos = 0;
    while (pos + 2 <= *rlen) {
      uint8_t b0 = (*rbuf)[pos];
      uint8_t b1 = (*rbuf)[pos + 1];
      uint8_t op = b0 & 0x0Fu;
      uint64_t plen = b1 & 0x7Fu;
      size_t hlen = 2;
      if (plen == 126) {
        if (pos + 4 > *rlen) break;
        plen = ((uint64_t)(*rbuf)[pos + 2] << 8) | (*rbuf)[pos + 3];
        hlen = 4;
      } else if (plen == 127) {
        if (pos + 10 > *rlen) break;
        plen = 0;
        for (int k = 0; k < 8; k++) plen = (plen << 8) | (*rbuf)[pos + 2 + k];
        hlen = 10;
      }
      if (pos + hlen + plen > *rlen) break;
      const uint8_t *fp = *rbuf + pos + hlen;
      if (op == 0x02 && plen >= sizeof(struct hbrdp_ws_hdr)) {
        struct hbrdp_ws_hdr wh;
        memcpy(&wh, fp, sizeof(wh));
        if (wh.type == HBRDP_MSG_VIDEO_FRAME &&
            wh.codec == HBRDP_CODEC_MJPEG_SLICES) {
          apply_video_frame(cc, &wh, fp + sizeof(wh), (size_t)plen - sizeof(wh));
        }
      }
      pos += hlen + (size_t)plen;
    }
    if (pos > 0) {
      memmove(*rbuf, *rbuf + pos, *rlen - pos);
      *rlen -= pos;
    }
  }
  return got_any;
}

static void broadcast_bar_frame(struct hbrdp_srv *srv, uint8_t *buf,
                                uint32_t frame_id, int is_partial) {
  memset(buf, 0, TEST_PAYLOAD_BYTES);
  struct bar_payload bp;
  memset(&bp, 0, sizeof(bp));
  uint32_t new_x = frame_id % CANVAS_COLS;
  uint32_t old_x = (frame_id - 1u) % CANVAS_COLS;
  bp.kind = is_partial ? 2u : 1u;
  bp.old_x = (uint8_t)old_x;
  bp.new_x = (uint8_t)new_x;
  bp.frame_id = frame_id;
  bp.base_id = is_partial ? (frame_id - 1u) : 0u;
  if (!is_partial)
    bp.cols[new_x] = 1u;
  memcpy(buf, &bp, sizeof(bp));

  uint8_t flags = is_partial ? HBRDP_FLAG_PARTIAL : HBRDP_FLAG_KEYFRAME;
  hbrdp_srv_broadcast_frame(srv, HBRDP_CODEC_MJPEG_SLICES, flags, frame_id,
                            640, 360, now_us(), buf, TEST_PAYLOAD_BYTES);
}

int main(void) {
  signal(SIGPIPE, SIG_IGN);

  /* Verify capture.c wait-flag policy: prefer RTX CE ring-slot snapshots over
   * live ZC BOs whenever GPU CE DMA is available or ZC is unadvertised. */
  assert(hbrdp_cap_select_wait_flags(HBRDP_KCAP_GPU_CE_DMA | HBRDP_KCAP_ZC_BO,
                                     0, 0, 0) == HBRDP_WAIT_F_PREFER_CE);
  assert(hbrdp_cap_select_wait_flags(HBRDP_KCAP_GPU_CE_DMA, 0, 0, 1) ==
         (HBRDP_WAIT_F_PREFER_CE | HBRDP_WAIT_F_FORCE_CUR));
  assert(hbrdp_cap_select_wait_flags(HBRDP_KCAP_DIRTY_RECTS, 0, 0, 0) == 0u);
  assert(hbrdp_cap_select_wait_flags(HBRDP_KCAP_ZC_BO, 0, 1, 0) == 0u);
  assert(hbrdp_cap_select_wait_flags(HBRDP_KCAP_ZC_BO, 0, 0, 0) ==
         HBRDP_WAIT_F_ALLOW_ZC);

  struct hbrdp_cap_cfg ccfg;
  memset(&ccfg, 0, sizeof(ccfg));
  ccfg.mock_mode = 1;
  ccfg.mock_width = 640;
  ccfg.mock_height = 360;
  ccfg.mock_fps = 60;
  struct hbrdp_cap_ctx *cap = hbrdp_cap_open(&ccfg);
  assert(cap != NULL);

  struct hbrdp_srv_cfg cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.http_port = 0;
  cfg.https_port = 0;
  cfg.www_dir = "/tmp";
  cfg.cap = cap;
  cfg.target_fps = 60;
  cfg.bitrate_mbps = 10;
  cfg.ws_tx_stall_ms = 5000;

  struct hbrdp_srv *srv = hbrdp_srv_start(&cfg);
  assert(srv != NULL);

  int sv[2] = { -1, -1 };
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  set_nonblock(sv[0], 1);

  struct conn_ctx cctx;
  memset(&cctx, 0, sizeof(cctx));
  cctx.srv = srv;
  cctx.fd = sv[0];
  cctx.is_tls = 0;
  snprintf(cctx.peer_ip, sizeof(cctx.peer_ip), "127.0.0.1");

  pthread_t srv_thr;
  assert(pthread_create(&srv_thr, NULL, ws_server_thread, &cctx) == 0);

  int fd = sv[1];
  struct hbrdp_c2s_hello hello = {
    .type = HBRDP_C2S_CLIENT_HELLO,
    .pref_codec = HBRDP_CODEC_MJPEG_SLICES,
    .target_fps = 60,
    .max_bitrate_mbps = 10,
    .caps = HBRDP_CAP_DIRTY_RECTS,
  };
  assert(ws_send_bin(fd, &hello, sizeof(hello)) == 0);

  int want_h264 = 0, want_mjpeg = 0, force_idr = 0;
  for (int i = 0; i < 40 && !want_mjpeg; i++) {
    usleep(5000);
    (void)hbrdp_srv_active_codecs(srv, &want_h264, &want_mjpeg, &force_idr, NULL, NULL);
  }
  assert(want_mjpeg == 1);

  uint8_t *rbuf = (uint8_t *)malloc(131072u);
  size_t rcap = 131072u;
  size_t rlen = 0;
  uint8_t *pl = (uint8_t *)malloc(TEST_PAYLOAD_BYTES);
  assert(rbuf != NULL && pl != NULL);

  struct client_canvas cc;
  memset(&cc, 0, sizeof(cc));

  /* Initial full frame #1 */
  broadcast_bar_frame(srv, pl, 1u, 0);
  for (int i = 0; i < 40 && cc.full_rx == 0; i++)
    drain_ws_frames(fd, &rbuf, &rcap, &rlen, &cc, 10);
  assert(cc.full_rx == 1 && cc.torn_frames == 0);

  /*
   * 360-frame rapid-motion vertical-bar stream with periodic burst stalls
   * forcing:
   *   - Case 1: unsent PARTIAL overwritten by newer PARTIAL
   *   - Case 2: unsent FULL overwritten by newer PARTIAL
   * Delivers >=120 frames to client with 0 torn / ghosted frames!
   */
  uint32_t recovery_fulls = 0;
  for (uint32_t f = 2u; f <= 360u; f++) {
    int all_partial = 0, need_full = 0;
    hbrdp_srv_mjpeg_dirty_mode(srv, &all_partial, &need_full);
    int send_partial = (all_partial && !need_full);
    if (need_full)
      recovery_fulls++;

    if ((f % 15u) == 0u) {
      /* Case 1 burst: partial overwritten by partials */
      broadcast_bar_frame(srv, pl, f, send_partial ? 1 : 0);
      broadcast_bar_frame(srv, pl, f + 1u, 1);
      broadcast_bar_frame(srv, pl, f + 2u, 1);
      broadcast_bar_frame(srv, pl, f + 3u, 1);
      f += 3u;
      usleep(2000);
      drain_ws_frames(fd, &rbuf, &rcap, &rlen, &cc, 20);
    } else if ((f % 15u) == 7u) {
      /* Case 2 burst: FULL overwritten immediately by PARTIAL */
      broadcast_bar_frame(srv, pl, f, 0);
      broadcast_bar_frame(srv, pl, f + 1u, 1);
      broadcast_bar_frame(srv, pl, f + 2u, 1);
      f += 2u;
      usleep(2000);
      drain_ws_frames(fd, &rbuf, &rcap, &rlen, &cc, 20);
    } else {
      broadcast_bar_frame(srv, pl, f, send_partial ? 1 : 0);
      drain_ws_frames(fd, &rbuf, &rcap, &rlen, &cc, 10);
    }
  }

  int all_p = 0, need_f = 0;
  hbrdp_srv_mjpeg_dirty_mode(srv, &all_p, &need_f);
  if (need_f) {
    broadcast_bar_frame(srv, pl, 361u, 0);
    recovery_fulls++;
  }
  for (int i = 0; i < 30; i++)
    drain_ws_frames(fd, &rbuf, &rcap, &rlen, &cc, 10);

  close(fd);
  pthread_join(srv_thr, NULL);
  hbrdp_srv_stop(srv);
  hbrdp_cap_close(cap);
  free(pl);
  free(rbuf);

  printf("ws_partial_tear_test: rx=%u full=%u partial=%u recovery_fulls=%u torn=%u\n",
         cc.total_video_rx, cc.full_rx, cc.partial_rx, recovery_fulls, cc.torn_frames);
  assert(cc.total_video_rx >= 120u);
  assert(recovery_fulls >= 1u);
  assert(cc.torn_frames == 0u);
  printf("ws_partial_tear_test: ALL PASSED\n");
  return 0;
}
