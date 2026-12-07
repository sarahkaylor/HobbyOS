/* src/user/hbrdp/http_ws.c — HTTP/HTTPS REST + RFC 6455 WebSocket server. */
#define _GNU_SOURCE
#include "http_ws.h"
#include "auth.h"
#include "capture.h"
#include "hbrdp_dev.h"
#include "proto.h"
#include "tls.h"
#include "x11_bridge.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>
#include <mbedtls/ssl.h>

#define MAX_WS_CLIENTS 16
#define MAX_HTTP_CONNS 64
#define CTRL_Q_SIZE    32
#define AUDIO_Q_SIZE   16
#define HTTP_HDR_MAX   16384
#define HTTP_BODY_MAX  4096
#define WS_RX_MAX      131072
#define WS_GUID        "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

#define DEFAULT_HTTP_HDR_TIMEOUT_MS 10000u
#define DEFAULT_WS_PING_IDLE_MS     15000u
#define DEFAULT_WS_RX_TIMEOUT_MS    45000u
#define DEFAULT_WS_TX_STALL_MS      20000u
#define DROP_IDR_MIN_INTERVAL_US    500000ull

#define CONN_IO_ERR        (-1)
#define CONN_IO_WANT_READ  (-2)
#define CONN_IO_WANT_WRITE (-3)
#define CONN_IO_ENOBUFS    (-4)

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

struct hbrdp_enc_pkt {
  atomic_int refcnt;
  size_t     ws_len;
  uint8_t    is_keyframe;
  uint8_t    is_partial;
  uint8_t    ws_bytes[]; /* RFC 6455 header + hbrdp_ws_hdr + payload */
};

struct ws_client {
  int                    in_use;
  int                    active;
  int                    hello_seen;
  uint8_t                default_codec;
  uint8_t                codec;
  uint8_t                target_fps;
  uint16_t               max_bitrate_mbps;
  uint8_t                caps;
  int                    need_full_mjpeg;
  int                    need_idr;
  atomic_int             tx_stalled;
  int                    wakeup_pipe[2];
  pthread_mutex_t        mu;
  struct hbrdp_enc_pkt  *ctrl_q[CTRL_Q_SIZE];
  int                    ctrl_head;
  int                    ctrl_tail;
  struct hbrdp_enc_pkt  *pending_video;
  uint8_t                prev_buttons_mask;
  /* Audio streaming state (Contract B) */
  uint8_t                audio_enabled;
  uint8_t                audio_codec;
  uint8_t                audio_pref;
  uint8_t                audio_ctl_seen;
  uint8_t                audio_muted;
  uint8_t                audio_need_discont;
  struct hbrdp_enc_pkt  *audio_q[AUDIO_Q_SIZE];
  int                    audio_head;
  int                    audio_tail;
};

struct hbrdp_srv {
  struct hbrdp_srv_cfg        cfg;
  struct hbrdp_tls_server     tls;
  int                         http_listen_fd;
  int                         https_listen_fd;
  atomic_int                  stopping;
  atomic_int                  active_conns;

  pthread_t                   http_accept_thr;
  pthread_t                   https_accept_thr;
  int                         http_thr_started;
  int                         https_thr_started;

  pthread_mutex_t             clients_mu;
  pthread_cond_t              clients_cv;
  pthread_cond_t              tx_cv;
  int                         use_mono_cond;
  atomic_int                  video_waiters;
  struct ws_client            clients[MAX_WS_CLIENTS];
  int                         num_clients;
  int                         force_idr;
  int                         drop_force_idr;
  uint64_t                    last_drop_idr_us;
  uint32_t                    neg_fps;
  uint32_t                    neg_bitrate_mbps;

  pthread_mutex_t             stats_mu;
  struct hbrdp_stats_snapshot stats;
  float                       audio_kbps;
  uint8_t                     audio_codec_stat;
  atomic_uint_fast64_t        tx_frames;
  atomic_uint_fast64_t        tx_bytes;
  atomic_uint_fast32_t        dropped_frames;
  pthread_mutex_t             resize_mu;
  atomic_uint_fast32_t        clip_seq;
  atomic_uint_fast64_t        tx_audio_packets;
  atomic_uint_fast64_t        audio_dropped;
};

struct conn_ctx {
  struct hbrdp_srv *srv;
  int               fd;
  int               is_tls;
  mbedtls_ssl_context ssl;
  char              peer_ip[64];
};

static uint64_t now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static void set_nonblock(int fd, int on) {
  int fl = fcntl(fd, F_GETFL, 0);
  if (fl < 0) return;
  if (on) fl |= O_NONBLOCK;
  else fl &= ~O_NONBLOCK;
  (void)fcntl(fd, F_SETFL, fl);
}

static int make_nonblock_pipe(int fds[2]) {
#if defined(__APPLE__)
  if (pipe(fds) != 0) return -1;
  for (int i = 0; i < 2; i++) {
    int fl = fcntl(fds[i], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(fds[i], F_SETFL, fl | O_NONBLOCK);
    int fdfl = fcntl(fds[i], F_GETFD, 0);
    if (fdfl >= 0) (void)fcntl(fds[i], F_SETFD, fdfl | FD_CLOEXEC);
  }
  return 0;
#else
  return pipe2(fds, O_NONBLOCK | O_CLOEXEC);
#endif
}

static void cond_init_mono(pthread_cond_t *cv, int *use_mono_out) {
  int mono = 0;
#if defined(CLOCK_MONOTONIC) && !defined(__APPLE__)
  pthread_condattr_t attr;
  if (pthread_condattr_init(&attr) == 0) {
    if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
        pthread_cond_init(cv, &attr) == 0) {
      mono = 1;
    }
    pthread_condattr_destroy(&attr);
  }
#endif
  if (!mono)
    pthread_cond_init(cv, NULL);
  if (use_mono_out) *use_mono_out = mono;
}

static void cond_deadline_from_now(int use_mono, int timeout_ms, struct timespec *ts) {
#if defined(CLOCK_MONOTONIC) && !defined(__APPLE__)
  clock_gettime(use_mono ? CLOCK_MONOTONIC : CLOCK_REALTIME, ts);
#else
  (void)use_mono;
  clock_gettime(CLOCK_REALTIME, ts);
#endif
  ts->tv_sec += timeout_ms / 1000;
  ts->tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
  if (ts->tv_nsec >= 1000000000L) {
    ts->tv_sec++;
    ts->tv_nsec -= 1000000000L;
  }
}

/* HobbyOS defaults TCP TX buffers to 64 KiB, which stalls 250-600 KiB MJPEG /
 * H.264 IDR frames across multiple EAGAIN/poll roundtrips.  Setting SO_SNDBUF
 * on the listening socket lets HobbyOS tcp_accept() inherit the larger buffer
 * size right from SYN/ACK, and applying it on accepted sockets covers Linux. */
static void tune_tcp_socket(int fd, int is_client) {
  int sndbuf = 1024 * 1024;
  int rcvbuf = 256 * 1024;
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
#ifdef SO_NOSIGPIPE
  {
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
  }
#endif
  if (is_client) {
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef TCP_KEEPIDLE
    int idle = 30;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#elif defined(TCP_KEEPALIVE)
    int idle = 30;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &idle, sizeof(idle));
#endif
#ifdef TCP_KEEPINTVL
    int intvl = 10;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
#endif
#ifdef TCP_KEEPCNT
    int cnt = 3;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
#endif
  }
}

static struct hbrdp_enc_pkt *pkt_create(uint8_t type, uint8_t codec, uint8_t flags,
                                        uint32_t seq, uint16_t width, uint16_t height,
                                        uint64_t capture_ts_us,
                                        const uint8_t *payload, uint32_t payload_len) {
  size_t body_len = sizeof(struct hbrdp_ws_hdr) + (size_t)payload_len;
  size_t ws_hdr_len = 2;
  if (body_len >= 126 && body_len <= 65535)
    ws_hdr_len = 4;
  else if (body_len > 65535)
    ws_hdr_len = 10;

  size_t total_ws = ws_hdr_len + body_len;
  struct hbrdp_enc_pkt *p = malloc(sizeof(*p) + total_ws);
  if (!p) return NULL;

  atomic_init(&p->refcnt, 1);
  p->ws_len = total_ws;
  p->is_keyframe = (type == HBRDP_MSG_VIDEO_FRAME && (flags & HBRDP_FLAG_KEYFRAME)) ? 1 : 0;
  p->is_partial  = (type == HBRDP_MSG_VIDEO_FRAME && (flags & HBRDP_FLAG_PARTIAL)) ? 1 : 0;

  uint8_t *w = p->ws_bytes;
  w[0] = 0x82; /* FIN=1, opcode=binary(2) */
  if (ws_hdr_len == 2) {
    w[1] = (uint8_t)body_len;
  } else if (ws_hdr_len == 4) {
    w[1] = 126;
    w[2] = (uint8_t)((body_len >> 8) & 0xff);
    w[3] = (uint8_t)(body_len & 0xff);
  } else {
    w[1] = 127;
    uint64_t bl = (uint64_t)body_len;
    for (int i = 0; i < 8; i++)
      w[2 + i] = (uint8_t)((bl >> ((7 - i) * 8)) & 0xff);
  }

  struct hbrdp_ws_hdr hdr;
  hdr.type = type;
  hdr.codec = codec;
  hdr.flags = flags;
  hdr.reserved = 0;
  hdr.seq = seq;
  hdr.width = width;
  hdr.height = height;
  hdr.capture_ts_us = capture_ts_us;
  hdr.payload_len = payload_len;

  memcpy(w + ws_hdr_len, &hdr, sizeof(hdr));
  if (payload_len > 0 && payload)
    memcpy(w + ws_hdr_len + sizeof(hdr), payload, payload_len);
  return p;
}

static struct hbrdp_enc_pkt *pkt_create_audio(uint8_t audio_codec, uint8_t flags,
                                              uint32_t seq, uint32_t sample_rate,
                                              uint16_t frame_samples, uint8_t channels,
                                              uint64_t capture_ts_us,
                                              const uint8_t *payload,
                                              uint32_t payload_len) {
  uint32_t total_payload = (uint32_t)sizeof(struct hbrdp_audio_hdr) + payload_len;
  size_t body_len = sizeof(struct hbrdp_ws_hdr) + (size_t)total_payload;
  size_t ws_hdr_len = 2;
  if (body_len >= 126 && body_len <= 65535)
    ws_hdr_len = 4;
  else if (body_len > 65535)
    ws_hdr_len = 10;

  size_t total_ws = ws_hdr_len + body_len;
  struct hbrdp_enc_pkt *p = malloc(sizeof(*p) + total_ws);
  if (!p) return NULL;

  atomic_init(&p->refcnt, 1);
  p->ws_len = total_ws;
  p->is_keyframe = 0;
  p->is_partial = 0;

  uint8_t *w = p->ws_bytes;
  w[0] = 0x82; /* FIN=1, opcode=binary(2) */
  if (ws_hdr_len == 2) {
    w[1] = (uint8_t)body_len;
  } else if (ws_hdr_len == 4) {
    w[1] = 126;
    w[2] = (uint8_t)((body_len >> 8) & 0xff);
    w[3] = (uint8_t)(body_len & 0xff);
  } else {
    w[1] = 127;
    uint64_t bl = (uint64_t)body_len;
    for (int i = 0; i < 8; i++)
      w[2 + i] = (uint8_t)((bl >> ((7 - i) * 8)) & 0xff);
  }

  struct hbrdp_ws_hdr hdr;
  hdr.type = HBRDP_MSG_AUDIO_FRAME;
  hdr.codec = audio_codec;
  hdr.flags = flags;
  hdr.reserved = 0;
  hdr.seq = seq;
  hdr.width = 0;
  hdr.height = 0;
  hdr.capture_ts_us = capture_ts_us;
  hdr.payload_len = total_payload;

  struct hbrdp_audio_hdr ahdr;
  ahdr.sample_rate = sample_rate;
  ahdr.frame_samples = frame_samples;
  ahdr.channels = channels;
  ahdr.bits_per_samp = 16;

  memcpy(w + ws_hdr_len, &hdr, sizeof(hdr));
  memcpy(w + ws_hdr_len + sizeof(hdr), &ahdr, sizeof(ahdr));
  if (payload_len > 0 && payload)
    memcpy(w + ws_hdr_len + sizeof(hdr) + sizeof(ahdr), payload, payload_len);
  return p;
}

static struct hbrdp_enc_pkt *pkt_create_ws_ctrl(uint8_t opcode,
                                                const uint8_t *payload,
                                                size_t len) {
  if (len > 125) len = 125;
  size_t total_ws = 2u + len;
  struct hbrdp_enc_pkt *p = malloc(sizeof(*p) + total_ws);
  if (!p) return NULL;
  atomic_init(&p->refcnt, 1);
  p->ws_len = total_ws;
  p->is_keyframe = 0;
  p->is_partial = 0;
  p->ws_bytes[0] = (uint8_t)(0x80u | (opcode & 0x0fu));
  p->ws_bytes[1] = (uint8_t)len;
  if (len > 0 && payload)
    memcpy(p->ws_bytes + 2, payload, len);
  return p;
}

static struct hbrdp_enc_pkt *pkt_ref(struct hbrdp_enc_pkt *p) {
  if (p) atomic_fetch_add_explicit(&p->refcnt, 1, memory_order_relaxed);
  return p;
}

static void pkt_unref(struct hbrdp_enc_pkt *p) {
  if (!p) return;
  if (atomic_fetch_sub_explicit(&p->refcnt, 1, memory_order_acq_rel) == 1)
    free(p);
}

static void wake_client(struct ws_client *c) {
  uint8_t b = 1;
  ssize_t r = write(c->wakeup_pipe[1], &b, 1);
  (void)r;
}

static int queue_ctrl_pkt(struct ws_client *c, struct hbrdp_enc_pkt *p) {
  if (!p) return -1;
  pthread_mutex_lock(&c->mu);
  int next = (c->ctrl_tail + 1) % CTRL_Q_SIZE;
  if (next == c->ctrl_head) {
    pthread_mutex_unlock(&c->mu);
    pkt_unref(p);
    return -1;
  }
  c->ctrl_q[c->ctrl_tail] = p;
  c->ctrl_tail = next;
  pthread_mutex_unlock(&c->mu);
  wake_client(c);
  return 0;
}

/* Non-blocking transport read/write wrappers.
 * Return >0 bytes, 0 on clean EOF, CONN_IO_WANT_READ/WANT_WRITE/ENOBUFS, or CONN_IO_ERR. */
static ssize_t conn_nb_read(struct conn_ctx *c, uint8_t *buf, size_t len) {
  if (!c->is_tls) {
    ssize_t r = recv(c->fd, buf, len, 0);
    if (r >= 0) return r;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
      return CONN_IO_WANT_READ;
    return CONN_IO_ERR;
  }
  int r = mbedtls_ssl_read(&c->ssl, buf, len);
  if (r > 0) return r;
  if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
  if (r == MBEDTLS_ERR_SSL_WANT_READ) return CONN_IO_WANT_READ;
  if (r == MBEDTLS_ERR_SSL_WANT_WRITE) return CONN_IO_WANT_WRITE;
  return CONN_IO_ERR;
}

static ssize_t conn_nb_write(struct conn_ctx *c, const uint8_t *buf, size_t len) {
  if (!c->is_tls) {
    ssize_t r = send(c->fd, buf, len, MSG_NOSIGNAL);
    if (r > 0) return r;
    if (r == 0) return CONN_IO_ERR;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
      return CONN_IO_WANT_WRITE;
    if (errno == ENOBUFS)
      return CONN_IO_ENOBUFS;
    return CONN_IO_ERR;
  }
  int r = mbedtls_ssl_write(&c->ssl, buf, len);
  if (r > 0) return r;
  if (r == 0) return CONN_IO_ERR;
  if (r == MBEDTLS_ERR_SSL_WANT_READ) return CONN_IO_WANT_READ;
  if (r == MBEDTLS_ERR_SSL_WANT_WRITE) return CONN_IO_WANT_WRITE;
  return CONN_IO_ERR;
}

/* Blocking-with-total-deadline read/write for HTTP request/response phase. */
static ssize_t conn_read_until(struct conn_ctx *c, uint8_t *buf, size_t len,
                               uint64_t deadline_us) {
  int zero_prog = 0;
  for (;;) {
    if (c->srv && atomic_load(&c->srv->stopping)) return -1;
    if (c->is_tls && mbedtls_ssl_get_bytes_avail(&c->ssl) > 0)
      return conn_nb_read(c, buf, len);
    ssize_t r = conn_nb_read(c, buf, len);
    if (r >= 0 || r == CONN_IO_ERR) return r;
    uint64_t cur = now_us();
    if (cur >= deadline_us) return -1;
    if (r == CONN_IO_ENOBUFS) {
      uint64_t rem_us = deadline_us - cur;
      usleep(rem_us < 5000ull ? (useconds_t)rem_us : 5000u);
      continue;
    }
    int rem_ms = (int)((deadline_us - cur + 999ull) / 1000ull);
    if (rem_ms < 1) rem_ms = 1;
    if (rem_ms > 250) rem_ms = 250;
    struct pollfd pfd = {
      .fd = c->fd,
      .events = (short)(r == CONN_IO_WANT_WRITE ? POLLOUT : POLLIN),
    };
    int pr = poll(&pfd, 1, rem_ms);
    if (pr < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (pr == 0) continue;
    if ((pfd.revents & (POLLERR | POLLNVAL)) &&
        !(pfd.revents & (POLLIN | POLLOUT)))
      return -1;
    if (r == CONN_IO_WANT_WRITE && ++zero_prog > 4)
      usleep(5000);
  }
}

static int conn_write_all_until(struct conn_ctx *c, const uint8_t *buf,
                                size_t len, uint64_t deadline_us) {
  size_t off = 0;
  int zero_prog = 0;
  while (off < len) {
    if (c->srv && atomic_load(&c->srv->stopping)) return -1;
    ssize_t w = conn_nb_write(c, buf + off, len - off);
    if (w > 0) {
      off += (size_t)w;
      zero_prog = 0;
      continue;
    }
    if (w == CONN_IO_ERR || w == 0) return -1;
    uint64_t cur = now_us();
    if (cur >= deadline_us) return -1;
    if (w == CONN_IO_ENOBUFS) {
      uint64_t rem_us = deadline_us - cur;
      usleep(rem_us < 5000ull ? (useconds_t)rem_us : 5000u);
      continue;
    }
    int rem_ms = (int)((deadline_us - cur + 999ull) / 1000ull);
    if (rem_ms < 1) rem_ms = 1;
    if (rem_ms > 250) rem_ms = 250;
    struct pollfd pfd = {
      .fd = c->fd,
      .events = (short)(w == CONN_IO_WANT_READ ? POLLIN : POLLOUT),
    };
    int pr = poll(&pfd, 1, rem_ms);
    if (pr < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (pr == 0) continue;
    if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) &&
        !(pfd.revents & POLLIN))
      return -1;
    if (++zero_prog > 4)
      usleep(5000);
  }
  return 0;
}

static int conn_write_all_tmo(struct conn_ctx *c, const uint8_t *buf, size_t len,
                              int timeout_ms) {
  uint64_t deadline_us = now_us() + (uint64_t)timeout_ms * 1000ull;
  return conn_write_all_until(c, buf, len, deadline_us);
}

static int conn_tls_handshake(struct conn_ctx *c, int timeout_ms) {
  uint64_t deadline = now_us() + (uint64_t)timeout_ms * 1000ull;
  int zero_prog = 0;
  for (;;) {
    if (c->srv && atomic_load(&c->srv->stopping)) return -1;
    int r = mbedtls_ssl_handshake(&c->ssl);
    if (r == 0) return 0;
    if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE)
      return -1;
    uint64_t cur = now_us();
    if (cur >= deadline) return -1;
    int rem_ms = (int)((deadline - cur + 999ull) / 1000ull);
    if (rem_ms < 1) rem_ms = 1;
    if (rem_ms > 250) rem_ms = 250;
    struct pollfd pfd = {
      .fd = c->fd,
      .events = (short)(r == MBEDTLS_ERR_SSL_WANT_WRITE ? POLLOUT : POLLIN),
    };
    int pr = poll(&pfd, 1, rem_ms);
    if (pr < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (pr == 0) continue;
    if ((pfd.revents & (POLLERR | POLLNVAL)) &&
        !(pfd.revents & (POLLIN | POLLOUT)))
      return -1;
    if (r == MBEDTLS_ERR_SSL_WANT_WRITE && ++zero_prog > 8)
      usleep(5000);
  }
}

static int ci_strncasecmp(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; i++) {
    unsigned char ca = (unsigned char)tolower((unsigned char)a[i]);
    unsigned char cb = (unsigned char)tolower((unsigned char)b[i]);
    if (ca != cb) return (int)ca - (int)cb;
    if (ca == 0) return 0;
  }
  return 0;
}

static const char *find_header(const char *hdrs, const char *name, char *out,
                               size_t out_cap) {
  size_t nlen = strlen(name);
  const char *p = hdrs;
  while (*p) {
    const char *eol = strstr(p, "\r\n");
    if (!eol) break;
    if (eol == p) break;
    if ((size_t)(eol - p) > nlen + 1 &&
        ci_strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
      const char *val = p + nlen + 1;
      while (val < eol && (*val == ' ' || *val == '\t')) val++;
      const char *end = eol;
      while (end > val && (end[-1] == ' ' || end[-1] == '\t')) end--;
      size_t vlen = (size_t)(end - val);
      if (vlen >= out_cap) vlen = out_cap - 1;
      memcpy(out, val, vlen);
      out[vlen] = '\0';
      return out;
    }
    p = eol + 2;
  }
  return NULL;
}

/* Minimal safe JSON string field extractor: finds `"key":"value"` in flat JSON. */
static int json_get_string(const char *json, const char *key, char *out,
                           size_t out_cap) {
  size_t klen = strlen(key);
  const char *p = json;
  while (*p) {
    if (*p != '"') {
      p++;
      continue;
    }
    p++;
    if (strncmp(p, key, klen) == 0 && p[klen] == '"') {
      p += klen + 1;
      while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
      if (*p != ':') continue;
      p++;
      while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
      if (*p != '"') return -1;
      p++;
      size_t o = 0;
      while (*p && *p != '"') {
        char ch = *p++;
        if (ch == '\\') {
          if (!*p) return -1;
          char esc = *p++;
          if (esc == 'n') ch = '\n';
          else if (esc == 'r') ch = '\r';
          else if (esc == 't') ch = '\t';
          else ch = esc;
        }
        if (o + 1 < out_cap)
          out[o++] = ch;
      }
      if (*p != '"') return -1;
      out[o] = '\0';
      return 0;
    }
    while (*p && *p != '"') {
      if (*p == '\\' && p[1]) p += 2;
      else p++;
    }
    if (*p == '"') p++;
  }
  return -1;
}

static void send_http_json(struct conn_ctx *c, int code, const char *status_text,
                           const char *extra_hdrs, const char *json_body) {
  size_t blen = json_body ? strlen(json_body) : 0;
  char hdr[1024];
  int hlen = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 %d %s\r\n"
                      "Content-Type: application/json\r\n"
                      "Content-Length: %zu\r\n"
                      "Cache-Control: no-store\r\n"
                      "Connection: close\r\n"
                      "%s"
                      "\r\n",
                      code, status_text, blen, extra_hdrs ? extra_hdrs : "");
  if (hlen > 0)
    (void)conn_write_all_tmo(c, (const uint8_t *)hdr, (size_t)hlen, 5000);
  if (blen > 0)
    (void)conn_write_all_tmo(c, (const uint8_t *)json_body, blen, 5000);
}

static const char *mime_for_path(const char *path) {
  const char *dot = strrchr(path, '.');
  if (!dot) return "application/octet-stream";
  if (strcmp(dot, ".html") == 0 || strcmp(dot, ".htm") == 0)
    return "text/html; charset=utf-8";
  if (strcmp(dot, ".js") == 0 || strcmp(dot, ".mjs") == 0)
    return "application/javascript; charset=utf-8";
  if (strcmp(dot, ".wasm") == 0)
    return "application/wasm";
  if (strcmp(dot, ".css") == 0)
    return "text/css; charset=utf-8";
  if (strcmp(dot, ".json") == 0)
    return "application/json";
  if (strcmp(dot, ".svg") == 0)
    return "image/svg+xml";
  if (strcmp(dot, ".png") == 0)
    return "image/png";
  if (strcmp(dot, ".ico") == 0)
    return "image/x-icon";
  return "application/octet-stream";
}

static void serve_static_file(struct conn_ctx *c, const char *req_path) {
  const char *www = c->srv->cfg.www_dir;
  if (!www || !www[0]) {
    send_http_json(c, 404, "Not Found", NULL, "{\"error\":\"www dir not configured\"}");
    return;
  }

  /* Strip query string if any. */
  char clean[256];
  size_t plen = 0;
  while (req_path[plen] && req_path[plen] != '?' && plen + 1 < sizeof(clean)) {
    clean[plen] = req_path[plen];
    plen++;
  }
  clean[plen] = '\0';

  if (strcmp(clean, "/") == 0)
    snprintf(clean, sizeof(clean), "/index.html");

  /* Reject path traversal or backslashes. */
  if (clean[0] != '/' || strstr(clean, "..") != NULL || strchr(clean, '\\') != NULL) {
    send_http_json(c, 403, "Forbidden", NULL, "{\"error\":\"forbidden\"}");
    return;
  }

  char full[512];
  snprintf(full, sizeof(full), "%s%s", www, clean);
  struct stat st;
  if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
    send_http_json(c, 404, "Not Found", NULL, "{\"error\":\"not found\"}");
    return;
  }

  int fd = open(full, O_RDONLY);
  if (fd < 0) {
    send_http_json(c, 404, "Not Found", NULL, "{\"error\":\"open failed\"}");
    return;
  }

  char hdr[512];
  int hlen = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 200 OK\r\n"
                      "Content-Type: %s\r\n"
                      "Content-Length: %lld\r\n"
                      "Cache-Control: no-cache\r\n"
                      "Connection: close\r\n\r\n",
                      mime_for_path(full), (long long)st.st_size);
  uint64_t file_dl = now_us() + 60000ull * 1000ull;
  if (hlen > 0 && conn_write_all_until(c, (const uint8_t *)hdr, (size_t)hlen, file_dl) == 0) {
    uint8_t buf[32768];
    ssize_t nr;
    while ((nr = read(fd, buf, sizeof(buf))) > 0) {
      uint64_t chunk_dl = now_us() + 10000ull * 1000ull;
      if (chunk_dl > file_dl) chunk_dl = file_dl;
      if (conn_write_all_until(c, buf, (size_t)nr, chunk_dl) != 0)
        break;
    }
  }
  close(fd);
}

static uint32_t srv_compute_server_caps(struct hbrdp_srv *srv) {
  uint32_t scaps = HBRDP_SCAP_H264 | HBRDP_SCAP_MJPEG |
                   HBRDP_SCAP_DIRTY_RECTS | HBRDP_SCAP_CLIPBOARD;
  if (srv && srv->cfg.audio_enabled) {
    scaps |= HBRDP_SCAP_AUDIO_PCM;
    if (srv->cfg.opus_available)
      scaps |= HBRDP_SCAP_AUDIO_OPUS;
  }
  if (srv && srv->cfg.cap) {
    uint32_t kc = hbrdp_cap_get_kcaps(srv->cfg.cap);
    if (kc & HBRDP_KCAP_ZC_BO)      scaps |= HBRDP_SCAP_ZERO_COPY;
    if (kc & HBRDP_KCAP_GPU_CE_DMA) scaps |= HBRDP_SCAP_GPU_CE;
    if (kc & HBRDP_KCAP_NVENC_HW)   scaps |= HBRDP_SCAP_NVENC_HW;
    if (hbrdp_cap_is_mock(srv->cfg.cap) || srv->cfg.x11 != NULL)
      scaps |= HBRDP_SCAP_RESIZE;
  }
  return scaps;
}

static struct ws_client *register_ws_client(struct hbrdp_srv *srv, int is_tls) {
  pthread_mutex_lock(&srv->clients_mu);
  struct ws_client *slot = NULL;
  for (int i = 0; i < MAX_WS_CLIENTS; i++) {
    if (!srv->clients[i].in_use) {
      slot = &srv->clients[i];
      break;
    }
  }
  if (!slot) {
    pthread_mutex_unlock(&srv->clients_mu);
    return NULL;
  }
  if (make_nonblock_pipe(slot->wakeup_pipe) != 0) {
    pthread_mutex_unlock(&srv->clients_mu);
    return NULL;
  }
  pthread_mutex_init(&slot->mu, NULL);
  slot->in_use = 1;
  slot->active = 1;
  slot->hello_seen = 0;
  slot->default_codec = is_tls ? HBRDP_CODEC_H264_ANNEXB : HBRDP_CODEC_MJPEG_SLICES;
  slot->codec = 0; /* wait for CLIENT_HELLO (150ms passive fallback) */
  slot->target_fps = (uint8_t)srv->cfg.target_fps;
  slot->max_bitrate_mbps = (uint16_t)srv->cfg.bitrate_mbps;
  slot->caps = is_tls ? HBRDP_CAP_WEBCODECS : HBRDP_CAP_WASM_SIMD;
  slot->need_full_mjpeg = 1;
  slot->need_idr = 0;
  atomic_init(&slot->tx_stalled, 0);
  slot->ctrl_head = 0;
  slot->ctrl_tail = 0;
  slot->pending_video = NULL;
  slot->prev_buttons_mask = 0;
  slot->audio_enabled = 0;
  slot->audio_codec = HBRDP_ACODEC_NONE;
  slot->audio_pref = 0;
  slot->audio_ctl_seen = 0;
  slot->audio_muted = 0;
  slot->audio_need_discont = 0;
  slot->audio_head = 0;
  slot->audio_tail = 0;
  memset(slot->audio_q, 0, sizeof(slot->audio_q));

  srv->num_clients++;
  pthread_cond_broadcast(&srv->clients_cv);
  pthread_cond_broadcast(&srv->tx_cv);
  pthread_mutex_unlock(&srv->clients_mu);
  return slot;
}

static void unregister_ws_client(struct hbrdp_srv *srv, struct ws_client *c) {
  if (!c) return;
  /* Phase 1: mark inactive under clients_mu so broadcasts/waiters stop touching c,
   * while keeping in_use=1 so register_ws_client() cannot reuse the slot yet. */
  pthread_mutex_lock(&srv->clients_mu);
  c->active = 0;
  c->audio_enabled = 0;
  c->need_idr = 0;
  atomic_store_explicit(&c->tx_stalled, 0, memory_order_release);
  if (srv->num_clients > 0)
    srv->num_clients--;
  pthread_cond_broadcast(&srv->clients_cv);
  pthread_cond_broadcast(&srv->tx_cv);
  pthread_mutex_unlock(&srv->clients_mu);

  /* Phase 2: exclusively own c; drain queues, destroy mutex, close pipe fds. */
  pthread_mutex_lock(&c->mu);
  while (c->ctrl_head != c->ctrl_tail) {
    pkt_unref(c->ctrl_q[c->ctrl_head]);
    c->ctrl_q[c->ctrl_head] = NULL;
    c->ctrl_head = (c->ctrl_head + 1) % CTRL_Q_SIZE;
  }
  while (c->audio_head != c->audio_tail) {
    pkt_unref(c->audio_q[c->audio_head]);
    c->audio_q[c->audio_head] = NULL;
    c->audio_head = (c->audio_head + 1) % AUDIO_Q_SIZE;
  }
  pkt_unref(c->pending_video);
  c->pending_video = NULL;
  pthread_mutex_unlock(&c->mu);
  pthread_mutex_destroy(&c->mu);

  if (c->wakeup_pipe[0] >= 0) close(c->wakeup_pipe[0]);
  if (c->wakeup_pipe[1] >= 0) close(c->wakeup_pipe[1]);
  c->wakeup_pipe[0] = -1;
  c->wakeup_pipe[1] = -1;

  /* Phase 3: release slot for reuse now that teardown is complete. */
  pthread_mutex_lock(&srv->clients_mu);
  c->in_use = 0;
  pthread_cond_broadcast(&srv->clients_cv);
  pthread_mutex_unlock(&srv->clients_mu);
}

static void srv_effective_dims(struct hbrdp_srv *srv,
                               uint16_t *cur_w, uint16_t *cur_h,
                               uint16_t *max_w, uint16_t *max_h) {
  uint32_t cw = 0, ch = 0, mw = 0, mh = 0;
  hbrdp_cap_get_dims(srv->cfg.cap, &cw, &ch);
  hbrdp_cap_get_max_dims(srv->cfg.cap, &mw, &mh);
  if (srv->cfg.x11) {
    uint16_t xw = 0, xh = 0, xmw = 0, xmh = 0;
    int have_rr = 0;
    if (hbrdp_x11_get_state(srv->cfg.x11, &xw, &xh, &xmw, &xmh, &have_rr, NULL) && have_rr) {
      if (xmw > 0 && xmw < mw) mw = xmw;
      if (xmh > 0 && xmh < mh) mh = xmh;
    }
  }
  if (cur_w) *cur_w = (uint16_t)cw;
  if (cur_h) *cur_h = (uint16_t)ch;
  if (max_w) *max_w = (uint16_t)mw;
  if (max_h) *max_h = (uint16_t)mh;
}

static struct hbrdp_enc_pkt *make_clipboard_pkt(struct hbrdp_srv *srv,
                                                uint8_t selection,
                                                const char *utf8, size_t len) {
  if (len > HBRDP_CLIP_MAX_BYTES) len = HBRDP_CLIP_MAX_BYTES;
  size_t plen = sizeof(struct hbrdp_clip_hdr) + len;
  uint8_t *buf = malloc(plen);
  if (!buf) return NULL;
  uint32_t seq = (uint32_t)atomic_fetch_add(&srv->clip_seq, 1) + 1u;
  struct hbrdp_clip_hdr ch;
  ch.format = HBRDP_CLIP_FMT_UTF8;
  ch.selection = selection;
  ch.flags = 0;
  ch.clip_seq = seq;
  memcpy(buf, &ch, sizeof(ch));
  if (len > 0 && utf8)
    memcpy(buf + sizeof(ch), utf8, len);
  struct hbrdp_enc_pkt *pkt = pkt_create(HBRDP_MSG_CLIPBOARD, 0, 0, seq,
                                         0, 0, now_us(), buf, (uint32_t)plen);
  free(buf);
  return pkt;
}

static struct hbrdp_enc_pkt *make_resize_pkt(uint16_t req_id, uint8_t status,
                                             uint16_t w, uint16_t h,
                                             uint16_t max_w, uint16_t max_h) {
  struct hbrdp_display_resize_ack ack;
  ack.req_id = req_id;
  ack.status = status;
  ack.flags = 0;
  ack.width = w;
  ack.height = h;
  ack.max_width = max_w;
  ack.max_height = max_h;
  return pkt_create(HBRDP_MSG_DISPLAY_RESIZE, 0, 0, req_id,
                    w, h, now_us(), (const uint8_t *)&ack, sizeof(ack));
}

static void broadcast_clipboard_internal(struct hbrdp_srv *srv,
                                         struct ws_client *exclude,
                                         uint8_t selection,
                                         const char *utf8, size_t len) {
  struct hbrdp_enc_pkt *pkt = make_clipboard_pkt(srv, selection, utf8, len);
  if (!pkt) return;
  pthread_mutex_lock(&srv->clients_mu);
  for (int i = 0; i < MAX_WS_CLIENTS; i++) {
    struct ws_client *c = &srv->clients[i];
    if (!c->active || c == exclude) continue;
    if (!(c->caps & HBRDP_CAP_CLIPBOARD)) continue;
    (void)queue_ctrl_pkt(c, pkt_ref(pkt));
  }
  pthread_mutex_unlock(&srv->clients_mu);
  pkt_unref(pkt);
}

static uint8_t negotiate_audio_codec(const struct hbrdp_srv *srv, uint8_t client_caps,
                                     uint8_t pref_codec) {
  if (!srv->cfg.audio_enabled)
    return HBRDP_ACODEC_NONE;
  if (pref_codec == HBRDP_ACODEC_PCM_S16LE)
    return HBRDP_ACODEC_PCM_S16LE;
  if (pref_codec == HBRDP_ACODEC_OPUS)
    return srv->cfg.opus_available ? HBRDP_ACODEC_OPUS : HBRDP_ACODEC_PCM_S16LE;
  if ((client_caps & HBRDP_CAP_AUDIO_OPUS) && srv->cfg.opus_available)
    return HBRDP_ACODEC_OPUS;
  if (client_caps & HBRDP_CAP_AUDIO_PCM)
    return HBRDP_ACODEC_PCM_S16LE;
  return HBRDP_ACODEC_NONE;
}

static void handle_c2s_message(struct hbrdp_srv *srv, struct ws_client *wc,
                               const uint8_t *msg, size_t len) {
  if (len == 0) return;
  uint8_t type = msg[0];
  switch (type) {
  case HBRDP_C2S_CLIENT_HELLO: {
    if (len < sizeof(struct hbrdp_c2s_hello)) return;
    struct hbrdp_c2s_hello h;
    memcpy(&h, msg, sizeof(h));

    uint8_t chosen = HBRDP_CODEC_H264_ANNEXB;
    if (h.pref_codec == HBRDP_CODEC_MJPEG_SLICES)
      chosen = HBRDP_CODEC_MJPEG_SLICES;
    else if (h.pref_codec == HBRDP_CODEC_H264_ANNEXB)
      chosen = HBRDP_CODEC_H264_ANNEXB;
    else /* AUTO */
      chosen = (h.caps & HBRDP_CAP_WEBCODECS) ? HBRDP_CODEC_H264_ANNEXB
                                              : HBRDP_CODEC_MJPEG_SLICES;

    uint32_t fps = h.target_fps;
    if (fps < 15) fps = srv->cfg.target_fps;
    if (fps > 120) fps = 120;

    uint32_t mbps = h.max_bitrate_mbps;
    if (mbps < 1) mbps = srv->cfg.bitrate_mbps;
    if (mbps > 50) mbps = 50;

    pthread_mutex_lock(&srv->clients_mu);
    uint8_t old_codec = wc->codec;
    wc->hello_seen = 1;
    wc->codec = chosen;
    wc->target_fps = (uint8_t)fps;
    wc->max_bitrate_mbps = (uint16_t)mbps;
    wc->caps = h.caps;
    wc->need_full_mjpeg = 1;
    if (old_codec != chosen) {
      /* Purge any queued video frame from the previous codec before switch. */
      pthread_mutex_lock(&wc->mu);
      if (wc->pending_video) {
        pkt_unref(wc->pending_video);
        wc->pending_video = NULL;
      }
      pthread_mutex_unlock(&wc->mu);
    }
    uint8_t acodec = negotiate_audio_codec(srv, h.caps, wc->audio_pref);
    wc->audio_codec = acodec;
    wc->audio_enabled = (acodec != HBRDP_ACODEC_NONE && !wc->audio_muted) ? 1 : 0;
    srv->neg_fps = fps;
    srv->neg_bitrate_mbps = mbps;
    srv->force_idr = 1;
    pthread_cond_broadcast(&srv->clients_cv);
    pthread_cond_broadcast(&srv->tx_cv);
    pthread_mutex_unlock(&srv->clients_mu);

    uint16_t cur_w = 0, cur_h = 0, max_w = 0, max_h = 0;
    srv_effective_dims(srv, &cur_w, &cur_h, &max_w, &max_h);

    struct hbrdp_hello_ack ack;
    ack.codec = chosen;
    ack.target_fps = (uint8_t)fps;
    ack.max_bitrate_mbps = (uint16_t)mbps;
    ack.server_caps = srv_compute_server_caps(srv);

    struct hbrdp_enc_pkt *p = pkt_create(HBRDP_MSG_HELLO_ACK, chosen, 0, 0,
                                         cur_w, cur_h, now_us(),
                                         (const uint8_t *)&ack, sizeof(ack));
    (void)queue_ctrl_pkt(wc, p);

    if (h.caps & HBRDP_CAP_RESIZE) {
      (void)queue_ctrl_pkt(wc, make_resize_pkt(0, HBRDP_RESIZE_OK,
                                               cur_w, cur_h, max_w, max_h));
    }
    if ((h.caps & HBRDP_CAP_CLIPBOARD) && srv->cfg.x11) {
      char *cbuf = malloc(HBRDP_CLIP_MAX_BYTES + 1);
      if (cbuf) {
        size_t clen = hbrdp_x11_get_clipboard(srv->cfg.x11, cbuf,
                                              HBRDP_CLIP_MAX_BYTES + 1, NULL);
        if (clen > 0) {
          (void)queue_ctrl_pkt(wc, make_clipboard_pkt(srv, HBRDP_CLIP_SEL_CLIPBOARD,
                                                      cbuf, clen));
        }
        free(cbuf);
      }
    }
    break;
  }
  case HBRDP_C2S_KEY_EVENT: {
    if (len < sizeof(struct hbrdp_c2s_key)) return;
    struct hbrdp_c2s_key k;
    memcpy(&k, msg, sizeof(k));
    hbrdp_cap_inject_key(srv->cfg.cap, k.linux_keycode, k.pressed);
    break;
  }
  case HBRDP_C2S_MOUSE_ABS: {
    if (len < sizeof(struct hbrdp_c2s_mouse_abs)) return;
    struct hbrdp_c2s_mouse_abs m;
    memcpy(&m, msg, sizeof(m));
    hbrdp_cap_inject_mouse_abs(srv->cfg.cap, m.x_norm, m.y_norm,
                               m.buttons_mask, m.wheel, &wc->prev_buttons_mask);
    break;
  }
  case HBRDP_C2S_MOUSE_REL: {
    if (len < sizeof(struct hbrdp_c2s_mouse_rel)) return;
    struct hbrdp_c2s_mouse_rel m;
    memcpy(&m, msg, sizeof(m));
    hbrdp_cap_inject_mouse_rel(srv->cfg.cap, m.dx, m.dy, m.buttons_mask,
                               m.wheel, &wc->prev_buttons_mask);
    break;
  }
  case HBRDP_C2S_MOUSE_BTN: {
    if (len < sizeof(struct hbrdp_c2s_mouse_btn)) return;
    struct hbrdp_c2s_mouse_btn m;
    memcpy(&m, msg, sizeof(m));
    uint8_t bit = 0;
    if (m.linux_btn_code == 0x110) bit = (uint8_t)(1u << 0);
    else if (m.linux_btn_code == 0x111) bit = (uint8_t)(1u << 1);
    else if (m.linux_btn_code == 0x112) bit = (uint8_t)(1u << 2);
    else if (m.linux_btn_code == 0x113) bit = (uint8_t)(1u << 3);
    else if (m.linux_btn_code == 0x114) bit = (uint8_t)(1u << 4);
    if (bit) {
      if (m.pressed) wc->prev_buttons_mask |= bit;
      else wc->prev_buttons_mask &= (uint8_t)~bit;
    }
    hbrdp_cap_inject_mouse_btn(srv->cfg.cap, m.linux_btn_code, m.pressed);
    break;
  }
  case HBRDP_C2S_REQUEST_KEYFRAME:
    pthread_mutex_lock(&srv->clients_mu);
    wc->need_full_mjpeg = 1;
    srv->force_idr = 1;
    pthread_cond_broadcast(&srv->tx_cv);
    pthread_mutex_unlock(&srv->clients_mu);
    break;
  case HBRDP_C2S_PING: {
    if (len < sizeof(struct hbrdp_c2s_ping)) return;
    struct hbrdp_c2s_ping pg;
    memcpy(&pg, msg, sizeof(pg));
    struct hbrdp_pong_payload pong = { .client_ts_us = pg.client_ts_us };
    struct hbrdp_enc_pkt *p = pkt_create(HBRDP_MSG_PONG, wc->codec, 0, 0,
                                         0, 0, now_us(),
                                         (const uint8_t *)&pong, sizeof(pong));
    (void)queue_ctrl_pkt(wc, p);
    break;
  }
  case HBRDP_C2S_CLIPBOARD: {
    if (len < sizeof(struct hbrdp_c2s_clipboard)) return;
    struct hbrdp_c2s_clipboard ch;
    memcpy(&ch, msg, sizeof(ch));
    if (ch.format != HBRDP_CLIP_FMT_UTF8) return;
    if (ch.text_len > HBRDP_CLIP_MAX_BYTES) return;
    if (sizeof(ch) + (size_t)ch.text_len > len) return;

    const char *text = (const char *)(msg + sizeof(ch));
    uint8_t sel = (ch.selection == HBRDP_CLIP_SEL_PRIMARY)
                    ? HBRDP_CLIP_SEL_PRIMARY
                    : HBRDP_CLIP_SEL_CLIPBOARD;
    int changed = 1;
    if (srv->cfg.x11) {
      changed = hbrdp_x11_set_clipboard(srv->cfg.x11, sel, text, ch.text_len);
      if (changed < 0) return;
    }
    if (changed > 0)
      broadcast_clipboard_internal(srv, wc, sel, text, ch.text_len);
    break;
  }
  case HBRDP_C2S_CLIENT_RESIZE: {
    if (len < sizeof(struct hbrdp_c2s_resize)) return;
    struct hbrdp_c2s_resize rq;
    memcpy(&rq, msg, sizeof(rq));

    pthread_mutex_lock(&srv->resize_mu);
    uint32_t cap_w = 0, cap_h = 0, cap_max_w = 0, cap_max_h = 0;
    hbrdp_cap_get_dims(srv->cfg.cap, &cap_w, &cap_h);
    hbrdp_cap_get_max_dims(srv->cfg.cap, &cap_max_w, &cap_max_h);

    uint16_t out_w = (uint16_t)cap_w;
    uint16_t out_h = (uint16_t)cap_h;
    uint16_t max_w = (uint16_t)cap_max_w;
    uint16_t max_h = (uint16_t)cap_max_h;
    uint8_t status = HBRDP_RESIZE_UNSUPPORTED;

    int x11_rr = 0;
    if (srv->cfg.x11 &&
        hbrdp_x11_get_state(srv->cfg.x11, NULL, NULL, NULL, NULL, &x11_rr, NULL) &&
        x11_rr) {
      uint16_t x_mw = max_w, x_mh = max_h;
      int rc = hbrdp_x11_request_resize(srv->cfg.x11, rq.width, rq.height,
                                        &out_w, &out_h, &x_mw, &x_mh);
      if (x_mw > 0 && x_mw < max_w) max_w = x_mw;
      if (x_mh > 0 && x_mh < max_h) max_h = x_mh;
      status = (uint8_t)rc;
      if (status == HBRDP_RESIZE_OK || status == HBRDP_RESIZE_CLAMPED) {
        if (hbrdp_cap_set_content_size(srv->cfg.cap, out_w, out_h) != 0)
          status = HBRDP_RESIZE_FAILED;
      }
    } else if (hbrdp_cap_is_mock(srv->cfg.cap)) {
      uint32_t w = rq.width;
      uint32_t h_px = rq.height;
      if (w < HBRDP_RESIZE_MIN_W) w = HBRDP_RESIZE_MIN_W;
      if (h_px < HBRDP_RESIZE_MIN_H) h_px = HBRDP_RESIZE_MIN_H;
      if (w > cap_max_w) w = cap_max_w;
      if (h_px > cap_max_h) h_px = cap_max_h;
      w &= ~1u;
      h_px &= ~1u;
      if (w < HBRDP_RESIZE_MIN_W) w = HBRDP_RESIZE_MIN_W;
      if (h_px < HBRDP_RESIZE_MIN_H) h_px = HBRDP_RESIZE_MIN_H;
      out_w = (uint16_t)w;
      out_h = (uint16_t)h_px;
      status = (out_w == rq.width && out_h == rq.height)
                 ? HBRDP_RESIZE_OK : HBRDP_RESIZE_CLAMPED;
      if (hbrdp_cap_set_content_size(srv->cfg.cap, out_w, out_h) != 0)
        status = HBRDP_RESIZE_FAILED;
    }
    pthread_mutex_unlock(&srv->resize_mu);

    if (status == HBRDP_RESIZE_OK || status == HBRDP_RESIZE_CLAMPED) {
      hbrdp_srv_broadcast_resize(srv, rq.req_id, status, out_w, out_h, max_w, max_h);
    } else {
      (void)queue_ctrl_pkt(wc, make_resize_pkt(rq.req_id, status,
                                               out_w, out_h, max_w, max_h));
    }
    break;
  }
  case HBRDP_C2S_AUDIO_CTL: {
    if (len < sizeof(struct hbrdp_c2s_audio_ctl)) return;
    struct hbrdp_c2s_audio_ctl ctl;
    memcpy(&ctl, msg, sizeof(ctl));
    int want_on = (ctl.flags & HBRDP_AUDIO_CTL_ENABLE) ? 1 : 0;
    pthread_mutex_lock(&srv->clients_mu);
    wc->audio_ctl_seen = 1;
    wc->audio_muted = want_on ? 0 : 1;
    wc->audio_pref = ctl.pref_codec;
    uint8_t ac = negotiate_audio_codec(srv, wc->caps, ctl.pref_codec);
    if (ac == HBRDP_ACODEC_NONE && want_on && srv->cfg.audio_enabled)
      ac = srv->cfg.opus_available ? HBRDP_ACODEC_OPUS : HBRDP_ACODEC_PCM_S16LE;
    wc->audio_codec = ac;
    wc->audio_enabled = (want_on && ac != HBRDP_ACODEC_NONE) ? 1 : 0;
    pthread_mutex_lock(&wc->mu);
    if (!wc->audio_enabled) {
      while (wc->audio_head != wc->audio_tail) {
        pkt_unref(wc->audio_q[wc->audio_head]);
        wc->audio_q[wc->audio_head] = NULL;
        wc->audio_head = (wc->audio_head + 1) % AUDIO_Q_SIZE;
      }
    } else {
      wc->audio_need_discont = 1;
    }
    pthread_mutex_unlock(&wc->mu);
    pthread_cond_broadcast(&srv->clients_cv);
    pthread_mutex_unlock(&srv->clients_mu);
    break;
  }
  default:
    break;
  }
}

static struct hbrdp_enc_pkt *dequeue_next_pkt(struct hbrdp_srv *srv,
                                              struct ws_client *wc) {
  struct hbrdp_enc_pkt *p = NULL;
  int took_video = 0;
  pthread_mutex_lock(&wc->mu);
  if (wc->ctrl_head != wc->ctrl_tail) {
    p = wc->ctrl_q[wc->ctrl_head];
    wc->ctrl_q[wc->ctrl_head] = NULL;
    wc->ctrl_head = (wc->ctrl_head + 1) % CTRL_Q_SIZE;
  } else if (wc->audio_head != wc->audio_tail) {
    p = wc->audio_q[wc->audio_head];
    wc->audio_q[wc->audio_head] = NULL;
    wc->audio_head = (wc->audio_head + 1) % AUDIO_Q_SIZE;
  } else if (wc->pending_video) {
    p = wc->pending_video;
    wc->pending_video = NULL;
    took_video = 1;
  }
  pthread_mutex_unlock(&wc->mu);

  if (took_video) {
    /* Dekker pair with hbrdp_srv_wait_video_ready(): lock order strictly
     * clients_mu -> c->mu (c->mu is already released above). */
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&srv->video_waiters, memory_order_seq_cst) > 0) {
      pthread_mutex_lock(&srv->clients_mu);
      pthread_cond_broadcast(&srv->tx_cv);
      pthread_mutex_unlock(&srv->clients_mu);
    }
  }
  return p;
}

static void ws_send_ctrl_raw(struct conn_ctx *c, uint8_t opcode,
                             const uint8_t *payload, size_t len) {
  if (len > 125) len = 125;
  uint8_t buf[127];
  buf[0] = (uint8_t)(0x80u | (opcode & 0x0fu));
  buf[1] = (uint8_t)len;
  if (len > 0 && payload) memcpy(buf + 2, payload, len);
  (void)conn_write_all_tmo(c, buf, 2 + len, 250);
}

static void ws_client_loop(struct conn_ctx *c, const uint8_t *init_rx,
                           size_t init_rx_len) {
  struct hbrdp_srv *srv = c->srv;
  struct ws_client *wc = register_ws_client(srv, c->is_tls);
  if (!wc) return;

  uint8_t *rx_buf = malloc(WS_RX_MAX);
  if (!rx_buf) {
    unregister_ws_client(srv, wc);
    return;
  }
  size_t rx_len = 0;
  if (init_rx && init_rx_len > 0) {
    if (init_rx_len > WS_RX_MAX) init_rx_len = WS_RX_MAX;
    memcpy(rx_buf, init_rx, init_rx_len);
    rx_len = init_rx_len;
  }

  struct hbrdp_enc_pkt *cur_pkt = NULL;
  size_t cur_off = 0;
  uint64_t connect_us = now_us();
  uint64_t last_stats_us = connect_us;
  uint64_t last_rx_us = connect_us;
  uint64_t last_ping_us = 0;
  uint64_t tx_stall_since_us = 0;

  uint64_t ping_idle_us = (uint64_t)(srv->cfg.ws_ping_idle_ms
                                       ? srv->cfg.ws_ping_idle_ms
                                       : DEFAULT_WS_PING_IDLE_MS) * 1000ull;
  uint64_t rx_timeout_us = (uint64_t)(srv->cfg.ws_rx_timeout_ms
                                        ? srv->cfg.ws_rx_timeout_ms
                                        : DEFAULT_WS_RX_TIMEOUT_MS) * 1000ull;
  uint64_t tx_stall_us = (uint64_t)(srv->cfg.ws_tx_stall_ms
                                      ? srv->cfg.ws_tx_stall_ms
                                      : DEFAULT_WS_TX_STALL_MS) * 1000ull;
  if (ping_idle_us >= rx_timeout_us && rx_timeout_us >= 3000ull)
    ping_idle_us = rx_timeout_us / 3ull;
  uint64_t stall_mark_us = 500000ull;
  if (stall_mark_us > tx_stall_us / 2ull && tx_stall_us >= 2000ull)
    stall_mark_us = tx_stall_us / 2ull;

  while (!atomic_load(&srv->stopping)) {
    /* 1. Drain RX first so interactive input (mouse/clicks/keys), CLIENT_HELLO,
     *    and PINGs are never delayed behind large outgoing video frames. */
    int closed = 0;
    int has_pending_move = 0;
    struct hbrdp_c2s_mouse_abs pending_move;
    for (;;) {
      if (rx_len >= 2) {
        size_t pos = 0;
        while (rx_len - pos >= 2) {
          const uint8_t *f = rx_buf + pos;
          uint8_t b0 = f[0], b1 = f[1];
          uint8_t opcode = b0 & 0x0fu;
          int masked = (b1 & 0x80u) != 0;
          uint64_t plen = b1 & 0x7fu;
          size_t hlen = 2;
          if (plen == 126) {
            if (rx_len - pos < 4) break;
            plen = ((uint64_t)f[2] << 8) | f[3];
            hlen = 4;
          } else if (plen == 127) {
            if (rx_len - pos < 10) break;
            plen = 0;
            for (int i = 0; i < 8; i++)
              plen = (plen << 8) | f[2 + i];
            hlen = 10;
          }
          if (plen > WS_RX_MAX - 16) {
            closed = 1;
            break;
          }
          size_t mask_len = masked ? 4 : 0;
          size_t frame_total = hlen + mask_len + (size_t)plen;
          if (rx_len - pos < frame_total) break;

          uint8_t *payload = rx_buf + pos + hlen + mask_len;
          if (masked) {
            const uint8_t *mk = f + hlen;
            for (size_t i = 0; i < (size_t)plen; i++)
              payload[i] ^= mk[i & 3u];
          }

          /* Any complete client WS frame (data, ping, pong) proves peer liveness. */
          last_rx_us = now_us();
          last_ping_us = 0;

          if (opcode == 0x08) {
            /* Only write Close inline on a frame boundary; never interleave mid-frame. */
            if (!cur_pkt || cur_off == 0)
              ws_send_ctrl_raw(c, 0x08, NULL, 0);
            closed = 1;
            break;
          } else if (opcode == 0x09) {
            /* Queue Pong through ctrl_q so it always emits on a clean frame boundary. */
            (void)queue_ctrl_pkt(wc, pkt_create_ws_ctrl(0x0A, payload, (size_t)plen));
          } else if (opcode == 0x0A) {
            /* Pong received: liveness timestamp already refreshed above. */
          } else if (opcode == 0x02 || opcode == 0x00) {
            if (plen >= sizeof(struct hbrdp_c2s_mouse_abs) &&
                payload[0] == HBRDP_C2S_MOUSE_ABS) {
              struct hbrdp_c2s_mouse_abs m;
              memcpy(&m, payload, sizeof(m));
              uint8_t expected_btn = has_pending_move ? pending_move.buttons_mask
                                                      : wc->prev_buttons_mask;
              if (m.wheel == 0 && m.buttons_mask == expected_btn) {
                pending_move = m;
                has_pending_move = 1;
              } else {
                if (has_pending_move) {
                  hbrdp_cap_inject_mouse_abs(srv->cfg.cap,
                                             pending_move.x_norm,
                                             pending_move.y_norm,
                                             pending_move.buttons_mask,
                                             pending_move.wheel,
                                             &wc->prev_buttons_mask);
                  has_pending_move = 0;
                }
                handle_c2s_message(srv, wc, payload, (size_t)plen);
              }
            } else {
              if (has_pending_move) {
                hbrdp_cap_inject_mouse_abs(srv->cfg.cap,
                                           pending_move.x_norm,
                                           pending_move.y_norm,
                                           pending_move.buttons_mask,
                                           pending_move.wheel,
                                           &wc->prev_buttons_mask);
                has_pending_move = 0;
              }
              handle_c2s_message(srv, wc, payload, (size_t)plen);
            }
          }
          pos += frame_total;
        }
        if (pos > 0) {
          if (pos < rx_len)
            memmove(rx_buf, rx_buf + pos, rx_len - pos);
          rx_len -= pos;
        }
        if (closed) break;
      }

      if (rx_len >= WS_RX_MAX) {
        closed = 1;
        break;
      }
      ssize_t r = conn_nb_read(c, rx_buf + rx_len, WS_RX_MAX - rx_len);
      if (r > 0) {
        rx_len += (size_t)r;
        continue;
      }
      if (r == 0 || r == CONN_IO_ERR) {
        closed = 1;
        break;
      }
      break; /* WANT_READ / WANT_WRITE */
    }
    if (has_pending_move) {
      hbrdp_cap_inject_mouse_abs(srv->cfg.cap,
                                 pending_move.x_norm,
                                 pending_move.y_norm,
                                 pending_move.buttons_mask,
                                 pending_move.wheel,
                                 &wc->prev_buttons_mask);
      has_pending_move = 0;
    }
    if (closed) break;

    uint64_t cur_us = now_us();

    /* RX liveness check: ping after idle threshold, evict unresponsive peers. */
    if (cur_us >= last_rx_us && (cur_us - last_rx_us) >= rx_timeout_us) {
      fprintf(stderr, "[hbrdpd] ws client %s rx liveness timeout (%llu ms)\n",
              c->peer_ip, (unsigned long long)((cur_us - last_rx_us) / 1000ull));
      break;
    }
    if (cur_us >= last_rx_us && (cur_us - last_rx_us) >= ping_idle_us &&
        (last_ping_us == 0 ||
         (cur_us >= last_ping_us && (cur_us - last_ping_us) >= ping_idle_us))) {
      uint64_t ping_ts = cur_us;
      (void)queue_ctrl_pkt(wc, pkt_create_ws_ctrl(0x09, (const uint8_t *)&ping_ts,
                                                  sizeof(ping_ts)));
      last_ping_us = cur_us;
    }

    /* Passive-client fallback: if no CLIENT_HELLO arrived within 150 ms,
     * negotiate default codec (H.264 on WSS, MJPEG on plain WS) and send HELLO_ACK. */
    if (!wc->hello_seen && cur_us >= connect_us + 150000ull) {
      pthread_mutex_lock(&srv->clients_mu);
      if (!wc->hello_seen) {
        wc->hello_seen = 1;
        wc->codec = wc->default_codec;
        wc->need_full_mjpeg = 1;
        srv->force_idr = 1;
        pthread_cond_broadcast(&srv->clients_cv);
        pthread_cond_broadcast(&srv->tx_cv);
      }
      uint8_t chosen = wc->codec;
      uint8_t tfps = wc->target_fps;
      uint16_t mbps = wc->max_bitrate_mbps;
      pthread_mutex_unlock(&srv->clients_mu);

      uint16_t w = 0, h = 0, mw = 0, mh = 0;
      srv_effective_dims(srv, &w, &h, &mw, &mh);
      struct hbrdp_hello_ack ack = {
        .codec = chosen,
        .target_fps = tfps,
        .max_bitrate_mbps = mbps,
        .server_caps = srv_compute_server_caps(srv),
      };
      (void)queue_ctrl_pkt(wc, pkt_create(HBRDP_MSG_HELLO_ACK, chosen, 0, 0,
                                          w, h, cur_us,
                                          (const uint8_t *)&ack, sizeof(ack)));
    }

    /* 2. Periodic STATS packet every 500ms (queued before TX flush). */
    if (wc->hello_seen && cur_us - last_stats_us >= 500000ull) {
      last_stats_us = cur_us;
      struct hbrdp_stats_snapshot snap;
      pthread_mutex_lock(&srv->stats_mu);
      snap = srv->stats;
      pthread_mutex_unlock(&srv->stats_mu);

      struct hbrdp_ws_stats ws_st;
      memset(&ws_st, 0, sizeof(ws_st));
      ws_st.server_fps = snap.server_fps;
      ws_st.encode_ms = snap.encode_ms;
      ws_st.capture_fps = snap.capture_fps;
      ws_st.bitrate_mbps = snap.bitrate_mbps;
      ws_st.frames_sent = (uint32_t)atomic_load(&srv->tx_frames);
      ws_st.input_events = (uint32_t)hbrdp_cap_input_count(srv->cfg.cap);
      ws_st.codec = wc->codec;
      ws_st.clients = (uint8_t)snap.clients;
      ws_st.dropped_frames = (uint32_t)atomic_load(&srv->dropped_frames);
      (void)queue_ctrl_pkt(wc, pkt_create(HBRDP_MSG_STATS, wc->codec, 0, 0,
                                          snap.width, snap.height, cur_us,
                                          (const uint8_t *)&ws_st, sizeof(ws_st)));
    }

    /* 3. Non-blocking TX drain (ctrl -> audio -> video) with stall detection. */
    if (!cur_pkt) {
      cur_pkt = dequeue_next_pkt(srv, wc);
      cur_off = 0;
    }

    int want_write = 0;
    int want_enobufs_backoff = 0;
    while (cur_pkt) {
      ssize_t w = conn_nb_write(c, cur_pkt->ws_bytes + cur_off,
                                cur_pkt->ws_len - cur_off);
      if (w > 0) {
        tx_stall_since_us = 0;
        if (atomic_exchange_explicit(&wc->tx_stalled, 0, memory_order_acq_rel) != 0) {
          pthread_mutex_lock(&srv->clients_mu);
          if (wc->need_idr) {
            wc->need_idr = 0;
            srv->force_idr = 1;
            pthread_cond_broadcast(&srv->tx_cv);
          }
          pthread_mutex_unlock(&srv->clients_mu);
        }
        cur_off += (size_t)w;
        if (cur_off >= cur_pkt->ws_len) {
          atomic_fetch_add(&srv->tx_bytes, cur_pkt->ws_len);
          pkt_unref(cur_pkt);
          cur_pkt = dequeue_next_pkt(srv, wc);
          cur_off = 0;
        }
        continue;
      }
      if (w == CONN_IO_WANT_WRITE || w == CONN_IO_WANT_READ || w == CONN_IO_ENOBUFS) {
        uint64_t now_tx = now_us();
        if (tx_stall_since_us == 0)
          tx_stall_since_us = now_tx;
        uint64_t stalled_us = (now_tx >= tx_stall_since_us)
                                ? (now_tx - tx_stall_since_us) : 0ull;
        if (stalled_us >= stall_mark_us)
          atomic_store_explicit(&wc->tx_stalled, 1, memory_order_release);
        if (stalled_us >= tx_stall_us) {
          fprintf(stderr, "[hbrdpd] ws client %s tx stall timeout (%llu ms)\n",
                  c->peer_ip, (unsigned long long)(stalled_us / 1000ull));
          goto done;
        }
        if (w == CONN_IO_WANT_WRITE)
          want_write = 1;
        else if (w == CONN_IO_ENOBUFS)
          want_enobufs_backoff = 1;
        break;
      }
      goto done; /* connection closed/error */
    }
    if (!cur_pkt) {
      tx_stall_since_us = 0;
      if (atomic_exchange_explicit(&wc->tx_stalled, 0, memory_order_acq_rel) != 0) {
        pthread_mutex_lock(&srv->clients_mu);
        if (wc->need_idr) {
          wc->need_idr = 0;
          srv->force_idr = 1;
          pthread_cond_broadcast(&srv->tx_cv);
        }
        pthread_mutex_unlock(&srv->clients_mu);
      }
    }

    int poll_ms = wc->hello_seen ? 250 : 50;
    if (want_enobufs_backoff && poll_ms > 10) poll_ms = 10;
    if (rx_timeout_us < 1000000ull) {
      int r_ms = (int)(rx_timeout_us / 4000ull);
      if (r_ms < 10) r_ms = 10;
      if (poll_ms > r_ms) poll_ms = r_ms;
    }
    if (tx_stall_us < 1000000ull) {
      int t_ms = (int)(tx_stall_us / 4000ull);
      if (t_ms < 10) t_ms = 10;
      if (poll_ms > t_ms) poll_ms = t_ms;
    }

    struct pollfd pfds[2] = {
      { .fd = c->fd, .events = (short)(POLLIN | (want_write ? POLLOUT : 0)) },
      { .fd = wc->wakeup_pipe[0], .events = POLLIN },
    };
    int pr = poll(pfds, 2, poll_ms);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pfds[1].revents & POLLIN) {
      uint8_t drain[64];
      while (read(wc->wakeup_pipe[0], drain, sizeof(drain)) > 0) {}
    }
    if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
      if (!(pfds[0].revents & POLLIN))
        break;
    }
  }

done:
  pkt_unref(cur_pkt);
  free(rx_buf);
  unregister_ws_client(srv, wc);
}

static void handle_http_connection(struct conn_ctx *c) {
  struct hbrdp_srv *srv = c->srv;
  set_nonblock(c->fd, 1);

  if (c->is_tls) {
    if (conn_tls_handshake(c, 5000) != 0)
      return;
  }

  char *req_buf = malloc(HTTP_HDR_MAX + HTTP_BODY_MAX + 1);
  if (!req_buf) return;

  uint32_t hdr_tmo_ms = srv->cfg.http_hdr_timeout_ms
                          ? srv->cfg.http_hdr_timeout_ms
                          : DEFAULT_HTTP_HDR_TIMEOUT_MS;
  uint64_t hdr_deadline = now_us() + (uint64_t)hdr_tmo_ms * 1000ull;

  size_t req_len = 0;
  char *hdr_end = NULL;
  while (req_len < HTTP_HDR_MAX) {
    ssize_t r = conn_read_until(c, (uint8_t *)req_buf + req_len,
                                HTTP_HDR_MAX - req_len, hdr_deadline);
    if (r <= 0) {
      free(req_buf);
      return;
    }
    req_len += (size_t)r;
    req_buf[req_len] = '\0';
    hdr_end = strstr(req_buf, "\r\n\r\n");
    if (hdr_end) break;
  }
  if (!hdr_end) {
    send_http_json(c, 400, "Bad Request", NULL, "{\"error\":\"bad headers\"}");
    free(req_buf);
    return;
  }

  size_t hdr_bytes = (size_t)(hdr_end - req_buf) + 4;
  size_t body_have = req_len - hdr_bytes;

  /* Parse request line: METHOD PATH HTTP/1.x */
  char *line_end = strstr(req_buf, "\r\n");
  if (!line_end) {
    free(req_buf);
    return;
  }
  *line_end = '\0';
  char method[16] = {0}, path[256] = {0};
  if (sscanf(req_buf, "%15s %255s", method, path) != 2) {
    send_http_json(c, 400, "Bad Request", NULL, "{\"error\":\"bad request line\"}");
    free(req_buf);
    return;
  }
  const char *hdrs = line_end + 2;

  /* Read Content-Length body if present (enforcing total monotonic deadline). */
  char cl_str[32] = {0};
  size_t content_len = 0;
  if (find_header(hdrs, "Content-Length", cl_str, sizeof(cl_str))) {
    long v = strtol(cl_str, NULL, 10);
    if (v > 0 && v <= HTTP_BODY_MAX) content_len = (size_t)v;
    else if (v > HTTP_BODY_MAX) {
      send_http_json(c, 413, "Payload Too Large", NULL, "{\"error\":\"body too large\"}");
      free(req_buf);
      return;
    }
  }
  char *body = req_buf + hdr_bytes;
  uint64_t body_deadline = now_us() + 5000ull * 1000ull;
  while (body_have < content_len) {
    ssize_t r = conn_read_until(c, (uint8_t *)body + body_have,
                                content_len - body_have, body_deadline);
    if (r <= 0) {
      free(req_buf);
      return;
    }
    body_have += (size_t)r;
  }
  body[content_len] = '\0';

  char cookie_hdr[512] = {0};
  find_header(hdrs, "Cookie", cookie_hdr, sizeof(cookie_hdr));

  char authed_user[HBRDP_AUTH_MAX_USER + 1] = {0};
  int is_authed = hbrdp_auth_check_cookie(cookie_hdr, authed_user,
                                          sizeof(authed_user));

  /* Strip query string for route matching. */
  char route[256];
  snprintf(route, sizeof(route), "%s", path);
  char *q = strchr(route, '?');
  if (q) *q = '\0';

  if (strcmp(method, "GET") == 0 && strcmp(route, "/ca.crt") == 0) {
    size_t ca_len = 0;
    const char *ca_pem = hbrdp_tls_get_ca_pem(&srv->tls, &ca_len);
    if (!ca_pem || ca_len == 0) {
      send_http_json(c, 404, "Not Found", NULL, "{\"error\":\"ca certificate unavailable\"}");
    } else {
      char hdr[512];
      int hlen = snprintf(hdr, sizeof(hdr),
                          "HTTP/1.1 200 OK\r\n"
                          "Content-Type: application/x-x509-ca-cert\r\n"
                          "Content-Disposition: attachment; filename=\"hobbyos-hbrdp-ca.crt\"\r\n"
                          "Content-Length: %zu\r\n"
                          "Cache-Control: no-cache\r\n"
                          "Connection: close\r\n\r\n",
                          ca_len);
      if (hlen > 0 && conn_write_all_tmo(c, (const uint8_t *)hdr, (size_t)hlen, 5000) == 0)
        (void)conn_write_all_tmo(c, (const uint8_t *)ca_pem, ca_len, 5000);
    }
  } else if (strcmp(method, "GET") == 0 && strcmp(route, "/api/tls/info") == 0) {
    const char *info = hbrdp_tls_get_info_json(&srv->tls);
    if (!info || !info[0]) {
      send_http_json(c, 200, "OK", NULL,
                     "{\"enabled\":false,\"https_port\":0,\"ca_available\":false,"
                     "\"mode\":\"disabled\",\"sans\":[]}");
    } else {
      send_http_json(c, 200, "OK", NULL, info);
    }
  } else if (strcmp(method, "GET") == 0 && strcmp(route, "/api/auth/status") == 0) {
    int inited = hbrdp_auth_is_initialized();
    char jbuf[256];
    snprintf(jbuf, sizeof(jbuf),
             "{\"initialized\":%s,\"authenticated\":%s,\"username\":\"%s\"}",
             inited ? "true" : "false",
             is_authed ? "true" : "false",
             is_authed ? authed_user : "");
    send_http_json(c, 200, "OK", NULL, jbuf);
  } else if (strcmp(method, "POST") == 0 && strcmp(route, "/api/auth/setup") == 0) {
    char user[HBRDP_AUTH_MAX_USER + 2] = {0};
    char pass[HBRDP_AUTH_MAX_PASS + 2] = {0};
    if (json_get_string(body, "username", user, sizeof(user)) != 0 ||
        json_get_string(body, "password", pass, sizeof(pass)) != 0) {
      send_http_json(c, 400, "Bad Request", NULL, "{\"error\":\"missing username or password\"}");
    } else {
      char sid[HBRDP_SID_HEX_LEN + 1];
      int rc = hbrdp_auth_setup(user, pass, sid, sizeof(sid));
      if (rc == HBRDP_AUTH_OK) {
        char set_cookie[256], jbuf[192];
        snprintf(set_cookie, sizeof(set_cookie),
                 "Set-Cookie: %s=%s; HttpOnly; SameSite=Strict; Path=/\r\n",
                 HBRDP_SESSION_COOKIE, sid);
        snprintf(jbuf, sizeof(jbuf), "{\"ok\":true,\"username\":\"%s\"}", user);
        send_http_json(c, 200, "OK", set_cookie, jbuf);
      } else if (rc == HBRDP_AUTH_ERR_EXISTS) {
        send_http_json(c, 409, "Conflict", NULL, "{\"error\":\"already initialized\"}");
      } else if (rc == HBRDP_AUTH_ERR_INVALID) {
        send_http_json(c, 400, "Bad Request", NULL, "{\"error\":\"invalid username or password\"}");
      } else {
        send_http_json(c, 500, "Internal Server Error", NULL, "{\"error\":\"auth db write failed\"}");
      }
    }
  } else if (strcmp(method, "POST") == 0 && strcmp(route, "/api/auth/login") == 0) {
    char user[HBRDP_AUTH_MAX_USER + 2] = {0};
    char pass[HBRDP_AUTH_MAX_PASS + 2] = {0};
    if (json_get_string(body, "username", user, sizeof(user)) != 0 ||
        json_get_string(body, "password", pass, sizeof(pass)) != 0) {
      send_http_json(c, 400, "Bad Request", NULL, "{\"error\":\"missing username or password\"}");
    } else {
      char sid[HBRDP_SID_HEX_LEN + 1];
      int retry_after = 0;
      int rc = hbrdp_auth_login(user, pass, c->peer_ip, sid, sizeof(sid),
                                &retry_after);
      if (rc == HBRDP_AUTH_OK) {
        char set_cookie[256], jbuf[192];
        snprintf(set_cookie, sizeof(set_cookie),
                 "Set-Cookie: %s=%s; HttpOnly; SameSite=Strict; Path=/\r\n",
                 HBRDP_SESSION_COOKIE, sid);
        snprintf(jbuf, sizeof(jbuf), "{\"ok\":true,\"username\":\"%s\"}", user);
        send_http_json(c, 200, "OK", set_cookie, jbuf);
      } else {
        char extra[64] = {0};
        if (retry_after > 0)
          snprintf(extra, sizeof(extra), "Retry-After: %d\r\n", retry_after);
        send_http_json(c, 401, "Unauthorized", extra,
                       rc == HBRDP_AUTH_ERR_THROTTLE
                         ? "{\"error\":\"too many attempts\"}"
                         : "{\"error\":\"invalid credentials\"}");
      }
    }
  } else if (strcmp(method, "POST") == 0 && strcmp(route, "/api/auth/logout") == 0) {
    hbrdp_auth_logout_cookie(cookie_hdr);
    char clear_cookie[128];
    snprintf(clear_cookie, sizeof(clear_cookie),
             "Set-Cookie: %s=; HttpOnly; SameSite=Strict; Path=/; Max-Age=0\r\n",
             HBRDP_SESSION_COOKIE);
    send_http_json(c, 200, "OK", clear_cookie, "{\"ok\":true}");
  } else if (strcmp(method, "GET") == 0 && strcmp(route, "/api/stats") == 0) {
    if (!is_authed) {
      send_http_json(c, 401, "Unauthorized", NULL, "{\"error\":\"unauthorized\"}");
    } else {
      struct hbrdp_stats_snapshot st;
      float akbps = 0.0f;
      uint8_t acodec = HBRDP_ACODEC_NONE;
      pthread_mutex_lock(&srv->stats_mu);
      st = srv->stats;
      akbps = srv->audio_kbps;
      acodec = srv->audio_codec_stat;
      pthread_mutex_unlock(&srv->stats_mu);

      uint64_t fs = atomic_load(&srv->tx_frames);
      uint64_t bs = atomic_load(&srv->tx_bytes);
      uint32_t df = (uint32_t)atomic_load(&srv->dropped_frames);
      uint64_t ap = atomic_load(&srv->tx_audio_packets);
      uint64_t ad = atomic_load(&srv->audio_dropped);
      uint64_t evs = hbrdp_cap_input_count(srv->cfg.cap);

      const char *ac_name = acodec == HBRDP_ACODEC_OPUS ? "opus" :
                            acodec == HBRDP_ACODEC_PCM_S16LE ? "pcm" : "none";
      char jbuf[1024];
      snprintf(jbuf, sizeof(jbuf),
               "{\"server_fps\":%.2f,\"encode_ms\":%.2f,\"capture_fps\":%.2f,"
               "\"bitrate_mbps\":%.2f,\"codec\":\"%s\",\"width\":%u,\"height\":%u,"
               "\"frames_sent\":%llu,\"bytes_sent\":%llu,\"clients\":%u,"
               "\"dropped_frames\":%u,"
               "\"input_events\":%llu,\"skipped_frames\":%llu,"
               "\"partial_frames\":%llu,\"zc_frames\":%llu,\"ce_frames\":%llu,"
               "\"dirty_pct\":%.1f,\"audio_codec\":\"%s\",\"audio_kbps\":%.1f,"
               "\"audio_packets\":%llu,\"audio_dropped\":%llu}",
               st.server_fps, st.encode_ms, st.capture_fps, st.bitrate_mbps,
               st.codec == HBRDP_CODEC_MJPEG_SLICES ? "mjpeg" : "h264",
               (unsigned)st.width, (unsigned)st.height,
               (unsigned long long)fs, (unsigned long long)bs,
               (unsigned)st.clients, (unsigned)df, (unsigned long long)evs,
               (unsigned long long)st.skipped_frames,
               (unsigned long long)st.partial_frames,
               (unsigned long long)st.zc_frames,
               (unsigned long long)st.ce_frames,
               st.dirty_pct,
               ac_name, akbps, (unsigned long long)ap, (unsigned long long)ad);
      send_http_json(c, 200, "OK", NULL, jbuf);
    }
  } else if (strcmp(method, "GET") == 0 && strcmp(route, "/ws") == 0) {
    if (!is_authed) {
      send_http_json(c, 401, "Unauthorized", NULL, "{\"error\":\"unauthorized\"}");
    } else {
      char ws_key[128] = {0};
      if (!find_header(hdrs, "Sec-WebSocket-Key", ws_key, sizeof(ws_key))) {
        send_http_json(c, 400, "Bad Request", NULL, "{\"error\":\"missing Sec-WebSocket-Key\"}");
      } else {
        char concat[256];
        snprintf(concat, sizeof(concat), "%s%s", ws_key, WS_GUID);
        uint8_t sha[20];
        mbedtls_sha1((const unsigned char *)concat, strlen(concat), sha);
        unsigned char accept_b64[64];
        size_t olen = 0;
        mbedtls_base64_encode(accept_b64, sizeof(accept_b64), &olen, sha, sizeof(sha));
        accept_b64[olen] = '\0';

        char resp[512];
        int rlen = snprintf(resp, sizeof(resp),
                            "HTTP/1.1 101 Switching Protocols\r\n"
                            "Upgrade: websocket\r\n"
                            "Connection: Upgrade\r\n"
                            "Sec-WebSocket-Accept: %s\r\n\r\n",
                            (char *)accept_b64);
        if (rlen > 0 && conn_write_all_tmo(c, (const uint8_t *)resp, (size_t)rlen, 5000) == 0) {
          uint8_t *pipelined = NULL;
          size_t pipelined_len = body_have;
          if (pipelined_len > 0) {
            pipelined = malloc(pipelined_len);
            if (pipelined) memcpy(pipelined, body, pipelined_len);
            else pipelined_len = 0;
          }
          free(req_buf);
          ws_client_loop(c, pipelined, pipelined_len);
          free(pipelined);
          return;
        }
      }
    }
  } else if (strcmp(method, "GET") == 0) {
    serve_static_file(c, path);
  } else {
    send_http_json(c, 405, "Method Not Allowed", NULL, "{\"error\":\"method not allowed\"}");
  }

  free(req_buf);
}

static void *conn_thread_fn(void *arg) {
  struct conn_ctx *c = (struct conn_ctx *)arg;
  struct hbrdp_srv *srv = c->srv;
  handle_http_connection(c);
  if (c->is_tls) {
    (void)mbedtls_ssl_close_notify(&c->ssl);
    mbedtls_ssl_free(&c->ssl);
  }
  close(c->fd);
  free(c);
  if (srv)
    atomic_fetch_sub_explicit(&srv->active_conns, 1, memory_order_acq_rel);
  return NULL;
}

static int open_listen_socket(uint16_t port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;

  int one = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  tune_tcp_socket(fd, 0);
  set_nonblock(fd, 1);

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(port);

  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    fprintf(stderr, "[hbrdpd] bind(:%u) failed: %s\n", port, strerror(errno));
    close(fd);
    return -1;
  }
  if (listen(fd, 16) != 0) {
    fprintf(stderr, "[hbrdpd] listen(:%u) failed: %s\n", port, strerror(errno));
    close(fd);
    return -1;
  }
  return fd;
}

struct accept_args {
  struct hbrdp_srv *srv;
  int               listen_fd;
  int               is_tls;
};

static int rate_limit_log(uint64_t *last_us, uint64_t interval_us) {
  uint64_t cur = now_us();
  if (*last_us == 0 || (cur >= *last_us && cur - *last_us >= interval_us)) {
    *last_us = cur;
    return 1;
  }
  return 0;
}

static void *accept_loop_fn(void *arg) {
  struct accept_args *aa = (struct accept_args *)arg;
  struct hbrdp_srv *srv = aa->srv;
  int lfd = aa->listen_fd;
  int is_tls = aa->is_tls;
  free(aa);

  uint64_t last_err_log_us = 0;

  while (!atomic_load(&srv->stopping)) {
    struct pollfd pfd = { .fd = lfd, .events = POLLIN };
    int pr = poll(&pfd, 1, 250);
    if (pr < 0) {
      if (errno == EINTR) continue;
      if (rate_limit_log(&last_err_log_us, 5000000ull)) {
        fprintf(stderr, "[hbrdpd] accept poll(fd=%d tls=%d) error: %s\n",
                lfd, is_tls, strerror(errno));
      }
      usleep(50000);
      continue;
    }
    if (pr == 0)
      continue;

    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
      int so_err = 0;
      socklen_t sl = sizeof(so_err);
      (void)getsockopt(lfd, SOL_SOCKET, SO_ERROR, &so_err, &sl);
      if (rate_limit_log(&last_err_log_us, 5000000ull)) {
        fprintf(stderr, "[hbrdpd] listen fd=%d tls=%d revents=0x%x so_error=%d\n",
                lfd, is_tls, (unsigned)pfd.revents, so_err);
      }
      if (!(pfd.revents & POLLIN)) {
        usleep(50000);
        continue;
      }
    }

    if (!(pfd.revents & POLLIN))
      continue;

    while (!atomic_load(&srv->stopping)) {
      struct sockaddr_in peer;
      socklen_t plen = sizeof(peer);
      int cfd = accept(lfd, (struct sockaddr *)&peer, &plen);
      if (cfd < 0) {
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        if (errno == ECONNABORTED) continue;
        if (rate_limit_log(&last_err_log_us, 5000000ull)) {
          fprintf(stderr, "[hbrdpd] accept(fd=%d tls=%d) error: %s\n",
                  lfd, is_tls, strerror(errno));
        }
        usleep(100000);
        break;
      }

      /* Enforce concurrent connection handler cap to prevent thread/FD exhaustion. */
      int cur = atomic_load_explicit(&srv->active_conns, memory_order_relaxed);
      int claimed = 0;
      while (cur < MAX_HTTP_CONNS) {
        if (atomic_compare_exchange_weak_explicit(&srv->active_conns, &cur, cur + 1,
                                                  memory_order_acq_rel,
                                                  memory_order_relaxed)) {
          claimed = 1;
          break;
        }
      }
      if (!claimed) {
        if (rate_limit_log(&last_err_log_us, 5000000ull)) {
          fprintf(stderr, "[hbrdpd] connection limit (%d) reached; dropping incoming socket\n",
                  MAX_HTTP_CONNS);
        }
        close(cfd);
        usleep(10000);
        break;
      }

      tune_tcp_socket(cfd, 1);
      set_nonblock(cfd, 1);

      struct conn_ctx *c = calloc(1, sizeof(*c));
      if (!c) {
        close(cfd);
        atomic_fetch_sub_explicit(&srv->active_conns, 1, memory_order_acq_rel);
        continue;
      }
      c->srv = srv;
      c->fd = cfd;
      c->is_tls = is_tls;
      inet_ntop(AF_INET, &peer.sin_addr, c->peer_ip, sizeof(c->peer_ip));

      if (is_tls) {
        mbedtls_ssl_init(&c->ssl);
        int s_rc = mbedtls_ssl_setup(&c->ssl, &srv->tls.conf);
        if (s_rc != 0) {
          if (rate_limit_log(&last_err_log_us, 5000000ull)) {
            fprintf(stderr, "[hbrdpd] mbedtls_ssl_setup failed: -0x%04x\n", -s_rc);
          }
          mbedtls_ssl_free(&c->ssl);
          close(cfd);
          free(c);
          atomic_fetch_sub_explicit(&srv->active_conns, 1, memory_order_acq_rel);
          continue;
        }
        mbedtls_ssl_set_bio(&c->ssl, &c->fd, hbrdp_tls_bio_send,
                            hbrdp_tls_bio_recv, NULL);
      }

      pthread_t tid;
      pthread_attr_t attr;
      pthread_attr_init(&attr);
      pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
      pthread_attr_setstacksize(&attr, 256 * 1024);
      int t_rc = pthread_create(&tid, &attr, conn_thread_fn, c);
      pthread_attr_destroy(&attr);
      if (t_rc != 0) {
        if (rate_limit_log(&last_err_log_us, 5000000ull)) {
          fprintf(stderr, "[hbrdpd] pthread_create(conn_thread_fn) failed: %s\n",
                  strerror(t_rc));
        }
        if (is_tls) mbedtls_ssl_free(&c->ssl);
        close(cfd);
        free(c);
        atomic_fetch_sub_explicit(&srv->active_conns, 1, memory_order_acq_rel);
        usleep(50000);
        break;
      }
    }
  }
  return NULL;
}

struct hbrdp_srv *hbrdp_srv_start(const struct hbrdp_srv_cfg *cfg) {
  if (!cfg) return NULL;
  struct hbrdp_srv *srv = calloc(1, sizeof(*srv));
  if (!srv) return NULL;
  srv->cfg = *cfg;
  srv->http_listen_fd = -1;
  srv->https_listen_fd = -1;
  srv->neg_fps = cfg->target_fps ? cfg->target_fps : 90;
  srv->neg_bitrate_mbps = cfg->bitrate_mbps ? cfg->bitrate_mbps : 20;
  atomic_init(&srv->stopping, 0);
  atomic_init(&srv->active_conns, 0);
  atomic_init(&srv->video_waiters, 0);
  atomic_init(&srv->tx_frames, 0);
  atomic_init(&srv->tx_bytes, 0);
  atomic_init(&srv->dropped_frames, 0);
  atomic_init(&srv->clip_seq, 0);
  atomic_init(&srv->tx_audio_packets, 0);
  atomic_init(&srv->audio_dropped, 0);

  pthread_mutex_init(&srv->clients_mu, NULL);
  int m1 = 0, m2 = 0;
  cond_init_mono(&srv->clients_cv, &m1);
  cond_init_mono(&srv->tx_cv, &m2);
  srv->use_mono_cond = (m1 && m2) ? 1 : 0;
  if (m1 != m2) {
    /* Keep both condvars on the same clock source. */
    pthread_cond_destroy(&srv->clients_cv);
    pthread_cond_destroy(&srv->tx_cv);
    pthread_cond_init(&srv->clients_cv, NULL);
    pthread_cond_init(&srv->tx_cv, NULL);
    srv->use_mono_cond = 0;
  }
  pthread_mutex_init(&srv->stats_mu, NULL);
  pthread_mutex_init(&srv->resize_mu, NULL);
  for (int i = 0; i < MAX_WS_CLIENTS; i++) {
    srv->clients[i].wakeup_pipe[0] = -1;
    srv->clients[i].wakeup_pipe[1] = -1;
  }

  uint32_t w = 0, h = 0;
  hbrdp_cap_get_dims(cfg->cap, &w, &h);
  srv->stats.width = (uint16_t)w;
  srv->stats.height = (uint16_t)h;
  srv->stats.codec = HBRDP_CODEC_H264_ANNEXB;

  if (cfg->https_port > 0) {
    struct hbrdp_tls_cfg tcfg = cfg->tls_cfg;
    tcfg.https_port = cfg->https_port;
    if (hbrdp_tls_init(&srv->tls, &tcfg) != 0) {
      hbrdp_srv_stop(srv);
      return NULL;
    }
    srv->https_listen_fd = open_listen_socket(cfg->https_port);
    if (srv->https_listen_fd < 0) {
      hbrdp_srv_stop(srv);
      return NULL;
    }
  }

  if (cfg->http_port > 0) {
    srv->http_listen_fd = open_listen_socket(cfg->http_port);
    if (srv->http_listen_fd < 0) {
      hbrdp_srv_stop(srv);
      return NULL;
    }
  }

  if (srv->http_listen_fd >= 0) {
    struct accept_args *aa = calloc(1, sizeof(*aa));
    aa->srv = srv;
    aa->listen_fd = srv->http_listen_fd;
    aa->is_tls = 0;
    if (pthread_create(&srv->http_accept_thr, NULL, accept_loop_fn, aa) == 0)
      srv->http_thr_started = 1;
    else
      free(aa);
  }

  if (srv->https_listen_fd >= 0) {
    struct accept_args *aa = calloc(1, sizeof(*aa));
    aa->srv = srv;
    aa->listen_fd = srv->https_listen_fd;
    aa->is_tls = 1;
    if (pthread_create(&srv->https_accept_thr, NULL, accept_loop_fn, aa) == 0)
      srv->https_thr_started = 1;
    else
      free(aa);
  }

  return srv;
}

void hbrdp_srv_stop(struct hbrdp_srv *srv) {
  if (!srv) return;
  atomic_store(&srv->stopping, 1);

  if (srv->http_thr_started)
    pthread_join(srv->http_accept_thr, NULL);
  if (srv->https_thr_started)
    pthread_join(srv->https_accept_thr, NULL);

  pthread_mutex_lock(&srv->clients_mu);
  for (int i = 0; i < MAX_WS_CLIENTS; i++) {
    if (srv->clients[i].active)
      wake_client(&srv->clients[i]);
  }
  pthread_cond_broadcast(&srv->clients_cv);
  pthread_cond_broadcast(&srv->tx_cv);
  if (srv->num_clients > 0) {
    struct timespec ts;
    cond_deadline_from_now(srv->use_mono_cond, 500, &ts);
    while (srv->num_clients > 0) {
      if (pthread_cond_timedwait(&srv->clients_cv, &srv->clients_mu, &ts) == ETIMEDOUT)
        break;
    }
  }
  pthread_mutex_unlock(&srv->clients_mu);

  /* Wait briefly for detached conn_thread_fn workers to finish unwinding. */
  for (int i = 0; i < 100 && atomic_load(&srv->active_conns) > 0; i++)
    usleep(10000);

  if (srv->http_listen_fd >= 0) close(srv->http_listen_fd);
  if (srv->https_listen_fd >= 0) close(srv->https_listen_fd);
  if (srv->tls.ready) hbrdp_tls_free(&srv->tls);

  pthread_mutex_destroy(&srv->clients_mu);
  pthread_cond_destroy(&srv->clients_cv);
  pthread_cond_destroy(&srv->tx_cv);
  pthread_mutex_destroy(&srv->stats_mu);
  pthread_mutex_destroy(&srv->resize_mu);
  free(srv);
}

static int count_negotiated_clients_locked(const struct hbrdp_srv *srv) {
  int n = 0;
  for (int i = 0; i < MAX_WS_CLIENTS; i++) {
    if (srv->clients[i].active && srv->clients[i].codec != 0)
      n++;
  }
  return n;
}

int hbrdp_srv_active_codecs(struct hbrdp_srv *srv, int *want_h264,
                            int *want_mjpeg, int *force_idr,
                            uint32_t *target_fps_out,
                            uint32_t *bitrate_mbps_out) {
  int h264 = 0, mjpeg = 0, count = 0;
  pthread_mutex_lock(&srv->clients_mu);
  for (int i = 0; i < MAX_WS_CLIENTS; i++) {
    if (!srv->clients[i].active || srv->clients[i].codec == 0) continue;
    count++;
    if (srv->clients[i].codec == HBRDP_CODEC_MJPEG_SLICES) mjpeg = 1;
    else if (srv->clients[i].codec == HBRDP_CODEC_H264_ANNEXB) h264 = 1;
  }
  if (force_idr) {
    int fidr = srv->force_idr;
    srv->force_idr = 0;
    if (!fidr && srv->drop_force_idr) {
      uint64_t now = now_us();
      if (srv->last_drop_idr_us == 0 ||
          (now >= srv->last_drop_idr_us &&
           now - srv->last_drop_idr_us >= DROP_IDR_MIN_INTERVAL_US)) {
        fidr = 1;
        srv->drop_force_idr = 0;
        srv->last_drop_idr_us = now;
      }
    } else if (fidr) {
      srv->drop_force_idr = 0;
    }
    *force_idr = fidr;
  }
  if (target_fps_out) *target_fps_out = srv->neg_fps;
  if (bitrate_mbps_out) *bitrate_mbps_out = srv->neg_bitrate_mbps;
  pthread_mutex_unlock(&srv->clients_mu);

  if (want_h264) *want_h264 = h264;
  if (want_mjpeg) *want_mjpeg = mjpeg;
  return count;
}

void hbrdp_srv_mjpeg_dirty_mode(struct hbrdp_srv *srv, int *all_partial_ok,
                                int *need_full_mjpeg) {
  int mjpeg_cnt = 0;
  int all_ok = 1;
  int need_full = 0;
  pthread_mutex_lock(&srv->clients_mu);
  for (int i = 0; i < MAX_WS_CLIENTS; i++) {
    struct ws_client *c = &srv->clients[i];
    if (!c->active || c->codec != HBRDP_CODEC_MJPEG_SLICES)
      continue;
    mjpeg_cnt++;
    if (!(c->caps & HBRDP_CAP_DIRTY_RECTS))
      all_ok = 0;
    if (c->need_full_mjpeg)
      need_full = 1;
  }
  pthread_mutex_unlock(&srv->clients_mu);
  if (all_partial_ok) *all_partial_ok = (mjpeg_cnt > 0 && all_ok) ? 1 : 0;
  if (need_full_mjpeg) *need_full_mjpeg = (mjpeg_cnt > 0 && need_full) ? 1 : 0;
}

void hbrdp_srv_broadcast_frame(struct hbrdp_srv *srv, uint8_t codec,
                               uint8_t flags, uint32_t seq,
                               uint16_t width, uint16_t height,
                               uint64_t capture_ts_us,
                               const uint8_t *payload, uint32_t payload_len) {
  struct hbrdp_enc_pkt *pkt = pkt_create(HBRDP_MSG_VIDEO_FRAME, codec, flags,
                                         seq, width, height, capture_ts_us,
                                         payload, payload_len);
  if (!pkt) return;

  int delivered = 0;
  int dropped_key = 0;
  int is_partial = (codec == HBRDP_CODEC_MJPEG_SLICES &&
                    (flags & HBRDP_FLAG_PARTIAL)) ? 1 : 0;
  int is_full_mjpeg = (codec == HBRDP_CODEC_MJPEG_SLICES && !is_partial) ? 1 : 0;

  pthread_mutex_lock(&srv->clients_mu);
  for (int i = 0; i < MAX_WS_CLIENTS; i++) {
    struct ws_client *c = &srv->clients[i];
    if (!c->active || c->codec != codec)
      continue;
    if (is_partial && (!(c->caps & HBRDP_CAP_DIRTY_RECTS) || c->need_full_mjpeg))
      continue;

    pthread_mutex_lock(&c->mu);
    if (c->pending_video) {
      atomic_fetch_add_explicit(&srv->dropped_frames, 1, memory_order_relaxed);
      /* Any dropped H.264 frame (IDR or P-frame) breaks the reference chain
       * for WebCodecs VideoDecoder, so request a rate-limited IDR — unless this
       * client is TX-stalled, in which case defer IDR until TX resumes so one
       * stalled peer cannot trigger an IDR encode storm for healthy clients. */
      if (c->pending_video->is_keyframe || codec == HBRDP_CODEC_H264_ANNEXB) {
        if (atomic_load_explicit(&c->tx_stalled, memory_order_acquire))
          c->need_idr = 1;
        else
          dropped_key = 1;
      }
      if (c->pending_video->is_partial || is_partial)
        c->need_full_mjpeg = 1;
      pkt_unref(c->pending_video);
      c->pending_video = NULL;
      if (is_partial) {
        /* Dropping any unsent MJPEG frame (full or partial) invalidates the
         * dirty-rect delta base for this partial update; never enqueue an
         * orphaned partial frame — wait for the next complete full MJPEG. */
        pthread_mutex_unlock(&c->mu);
        continue;
      }
    }
    c->pending_video = pkt_ref(pkt);
    if (is_full_mjpeg)
      c->need_full_mjpeg = 0;
    pthread_mutex_unlock(&c->mu);
    wake_client(c);
    delivered++;
  }
  if (dropped_key)
    srv->drop_force_idr = 1;
  pthread_mutex_unlock(&srv->clients_mu);

  if (delivered > 0)
    atomic_fetch_add(&srv->tx_frames, 1);
  pkt_unref(pkt);
}

void hbrdp_srv_update_stats(struct hbrdp_srv *srv,
                            const struct hbrdp_stats_snapshot *st) {
  pthread_mutex_lock(&srv->stats_mu);
  srv->stats = *st;
  pthread_mutex_unlock(&srv->stats_mu);
}

int hbrdp_srv_wait_for_clients(struct hbrdp_srv *srv, int timeout_ms) {
  struct timespec ts;
  cond_deadline_from_now(srv->use_mono_cond, timeout_ms, &ts);

  pthread_mutex_lock(&srv->clients_mu);
  while (count_negotiated_clients_locked(srv) == 0 && !atomic_load(&srv->stopping)) {
    int rc = pthread_cond_timedwait(&srv->clients_cv, &srv->clients_mu, &ts);
    if (rc == ETIMEDOUT) break;
  }
  int n = count_negotiated_clients_locked(srv);
  int stop = atomic_load(&srv->stopping);
  pthread_mutex_unlock(&srv->clients_mu);
  if (stop) return 0;
  return n > 0 ? 1 : -1;
}

int hbrdp_srv_wait_video_ready(struct hbrdp_srv *srv, int timeout_ms) {
  if (!srv) return 0;
  struct timespec ts;
  cond_deadline_from_now(srv->use_mono_cond, timeout_ms, &ts);

  pthread_mutex_lock(&srv->clients_mu);
  atomic_fetch_add_explicit(&srv->video_waiters, 1, memory_order_seq_cst);
  int ret = 1;
  for (;;) {
    if (atomic_load(&srv->stopping)) {
      ret = 0;
      break;
    }
    if (count_negotiated_clients_locked(srv) == 0 || srv->force_idr) {
      ret = 1;
      break;
    }
    int any_ready = 0;
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
      struct ws_client *c = &srv->clients[i];
      if (!c->active || c->codec == 0) continue;
      if (c->codec == HBRDP_CODEC_MJPEG_SLICES && c->need_full_mjpeg) {
        any_ready = 1;
        break;
      }
      pthread_mutex_lock(&c->mu);
      int empty = (c->pending_video == NULL);
      pthread_mutex_unlock(&c->mu);
      if (empty) {
        any_ready = 1;
        break;
      }
    }
    if (any_ready) {
      ret = 1;
      break;
    }
    int rc = pthread_cond_timedwait(&srv->tx_cv, &srv->clients_mu, &ts);
    if (rc == ETIMEDOUT) {
      ret = atomic_load(&srv->stopping) ? 0 : -1;
      break;
    }
  }
  atomic_fetch_sub_explicit(&srv->video_waiters, 1, memory_order_relaxed);
  pthread_mutex_unlock(&srv->clients_mu);
  return ret;
}

void hbrdp_srv_broadcast_clipboard(struct hbrdp_srv *srv, uint8_t selection,
                                   const char *utf8, size_t len) {
  if (!srv) return;
  broadcast_clipboard_internal(srv, NULL, selection, utf8, len);
}

void hbrdp_srv_broadcast_resize(struct hbrdp_srv *srv, uint16_t req_id,
                                uint8_t status, uint16_t width, uint16_t height,
                                uint16_t max_w, uint16_t max_h) {
  if (!srv) return;
  struct hbrdp_enc_pkt *pkt = make_resize_pkt(req_id, status, width, height,
                                              max_w, max_h);
  if (!pkt) return;

  int resized = (status == HBRDP_RESIZE_OK || status == HBRDP_RESIZE_CLAMPED);
  pthread_mutex_lock(&srv->clients_mu);
  for (int i = 0; i < MAX_WS_CLIENTS; i++) {
    struct ws_client *c = &srv->clients[i];
    if (!c->active) continue;
    if (resized) {
      pthread_mutex_lock(&c->mu);
      c->need_full_mjpeg = 1;
      pthread_mutex_unlock(&c->mu);
    }
    if (!(c->caps & HBRDP_CAP_RESIZE)) continue;
    (void)queue_ctrl_pkt(c, pkt_ref(pkt));
  }
  if (resized) {
    srv->force_idr = 1;
    pthread_cond_broadcast(&srv->tx_cv);
  }
  pthread_mutex_unlock(&srv->clients_mu);
  pkt_unref(pkt);
}

/* --- Audio Streaming Broadcast & Client Tracking (Contract B) ----------- */

int hbrdp_srv_active_audio(struct hbrdp_srv *srv, int *want_opus, int *want_pcm) {
  int opus = 0, pcm = 0, count = 0;
  pthread_mutex_lock(&srv->clients_mu);
  for (int i = 0; i < MAX_WS_CLIENTS; i++) {
    if (!srv->clients[i].active || !srv->clients[i].audio_enabled)
      continue;
    if (srv->clients[i].audio_codec == HBRDP_ACODEC_OPUS) {
      opus = 1;
      count++;
    } else if (srv->clients[i].audio_codec == HBRDP_ACODEC_PCM_S16LE) {
      pcm = 1;
      count++;
    }
  }
  pthread_mutex_unlock(&srv->clients_mu);
  if (want_opus) *want_opus = opus;
  if (want_pcm) *want_pcm = pcm;
  return count;
}

int hbrdp_srv_wait_for_audio(struct hbrdp_srv *srv, int timeout_ms) {
  struct timespec ts;
  cond_deadline_from_now(srv->use_mono_cond, timeout_ms, &ts);

  pthread_mutex_lock(&srv->clients_mu);
  for (;;) {
    int count = 0;
    for (int i = 0; i < MAX_WS_CLIENTS; i++) {
      if (srv->clients[i].active && srv->clients[i].audio_enabled)
        count++;
    }
    if (count > 0 || atomic_load(&srv->stopping)) {
      int stop = atomic_load(&srv->stopping);
      pthread_mutex_unlock(&srv->clients_mu);
      if (stop) return 0;
      return 1;
    }
    int rc = pthread_cond_timedwait(&srv->clients_cv, &srv->clients_mu, &ts);
    if (rc == ETIMEDOUT) {
      int stop = atomic_load(&srv->stopping);
      pthread_mutex_unlock(&srv->clients_mu);
      return stop ? 0 : -1;
    }
  }
}

void hbrdp_srv_broadcast_audio(struct hbrdp_srv *srv, uint8_t audio_codec,
                               uint8_t flags, uint32_t seq,
                               uint32_t sample_rate, uint16_t frame_samples,
                               uint8_t channels, uint64_t capture_ts_us,
                               const uint8_t *payload, uint32_t payload_len) {
  struct hbrdp_enc_pkt *pkt = pkt_create_audio(audio_codec, flags, seq,
                                               sample_rate, frame_samples,
                                               channels, capture_ts_us,
                                               payload, payload_len);
  if (!pkt) return;
  struct hbrdp_enc_pkt *discont_pkt = NULL;

  int delivered = 0;
  pthread_mutex_lock(&srv->clients_mu);
  for (int i = 0; i < MAX_WS_CLIENTS; i++) {
    struct ws_client *c = &srv->clients[i];
    if (!c->active || !c->audio_enabled || c->audio_codec != audio_codec)
      continue;

    pthread_mutex_lock(&c->mu);
    struct hbrdp_enc_pkt *use_pkt = pkt;
    if (c->audio_need_discont && !(flags & HBRDP_AFLAG_DISCONT)) {
      if (!discont_pkt) {
        discont_pkt = pkt_create_audio(audio_codec, (uint8_t)(flags | HBRDP_AFLAG_DISCONT),
                                       seq, sample_rate, frame_samples, channels,
                                       capture_ts_us, payload, payload_len);
      }
      if (discont_pkt) use_pkt = discont_pkt;
    }
    c->audio_need_discont = 0;

    int next = (c->audio_tail + 1) % AUDIO_Q_SIZE;
    if (next == c->audio_head) {
      pkt_unref(c->audio_q[c->audio_head]);
      c->audio_q[c->audio_head] = NULL;
      c->audio_head = (c->audio_head + 1) % AUDIO_Q_SIZE;
      c->audio_need_discont = 1;
      atomic_fetch_add(&srv->audio_dropped, 1);
    }
    c->audio_q[c->audio_tail] = pkt_ref(use_pkt);
    c->audio_tail = next;
    pthread_mutex_unlock(&c->mu);
    wake_client(c);
    delivered++;
  }
  pthread_mutex_unlock(&srv->clients_mu);

  if (delivered > 0)
    atomic_fetch_add(&srv->tx_audio_packets, 1);
  pkt_unref(discont_pkt);
  pkt_unref(pkt);
}

void hbrdp_srv_update_audio_stats(struct hbrdp_srv *srv, float audio_kbps,
                                  uint8_t audio_codec) {
  pthread_mutex_lock(&srv->stats_mu);
  srv->audio_kbps = audio_kbps;
  srv->audio_codec_stat = audio_codec;
  pthread_mutex_unlock(&srv->stats_mu);
}

int hbrdp_srv_num_clients(struct hbrdp_srv *srv) {
  if (!srv) return 0;
  pthread_mutex_lock(&srv->clients_mu);
  int n = srv->num_clients;
  pthread_mutex_unlock(&srv->clients_mu);
  return n;
}

int hbrdp_srv_active_conns(struct hbrdp_srv *srv) {
  if (!srv) return 0;
  return atomic_load_explicit(&srv->active_conns, memory_order_acquire);
}
