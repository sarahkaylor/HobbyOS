/* src/user/hbrdp/x11_bridge.c — Zero-dependency raw X11 wire bridge (Clipboard + RandR). */
#define _GNU_SOURCE
#include "x11_bridge.h"
#include "proto.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* Core X11 opcodes & constants */
#define X_OP_CREATE_WINDOW       1
#define X_OP_GET_GEOMETRY        14
#define X_OP_INTERN_ATOM         16
#define X_OP_CHANGE_PROPERTY     18
#define X_OP_DELETE_PROPERTY     19
#define X_OP_GET_PROPERTY        20
#define X_OP_SET_SEL_OWNER       22
#define X_OP_GET_SEL_OWNER       23
#define X_OP_CONVERT_SELECTION   24
#define X_OP_SEND_EVENT          25
#define X_OP_QUERY_EXTENSION     98

#define X_EV_PROPERTY_NOTIFY     28
#define X_EV_SELECTION_CLEAR     29
#define X_EV_SELECTION_REQUEST   30
#define X_EV_SELECTION_NOTIFY    31
#define X_EV_GENERIC_EVENT       35

#define X_ATOM_PRIMARY           1u
#define X_ATOM_ATOM              4u
#define X_ATOM_INTEGER           19u
#define X_ATOM_STRING            31u

#define X_CW_EVENT_MASK          0x00000800u
#define X_PROPERTY_CHANGE_MASK   0x00400000u

/* XFIXES minor opcodes & masks */
#define XFIXES_QUERY_VERSION         0
#define XFIXES_SELECT_SEL_INPUT      2
#define XFIXES_SET_SEL_OWNER_MASK    (1u << 0)
#define XFIXES_SEL_WIN_DESTROY_MASK  (1u << 1)
#define XFIXES_SEL_CLIENT_CLOSE_MASK (1u << 2)
#define XFIXES_SEL_NOTIFY_SUB_OWNER  0

/* RANDR minor opcodes & masks */
#define RR_QUERY_VERSION         0
#define RR_SELECT_INPUT          4
#define RR_GET_SCREEN_SIZE_RANGE 6
#define RR_SET_SCREEN_SIZE       7
#define RR_GET_SCREEN_RESOURCES  8
#define RR_CREATE_MODE           16
#define RR_DESTROY_MODE          17
#define RR_ADD_OUTPUT_MODE       18
#define RR_DELETE_OUTPUT_MODE    19
#define RR_GET_CRTC_INFO         20
#define RR_SET_CRTC_CONFIG       21

#define RR_SCREEN_CHANGE_MASK    (1u << 0)
#define RR_CRTC_CHANGE_MASK      (1u << 1)
#define RR_ROTATE_0              1u
#define RR_SET_CONFIG_SUCCESS    0u

#define PENDING_EV_CAP           64

struct x11_conn {
  int      fd;
  uint16_t seq;
  uint32_t rid_base;
  uint32_t rid_mask;
  uint32_t rid_next;
  uint32_t max_req_bytes;
  uint32_t root;
  uint16_t root_w;
  uint16_t root_h;
  uint32_t clip_win;

  /* Interned atoms */
  uint32_t atom_clipboard;
  uint32_t atom_targets;
  uint32_t atom_timestamp;
  uint32_t atom_utf8;
  uint32_t atom_text;
  uint32_t atom_text_plain_utf8;
  uint32_t atom_incr;
  uint32_t atom_prop;

  /* XFIXES */
  int     have_xfixes;
  uint8_t xfixes_op;
  uint8_t xfixes_ev_base;

  /* RANDR */
  int      have_randr;
  uint8_t  randr_op;
  uint8_t  randr_ev_base;
  uint16_t rr_min_w;
  uint16_t rr_min_h;
  uint16_t rr_max_w;
  uint16_t rr_max_h;
  uint32_t custom_mode_id;
  uint32_t custom_mode_output;
  uint64_t suppress_rr_until_ms;

  /* Selection transfer state */
  uint32_t own_time;
  uint32_t pending_sel_time;
  uint32_t pending_sel_atom;
  int      tried_string_fallback;
  int      incr_active;
  uint64_t incr_deadline_ms;
  char    *incr_buf;
  size_t   incr_len;
  size_t   incr_cap;

  /* Buffered async events received while awaiting a reply */
  uint8_t  pending_evs[PENDING_EV_CAP][32];
  int      pending_ev_head;
  int      pending_ev_tail;
};

struct hbrdp_x11_bridge {
  struct hbrdp_x11_cfg cfg;
  char                 display_str[128];
  atomic_int           stopping;
  pthread_t            thr;
  int                  thr_started;
  int                  cmd_pipe[2];

  pthread_mutex_t      mu;
  pthread_mutex_t      resize_rpc_mu;
  pthread_cond_t       resize_cv;
  int                  use_mono_cond;

  /* Connection & screen state (protected by mu) */
  int      connected;
  int      have_randr;
  int      have_xfixes;
  uint16_t cur_w;
  uint16_t cur_h;
  uint16_t max_w;
  uint16_t max_h;

  /* Clipboard cache (protected by mu) */
  char    *clip_buf;
  size_t   clip_len;
  size_t   clip_cap;
  uint64_t clip_hash;
  uint8_t  clip_sel;
  int      clip_dirty_for_x11;

  /* Pending resize RPC (protected by mu) */
  int      resize_pending;
  int      resize_done;
  uint16_t resize_req_w;
  uint16_t resize_req_h;
  int      resize_result;
  uint16_t resize_res_w;
  uint16_t resize_res_h;
  uint16_t resize_res_max_w;
  uint16_t resize_res_max_h;
};

/* ---- Little-endian / big-endian helpers ---- */
static inline void put_u16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
}
static inline void put_u32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}
static inline uint16_t get_u16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static inline uint32_t get_u32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline size_t pad4(size_t n) { return (n + 3u) & ~3u; }

static uint64_t mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static int x11_make_nonblock_pipe(int fds[2]) {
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

static void x11_cond_init_mono(pthread_cond_t *cv, int *use_mono_out) {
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

int hbrdp_x11_calc_retry_wait_ms(uint64_t next_retry_ms, uint64_t now) {
  if (next_retry_ms <= now)
    return 100;
  uint64_t diff = next_retry_ms - now;
  if (diff > 500ull)
    return 500;
  return diff < 1ull ? 1 : (int)diff;
}

uint64_t hbrdp_clip_hash64(const void *data, size_t len) {
  const uint8_t *p = (const uint8_t *)data;
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < len; i++) {
    h ^= (uint64_t)p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static uint32_t x11_alloc_id(struct x11_conn *x) {
  uint32_t id = x->rid_base | (x->rid_next & x->rid_mask);
  x->rid_next++;
  return id;
}

static int x11_write_all(struct x11_conn *x, const void *buf, size_t len, int tmo_ms) {
  const uint8_t *p = (const uint8_t *)buf;
  size_t off = 0;
  uint64_t dl = mono_ms() + (uint64_t)tmo_ms;
  while (off < len) {
    ssize_t w = send(x->fd, p + off, len - off, MSG_NOSIGNAL);
    if (w > 0) {
      off += (size_t)w;
      continue;
    }
    if (w < 0 && (errno == EINTR)) continue;
    if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      uint64_t now = mono_ms();
      if (now >= dl) return -1;
      struct pollfd pfd = { .fd = x->fd, .events = POLLOUT };
      if (poll(&pfd, 1, (int)(dl - now)) <= 0) return -1;
      continue;
    }
    return -1;
  }
  return 0;
}

static int x11_read_exact(struct x11_conn *x, void *buf, size_t len, int tmo_ms) {
  uint8_t *p = (uint8_t *)buf;
  size_t off = 0;
  uint64_t dl = mono_ms() + (uint64_t)tmo_ms;
  while (off < len) {
    ssize_t r = recv(x->fd, p + off, len - off, 0);
    if (r > 0) {
      off += (size_t)r;
      continue;
    }
    if (r == 0) return -1;
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      uint64_t now = mono_ms();
      if (now >= dl) return -1;
      struct pollfd pfd = { .fd = x->fd, .events = POLLIN };
      if (poll(&pfd, 1, (int)(dl - now)) <= 0) return -1;
      continue;
    }
    return -1;
  }
  return 0;
}

static int x11_drain_bytes(struct x11_conn *x, size_t len, int tmo_ms) {
  uint8_t sink[512];
  while (len > 0) {
    size_t chunk = len > sizeof(sink) ? sizeof(sink) : len;
    if (x11_read_exact(x, sink, chunk, tmo_ms) != 0)
      return -1;
    len -= chunk;
  }
  return 0;
}

static void x11_push_ev(struct x11_conn *x, const uint8_t ev[32]) {
  int next = (x->pending_ev_tail + 1) % PENDING_EV_CAP;
  if (next == x->pending_ev_head)
    return; /* drop oldest overflow rather than stall */
  memcpy(x->pending_evs[x->pending_ev_tail], ev, 32);
  x->pending_ev_tail = next;
}

static int x11_pop_ev(struct x11_conn *x, uint8_t out[32]) {
  if (x->pending_ev_head == x->pending_ev_tail)
    return 0;
  memcpy(out, x->pending_evs[x->pending_ev_head], 32);
  x->pending_ev_head = (x->pending_ev_head + 1) % PENDING_EV_CAP;
  return 1;
}

static int x11_send_req(struct x11_conn *x, const void *req, size_t len) {
  if (x11_write_all(x, req, len, 2000) != 0)
    return -1;
  x->seq = (uint16_t)(x->seq + 1u);
  return (int)x->seq;
}

/* Wait for X11 reply matching want_seq.
 * Returns 0 on Reply, -error_code on X11 Error (1..255 -> -1..-255), -1000 on IO/timeout. */
static int x11_wait_reply(struct x11_conn *x, uint16_t want_seq,
                          uint8_t rep32[32], uint8_t **extra_out,
                          size_t *extra_len_out, int tmo_ms) {
  if (extra_out) *extra_out = NULL;
  if (extra_len_out) *extra_len_out = 0;

  uint64_t dl = mono_ms() + (uint64_t)tmo_ms;
  for (;;) {
    uint64_t now = mono_ms();
    if (now >= dl) return -1000;
    uint8_t pkt[32];
    if (x11_read_exact(x, pkt, 32, (int)(dl - now)) != 0)
      return -1000;

    uint8_t kind = pkt[0];
    if (kind == 0) {
      /* X11 Error */
      uint16_t eseq = get_u16(pkt + 2);
      if (eseq == want_seq)
        return -(int)pkt[1];
      continue;
    }
    if (kind == 1) {
      /* X11 Reply */
      uint16_t rseq = get_u16(pkt + 2);
      uint32_t extra_words = get_u32(pkt + 4);
      size_t extra_bytes = (size_t)extra_words * 4u;
      if (extra_bytes > 4u * 1024u * 1024u)
        return -1000;
      if (rseq == want_seq) {
        memcpy(rep32, pkt, 32);
        if (extra_bytes > 0) {
          if (extra_out) {
            uint8_t *eb = malloc(extra_bytes);
            if (!eb) return -1000;
            if (x11_read_exact(x, eb, extra_bytes, 2000) != 0) {
              free(eb);
              return -1000;
            }
            *extra_out = eb;
            if (extra_len_out) *extra_len_out = extra_bytes;
          } else {
            if (x11_drain_bytes(x, extra_bytes, 2000) != 0)
              return -1000;
          }
        }
        return 0;
      }
      if (extra_bytes > 0 && x11_drain_bytes(x, extra_bytes, 2000) != 0)
        return -1000;
      continue;
    }

    /* Async Event */
    if ((kind & 0x7fu) == X_EV_GENERIC_EVENT) {
      uint32_t ge_words = get_u32(pkt + 4);
      if (ge_words > 0 && ge_words < 65536u) {
        if (x11_drain_bytes(x, (size_t)ge_words * 4u, 1000) != 0)
          return -1000;
      }
    } else {
      x11_push_ev(x, pkt);
    }
  }
}

/* ---- Optional .Xauthority parser (for Linux Xvfb/Xorg auth) ---- */
static uint16_t read_be16(const uint8_t *p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void load_xauth_cookie(const char *dpy_num,
                              char *name_out, size_t *name_len,
                              uint8_t *data_out, size_t *data_len) {
  *name_len = 0;
  *data_len = 0;
  const char *xauth = getenv("XAUTHORITY");
  char path_buf[512];
  if (!xauth || !xauth[0]) {
    const char *home = getenv("HOME");
    if (!home || !home[0]) return;
    snprintf(path_buf, sizeof(path_buf), "%s/.Xauthority", home);
    xauth = path_buf;
  }
  int fd = open(xauth, O_RDONLY);
  if (fd < 0) return;
  uint8_t buf[16384];
  ssize_t nr = read(fd, buf, sizeof(buf));
  close(fd);
  if (nr <= 0) return;

  size_t pos = 0, len = (size_t)nr;
  while (pos + 2 <= len) {
    uint16_t fam = read_be16(buf + pos); pos += 2;
    if (pos + 2 > len) break;
    uint16_t alen = read_be16(buf + pos); pos += 2;
    if (pos + alen + 2 > len) break;
    pos += alen;
    uint16_t nlen = read_be16(buf + pos); pos += 2;
    if (pos + nlen + 2 > len) break;
    const uint8_t *num = buf + pos; pos += nlen;
    uint16_t mnlen = read_be16(buf + pos); pos += 2;
    if (pos + mnlen + 2 > len) break;
    const uint8_t *mname = buf + pos; pos += mnlen;
    uint16_t dlen = read_be16(buf + pos); pos += 2;
    if (pos + dlen > len) break;
    const uint8_t *mdata = buf + pos; pos += dlen;

    if ((fam == 256 || fam == 65535) &&
        (nlen == 0 || (nlen == strlen(dpy_num) && memcmp(num, dpy_num, nlen) == 0)) &&
        mnlen == 18 && memcmp(mname, "MIT-MAGIC-COOKIE-1", 18) == 0 &&
        dlen <= 64) {
      memcpy(name_out, mname, mnlen);
      *name_len = mnlen;
      memcpy(data_out, mdata, dlen);
      *data_len = dlen;
      return;
    }
  }
}

/* ---- X11 socket connect + setup handshake ---- */
static int x11_open_socket(const char *display_str, char dpy_num_out[16]) {
  const char *colon = strrchr(display_str, ':');
  if (!colon || !colon[1]) return -1;

  char host[128] = {0};
  size_t hlen = (size_t)(colon - display_str);
  if (hlen >= sizeof(host)) hlen = sizeof(host) - 1;
  memcpy(host, display_str, hlen);
  host[hlen] = '\0';

  int dpy_num = atoi(colon + 1);
  if (dpy_num < 0 || dpy_num > 9999) return -1;
  snprintf(dpy_num_out, 16, "%d", dpy_num);

  /* Prefer local AF_UNIX socket when host is empty or "unix". */
  if (host[0] == '\0' || strcmp(host, "unix") == 0) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0) {
      struct sockaddr_un sa;
      memset(&sa, 0, sizeof(sa));
      sa.sun_family = AF_UNIX;
      snprintf(sa.sun_path, sizeof(sa.sun_path), "/tmp/.X11-unix/X%d", dpy_num);
      if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0)
        return fd;
#ifdef __linux__
      /* Fallback to Linux abstract namespace socket if filesystem socket absent. */
      memset(&sa, 0, sizeof(sa));
      sa.sun_family = AF_UNIX;
      sa.sun_path[0] = '\0';
      int alen = snprintf(sa.sun_path + 1, sizeof(sa.sun_path) - 1,
                          "/tmp/.X11-unix/X%d", dpy_num);
      if (alen > 0 &&
          connect(fd, (struct sockaddr *)&sa,
                  (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + alen)) == 0)
        return fd;
#endif
      close(fd);
    }
    return -1;
  }

  /* TCP connection (host:N -> port 6000+N). */
  char port_s[16];
  snprintf(port_s, sizeof(port_s), "%d", 6000 + dpy_num);
  struct addrinfo hints, *res = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(host, port_s, &hints, &res) != 0 || !res)
    return -1;
  int fd = -1;
  for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
    fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) continue;
    if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
    close(fd);
    fd = -1;
  }
  freeaddrinfo(res);
  return fd;
}

static uint32_t x11_intern_atom(struct x11_conn *x, const char *name) {
  size_t nlen = strlen(name);
  size_t padded = pad4(nlen);
  size_t total = 8 + padded;
  uint8_t req[128];
  if (total > sizeof(req)) return 0;
  memset(req, 0, total);
  req[0] = X_OP_INTERN_ATOM;
  req[1] = 0; /* create if missing */
  put_u16(req + 2, (uint16_t)(total / 4));
  put_u16(req + 4, (uint16_t)nlen);
  memcpy(req + 8, name, nlen);
  int seq = x11_send_req(x, req, total);
  if (seq < 0) return 0;
  uint8_t rep[32];
  if (x11_wait_reply(x, (uint16_t)seq, rep, NULL, NULL, 2000) != 0)
    return 0;
  return get_u32(rep + 8);
}

static int x11_query_ext(struct x11_conn *x, const char *name,
                         uint8_t *major_op, uint8_t *first_ev) {
  size_t nlen = strlen(name);
  size_t padded = pad4(nlen);
  size_t total = 8 + padded;
  uint8_t req[64];
  if (total > sizeof(req)) return 0;
  memset(req, 0, total);
  req[0] = X_OP_QUERY_EXTENSION;
  put_u16(req + 2, (uint16_t)(total / 4));
  put_u16(req + 4, (uint16_t)nlen);
  memcpy(req + 8, name, nlen);
  int seq = x11_send_req(x, req, total);
  if (seq < 0) return 0;
  uint8_t rep[32];
  if (x11_wait_reply(x, (uint16_t)seq, rep, NULL, NULL, 2000) != 0)
    return 0;
  if (!rep[8]) return 0;
  if (major_op) *major_op = rep[9];
  if (first_ev) *first_ev = rep[10];
  return 1;
}

static int x11_change_property(struct x11_conn *x, uint32_t win, uint32_t prop,
                               uint32_t type, uint8_t fmt, uint8_t mode,
                               const void *data, size_t n_elems) {
  size_t elem_sz = (fmt == 32) ? 4u : ((fmt == 16) ? 2u : 1u);
  size_t max_payload = (x->max_req_bytes > 64) ? (x->max_req_bytes - 32u) : 65536u;
  max_payload &= ~3u;

  size_t sent_elems = 0;
  uint8_t cur_mode = mode;
  do {
    size_t rem_elems = n_elems - sent_elems;
    size_t chunk_elems = rem_elems;
    if (chunk_elems * elem_sz > max_payload)
      chunk_elems = max_payload / elem_sz;
    size_t chunk_bytes = chunk_elems * elem_sz;
    size_t padded = pad4(chunk_bytes);
    size_t total = 24 + padded;

    uint8_t *req = calloc(1, total);
    if (!req) return -1;
    req[0] = X_OP_CHANGE_PROPERTY;
    req[1] = cur_mode;
    put_u16(req + 2, (uint16_t)(total / 4));
    put_u32(req + 4, win);
    put_u32(req + 8, prop);
    put_u32(req + 12, type);
    req[16] = fmt;
    put_u32(req + 20, (uint32_t)chunk_elems);
    if (chunk_bytes > 0 && data)
      memcpy(req + 24, (const uint8_t *)data + sent_elems * elem_sz, chunk_bytes);
    int seq = x11_send_req(x, req, total);
    free(req);
    if (seq < 0) return -1;

    sent_elems += chunk_elems;
    cur_mode = 2; /* Append */
  } while (sent_elems < n_elems);
  return 0;
}

static int x11_delete_property(struct x11_conn *x, uint32_t win, uint32_t prop) {
  uint8_t req[12];
  memset(req, 0, sizeof(req));
  req[0] = X_OP_DELETE_PROPERTY;
  put_u16(req + 2, 3);
  put_u32(req + 4, win);
  put_u32(req + 8, prop);
  return x11_send_req(x, req, sizeof(req)) >= 0 ? 0 : -1;
}

static int x11_set_sel_owner(struct x11_conn *x, uint32_t owner, uint32_t sel,
                             uint32_t ts) {
  uint8_t req[16];
  memset(req, 0, sizeof(req));
  req[0] = X_OP_SET_SEL_OWNER;
  put_u16(req + 2, 4);
  put_u32(req + 4, owner);
  put_u32(req + 8, sel);
  put_u32(req + 12, ts);
  return x11_send_req(x, req, sizeof(req)) >= 0 ? 0 : -1;
}

static int x11_convert_selection(struct x11_conn *x, uint32_t req_win,
                                 uint32_t sel, uint32_t target,
                                 uint32_t prop, uint32_t ts) {
  uint8_t req[24];
  memset(req, 0, sizeof(req));
  req[0] = X_OP_CONVERT_SELECTION;
  put_u16(req + 2, 6);
  put_u32(req + 4, req_win);
  put_u32(req + 8, sel);
  put_u32(req + 12, target);
  put_u32(req + 16, prop);
  put_u32(req + 20, ts);
  return x11_send_req(x, req, sizeof(req)) >= 0 ? 0 : -1;
}

static int x11_send_sel_notify(struct x11_conn *x, uint32_t ts, uint32_t requestor,
                               uint32_t sel, uint32_t target, uint32_t prop) {
  uint8_t req[44];
  memset(req, 0, sizeof(req));
  req[0] = X_OP_SEND_EVENT;
  req[1] = 0; /* propagate = False */
  put_u16(req + 2, 11);
  put_u32(req + 4, requestor);
  put_u32(req + 8, 0); /* event_mask */
  uint8_t *ev = req + 12;
  ev[0] = X_EV_SELECTION_NOTIFY;
  put_u32(ev + 4, ts);
  put_u32(ev + 8, requestor);
  put_u32(ev + 12, sel);
  put_u32(ev + 16, target);
  put_u32(ev + 20, prop);
  return x11_send_req(x, req, sizeof(req)) >= 0 ? 0 : -1;
}

static int x11_get_property_chunk(struct x11_conn *x, uint32_t win, uint32_t prop,
                                  int del, uint32_t *type_out, uint8_t *fmt_out,
                                  uint8_t **data_out, size_t *len_out) {
  *type_out = 0;
  *fmt_out = 0;
  *data_out = NULL;
  *len_out = 0;

  uint8_t req[24];
  memset(req, 0, sizeof(req));
  req[0] = X_OP_GET_PROPERTY;
  req[1] = del ? 1 : 0;
  put_u16(req + 2, 6);
  put_u32(req + 4, win);
  put_u32(req + 8, prop);
  put_u32(req + 12, 0); /* AnyPropertyType */
  put_u32(req + 16, 0); /* long_offset */
  put_u32(req + 20, (HBRDP_CLIP_MAX_BYTES + 3u) / 4u);

  int seq = x11_send_req(x, req, sizeof(req));
  if (seq < 0) return -1;
  uint8_t rep[32];
  uint8_t *extra = NULL;
  size_t extra_len = 0;
  if (x11_wait_reply(x, (uint16_t)seq, rep, &extra, &extra_len, 2000) != 0)
    return -1;

  uint8_t fmt = rep[1];
  uint32_t rtype = get_u32(rep + 8);
  uint32_t nitems = get_u32(rep + 16);
  size_t elem_sz = (fmt == 32) ? 4u : ((fmt == 16) ? 2u : 1u);
  size_t bytes = (size_t)nitems * elem_sz;
  if (bytes > extra_len) bytes = extra_len;

  *type_out = rtype;
  *fmt_out = fmt;
  *data_out = extra;
  *len_out = bytes;
  return 0;
}

/* ---- RANDR helpers ---- */
static uint32_t hb_px_to_mm(uint16_t px) {
  return ((uint32_t)px * 254u + 480u) / 960u; /* 96 DPI */
}

static int rr_query_screen_size(struct x11_conn *x, uint16_t *w_out, uint16_t *h_out) {
  if (!x->have_randr) return -1;
  uint8_t req[8];
  memset(req, 0, sizeof(req));
  req[0] = x->randr_op;
  req[1] = RR_GET_SCREEN_RESOURCES;
  put_u16(req + 2, 2);
  put_u32(req + 4, x->root);
  int seq = x11_send_req(x, req, sizeof(req));
  if (seq < 0) return -1;

  uint8_t rep[32];
  uint8_t *extra = NULL;
  size_t extra_len = 0;
  if (x11_wait_reply(x, (uint16_t)seq, rep, &extra, &extra_len, 2000) != 0)
    return -1;

  uint32_t cfg_ts = get_u32(rep + 12);
  uint16_t n_crtcs = get_u16(rep + 16);
  if (n_crtcs < 1 || !extra || extra_len < 4u) {
    free(extra);
    return -1;
  }
  uint32_t crtc0 = get_u32(extra);
  free(extra);

  uint8_t creq[12];
  memset(creq, 0, sizeof(creq));
  creq[0] = x->randr_op;
  creq[1] = RR_GET_CRTC_INFO;
  put_u16(creq + 2, 3);
  put_u32(creq + 4, crtc0);
  put_u32(creq + 8, cfg_ts);
  seq = x11_send_req(x, creq, sizeof(creq));
  if (seq < 0) return -1;

  uint8_t crep[32];
  if (x11_wait_reply(x, (uint16_t)seq, crep, NULL, NULL, 2000) != 0)
    return -1;
  uint32_t mode = get_u32(crep + 20);
  uint16_t cw = get_u16(crep + 16);
  uint16_t ch = get_u16(crep + 18);
  if (mode == 0 || cw == 0 || ch == 0)
    return 0; /* transient CRTC-off state */
  *w_out = cw;
  *h_out = ch;
  return 1;
}

static int rr_set_crtc(struct x11_conn *x, uint32_t crtc, uint32_t cfg_ts,
                       uint32_t mode, uint32_t output) {
  uint32_t has_out = (mode != 0 && output != 0) ? 1u : 0u;
  uint8_t req[32];
  memset(req, 0, sizeof(req));
  size_t len = 28u + has_out * 4u;
  req[0] = x->randr_op;
  req[1] = RR_SET_CRTC_CONFIG;
  put_u16(req + 2, (uint16_t)(len / 4u));
  put_u32(req + 4, crtc);
  put_u32(req + 8, 0);      /* CurrentTime */
  put_u32(req + 12, cfg_ts);
  put_u16(req + 16, 0);     /* x = 0 */
  put_u16(req + 18, 0);     /* y = 0 */
  put_u32(req + 20, mode);
  put_u16(req + 24, RR_ROTATE_0);
  if (has_out)
    put_u32(req + 28, output);

  int seq = x11_send_req(x, req, len);
  if (seq < 0) return -1;
  uint8_t rep[32];
  if (x11_wait_reply(x, (uint16_t)seq, rep, NULL, NULL, 2000) != 0)
    return -1;
  return (rep[1] == RR_SET_CONFIG_SUCCESS) ? 0 : -1;
}

static uint32_t rr_create_custom_mode(struct x11_conn *x, uint16_t w, uint16_t h) {
  char name[32];
  int nlen = snprintf(name, sizeof(name), "%ux%u", (unsigned)w, (unsigned)h);
  if (nlen <= 0) return 0;
  size_t padded = pad4((size_t)nlen);
  size_t total = 40u + padded;
  uint8_t req[80];
  if (total > sizeof(req)) return 0;
  memset(req, 0, total);
  req[0] = x->randr_op;
  req[1] = RR_CREATE_MODE;
  put_u16(req + 2, (uint16_t)(total / 4u));
  put_u32(req + 4, x->root);

  /* xRRModeInfo at offset 8 (32 bytes, matching hbRRMode in hbscreen.c). */
  uint16_t hss = (uint16_t)(w + 48u);
  uint16_t hse = (uint16_t)(w + 80u);
  uint16_t htot = (uint16_t)(w + 160u);
  uint16_t vss = (uint16_t)(h + 3u);
  uint16_t vse = (uint16_t)(h + 8u);
  uint16_t vtot = (uint16_t)(h + 45u);
  uint32_t dot_clock = (uint32_t)htot * (uint32_t)vtot * 60u;

  uint8_t *mi = req + 8;
  put_u32(mi + 0, 0);          /* id */
  put_u16(mi + 4, w);          /* width */
  put_u16(mi + 6, h);          /* height */
  put_u32(mi + 8, dot_clock);  /* dotClock */
  put_u16(mi + 12, hss);       /* hSyncStart */
  put_u16(mi + 14, hse);       /* hSyncEnd */
  put_u16(mi + 16, htot);      /* hTotal */
  put_u16(mi + 18, 0);         /* hSkew */
  put_u16(mi + 20, vss);       /* vSyncStart */
  put_u16(mi + 22, vse);       /* vSyncEnd */
  put_u16(mi + 24, vtot);      /* vTotal */
  put_u16(mi + 26, (uint16_t)nlen); /* nameLength */
  put_u32(mi + 28, 0);         /* modeFlags */
  memcpy(req + 40, name, (size_t)nlen);

  int seq = x11_send_req(x, req, total);
  if (seq < 0) return 0;
  uint8_t rep[32];
  if (x11_wait_reply(x, (uint16_t)seq, rep, NULL, NULL, 2000) != 0)
    return 0;
  return get_u32(rep + 8);
}

static void rr_add_output_mode(struct x11_conn *x, uint32_t output, uint32_t mode) {
  uint8_t req[12];
  memset(req, 0, sizeof(req));
  req[0] = x->randr_op;
  req[1] = RR_ADD_OUTPUT_MODE;
  put_u16(req + 2, 3);
  put_u32(req + 4, output);
  put_u32(req + 8, mode);
  (void)x11_send_req(x, req, sizeof(req));
}

static void rr_delete_and_destroy_mode(struct x11_conn *x, uint32_t output,
                                       uint32_t mode) {
  if (!mode) return;
  if (output) {
    uint8_t dreq[12];
    memset(dreq, 0, sizeof(dreq));
    dreq[0] = x->randr_op;
    dreq[1] = RR_DELETE_OUTPUT_MODE;
    put_u16(dreq + 2, 3);
    put_u32(dreq + 4, output);
    put_u32(dreq + 8, mode);
    (void)x11_send_req(x, dreq, sizeof(dreq));
  }
  uint8_t mreq[8];
  memset(mreq, 0, sizeof(mreq));
  mreq[0] = x->randr_op;
  mreq[1] = RR_DESTROY_MODE;
  put_u16(mreq + 2, 2);
  put_u32(mreq + 4, mode);
  (void)x11_send_req(x, mreq, sizeof(mreq));
}

static int rr_apply_resize(struct x11_conn *x, uint16_t w, uint16_t h) {
  if (!x->have_randr)
    return HBRDP_RESIZE_UNSUPPORTED;

  /* 1. Fetch screen resources (CRTC, output, existing modes, configTimestamp). */
  uint8_t req[8];
  memset(req, 0, sizeof(req));
  req[0] = x->randr_op;
  req[1] = RR_GET_SCREEN_RESOURCES;
  put_u16(req + 2, 2);
  put_u32(req + 4, x->root);
  int seq = x11_send_req(x, req, sizeof(req));
  if (seq < 0) return HBRDP_RESIZE_FAILED;

  uint8_t rep[32];
  uint8_t *extra = NULL;
  size_t extra_len = 0;
  if (x11_wait_reply(x, (uint16_t)seq, rep, &extra, &extra_len, 2000) != 0 || !extra) {
    free(extra);
    return HBRDP_RESIZE_FAILED;
  }

  uint32_t cfg_ts = get_u32(rep + 12);
  uint16_t n_crtcs = get_u16(rep + 16);
  uint16_t n_outputs = get_u16(rep + 18);
  uint16_t n_modes = get_u16(rep + 20);
  size_t need = (size_t)n_crtcs * 4u + (size_t)n_outputs * 4u + (size_t)n_modes * 32u;
  if (n_crtcs < 1 || n_outputs < 1 || extra_len < need) {
    free(extra);
    return HBRDP_RESIZE_FAILED;
  }

  uint32_t crtc = get_u32(extra);
  uint32_t output = get_u32(extra + (size_t)n_crtcs * 4u);
  const uint8_t *modes_p = extra + (size_t)(n_crtcs + n_outputs) * 4u;

  uint32_t target_mode = 0;
  uint32_t orig_mode = 0;
  for (uint16_t i = 0; i < n_modes; i++) {
    const uint8_t *mi = modes_p + (size_t)i * 32u;
    uint16_t mw = get_u16(mi + 4);
    uint16_t mh = get_u16(mi + 6);
    if (mw == w && mh == h && target_mode == 0)
      target_mode = get_u32(mi + 0);
    if (mw == x->root_w && mh == x->root_h && orig_mode == 0)
      orig_mode = get_u32(mi + 0);
  }
  free(extra);

  uint32_t newly_created = 0;
  if (target_mode == 0) {
    newly_created = rr_create_custom_mode(x, w, h);
    if (!newly_created)
      return HBRDP_RESIZE_FAILED;
    rr_add_output_mode(x, output, newly_created);
    target_mode = newly_created;
  }

  /* 2. Suppress echo of our own RandR change notifications. */
  x->suppress_rr_until_ms = mono_ms() + 350ull;

  /* 3. Universal shrink/grow-safe RandR transition (matches IceWM 0005 patch):
   *    CRTC off -> RRSetScreenSize -> CRTC on. */
  if (rr_set_crtc(x, crtc, cfg_ts, 0, 0) != 0) {
    if (newly_created) rr_delete_and_destroy_mode(x, output, newly_created);
    return HBRDP_RESIZE_FAILED;
  }

  uint8_t sreq[20];
  memset(sreq, 0, sizeof(sreq));
  sreq[0] = x->randr_op;
  sreq[1] = RR_SET_SCREEN_SIZE;
  put_u16(sreq + 2, 5);
  put_u32(sreq + 4, x->root);
  put_u16(sreq + 8, w);
  put_u16(sreq + 10, h);
  put_u32(sreq + 12, hb_px_to_mm(w));
  put_u32(sreq + 16, hb_px_to_mm(h));
  if (x11_send_req(x, sreq, sizeof(sreq)) < 0 ||
      rr_set_crtc(x, crtc, cfg_ts, target_mode, output) != 0) {
    /* Roll back to previous mode so display is never left blank. */
    put_u16(sreq + 8, x->root_w);
    put_u16(sreq + 10, x->root_h);
    put_u32(sreq + 12, hb_px_to_mm(x->root_w));
    put_u32(sreq + 16, hb_px_to_mm(x->root_h));
    (void)x11_send_req(x, sreq, sizeof(sreq));
    if (orig_mode) (void)rr_set_crtc(x, crtc, cfg_ts, orig_mode, output);
    if (newly_created) rr_delete_and_destroy_mode(x, output, newly_created);
    return HBRDP_RESIZE_FAILED;
  }

  /* Clean up previous custom user mode if we switched away from it. */
  if (x->custom_mode_id && x->custom_mode_id != target_mode) {
    rr_delete_and_destroy_mode(x, x->custom_mode_output, x->custom_mode_id);
    x->custom_mode_id = 0;
    x->custom_mode_output = 0;
  }
  if (newly_created) {
    x->custom_mode_id = newly_created;
    x->custom_mode_output = output;
  }

  x->root_w = w;
  x->root_h = h;
  return HBRDP_RESIZE_OK;
}

/* ---- X11 session connect & extension initialization ---- */
static void x11_close_conn(struct x11_conn *x) {
  if (x->fd >= 0) close(x->fd);
  free(x->incr_buf);
  memset(x, 0, sizeof(*x));
  x->fd = -1;
}

static int x11_connect_and_setup(struct hbrdp_x11_bridge *b, struct x11_conn *x) {
  x11_close_conn(x);

  char dpy_num[16] = "0";
  int fd = x11_open_socket(b->display_str, dpy_num);
  if (fd < 0) return -1;

  int fl = fcntl(fd, F_GETFL, 0);
  if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  x->fd = fd;

  char auth_name[32] = {0};
  uint8_t auth_data[64] = {0};
  size_t anlen = 0, adlen = 0;
  load_xauth_cookie(dpy_num, auth_name, &anlen, auth_data, &adlen);

  size_t setup_len = 12u + pad4(anlen) + pad4(adlen);
  uint8_t setup[160];
  memset(setup, 0, setup_len);
  setup[0] = 'l'; /* LSB first */
  put_u16(setup + 2, 11);
  put_u16(setup + 4, 0);
  put_u16(setup + 6, (uint16_t)anlen);
  put_u16(setup + 8, (uint16_t)adlen);
  if (anlen) memcpy(setup + 12, auth_name, anlen);
  if (adlen) memcpy(setup + 12 + pad4(anlen), auth_data, adlen);

  if (x11_write_all(x, setup, setup_len, 2000) != 0) {
    x11_close_conn(x);
    return -1;
  }

  uint8_t shdr[8];
  if (x11_read_exact(x, shdr, 8, 2000) != 0 || shdr[0] != 1) {
    x11_close_conn(x);
    return -1;
  }
  size_t body_len = (size_t)get_u16(shdr + 6) * 4u;
  if (body_len < 32 || body_len > 262144) {
    x11_close_conn(x);
    return -1;
  }
  uint8_t *body = malloc(body_len);
  if (!body) {
    x11_close_conn(x);
    return -1;
  }
  if (x11_read_exact(x, body, body_len, 2000) != 0) {
    free(body);
    x11_close_conn(x);
    return -1;
  }

  x->rid_base = get_u32(body + 4);
  x->rid_mask = get_u32(body + 8);
  uint16_t max_req_words = get_u16(body + 18);
  x->max_req_bytes = max_req_words ? (uint32_t)max_req_words * 4u : 65536u;
  uint16_t vendor_len = get_u16(body + 16);
  uint8_t num_roots = body[20];
  uint8_t num_formats = body[21];

  size_t screen_off = 32u + pad4(vendor_len) + (size_t)num_formats * 8u;
  if (num_roots < 1 || screen_off + 28u > body_len) {
    free(body);
    x11_close_conn(x);
    return -1;
  }
  x->root = get_u32(body + screen_off + 0);
  x->root_w = get_u16(body + screen_off + 20);
  x->root_h = get_u16(body + screen_off + 22);
  free(body);

  /* Create 1x1 unmapped InputOnly helper window for selection ownership. */
  x->clip_win = x11_alloc_id(x);
  uint8_t cw_req[36];
  memset(cw_req, 0, sizeof(cw_req));
  cw_req[0] = X_OP_CREATE_WINDOW;
  cw_req[1] = 0; /* CopyFromParent depth */
  put_u16(cw_req + 2, 9);
  put_u32(cw_req + 4, x->clip_win);
  put_u32(cw_req + 8, x->root);
  put_u16(cw_req + 12, 0);
  put_u16(cw_req + 14, 0);
  put_u16(cw_req + 16, 1);
  put_u16(cw_req + 18, 1);
  put_u16(cw_req + 20, 0);
  put_u16(cw_req + 22, 2); /* InputOnly */
  put_u32(cw_req + 24, 0); /* CopyFromParent visual */
  put_u32(cw_req + 28, X_CW_EVENT_MASK);
  put_u32(cw_req + 32, X_PROPERTY_CHANGE_MASK);
  if (x11_send_req(x, cw_req, sizeof(cw_req)) < 0) {
    x11_close_conn(x);
    return -1;
  }

  /* Intern clipboard atoms. */
  x->atom_clipboard = x11_intern_atom(x, "CLIPBOARD");
  x->atom_targets = x11_intern_atom(x, "TARGETS");
  x->atom_timestamp = x11_intern_atom(x, "TIMESTAMP");
  x->atom_utf8 = x11_intern_atom(x, "UTF8_STRING");
  x->atom_text = x11_intern_atom(x, "TEXT");
  x->atom_text_plain_utf8 = x11_intern_atom(x, "text/plain;charset=utf-8");
  x->atom_incr = x11_intern_atom(x, "INCR");
  x->atom_prop = x11_intern_atom(x, "HBRDP_CLIP");

  /* Initialize XFIXES for zero-poll clipboard change notifications. */
  if (x11_query_ext(x, "XFIXES", &x->xfixes_op, &x->xfixes_ev_base)) {
    uint8_t qv[12];
    memset(qv, 0, sizeof(qv));
    qv[0] = x->xfixes_op;
    qv[1] = XFIXES_QUERY_VERSION;
    put_u16(qv + 2, 3);
    put_u32(qv + 4, 5);
    put_u32(qv + 8, 0);
    int seq = x11_send_req(x, qv, sizeof(qv));
    uint8_t rep[32];
    if (seq >= 0 && x11_wait_reply(x, (uint16_t)seq, rep, NULL, NULL, 2000) == 0) {
      x->have_xfixes = 1;
      if (x->atom_clipboard) {
        uint8_t ss[16];
        memset(ss, 0, sizeof(ss));
        ss[0] = x->xfixes_op;
        ss[1] = XFIXES_SELECT_SEL_INPUT;
        put_u16(ss + 2, 4);
        put_u32(ss + 4, x->clip_win);
        put_u32(ss + 8, x->atom_clipboard);
        put_u32(ss + 12, XFIXES_SET_SEL_OWNER_MASK |
                         XFIXES_SEL_WIN_DESTROY_MASK |
                         XFIXES_SEL_CLIENT_CLOSE_MASK);
        (void)x11_send_req(x, ss, sizeof(ss));
      }
    }
  }

  /* Initialize RANDR for dynamic resolution resize + guest-initiated mode tracking. */
  x->rr_min_w = HBRDP_RESIZE_MIN_W;
  x->rr_min_h = HBRDP_RESIZE_MIN_H;
  x->rr_max_w = b->cfg.max_width ? b->cfg.max_width : x->root_w;
  x->rr_max_h = b->cfg.max_height ? b->cfg.max_height : x->root_h;
  if (x11_query_ext(x, "RANDR", &x->randr_op, &x->randr_ev_base)) {
    uint8_t qv[12];
    memset(qv, 0, sizeof(qv));
    qv[0] = x->randr_op;
    qv[1] = RR_QUERY_VERSION;
    put_u16(qv + 2, 3);
    put_u32(qv + 4, 1);
    put_u32(qv + 8, 5);
    int seq = x11_send_req(x, qv, sizeof(qv));
    uint8_t rep[32];
    if (seq >= 0 && x11_wait_reply(x, (uint16_t)seq, rep, NULL, NULL, 2000) == 0) {
      x->have_randr = 1;
      /* Query screen size range. */
      uint8_t sr[8];
      memset(sr, 0, sizeof(sr));
      sr[0] = x->randr_op;
      sr[1] = RR_GET_SCREEN_SIZE_RANGE;
      put_u16(sr + 2, 2);
      put_u32(sr + 4, x->root);
      seq = x11_send_req(x, sr, sizeof(sr));
      if (seq >= 0 && x11_wait_reply(x, (uint16_t)seq, rep, NULL, NULL, 2000) == 0) {
        uint16_t minw = get_u16(rep + 8);
        uint16_t minh = get_u16(rep + 10);
        uint16_t maxw = get_u16(rep + 12);
        uint16_t maxh = get_u16(rep + 14);
        if (minw >= 64) x->rr_min_w = minw;
        if (minh >= 64) x->rr_min_h = minh;
        if (maxw >= minw && (x->rr_max_w == 0 || maxw < x->rr_max_w))
          x->rr_max_w = maxw;
        if (maxh >= minh && (x->rr_max_h == 0 || maxh < x->rr_max_h))
          x->rr_max_h = maxh;
      }
      /* Select RandR screen/CRTC notifications for guest-initiated mode switches. */
      uint8_t si[12];
      memset(si, 0, sizeof(si));
      si[0] = x->randr_op;
      si[1] = RR_SELECT_INPUT;
      put_u16(si + 2, 3);
      put_u32(si + 4, x->root);
      put_u16(si + 8, RR_SCREEN_CHANGE_MASK | RR_CRTC_CHANGE_MASK);
      (void)x11_send_req(x, si, sizeof(si));

      uint16_t cw = 0, ch = 0;
      if (rr_query_screen_size(x, &cw, &ch) == 1) {
        x->root_w = cw;
        x->root_h = ch;
      }
    }
  }

  pthread_mutex_lock(&b->mu);
  b->connected = 1;
  b->have_xfixes = x->have_xfixes;
  b->have_randr = x->have_randr;
  b->cur_w = x->root_w;
  b->cur_h = x->root_h;
  b->max_w = x->rr_max_w;
  b->max_h = x->rr_max_h;
  int has_cached_clip = (b->clip_len > 0 && b->clip_dirty_for_x11);
  pthread_mutex_unlock(&b->mu);

  printf("[hbrdpd:x11] connected to %s (%ux%u, max=%ux%u, xfixes=%d, randr=%d)\n",
         b->display_str, (unsigned)x->root_w, (unsigned)x->root_h,
         (unsigned)x->rr_max_w, (unsigned)x->rr_max_h,
         x->have_xfixes, x->have_randr);
  fflush(stdout);

  /* Notify hbrdpd of current initial X11 screen size (e.g. HB_SCREEN_SIZE=1280x720). */
  if (b->cfg.on_resize && x->root_w > 0 && x->root_h > 0) {
    b->cfg.on_resize(b->cfg.cb_user, x->root_w, x->root_h,
                     x->rr_max_w, x->rr_max_h);
  }
  if (has_cached_clip && x->atom_clipboard) {
    (void)x11_set_sel_owner(x, x->clip_win, x->atom_clipboard, 0);
  }
  return 0;
}

/* ---- X11 Event Dispatch ---- */
static void deliver_guest_clipboard(struct hbrdp_x11_bridge *b,
                                    uint8_t sel, const char *data, size_t len) {
  if (len > HBRDP_CLIP_MAX_BYTES) len = HBRDP_CLIP_MAX_BYTES;
  uint64_t h = hbrdp_clip_hash64(data, len);

  int changed = 0;
  pthread_mutex_lock(&b->mu);
  if (h != b->clip_hash || len != b->clip_len) {
    if (len + 1 > b->clip_cap) {
      char *nb = realloc(b->clip_buf, len + 1);
      if (nb) {
        b->clip_buf = nb;
        b->clip_cap = len + 1;
      }
    }
    if (b->clip_buf && len + 1 <= b->clip_cap) {
      if (len > 0) memcpy(b->clip_buf, data, len);
      b->clip_buf[len] = '\0';
      b->clip_len = len;
      b->clip_hash = h;
      b->clip_sel = sel;
      b->clip_dirty_for_x11 = 0;
      changed = 1;
    }
  }
  pthread_mutex_unlock(&b->mu);

  if (changed && b->cfg.on_clipboard)
    b->cfg.on_clipboard(b->cfg.cb_user, sel, data, len);
}

static void handle_selection_request(struct hbrdp_x11_bridge *b,
                                     struct x11_conn *x, const uint8_t ev[32]) {
  uint32_t ts = get_u32(ev + 4);
  uint32_t requestor = get_u32(ev + 12);
  uint32_t sel = get_u32(ev + 16);
  uint32_t target = get_u32(ev + 20);
  uint32_t prop = get_u32(ev + 24);
  if (prop == 0) prop = target;

  uint32_t reply_prop = 0;
  if (target == x->atom_targets) {
    uint32_t targets[6];
    size_t nt = 0;
    targets[nt++] = x->atom_targets;
    if (x->atom_timestamp) targets[nt++] = x->atom_timestamp;
    if (x->atom_utf8) targets[nt++] = x->atom_utf8;
    targets[nt++] = X_ATOM_STRING;
    if (x->atom_text) targets[nt++] = x->atom_text;
    if (x->atom_text_plain_utf8) targets[nt++] = x->atom_text_plain_utf8;
    if (x11_change_property(x, requestor, prop, X_ATOM_ATOM, 32, 0,
                            targets, nt) == 0)
      reply_prop = prop;
  } else if (x->atom_timestamp && target == x->atom_timestamp) {
    uint32_t tval = x->own_time;
    if (x11_change_property(x, requestor, prop, X_ATOM_INTEGER, 32, 0,
                            &tval, 1) == 0)
      reply_prop = prop;
  } else if ((x->atom_utf8 && target == x->atom_utf8) ||
             target == X_ATOM_STRING ||
             (x->atom_text && target == x->atom_text) ||
             (x->atom_text_plain_utf8 && target == x->atom_text_plain_utf8)) {
    char *copy = NULL;
    size_t clen = 0;
    pthread_mutex_lock(&b->mu);
    clen = b->clip_len;
    if (clen > 0 && b->clip_buf) {
      copy = malloc(clen);
      if (copy) memcpy(copy, b->clip_buf, clen);
    }
    pthread_mutex_unlock(&b->mu);

    uint32_t out_type = (target == x->atom_text && x->atom_utf8) ? x->atom_utf8 : target;
    if (x11_change_property(x, requestor, prop, out_type, 8, 0,
                            copy ? copy : "", copy ? clen : 0) == 0)
      reply_prop = prop;
    free(copy);
  }

  (void)x11_send_sel_notify(x, ts, requestor, sel, target, reply_prop);
}

static void handle_selection_notify(struct hbrdp_x11_bridge *b,
                                    struct x11_conn *x, const uint8_t ev[32]) {
  uint32_t requestor = get_u32(ev + 8);
  uint32_t sel = get_u32(ev + 12);
  uint32_t prop = get_u32(ev + 20);
  if (requestor != x->clip_win) return;

  if (prop == 0) {
    /* UTF8_STRING refused -> retry once with legacy STRING target. */
    if (!x->tried_string_fallback) {
      x->tried_string_fallback = 1;
      (void)x11_convert_selection(x, x->clip_win, sel, X_ATOM_STRING,
                                  x->atom_prop, x->pending_sel_time);
    }
    return;
  }

  uint32_t rtype = 0;
  uint8_t fmt = 0;
  uint8_t *data = NULL;
  size_t len = 0;
  if (x11_get_property_chunk(x, x->clip_win, prop, 1, &rtype, &fmt,
                             &data, &len) != 0)
    return;

  if (x->atom_incr && rtype == x->atom_incr) {
    /* Start incremental ICCCM transfer. */
    free(data);
    x->incr_active = 1;
    x->incr_len = 0;
    x->incr_deadline_ms = mono_ms() + 2000ull;
    return;
  }

  if (fmt == 8 && data && len > 0) {
    uint8_t sel_id = (sel == X_ATOM_PRIMARY) ? HBRDP_CLIP_SEL_PRIMARY
                                             : HBRDP_CLIP_SEL_CLIPBOARD;
    deliver_guest_clipboard(b, sel_id, (const char *)data, len);
  }
  free(data);
}

static void handle_property_notify(struct hbrdp_x11_bridge *b,
                                   struct x11_conn *x, const uint8_t ev[32]) {
  if (!x->incr_active) return;
  uint32_t win = get_u32(ev + 4);
  uint32_t atom = get_u32(ev + 8);
  uint8_t state = ev[16];
  if (win != x->clip_win || atom != x->atom_prop || state != 0 /* NewValue */)
    return;

  uint32_t rtype = 0;
  uint8_t fmt = 0;
  uint8_t *data = NULL;
  size_t len = 0;
  if (x11_get_property_chunk(x, x->clip_win, x->atom_prop, 1, &rtype, &fmt,
                             &data, &len) != 0) {
    x->incr_active = 0;
    return;
  }

  if (len == 0) {
    /* End of INCR transfer. */
    x->incr_active = 0;
    if (x->incr_buf && x->incr_len > 0) {
      deliver_guest_clipboard(b, HBRDP_CLIP_SEL_CLIPBOARD, x->incr_buf, x->incr_len);
    }
    x->incr_len = 0;
  } else if (fmt == 8 && data) {
    size_t room = (x->incr_len < HBRDP_CLIP_MAX_BYTES)
                    ? (HBRDP_CLIP_MAX_BYTES - x->incr_len) : 0;
    size_t take = len < room ? len : room;
    if (take > 0) {
      if (x->incr_len + take + 1 > x->incr_cap) {
        size_t ncap = x->incr_len + take + 4096u;
        if (ncap > HBRDP_CLIP_MAX_BYTES + 1) ncap = HBRDP_CLIP_MAX_BYTES + 1;
        char *nb = realloc(x->incr_buf, ncap);
        if (nb) {
          x->incr_buf = nb;
          x->incr_cap = ncap;
        }
      }
      if (x->incr_buf && x->incr_len + take <= x->incr_cap) {
        memcpy(x->incr_buf + x->incr_len, data, take);
        x->incr_len += take;
      }
    }
    x->incr_deadline_ms = mono_ms() + 2000ull;
  }
  free(data);
}

static void dispatch_x11_event(struct hbrdp_x11_bridge *b, struct x11_conn *x,
                               const uint8_t ev[32]) {
  uint8_t code = ev[0] & 0x7fu;

  if (code == X_EV_SELECTION_REQUEST) {
    handle_selection_request(b, x, ev);
    return;
  }
  if (code == X_EV_SELECTION_NOTIFY) {
    handle_selection_notify(b, x, ev);
    return;
  }
  if (code == X_EV_PROPERTY_NOTIFY) {
    handle_property_notify(b, x, ev);
    return;
  }
  if (code == X_EV_SELECTION_CLEAR) {
    return;
  }

  /* XFixesSelectionNotify */
  if (x->have_xfixes && code == x->xfixes_ev_base) {
    uint8_t subtype = ev[1];
    uint32_t owner = get_u32(ev + 8);
    uint32_t sel = get_u32(ev + 12);
    uint32_t sel_ts = get_u32(ev + 20);
    if (subtype == XFIXES_SEL_NOTIFY_SUB_OWNER &&
        owner != 0 && owner != x->clip_win && sel == x->atom_clipboard) {
      x->incr_active = 0;
      x->incr_len = 0;
      x->pending_sel_atom = sel;
      x->pending_sel_time = sel_ts;
      x->tried_string_fallback = 0;
      uint32_t target = x->atom_utf8 ? x->atom_utf8 : X_ATOM_STRING;
      (void)x11_convert_selection(x, x->clip_win, sel, target,
                                  x->atom_prop, sel_ts);
    }
    return;
  }

  /* RANDR ScreenChangeNotify / CrtcChangeNotify (guest-initiated resize) */
  if (x->have_randr && (code == x->randr_ev_base || code == (uint8_t)(x->randr_ev_base + 1))) {
    if (mono_ms() < x->suppress_rr_until_ms)
      return;
    uint16_t cw = 0, ch = 0;
    if (rr_query_screen_size(x, &cw, &ch) == 1) {
      cw &= (uint16_t)~1u;
      ch &= (uint16_t)~1u;
      if (cw >= HBRDP_RESIZE_MIN_W && ch >= HBRDP_RESIZE_MIN_H &&
          (cw != x->root_w || ch != x->root_h)) {
        x->root_w = cw;
        x->root_h = ch;
        pthread_mutex_lock(&b->mu);
        b->cur_w = cw;
        b->cur_h = ch;
        pthread_mutex_unlock(&b->mu);
        if (b->cfg.on_resize)
          b->cfg.on_resize(b->cfg.cb_user, cw, ch, x->rr_max_w, x->rr_max_h);
      }
    }
  }
}

static void drain_pending_events(struct hbrdp_x11_bridge *b, struct x11_conn *x) {
  uint8_t ev[32];
  while (x11_pop_ev(x, ev))
    dispatch_x11_event(b, x, ev);
}

static void process_bridge_commands(struct hbrdp_x11_bridge *b, struct x11_conn *x) {
  int do_clip = 0;
  uint8_t sel = HBRDP_CLIP_SEL_CLIPBOARD;
  int do_resize = 0;
  uint16_t rw = 0, rh = 0;

  pthread_mutex_lock(&b->mu);
  if (b->clip_dirty_for_x11) {
    do_clip = 1;
    sel = b->clip_sel;
    b->clip_dirty_for_x11 = 0;
  }
  if (b->resize_pending) {
    do_resize = 1;
    rw = b->resize_req_w;
    rh = b->resize_req_h;
    b->resize_pending = 0;
  }
  pthread_mutex_unlock(&b->mu);

  if (do_clip && x->fd >= 0 && x->atom_clipboard) {
    uint32_t sel_atom = (sel == HBRDP_CLIP_SEL_PRIMARY) ? X_ATOM_PRIMARY
                                                        : x->atom_clipboard;
    x->own_time = 0;
    (void)x11_set_sel_owner(x, x->clip_win, sel_atom, 0);
  }

  if (do_resize) {
    int status = HBRDP_RESIZE_UNSUPPORTED;
    uint16_t out_w = x->root_w, out_h = x->root_h;
    uint16_t max_w = x->rr_max_w, max_h = x->rr_max_h;

    if (x->fd >= 0 && x->have_randr) {
      uint16_t cw = rw, ch = rh;
      int clamped = 0;
      if (cw < x->rr_min_w) { cw = x->rr_min_w; clamped = 1; }
      if (ch < x->rr_min_h) { ch = x->rr_min_h; clamped = 1; }
      if (max_w && cw > max_w) { cw = max_w; clamped = 1; }
      if (max_h && ch > max_h) { ch = max_h; clamped = 1; }
      if (cw & 1u) { cw &= (uint16_t)~1u; clamped = 1; }
      if (ch & 1u) { ch &= (uint16_t)~1u; clamped = 1; }

      if (cw == x->root_w && ch == x->root_h) {
        status = clamped ? HBRDP_RESIZE_CLAMPED : HBRDP_RESIZE_OK;
        out_w = cw;
        out_h = ch;
      } else {
        int rrc = rr_apply_resize(x, cw, ch);
        if (rrc == HBRDP_RESIZE_OK) {
          status = clamped ? HBRDP_RESIZE_CLAMPED : HBRDP_RESIZE_OK;
          out_w = cw;
          out_h = ch;
        } else {
          status = rrc;
        }
      }
    }

    pthread_mutex_lock(&b->mu);
    if (status == HBRDP_RESIZE_OK || status == HBRDP_RESIZE_CLAMPED) {
      b->cur_w = out_w;
      b->cur_h = out_h;
    }
    b->resize_result = status;
    b->resize_res_w = out_w;
    b->resize_res_h = out_h;
    b->resize_res_max_w = max_w;
    b->resize_res_max_h = max_h;
    b->resize_done = 1;
    pthread_cond_broadcast(&b->resize_cv);
    pthread_mutex_unlock(&b->mu);
  }
}

static void *x11_thread_fn(void *arg) {
  struct hbrdp_x11_bridge *b = (struct hbrdp_x11_bridge *)arg;
  struct x11_conn x;
  memset(&x, 0, sizeof(x));
  x.fd = -1;

  int backoff_ms = 500;
  uint64_t next_retry_ms = 0;

  while (!atomic_load(&b->stopping)) {
    if (x.fd < 0) {
      uint64_t now = mono_ms();
      if (now >= next_retry_ms) {
        if (x11_connect_and_setup(b, &x) == 0) {
          backoff_ms = 500;
          continue;
        }
        next_retry_ms = mono_ms() + (uint64_t)backoff_ms;
        if (backoff_ms < 5000) backoff_ms *= 2;
      }

      /* Answer any pending resize RPC immediately as UNSUPPORTED while disconnected. */
      process_bridge_commands(b, &x);

      struct pollfd pfd = { .fd = b->cmd_pipe[0], .events = POLLIN };
      int wait_ms = hbrdp_x11_calc_retry_wait_ms(next_retry_ms, mono_ms());
      if (poll(&pfd, 1, wait_ms) > 0 && (pfd.revents & POLLIN)) {
        uint8_t drain[32];
        while (read(b->cmd_pipe[0], drain, sizeof(drain)) > 0) {}
      }
      continue;
    }

    drain_pending_events(b, &x);
    process_bridge_commands(b, &x);

    if (x.incr_active && mono_ms() >= x.incr_deadline_ms) {
      x.incr_active = 0;
      x.incr_len = 0;
      (void)x11_delete_property(&x, x.clip_win, x.atom_prop);
    }

    struct pollfd pfds[2] = {
      { .fd = x.fd, .events = POLLIN },
      { .fd = b->cmd_pipe[0], .events = POLLIN },
    };
    int pr = poll(pfds, 2, x.incr_active ? 200 : 1000);
    if (pr < 0) {
      if (errno == EINTR) continue;
      usleep(50000);
      continue;
    }

    if (pfds[1].revents & POLLIN) {
      uint8_t drain[32];
      while (read(b->cmd_pipe[0], drain, sizeof(drain)) > 0) {}
      process_bridge_commands(b, &x);
    }

    if (pfds[0].revents & (POLLIN | POLLERR | POLLHUP)) {
      for (;;) {
        uint8_t pkt[32];
        ssize_t r0;
        do {
          r0 = recv(x.fd, pkt, 1, 0);
        } while (r0 < 0 && errno == EINTR);
        if (r0 < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
          break;
        if (r0 <= 0 || x11_read_exact(&x, pkt + 1, 31, 1000) != 0) {
          /* X11 server disconnected -> clean up and reconnect later. */
          x11_close_conn(&x);
          pthread_mutex_lock(&b->mu);
          b->connected = 0;
          b->have_randr = 0;
          b->have_xfixes = 0;
          pthread_mutex_unlock(&b->mu);
          next_retry_ms = mono_ms() + 1000ull;
          break;
        }
        uint8_t kind = pkt[0];
        if (kind == 1) {
          uint32_t ew = get_u32(pkt + 4);
          if (ew > 0 && ew < 1048576u)
            (void)x11_drain_bytes(&x, (size_t)ew * 4u, 1000);
        } else if (kind >= 2) {
          if ((kind & 0x7fu) == X_EV_GENERIC_EVENT) {
            uint32_t ew = get_u32(pkt + 4);
            if (ew > 0 && ew < 65536u)
              (void)x11_drain_bytes(&x, (size_t)ew * 4u, 1000);
          } else {
            dispatch_x11_event(b, &x, pkt);
          }
        }
      }
    }
  }

  x11_close_conn(&x);
  return NULL;
}

static void wake_x11_thread(struct hbrdp_x11_bridge *b) {
  if (b->cmd_pipe[1] >= 0) {
    uint8_t byte = 1;
    ssize_t w = write(b->cmd_pipe[1], &byte, 1);
    (void)w;
  }
}

/* ---- Public API ---- */

struct hbrdp_x11_bridge *hbrdp_x11_start(const struct hbrdp_x11_cfg *cfg) {
  if (!cfg) return NULL;
  struct hbrdp_x11_bridge *b = calloc(1, sizeof(*b));
  if (!b) return NULL;
  b->cfg = *cfg;
  b->cmd_pipe[0] = -1;
  b->cmd_pipe[1] = -1;
  b->max_w = cfg->max_width ? cfg->max_width : 1920;
  b->max_h = cfg->max_height ? cfg->max_height : 1080;
  atomic_init(&b->stopping, 0);
  pthread_mutex_init(&b->mu, NULL);
  pthread_mutex_init(&b->resize_rpc_mu, NULL);
  x11_cond_init_mono(&b->resize_cv, &b->use_mono_cond);

  const char *dpy = cfg->display;
  if (!dpy || !dpy[0]) dpy = getenv("DISPLAY");
  if (!dpy || !dpy[0]) dpy = ":0";
  snprintf(b->display_str, sizeof(b->display_str), "%s", dpy);

  if (!cfg->disabled) {
    if (x11_make_nonblock_pipe(b->cmd_pipe) != 0) {
      pthread_cond_destroy(&b->resize_cv);
      pthread_mutex_destroy(&b->resize_rpc_mu);
      pthread_mutex_destroy(&b->mu);
      free(b);
      return NULL;
    }
    if (pthread_create(&b->thr, NULL, x11_thread_fn, b) == 0) {
      b->thr_started = 1;
    }
  }
  return b;
}

void hbrdp_x11_stop(struct hbrdp_x11_bridge *b) {
  if (!b) return;
  atomic_store(&b->stopping, 1);
  wake_x11_thread(b);
  if (b->thr_started)
    pthread_join(b->thr, NULL);
  if (b->cmd_pipe[0] >= 0) close(b->cmd_pipe[0]);
  if (b->cmd_pipe[1] >= 0) close(b->cmd_pipe[1]);
  free(b->clip_buf);
  pthread_cond_destroy(&b->resize_cv);
  pthread_mutex_destroy(&b->resize_rpc_mu);
  pthread_mutex_destroy(&b->mu);
  free(b);
}

int hbrdp_x11_set_clipboard(struct hbrdp_x11_bridge *b, uint8_t selection,
                            const char *utf8, size_t len) {
  if (!b || (!utf8 && len > 0) || len > HBRDP_CLIP_MAX_BYTES)
    return -1;
  uint64_t h = hbrdp_clip_hash64(utf8 ? utf8 : "", len);

  int changed = 0;
  pthread_mutex_lock(&b->mu);
  if (h != b->clip_hash || len != b->clip_len || selection != b->clip_sel) {
    if (len + 1 > b->clip_cap) {
      char *nb = realloc(b->clip_buf, len + 1);
      if (!nb) {
        pthread_mutex_unlock(&b->mu);
        return -1;
      }
      b->clip_buf = nb;
      b->clip_cap = len + 1;
    }
    if (len > 0) memcpy(b->clip_buf, utf8, len);
    b->clip_buf[len] = '\0';
    b->clip_len = len;
    b->clip_hash = h;
    b->clip_sel = selection;
    changed = 1;
  }
  /* Always re-assert X11 ownership in case a guest app overwrote and cleared. */
  b->clip_dirty_for_x11 = 1;
  pthread_mutex_unlock(&b->mu);

  if (!b->cfg.disabled)
    wake_x11_thread(b);
  return changed;
}

int hbrdp_x11_request_resize(struct hbrdp_x11_bridge *b,
                             uint16_t req_w, uint16_t req_h,
                             uint16_t *out_w, uint16_t *out_h,
                             uint16_t *out_max_w, uint16_t *out_max_h) {
  if (!b || b->cfg.disabled || !b->thr_started)
    return HBRDP_RESIZE_UNSUPPORTED;

  pthread_mutex_lock(&b->resize_rpc_mu);
  pthread_mutex_lock(&b->mu);
  if (!b->connected || !b->have_randr) {
    if (out_w) *out_w = b->cur_w;
    if (out_h) *out_h = b->cur_h;
    if (out_max_w) *out_max_w = b->max_w;
    if (out_max_h) *out_max_h = b->max_h;
    pthread_mutex_unlock(&b->mu);
    pthread_mutex_unlock(&b->resize_rpc_mu);
    return HBRDP_RESIZE_UNSUPPORTED;
  }

  b->resize_req_w = req_w;
  b->resize_req_h = req_h;
  b->resize_done = 0;
  b->resize_pending = 1;
  pthread_mutex_unlock(&b->mu);

  wake_x11_thread(b);

  struct timespec ts;
#if defined(CLOCK_MONOTONIC) && !defined(__APPLE__)
  clock_gettime(b->use_mono_cond ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
#else
  clock_gettime(CLOCK_REALTIME, &ts);
#endif
  ts.tv_sec += 2;

  pthread_mutex_lock(&b->mu);
  while (!b->resize_done && !atomic_load(&b->stopping)) {
    if (pthread_cond_timedwait(&b->resize_cv, &b->mu, &ts) == ETIMEDOUT)
      break;
  }
  int status = b->resize_done ? b->resize_result : HBRDP_RESIZE_FAILED;
  if (out_w) *out_w = b->resize_res_w;
  if (out_h) *out_h = b->resize_res_h;
  if (out_max_w) *out_max_w = b->resize_res_max_w;
  if (out_max_h) *out_max_h = b->resize_res_max_h;
  pthread_mutex_unlock(&b->mu);
  pthread_mutex_unlock(&b->resize_rpc_mu);
  return status;
}

int hbrdp_x11_get_state(struct hbrdp_x11_bridge *b,
                        uint16_t *cur_w, uint16_t *cur_h,
                        uint16_t *max_w, uint16_t *max_h,
                        int *have_randr_out, int *have_xfixes_out) {
  if (!b) return 0;
  pthread_mutex_lock(&b->mu);
  int conn = b->connected;
  if (cur_w) *cur_w = b->cur_w;
  if (cur_h) *cur_h = b->cur_h;
  if (max_w) *max_w = b->max_w;
  if (max_h) *max_h = b->max_h;
  if (have_randr_out) *have_randr_out = b->have_randr;
  if (have_xfixes_out) *have_xfixes_out = b->have_xfixes;
  pthread_mutex_unlock(&b->mu);
  return conn;
}

size_t hbrdp_x11_get_clipboard(struct hbrdp_x11_bridge *b,
                               char *out, size_t cap, uint64_t *hash_out) {
  if (!b) return 0;
  pthread_mutex_lock(&b->mu);
  size_t len = b->clip_len;
  if (hash_out) *hash_out = b->clip_hash;
  if (out && cap > 0) {
    size_t n = len < (cap - 1) ? len : (cap - 1);
    if (n > 0 && b->clip_buf) memcpy(out, b->clip_buf, n);
    out[n] = '\0';
  }
  pthread_mutex_unlock(&b->mu);
  return len;
}

int hbrdp_x11_selftest_seq_wrap(void) {
  int sv[2] = { -1, -1 };
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
    return -1;
  int fl = fcntl(sv[0], F_GETFL, 0);
  if (fl >= 0) (void)fcntl(sv[0], F_SETFL, fl | O_NONBLOCK);

  struct x11_conn x;
  memset(&x, 0, sizeof(x));
  x.fd = sv[0];
  x.seq = 0xFFFEu;

  uint8_t dummy_req[4] = { 43, 0, 1, 0 }; /* 4-byte X11 request */
  int s1 = x11_send_req(&x, dummy_req, sizeof(dummy_req));
  int s2 = x11_send_req(&x, dummy_req, sizeof(dummy_req)); /* wraps to 0 */
  int s3 = x11_send_req(&x, dummy_req, sizeof(dummy_req)); /* 1 */

  int ok = (s1 == 0xFFFF && s2 == 0 && s3 == 1);
  if (ok) {
    uint8_t reply[32];
    memset(reply, 0, sizeof(reply));
    reply[0] = 1; /* X11 Reply */
    put_u16(reply + 2, 0u);
    reply[8] = 0x5Au;
    ssize_t wr = send(sv[1], reply, sizeof(reply), MSG_NOSIGNAL);
    uint8_t rep_out[32];
    memset(rep_out, 0, sizeof(rep_out));
    if (wr != (ssize_t)sizeof(reply) ||
        x11_wait_reply(&x, (uint16_t)s2, rep_out, NULL, NULL, 1000) != 0 ||
        get_u16(rep_out + 2) != 0u || rep_out[8] != 0x5Au) {
      ok = 0;
    }
  }

  close(sv[0]);
  close(sv[1]);
  return ok ? 0 : -1;
}
