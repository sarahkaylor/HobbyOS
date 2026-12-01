/* src/user/hbrdp/main.c — HobbyOS Remote Desktop streaming & auth daemon (hbrdpd). */
#define _GNU_SOURCE
#include "auth.h"
#include "capture.h"
#include "enc.h"
#include "http_ws.h"
#include "proto.h"
#include "tls_prov.h"
#include "x11_bridge.h"

#include <getopt.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static atomic_int g_quit = 0;

static void sig_handler(int sig) {
  (void)sig;
  atomic_store(&g_quit, 1);
}

static uint64_t mono_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static void usage(const char *argv0) {
  fprintf(stderr,
          "Usage: %s [options]\n"
          "  --http-port <port>     HTTP listen port (default %d, 0=disable)\n"
          "  --https-port <port>    HTTPS listen port (default %d, 0=disable)\n"
          "  --auth-db <path>       Auth DB file (default %s)\n"
          "  --www-dir <path>       Static web root (default %s)\n"
          "  --tls-dir <dir>        Persistent TLS CA/leaf dir (default %s)\n"
          "  --tls-cert <pem>       Custom server certificate/chain PEM\n"
          "  --tls-key <pem>        Custom server private key PEM\n"
          "  --tls-ca <pem>         Optional custom CA PEM served at /ca.crt\n"
          "  --tls-san <ip|dns>     Extra TLS SAN entry (repeatable)\n"
          "  --display <dpy>        X11 DISPLAY for clipboard/RandR (default $DISPLAY or :0)\n"
          "  --no-x11               Disable X11 clipboard & RandR bridge\n"
          "  --fps <n>              Target FPS (default 90)\n"
          "  --bitrate <mbps>       Target bitrate Mbps (default 20)\n"
          "  --jpeg-quality <1..100> MJPEG slice quality (default 80)\n"
          "  --mock-capture         Synthetic animated 1280x720@90fps source\n"
          "  --mock-width <w>       Mock capture width (default 1280)\n"
          "  --mock-height <h>      Mock capture height (default 720)\n"
          "  --log-input            Log received input events (mock mode)\n"
          "  --bench-frames <n>     Run N-frame encode benchmark and exit\n"
          "  --pidfile <path>       Write daemon PID to file\n",
          argv0, HBRDP_DEFAULT_HTTP_PORT, HBRDP_DEFAULT_HTTPS_PORT,
          HBRDP_DEFAULT_AUTH_DB, HBRDP_DEFAULT_WWW_DIR, HBRDP_DEFAULT_TLS_DIR);
}

struct hbrdp_qol_ctx {
  struct hbrdp_cap_ctx *cap;
  _Atomic(struct hbrdp_srv *) srv;
};

static void on_x11_clipboard(void *user, uint8_t selection,
                             const char *utf8, size_t len) {
  struct hbrdp_qol_ctx *q = (struct hbrdp_qol_ctx *)user;
  struct hbrdp_srv *srv = atomic_load(&q->srv);
  if (srv)
    hbrdp_srv_broadcast_clipboard(srv, selection, utf8, len);
}

static void on_x11_resize(void *user, uint16_t width, uint16_t height,
                          uint16_t max_w, uint16_t max_h) {
  struct hbrdp_qol_ctx *q = (struct hbrdp_qol_ctx *)user;
  (void)hbrdp_cap_set_content_size(q->cap, width, height);
  struct hbrdp_srv *srv = atomic_load(&q->srv);
  if (srv)
    hbrdp_srv_broadcast_resize(srv, 0, HBRDP_RESIZE_OK, width, height, max_w, max_h);
}

static int run_benchmark(struct hbrdp_cap_ctx *cap, struct hbrdp_encoder *enc,
                         uint32_t frames) {
  if (hbrdp_cap_start(cap) != 0)
    return 1;
  uint64_t t0 = mono_us();
  uint64_t total_h264_bytes = 0;
  uint64_t total_enc_us = 0;
  uint64_t last_seq = 0;

  for (uint32_t i = 0; i < frames; i++) {
    struct hbrdp_cap_frame fr;
    int rc = hbrdp_cap_wait_frame(cap, last_seq, 1000, &fr);
    if (rc <= 0) continue;
    last_seq = fr.seq;

    uint64_t e0 = mono_us();
    hbrdp_enc_load_bgra(enc, fr.bgra, (int)fr.stride, fr.width, fr.height, 1, 0);
    hbrdp_cap_release_frame(cap, &fr);

    struct hbrdp_enc_out out;
    if (hbrdp_enc_encode_h264(enc, fr.timestamp_us, i == 0, &out) == 0)
      total_h264_bytes += out.len;
    total_enc_us += mono_us() - e0;
  }

  uint64_t elapsed_us = mono_us() - t0;
  double sec = (double)elapsed_us / 1e6;
  double fps = sec > 0.0 ? (double)frames / sec : 0.0;
  double avg_enc_ms = frames > 0 ? ((double)total_enc_us / 1000.0) / frames : 0.0;
  double mbps = sec > 0.0 ? ((double)total_h264_bytes * 8.0) / (sec * 1e6) : 0.0;

  printf("BENCH frames=%u wall=%.3fs fps=%.2f avg_encode_ms=%.3f bitrate=%.2fMbps\n",
         frames, sec, fps, avg_enc_ms, mbps);
  hbrdp_cap_stop(cap);
  return 0;
}

int main(int argc, char **argv) {
  uint16_t http_port = HBRDP_DEFAULT_HTTP_PORT;
  uint16_t https_port = HBRDP_DEFAULT_HTTPS_PORT;
  const char *auth_db = HBRDP_DEFAULT_AUTH_DB;
  const char *www_dir = HBRDP_DEFAULT_WWW_DIR;
  uint32_t fps = 90;
  uint32_t bitrate = 20;
  uint32_t jpeg_quality = 80;
  int mock_capture = 0;
  uint32_t mock_w = 1280;
  uint32_t mock_h = 720;
  int log_input = 0;
  uint32_t bench_frames = 0;
  const char *pidfile = NULL;
  const char *tls_dir_arg = NULL;
  const char *tls_cert = NULL;
  const char *tls_key = NULL;
  const char *tls_ca = NULL;
  const char *extra_sans[HBRDP_TLS_MAX_EXTRA_SANS];
  int extra_san_count = 0;
  const char *display_arg = NULL;
  int no_x11 = 0;

  enum {
    OPT_TLS_DIR = 256,
    OPT_TLS_CERT,
    OPT_TLS_KEY,
    OPT_TLS_CA,
    OPT_TLS_SAN,
    OPT_DISPLAY,
    OPT_NO_X11,
  };

  static const struct option long_opts[] = {
    {"http-port",    required_argument, NULL, 'p'},
    {"https-port",   required_argument, NULL, 's'},
    {"auth-db",      required_argument, NULL, 'a'},
    {"www-dir",      required_argument, NULL, 'w'},
    {"tls-dir",      required_argument, NULL, OPT_TLS_DIR},
    {"tls-cert",     required_argument, NULL, OPT_TLS_CERT},
    {"tls-key",      required_argument, NULL, OPT_TLS_KEY},
    {"tls-ca",       required_argument, NULL, OPT_TLS_CA},
    {"tls-san",      required_argument, NULL, OPT_TLS_SAN},
    {"display",      required_argument, NULL, OPT_DISPLAY},
    {"no-x11",       no_argument,       NULL, OPT_NO_X11},
    {"fps",          required_argument, NULL, 'f'},
    {"bitrate",      required_argument, NULL, 'b'},
    {"jpeg-quality", required_argument, NULL, 'q'},
    {"mock-capture", no_argument,       NULL, 'm'},
    {"mock-width",   required_argument, NULL, 'W'},
    {"mock-height",  required_argument, NULL, 'H'},
    {"log-input",    no_argument,       NULL, 'l'},
    {"bench-frames", required_argument, NULL, 'B'},
    {"pidfile",      required_argument, NULL, 'P'},
    {"help",         no_argument,       NULL, 'h'},
    {NULL, 0, NULL, 0}
  };

  int opt;
  while ((opt = getopt_long(argc, argv, "p:s:a:w:f:b:q:mW:H:lB:P:h",
                            long_opts, NULL)) != -1) {
    switch (opt) {
    case 'p': http_port = (uint16_t)atoi(optarg); break;
    case 's': https_port = (uint16_t)atoi(optarg); break;
    case 'a': auth_db = optarg; break;
    case 'w': www_dir = optarg; break;
    case OPT_TLS_DIR:  tls_dir_arg = optarg; break;
    case OPT_TLS_CERT: tls_cert = optarg; break;
    case OPT_TLS_KEY:  tls_key = optarg; break;
    case OPT_TLS_CA:   tls_ca = optarg; break;
    case OPT_TLS_SAN:
      if (extra_san_count < HBRDP_TLS_MAX_EXTRA_SANS)
        extra_sans[extra_san_count++] = optarg;
      break;
    case OPT_DISPLAY:  display_arg = optarg; break;
    case OPT_NO_X11:   no_x11 = 1; break;
    case 'f': fps = (uint32_t)atoi(optarg); break;
    case 'b': bitrate = (uint32_t)atoi(optarg); break;
    case 'q': jpeg_quality = (uint32_t)atoi(optarg); break;
    case 'm': mock_capture = 1; break;
    case 'W': mock_w = (uint32_t)atoi(optarg); break;
    case 'H': mock_h = (uint32_t)atoi(optarg); break;
    case 'l': log_input = 1; break;
    case 'B': bench_frames = (uint32_t)atoi(optarg); break;
    case 'P': pidfile = optarg; break;
    default:
      usage(argv[0]);
      return opt == 'h' ? 0 : 2;
    }
  }

  signal(SIGPIPE, SIG_IGN);
  signal(SIGINT, sig_handler);
  signal(SIGTERM, sig_handler);

  if (hbrdp_auth_init(auth_db) != 0) {
    fprintf(stderr, "[hbrdpd] failed to initialize auth DB (%s)\n", auth_db);
    return 1;
  }

  struct hbrdp_cap_cfg cap_cfg = {
    .mock_mode = mock_capture,
    .mock_width = mock_w,
    .mock_height = mock_h,
    .mock_fps = bench_frames ? 1000 : fps,
    .log_input = log_input,
  };
  struct hbrdp_cap_ctx *cap = hbrdp_cap_open(&cap_cfg);
  if (!cap) {
    fprintf(stderr, "[hbrdpd] failed to open capture source\n");
    hbrdp_auth_shutdown();
    return 1;
  }

  uint32_t w = 0, h = 0;
  hbrdp_cap_get_dims(cap, &w, &h);
  struct hbrdp_enc_cfg enc_cfg = {
    .width = w,
    .height = h,
    .fps = fps,
    .bitrate_mbps = bitrate,
    .jpeg_quality = jpeg_quality,
    .mjpeg_slices = 4,
  };
  struct hbrdp_encoder *enc = hbrdp_enc_create(&enc_cfg);
  if (!enc) {
    fprintf(stderr, "[hbrdpd] failed to initialize encoder\n");
    hbrdp_cap_close(cap);
    hbrdp_auth_shutdown();
    return 1;
  }

  if (bench_frames > 0) {
    int brc = run_benchmark(cap, enc, bench_frames);
    hbrdp_enc_destroy(enc);
    hbrdp_cap_close(cap);
    hbrdp_auth_shutdown();
    return brc;
  }

  /* Derive default TLS cert dir: explicit --tls-dir, else sibling certs/ of --auth-db. */
  char derived_tls_dir[512];
  const char *tls_dir = tls_dir_arg;
  if (!tls_dir || !tls_dir[0]) {
    if (strcmp(auth_db, HBRDP_DEFAULT_AUTH_DB) != 0) {
      const char *slash = strrchr(auth_db, '/');
      if (slash && slash > auth_db) {
        size_t dlen = (size_t)(slash - auth_db);
        if (dlen + 8 < sizeof(derived_tls_dir)) {
          memcpy(derived_tls_dir, auth_db, dlen);
          snprintf(derived_tls_dir + dlen, sizeof(derived_tls_dir) - dlen, "/certs");
          tls_dir = derived_tls_dir;
        }
      } else {
        snprintf(derived_tls_dir, sizeof(derived_tls_dir), "./certs");
        tls_dir = derived_tls_dir;
      }
    } else {
      tls_dir = HBRDP_DEFAULT_TLS_DIR;
    }
  }

  uint32_t max_w = 0, max_h = 0;
  hbrdp_cap_get_max_dims(cap, &max_w, &max_h);

  struct hbrdp_qol_ctx qol_ctx;
  qol_ctx.cap = cap;
  atomic_init(&qol_ctx.srv, NULL);

  int x11_disabled = no_x11 || (mock_capture && display_arg == NULL);
  struct hbrdp_x11_cfg x11_cfg = {
    .display = display_arg,
    .disabled = x11_disabled,
    .max_width = (uint16_t)max_w,
    .max_height = (uint16_t)max_h,
    .on_clipboard = on_x11_clipboard,
    .on_resize = on_x11_resize,
    .cb_user = &qol_ctx,
  };
  struct hbrdp_x11_bridge *x11 = hbrdp_x11_start(&x11_cfg);

  struct hbrdp_srv_cfg srv_cfg;
  memset(&srv_cfg, 0, sizeof(srv_cfg));
  srv_cfg.http_port = http_port;
  srv_cfg.https_port = https_port;
  srv_cfg.www_dir = www_dir;
  srv_cfg.target_fps = fps;
  srv_cfg.bitrate_mbps = bitrate;
  srv_cfg.jpeg_quality = jpeg_quality;
  srv_cfg.cap = cap;
  srv_cfg.x11 = x11;
  srv_cfg.tls_cfg.tls_dir = tls_dir;
  srv_cfg.tls_cfg.cert_path = tls_cert;
  srv_cfg.tls_cfg.key_path = tls_key;
  srv_cfg.tls_cfg.ca_path = tls_ca;
  srv_cfg.tls_cfg.https_port = https_port;
  srv_cfg.tls_cfg.extra_san_count = extra_san_count;
  for (int i = 0; i < extra_san_count; i++)
    srv_cfg.tls_cfg.extra_sans[i] = extra_sans[i];

  struct hbrdp_srv *srv = hbrdp_srv_start(&srv_cfg);
  if (!srv) {
    fprintf(stderr, "[hbrdpd] failed to start HTTP/HTTPS server\n");
    hbrdp_x11_stop(x11);
    hbrdp_enc_destroy(enc);
    hbrdp_cap_close(cap);
    hbrdp_auth_shutdown();
    return 1;
  }
  atomic_store(&qol_ctx.srv, srv);

  if (pidfile) {
    FILE *pf = fopen(pidfile, "w");
    if (pf) {
      fprintf(pf, "%ld\n", (long)getpid());
      fclose(pf);
    }
  }

  printf("[hbrdpd] listening http=:%u https=:%u (%ux%u @ %ufps, %uMbps, %s, auth=%s, www=%s)\n",
         http_port, https_port, w, h, fps, bitrate,
         mock_capture ? "mock-capture" : "/dev/hbrdp",
         auth_db, www_dir);
  fflush(stdout);

  int capturing = 0;
  int have_cached_frame = 0;
  uint64_t last_seq = 0;
  uint32_t out_seq = 0;
  uint32_t last_w = w, last_h = h;
  int last_is_3d = 0;

  /* Rolling 1-second stats window. */
  uint64_t win_start_us = mono_us();
  uint32_t win_cap_frames = 0;
  uint32_t win_enc_frames = 0;
  uint64_t win_enc_us = 0;
  uint64_t win_bytes = 0;

  while (!atomic_load(&g_quit)) {
    int want_h264 = 0, want_mjpeg = 0, force_idr = 0;
    uint32_t neg_fps = fps, neg_mbps = bitrate;
    int n_clients = hbrdp_srv_active_codecs(srv, &want_h264, &want_mjpeg,
                                            &force_idr, &neg_fps, &neg_mbps);
    if (n_clients == 0) {
      if (capturing) {
        hbrdp_cap_stop(cap);
        capturing = 0;
      }
      (void)hbrdp_srv_wait_for_clients(srv, 500);
      win_start_us = mono_us();
      win_cap_frames = 0;
      win_enc_frames = 0;
      win_enc_us = 0;
      win_bytes = 0;
      continue;
    }

    if (!capturing) {
      if (hbrdp_cap_start(cap) != 0) {
        usleep(100000);
        continue;
      }
      capturing = 1;
      force_idr = 1;
    }

    struct hbrdp_cap_frame fr;
    int wrc = hbrdp_cap_wait_frame(cap, last_seq, 100, &fr);
    int got_new = (wrc == 1);
    if (got_new) {
      if (fr.width != last_w || fr.height != last_h)
        force_idr = 1;
      last_seq = fr.seq;
      last_w = fr.width;
      last_h = fr.height;
      last_is_3d = fr.is_3d;
      win_cap_frames++;

      uint64_t e0 = mono_us();
      /* Stage both I420 and BGRA so idle-screen codec switches use the latest frame. */
      hbrdp_enc_load_bgra(enc, fr.bgra, (int)fr.stride, fr.width, fr.height, 1, 1);
      hbrdp_cap_release_frame(cap, &fr);
      have_cached_frame = 1;
      win_enc_us += mono_us() - e0;
    } else if (!have_cached_frame || !force_idr) {
      /* Nothing new and no keyframe requested on idle screen. */
      continue;
    }

    (void)hbrdp_enc_reconfigure(enc, last_w, last_h, neg_fps, neg_mbps);

    uint64_t ts_us = got_new ? fr.timestamp_us : mono_us();
    uint32_t seq_id = ++out_seq;

    if (want_h264) {
      uint64_t e0 = mono_us();
      struct hbrdp_enc_out out;
      if (hbrdp_enc_encode_h264(enc, ts_us, force_idr, &out) == 0 && out.len > 0) {
        win_enc_us += mono_us() - e0;
        uint8_t flags = (out.is_keyframe ? HBRDP_FLAG_KEYFRAME : 0) |
                        (last_is_3d ? HBRDP_FLAG_IS_3D : 0);
        hbrdp_srv_broadcast_frame(srv, HBRDP_CODEC_H264_ANNEXB, flags, seq_id,
                                  (uint16_t)last_w, (uint16_t)last_h, ts_us,
                                  out.data, (uint32_t)out.len);
        win_bytes += out.len;
        win_enc_frames++;
      }
    }

    if (want_mjpeg) {
      uint64_t e0 = mono_us();
      struct hbrdp_enc_out out;
      if (hbrdp_enc_encode_mjpeg(enc, &out) == 0 && out.len > 0) {
        win_enc_us += mono_us() - e0;
        uint8_t flags = HBRDP_FLAG_KEYFRAME | (last_is_3d ? HBRDP_FLAG_IS_3D : 0);
        hbrdp_srv_broadcast_frame(srv, HBRDP_CODEC_MJPEG_SLICES, flags, seq_id,
                                  (uint16_t)last_w, (uint16_t)last_h, ts_us,
                                  out.data, (uint32_t)out.len);
        if (!want_h264) {
          win_bytes += out.len;
          win_enc_frames++;
        }
      }
    }

    uint64_t now = mono_us();
    if (now - win_start_us >= 500000ull) {
      double dt = (double)(now - win_start_us) / 1e6;
      struct hbrdp_stats_snapshot snap = {
        .server_fps = (float)((double)win_enc_frames / dt),
        .encode_ms = win_enc_frames ? (float)(((double)win_enc_us / 1000.0) / win_enc_frames) : 0.0f,
        .capture_fps = (float)((double)win_cap_frames / dt),
        .bitrate_mbps = (float)(((double)win_bytes * 8.0) / (dt * 1e6)),
        .codec = want_h264 ? HBRDP_CODEC_H264_ANNEXB : HBRDP_CODEC_MJPEG_SLICES,
        .width = (uint16_t)last_w,
        .height = (uint16_t)last_h,
        .clients = (uint32_t)n_clients,
      };
      hbrdp_srv_update_stats(srv, &snap);
      win_start_us = now;
      win_cap_frames = 0;
      win_enc_frames = 0;
      win_enc_us = 0;
      win_bytes = 0;
    }
  }

  atomic_store(&qol_ctx.srv, NULL);
  if (capturing) hbrdp_cap_stop(cap);
  hbrdp_srv_stop(srv);
  hbrdp_x11_stop(x11);
  hbrdp_enc_destroy(enc);
  hbrdp_cap_close(cap);
  hbrdp_auth_shutdown();
  if (pidfile) unlink(pidfile);
  return 0;
}
