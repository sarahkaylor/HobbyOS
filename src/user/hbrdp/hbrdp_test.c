/* src/user/hbrdp/hbrdp_test.c — Unit tests for proto, auth, AVX2 YUV, H.264, MJPEG, Audio. */
#define _GNU_SOURCE
#include "audio.h"
#include "auth.h"
#include "capture.h"
#include "enc.h"
#include "hbrdp_dev.h"
#include "http_ws.h"
#include "proto.h"
#include "tls.h"
#include "tls_prov.h"
#include "x11_bridge.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <turbojpeg.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define CHECK(cond, msg) do { \
  if (!(cond)) { \
    fprintf(stderr, "FAIL: %s (%s:%d)\n", (msg), __FILE__, __LINE__); \
    return 1; \
  } \
} while (0)

static uint64_t now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static int test_proto_layout(void) {
  printf("[test] proto layout...\n");
  CHECK(sizeof(struct hbrdp_ws_hdr) == 24, "ws_hdr == 24");
  CHECK(sizeof(struct hbrdp_hello_ack) == 8, "hello_ack == 8");
  CHECK(sizeof(struct hbrdp_pong_payload) == 8, "pong == 8");
  CHECK(sizeof(struct hbrdp_ws_stats) == 32, "ws_stats == 32");
  CHECK(sizeof(struct hbrdp_mjpeg_slices_hdr) == 4, "mjpeg_slices_hdr == 4");
  CHECK(sizeof(struct hbrdp_mjpeg_rects_hdr) == 4, "mjpeg_rects_hdr == 4");
  CHECK(sizeof(struct hbrdp_mjpeg_rect_entry) == 12, "mjpeg_rect_entry == 12");
  CHECK(sizeof(struct hbrdp_audio_hdr) == 8, "audio_hdr == 8");
  CHECK(sizeof(struct hbrdp_c2s_hello) == 6, "c2s_hello == 6");
  CHECK(sizeof(struct hbrdp_c2s_key) == 5, "c2s_key == 5");
  CHECK(sizeof(struct hbrdp_c2s_mouse_abs) == 7, "c2s_mouse_abs == 7");
  CHECK(sizeof(struct hbrdp_c2s_mouse_rel) == 7, "c2s_mouse_rel == 7");
  CHECK(sizeof(struct hbrdp_c2s_mouse_btn) == 5, "c2s_mouse_btn == 5");
  CHECK(sizeof(struct hbrdp_c2s_req_keyframe) == 1, "c2s_req_keyframe == 1");
  CHECK(sizeof(struct hbrdp_c2s_ping) == 9, "c2s_ping == 9");
  CHECK(sizeof(struct hbrdp_clip_hdr) == 8, "clip_hdr == 8");
  CHECK(sizeof(struct hbrdp_display_resize_ack) == 12, "display_resize_ack == 12");
  CHECK(sizeof(struct hbrdp_c2s_clipboard) == 12, "c2s_clipboard == 12");
  CHECK(sizeof(struct hbrdp_c2s_resize) == 8, "c2s_resize == 8");
  CHECK(sizeof(struct hbrdp_c2s_audio_ctl) == 4, "c2s_audio_ctl == 4");
  CHECK(HBRDP_MSG_AUDIO_FRAME == 5, "MSG_AUDIO_FRAME == 5");
  CHECK(HBRDP_C2S_AUDIO_CTL == 0x17, "C2S_AUDIO_CTL == 0x17");
  CHECK(HBRDP_CAP_AUDIO_OPUS == (1u << 2) && HBRDP_CAP_AUDIO_PCM == (1u << 3), "audio cap bits");
  CHECK(HBRDP_SCAP_AUDIO_OPUS == (1u << 2) && HBRDP_SCAP_AUDIO_PCM == (1u << 3), "audio scap bits");
  return 0;
}

static int test_auth_lifecycle(void) {
  printf("[test] auth PBKDF2-SHA256 + persistence + throttle...\n");
  char db_path[128];
  snprintf(db_path, sizeof(db_path), "/tmp/hbrdp_test_auth_%ld.db", (long)getpid());
  unlink(db_path);

  CHECK(hbrdp_auth_init(db_path) == 0, "auth_init fresh");
  CHECK(hbrdp_auth_is_initialized() == 0, "initially uninitialized");

  char sid[HBRDP_SID_HEX_LEN + 1];
  CHECK(hbrdp_auth_setup("", "secret", sid, sizeof(sid)) == HBRDP_AUTH_ERR_INVALID,
        "empty user rejected");
  CHECK(hbrdp_auth_setup("bad:user", "secret", sid, sizeof(sid)) == HBRDP_AUTH_ERR_INVALID,
        "colon in user rejected");
  CHECK(hbrdp_auth_setup("sarah", "", sid, sizeof(sid)) == HBRDP_AUTH_ERR_INVALID,
        "empty pass rejected");

  CHECK(hbrdp_auth_setup("sarah", "correct-horse-battery", sid, sizeof(sid)) == HBRDP_AUTH_OK,
        "first-run setup succeeds");
  CHECK(strlen(sid) == HBRDP_SID_HEX_LEN, "sid is 64 hex chars");
  CHECK(hbrdp_auth_is_initialized() == 1, "now initialized");

  char sid2[HBRDP_SID_HEX_LEN + 1];
  CHECK(hbrdp_auth_setup("other", "pass", sid2, sizeof(sid2)) == HBRDP_AUTH_ERR_EXISTS,
        "second setup returns ERR_EXISTS (409)");

  /* Verify auth.db format: v1:<user>:<32hex>:<64hex> */
  FILE *f = fopen(db_path, "r");
  CHECK(f != NULL, "auth.db exists on disk");
  char line[256] = {0};
  CHECK(fgets(line, sizeof(line), f) != NULL, "auth.db readable");
  fclose(f);
  CHECK(strncmp(line, "v1:sarah:", 9) == 0, "auth.db v1 prefix");
  CHECK(strstr(line, "correct-horse-battery") == NULL, "no plaintext password in auth.db");

  /* Cookie check & logout */
  char cookie[128];
  snprintf(cookie, sizeof(cookie), "foo=1; hbrdp_sid=%s; bar=2", sid);
  char user[64] = {0};
  CHECK(hbrdp_auth_check_cookie(cookie, user, sizeof(user)) == 1, "valid cookie accepted");
  CHECK(strcmp(user, "sarah") == 0, "username extracted from session");
  hbrdp_auth_logout_cookie(cookie);
  CHECK(hbrdp_auth_check_cookie(cookie, NULL, 0) == 0, "logged-out cookie rejected");

  /* Persistence across restart */
  hbrdp_auth_shutdown();
  CHECK(hbrdp_auth_init(db_path) == 0, "re-init loads existing db");
  CHECK(hbrdp_auth_is_initialized() == 1, "persisted initialized=1");
  CHECK(hbrdp_auth_check_cookie(cookie, NULL, 0) == 0, "old sid not valid after restart");

  int retry = 0;
  CHECK(hbrdp_auth_login("sarah", "wrong1", "10.0.0.1", sid, sizeof(sid), &retry) == HBRDP_AUTH_ERR_DENIED,
        "bad password denied");
  CHECK(hbrdp_auth_login("unknown", "correct-horse-battery", "10.0.0.1", sid, sizeof(sid), &retry) == HBRDP_AUTH_ERR_DENIED,
        "bad user denied");
  CHECK(hbrdp_auth_login("sarah", "correct-horse-battery", "10.0.0.1", sid, sizeof(sid), &retry) == HBRDP_AUTH_OK,
        "valid login after reload");

  /* Brute-force throttle after 5 failures */
  for (int i = 0; i < 5; i++) {
    int rc = hbrdp_auth_login("sarah", "nope", "10.0.0.2", sid, sizeof(sid), &retry);
    CHECK(rc == HBRDP_AUTH_ERR_DENIED, "failure triggers denied");
  }
  CHECK(retry > 0, "5th failure sets throttle retry_after > 0");
  CHECK(hbrdp_auth_login("sarah", "correct-horse-battery", "10.0.0.2", sid, sizeof(sid), &retry) == HBRDP_AUTH_ERR_THROTTLE,
        "throttled peer blocked even on valid password during cooldown");

  hbrdp_auth_shutdown();
  unlink(db_path);
  return 0;
}

static int test_avx2_bgra_to_i420(void) {
  printf("[test] AVX2 BGRA->I420 bit-exactness...\n");
  const int dims[2][2] = { {1280, 720}, {134, 64} };
  for (int d = 0; d < 2; d++) {
    int w = dims[d][0], h = dims[d][1];
    int stride = w * 4 + 16; /* non-zero padding */
    uint8_t *bgra = malloc((size_t)stride * (size_t)h);
    uint8_t *y_ref = malloc((size_t)w * (size_t)h);
    uint8_t *u_ref = malloc((size_t)(w / 2) * (size_t)(h / 2));
    uint8_t *v_ref = malloc((size_t)(w / 2) * (size_t)(h / 2));
    uint8_t *y_avx = malloc((size_t)w * (size_t)h);
    uint8_t *u_avx = malloc((size_t)(w / 2) * (size_t)(h / 2));
    uint8_t *v_avx = malloc((size_t)(w / 2) * (size_t)(h / 2));
    CHECK(bgra && y_ref && u_ref && v_ref && y_avx && u_avx && v_avx, "alloc");

    uint32_t rng = 0x12345678u;
    for (int row = 0; row < h; row++) {
      uint8_t *p = bgra + (size_t)row * (size_t)stride;
      for (int col = 0; col < w * 4; col++) {
        rng = rng * 1664525u + 1013904223u;
        p[col] = (uint8_t)(rng >> 24);
      }
    }

    hbrdp_bgra_to_i420_scalar(bgra, stride, y_ref, w, u_ref, w / 2, v_ref, w / 2, w, h);
    hbrdp_bgra_to_i420_avx2(bgra, stride, y_avx, w, u_avx, w / 2, v_avx, w / 2, w, h);

    CHECK(memcmp(y_ref, y_avx, (size_t)w * (size_t)h) == 0, "Y plane bit-exact");
    CHECK(memcmp(u_ref, u_avx, (size_t)(w / 2) * (size_t)(h / 2)) == 0, "U plane bit-exact");
    CHECK(memcmp(v_ref, v_avx, (size_t)(w / 2) * (size_t)(h / 2)) == 0, "V plane bit-exact");

    /* Also verify zero-cost AVX2 RGBA->I420 produces bit-exact output vs R/B-swapped BGRA */
    uint8_t *rgba = malloc((size_t)stride * (size_t)h);
    CHECK(rgba != NULL, "alloc rgba");
    for (int row = 0; row < h; row++) {
      const uint8_t *s = bgra + (size_t)row * (size_t)stride;
      uint8_t *dst = rgba + (size_t)row * (size_t)stride;
      for (int col = 0; col < w; col++) {
        dst[col * 4 + 0] = s[col * 4 + 2]; /* R */
        dst[col * 4 + 1] = s[col * 4 + 1]; /* G */
        dst[col * 4 + 2] = s[col * 4 + 0]; /* B */
        dst[col * 4 + 3] = s[col * 4 + 3]; /* A */
      }
    }
    memset(y_avx, 0, (size_t)w * (size_t)h);
    memset(u_avx, 0, (size_t)(w / 2) * (size_t)(h / 2));
    memset(v_avx, 0, (size_t)(w / 2) * (size_t)(h / 2));
    hbrdp_rgba_to_i420_avx2(rgba, stride, y_avx, w, u_avx, w / 2, v_avx, w / 2, w, h);
    CHECK(memcmp(y_ref, y_avx, (size_t)w * (size_t)h) == 0, "RGBA Y bit-exact");
    CHECK(memcmp(u_ref, u_avx, (size_t)(w / 2) * (size_t)(h / 2)) == 0, "RGBA U bit-exact");
    CHECK(memcmp(v_ref, v_avx, (size_t)(w / 2) * (size_t)(h / 2)) == 0, "RGBA V bit-exact");
    free(rgba);

    free(bgra);
    free(y_ref); free(u_ref); free(v_ref);
    free(y_avx); free(u_avx); free(v_avx);
  }
  return 0;
}

static int find_nal(const uint8_t *buf, size_t len, uint8_t nal_type) {
  for (size_t i = 0; i + 4 < len; i++) {
    if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) {
      if ((buf[i + 4] & 0x1fu) == nal_type) return 1;
    } else if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
      if ((buf[i + 3] & 0x1fu) == nal_type) return 1;
    }
  }
  return 0;
}

static int test_encoders_and_throughput(void) {
  printf("[test] H.264 Annex-B + MJPEG_SLICES + 90fps throughput...\n");
  struct hbrdp_cap_cfg ccfg = {
    .mock_mode = 1,
    .mock_width = 1280,
    .mock_height = 720,
    .mock_fps = 1000, /* unthrottled for throughput test */
  };
  struct hbrdp_cap_ctx *cap = hbrdp_cap_open(&ccfg);
  CHECK(cap != NULL, "mock cap open");
  CHECK(hbrdp_cap_start(cap) == 0, "cap start");

  struct hbrdp_enc_cfg ecfg = {
    .width = 1280,
    .height = 720,
    .fps = 90,
    .bitrate_mbps = 20,
    .jpeg_quality = 80,
    .mjpeg_slices = 4,
  };
  struct hbrdp_encoder *enc = hbrdp_enc_create(&ecfg);
  CHECK(enc != NULL, "encoder create");

  const int N = 120;
  uint64_t t0 = now_us();
  uint64_t last_seq = 0;
  size_t total_h264 = 0;
  for (int i = 0; i < N; i++) {
    struct hbrdp_cap_frame fr;
    CHECK(hbrdp_cap_wait_frame(cap, last_seq, 1000, &fr) == 1, "mock wait frame");
    last_seq = fr.seq;
    CHECK(hbrdp_enc_load_bgra(enc, fr.bgra, (int)fr.stride, fr.width, fr.height, 1, i == 0) == 0,
          "load bgra");
    struct hbrdp_enc_out out;
    CHECK(hbrdp_enc_encode_h264(enc, fr.timestamp_us, i == 0, &out) == 0,
          "encode h264");
    CHECK(out.len > 0, "non-empty h264 AU");
    if (i == 0) {
      CHECK(out.is_keyframe == 1, "first frame is IDR keyframe");
      CHECK(find_nal(out.data, out.len, 7), "SPS NAL present");
      CHECK(find_nal(out.data, out.len, 8), "PPS NAL present");
      CHECK(find_nal(out.data, out.len, 5), "IDR NAL present");
    }
    total_h264 += out.len;

    if (i == 0) {
      struct hbrdp_enc_out jout;
      CHECK(hbrdp_enc_encode_mjpeg(enc, &jout) == 0, "encode mjpeg slices");
      CHECK(jout.len > sizeof(struct hbrdp_mjpeg_slices_hdr), "non-empty mjpeg");
      struct hbrdp_mjpeg_slices_hdr sh;
      memcpy(&sh, jout.data, sizeof(sh));
      CHECK(sh.num_slices == 4, "4 mjpeg slices");
      CHECK(sh.slice_h == 192, "16px MCU aligned slice height 192");

      tjhandle tjd = tjInitDecompress();
      CHECK(tjd != NULL, "tjInitDecompress");
      const uint8_t *jp = jout.data + sizeof(sh) + sh.num_slices * sizeof(uint32_t);
      uint32_t slens[4];
      memcpy(slens, jout.data + sizeof(sh), sizeof(slens));
      for (int s = 0; s < 4; s++) {
        int jw = 0, jh = 0, js = 0, jc = 0;
        CHECK(tjDecompressHeader3(tjd, jp, slens[s], &jw, &jh, &js, &jc) == 0,
              "valid jpeg slice header");
        CHECK(jw == 1280, "slice width 1280");
        CHECK(jh == (s < 3 ? 192 : 144), "slice height matches");
        jp += slens[s];
      }
      tjDestroy(tjd);
    }
  }
  uint64_t dt_us = now_us() - t0;
  double fps = (double)N / ((double)dt_us / 1e6);
  printf("  -> %d frames in %.2f ms (%.1f FPS, avg %zu B/frame)\n",
         N, (double)dt_us / 1000.0, fps, total_h264 / (size_t)N);
  CHECK(fps >= 90.0, "1280x720 H.264 encode throughput >= 90 FPS");

  hbrdp_enc_destroy(enc);
  hbrdp_cap_close(cap);
  return 0;
}

static int test_dirty_rect_and_partial_encode(void) {
  printf("[test] dirty-rect coalescing, inline AVX2 diff, idle skip & partial MJPEG...\n");

  /* 1. dirty_rect.c unit checks */
  struct hbrdp_dirty_set ds;
  memset(&ds, 0, sizeof(ds));
  hbrdp_dirty_add_rect(&ds, 5, 7, 20, 20);
  hbrdp_dirty_add_rect(&ds, 24, 10, 30, 25); /* overlaps after 16px align -> merges */
  hbrdp_dirty_add_rect(&ds, 500, 300, 32, 32);
  hbrdp_dirty_normalize(&ds, 1280, 720, 16u, 75u);
  CHECK(!ds.is_full && ds.count == 2, "normalized coalesced to 2 disjoint rects");
  for (uint32_t i = 0; i < ds.count; i++) {
    CHECK((ds.rects[i].x & 15u) == 0 && (ds.rects[i].y & 15u) == 0, "16px origin align");
    CHECK((ds.rects[i].w & 15u) == 0 && (ds.rects[i].h & 15u) == 0, "16px size align");
  }

  /* 2. Partial desktop encode + idle skip + partial MJPEG container validation */
  const uint32_t w = 1280, h = 720, stride = w * 4u;
  uint8_t *fb = aligned_alloc(64, (size_t)stride * h);
  CHECK(fb != NULL, "alloc desktop fb");
  memset(fb, 0x40, (size_t)stride * h);

  struct hbrdp_enc_cfg ecfg = {
    .width = w, .height = h, .fps = 60, .bitrate_mbps = 15,
    .jpeg_quality = 80, .mjpeg_slices = 4,
  };
  struct hbrdp_encoder *enc = hbrdp_enc_create(&ecfg);
  CHECK(enc != NULL, "enc create");

  /* Frame 0: full desktop seed */
  struct hbrdp_dirty_set full_ds;
  hbrdp_dirty_set_full(&full_ds, w, h);
  struct hbrdp_load_result lr;
  CHECK(hbrdp_enc_load_dirty(enc, fb, (int)stride, w, h, 0, 0, &full_ds, 1, 1, &lr) == 0,
        "load full desktop");
  CHECK(lr.any_changed == 1 && lr.used_partial == 0, "cold frame is full");
  struct hbrdp_enc_out hout, jout;
  CHECK(hbrdp_enc_encode_h264(enc, 1000, 1, &hout) == 0 && hout.len > 0, "h264 idr");
  int is_part = 0;
  CHECK(hbrdp_enc_encode_mjpeg_dirty(enc, 1, &jout, &is_part) == 0 && is_part == 0,
        "cold mjpeg is full slices");
  size_t full_mjpeg_len = jout.len;

  /* Frame 1: pixel-identical re-flush of (128,128,64,64) -> idle skip! */
  struct hbrdp_dirty_set pds;
  memset(&pds, 0, sizeof(pds));
  hbrdp_dirty_add_rect(&pds, 128, 128, 64, 64);
  CHECK(hbrdp_enc_load_dirty(enc, fb, (int)stride, w, h, 0, 0, &pds, 1, 1, &lr) == 0,
        "load identical rect");
  CHECK(lr.used_partial == 1 && lr.any_changed == 0 && lr.dirty_mbs == 0,
        "pixel-identical rect detected for idle skip");
  CHECK(lr.csc_pixels == 64u * 64u, "only 64x64 pixels converted");

  /* Frame 2: mutate (256, 256, 64, 64) -> partial H.264 mb_info + partial MJPEG! */
  for (uint32_t y = 256; y < 320; y++) {
    uint32_t *row = (uint32_t *)(fb + (size_t)y * stride);
    for (uint32_t x = 256; x < 320; x++)
      row[x] = 0xFF22CCEEu;
  }
  memset(&pds, 0, sizeof(pds));
  hbrdp_dirty_add_rect(&pds, 256, 256, 64, 64);
  CHECK(hbrdp_enc_load_dirty(enc, fb, (int)stride, w, h, 0, 0, &pds, 1, 1, &lr) == 0,
        "load mutated rect");
  CHECK(lr.used_partial == 1 && lr.any_changed == 1 && lr.dirty_mbs == 16u,
        "exact 4x4=16 changed MBs detected");
  CHECK(hbrdp_enc_encode_h264(enc, 2000, 0, &hout) == 0 && hout.len > 0 && !hout.is_keyframe,
        "partial P-frame with X264_MBINFO_CONSTANT encodes cleanly");

  CHECK(hbrdp_enc_encode_mjpeg_dirty(enc, 1, &jout, &is_part) == 0 && is_part == 1,
        "partial MJPEG emitted");
  CHECK(jout.len < full_mjpeg_len / 4u, "partial MJPEG dramatically smaller than full frame");

  struct hbrdp_mjpeg_rects_hdr rh;
  memcpy(&rh, jout.data, sizeof(rh));
  CHECK(rh.num_rects == 1, "1 partial rect");
  struct hbrdp_mjpeg_rect_entry re;
  memcpy(&re, jout.data + sizeof(rh), sizeof(re));
  CHECK(re.x == 256 && re.y == 256 && re.w == 64 && re.h == 64 && re.jpeg_len > 0,
        "partial rect coords match");

  tjhandle tjd = tjInitDecompress();
  CHECK(tjd != NULL, "tjInitDecompress");
  int jw = 0, jh = 0, js = 0, jc = 0;
  const uint8_t *jblob = jout.data + sizeof(rh) + sizeof(re);
  CHECK(tjDecompressHeader3(tjd, jblob, re.jpeg_len, &jw, &jh, &js, &jc) == 0,
        "partial JPEG header valid");
  CHECK(jw == 64 && jh == 64, "partial JPEG dims 64x64");
  tjDestroy(tjd);

  hbrdp_enc_destroy(enc);
  free(fb);
  return 0;
}

static int test_tls_provisioning(void) {
  printf("[test] TLS Local Root CA persistence, dynamic SAN reissue, and BYO certs...\n");
  char dir[160];
  snprintf(dir, sizeof(dir), "/tmp/hbrdp_test_tls_%ld", (long)getpid());
  char p_ca_crt[200], p_ca_key[200], p_srv_crt[200], p_srv_key[200];
  snprintf(p_ca_crt, sizeof(p_ca_crt), "%s/ca.crt", dir);
  snprintf(p_ca_key, sizeof(p_ca_key), "%s/ca.key", dir);
  snprintf(p_srv_crt, sizeof(p_srv_crt), "%s/server.crt", dir);
  snprintf(p_srv_key, sizeof(p_srv_key), "%s/server.key", dir);
  unlink(p_ca_crt); unlink(p_ca_key); unlink(p_srv_crt); unlink(p_srv_key);
  rmdir(dir);

  /* 1. Initial auto-CA generation */
  struct hbrdp_tls_cfg cfg1;
  memset(&cfg1, 0, sizeof(cfg1));
  cfg1.tls_dir = dir;
  cfg1.https_port = 8443;

  struct hbrdp_tls_material m1;
  CHECK(hbrdp_tls_provision(&cfg1, &m1) == 0, "provision #1");
  CHECK(m1.loaded == 1, "m1 loaded");
  CHECK(strcmp(m1.mode, "auto-ca") == 0, "m1 mode auto-ca");
  CHECK(m1.ca_pem != NULL && m1.ca_pem_len > 100, "m1 ca_pem present");
  CHECK(m1.ca_sha256[0] != '\0' && m1.leaf_sha256[0] != '\0', "fingerprints present");
  CHECK(strcmp(m1.ca_sha256, m1.leaf_sha256) != 0, "CA and leaf certs distinct");
  CHECK(strstr(m1.info_json, "\"enabled\":true") != NULL, "info_json enabled");
  CHECK(strstr(m1.info_json, "\"DNS:localhost\"") != NULL, "info_json has localhost SAN");
  CHECK(strstr(m1.info_json, "\"IP:127.0.0.1\"") != NULL, "info_json has 127.0.0.1 SAN");

  /* Verify leaf against generated CA via mbedTLS X.509 verifier */
  mbedtls_x509_crt ca_crt;
  mbedtls_x509_crt_init(&ca_crt);
  CHECK(mbedtls_x509_crt_parse(&ca_crt, (const unsigned char *)m1.ca_pem,
                               m1.ca_pem_len + 1) == 0, "parse ca_pem");
  uint32_t vflags = 0;
  CHECK(mbedtls_x509_crt_verify(&m1.cert_chain, &ca_crt, NULL, "localhost",
                                &vflags, NULL, NULL) == 0 && vflags == 0,
        "leaf verifies against CA for localhost");

  char ca_fp1[96], leaf_fp1[96];
  snprintf(ca_fp1, sizeof(ca_fp1), "%s", m1.ca_sha256);
  snprintf(leaf_fp1, sizeof(leaf_fp1), "%s", m1.leaf_sha256);
  hbrdp_tls_material_free(&m1);

  /* 2. Re-init with same SANs: CA and leaf must both persist unchanged */
  struct hbrdp_tls_material m2;
  CHECK(hbrdp_tls_provision(&cfg1, &m2) == 0, "provision #2 (reuse)");
  CHECK(strcmp(m2.ca_sha256, ca_fp1) == 0, "CA persisted unchanged");
  CHECK(strcmp(m2.leaf_sha256, leaf_fp1) == 0, "leaf persisted unchanged when SANs match");
  hbrdp_tls_material_free(&m2);

  /* 3. Add new dynamic SAN (simulates DHCP IP change): CA unchanged, leaf reissued */
  struct hbrdp_tls_cfg cfg3 = cfg1;
  cfg3.extra_sans[0] = "198.51.100.42";
  cfg3.extra_sans[1] = "hobbyos-test.lan";
  cfg3.extra_san_count = 2;

  struct hbrdp_tls_material m3;
  CHECK(hbrdp_tls_provision(&cfg3, &m3) == 0, "provision #3 (SAN change)");
  CHECK(strcmp(m3.ca_sha256, ca_fp1) == 0, "CA stays identical across leaf reissue");
  CHECK(strcmp(m3.leaf_sha256, leaf_fp1) != 0, "leaf reissued for new SANs");
  CHECK(strstr(m3.info_json, "\"IP:198.51.100.42\"") != NULL, "new IP SAN in info_json");
  CHECK(strstr(m3.info_json, "\"DNS:hobbyos-test.lan\"") != NULL, "new DNS SAN in info_json");
  vflags = 0;
  CHECK(mbedtls_x509_crt_verify(&m3.cert_chain, &ca_crt, NULL, "hobbyos-test.lan",
                                &vflags, NULL, NULL) == 0 && vflags == 0,
        "reissued leaf verifies against ORIGINAL CA for new DNS SAN");

  char leaf_fp3[96];
  snprintf(leaf_fp3, sizeof(leaf_fp3), "%s", m3.leaf_sha256);
  hbrdp_tls_material_free(&m3);
  mbedtls_x509_crt_free(&ca_crt);

  /* 4. Custom BYO cert/key/ca mode via hbrdp_tls_init */
  struct hbrdp_tls_cfg cfg4;
  memset(&cfg4, 0, sizeof(cfg4));
  cfg4.cert_path = p_srv_crt;
  cfg4.key_path = p_srv_key;
  cfg4.ca_path = p_ca_crt;
  cfg4.https_port = 8443;

  struct hbrdp_tls_server tsrv;
  CHECK(hbrdp_tls_init(&tsrv, &cfg4) == 0, "tls_init BYO mode");
  size_t ca_len = 0;
  CHECK(hbrdp_tls_get_ca_pem(&tsrv, &ca_len) != NULL && ca_len > 100, "BYO ca_pem served");
  const char *ij = hbrdp_tls_get_info_json(&tsrv);
  CHECK(ij != NULL && strstr(ij, "\"mode\":\"custom\"") != NULL, "BYO mode=custom");
  CHECK(strcmp(tsrv.mat.leaf_sha256, leaf_fp3) == 0, "BYO leaf matches loaded cert");
  hbrdp_tls_free(&tsrv);

  unlink(p_ca_crt); unlink(p_ca_key); unlink(p_srv_crt); unlink(p_srv_key);
  rmdir(dir);
  return 0;
}

static int test_qol_clipboard_and_resize(void) {
  printf("[test] QoL clipboard echo dedup & dynamic mock resize + encoder reconfigure...\n");

  /* Clipboard hash & disabled-X11 cache dedup */
  uint64_t h1 = hbrdp_clip_hash64("Hello HobbyOS", 13);
  uint64_t h2 = hbrdp_clip_hash64("Hello HobbyOS", 13);
  uint64_t h3 = hbrdp_clip_hash64("Hello HobbyOS!", 14);
  CHECK(h1 == h2 && h1 != h3, "FNV-1a hash determinism");

  struct hbrdp_x11_cfg xcfg;
  memset(&xcfg, 0, sizeof(xcfg));
  xcfg.disabled = 1;
  xcfg.max_width = 1920;
  xcfg.max_height = 1080;
  struct hbrdp_x11_bridge *x11 = hbrdp_x11_start(&xcfg);
  CHECK(x11 != NULL, "disabled x11 bridge start");

  const char *msg1 = "HobbyOS UTF-8 clipboard: \xCE\xB1\xCE\xB2\xCE\xB3";
  CHECK(hbrdp_x11_set_clipboard(x11, HBRDP_CLIP_SEL_CLIPBOARD, msg1, strlen(msg1)) == 1,
        "first clipboard set returns changed=1");
  CHECK(hbrdp_x11_set_clipboard(x11, HBRDP_CLIP_SEL_CLIPBOARD, msg1, strlen(msg1)) == 0,
        "duplicate clipboard set echo-suppressed (0)");
  CHECK(hbrdp_x11_set_clipboard(x11, HBRDP_CLIP_SEL_CLIPBOARD, msg1, HBRDP_CLIP_MAX_BYTES + 1) == -1,
        "oversized clipboard rejected");

  char rbuf[128] = {0};
  uint64_t rh = 0;
  size_t rlen = hbrdp_x11_get_clipboard(x11, rbuf, sizeof(rbuf), &rh);
  CHECK(rlen == strlen(msg1) && strcmp(rbuf, msg1) == 0, "clipboard readback exact");
  CHECK(rh == hbrdp_clip_hash64(msg1, strlen(msg1)), "clipboard hash exact");
  CHECK(hbrdp_x11_set_clipboard(x11, HBRDP_CLIP_SEL_CLIPBOARD, "Updated", 7) == 1,
        "new clipboard text returns changed=1");
  hbrdp_x11_stop(x11);

  /* Mock capture dynamic resize + H.264/MJPEG reconfigure */
  struct hbrdp_cap_cfg ccfg = {
    .mock_mode = 1,
    .mock_width = 1280,
    .mock_height = 720,
    .mock_fps = 1000,
  };
  struct hbrdp_cap_ctx *cap = hbrdp_cap_open(&ccfg);
  CHECK(cap != NULL, "mock cap open");
  uint32_t mw = 0, mh = 0;
  hbrdp_cap_get_max_dims(cap, &mw, &mh);
  CHECK(mw >= 1920 && mh >= 1080, "mock max dims >= 1920x1080");
  CHECK(hbrdp_cap_start(cap) == 0, "mock cap start");

  struct hbrdp_enc_cfg ecfg = {
    .width = 1280, .height = 720, .fps = 90,
    .bitrate_mbps = 20, .jpeg_quality = 80, .mjpeg_slices = 4,
  };
  struct hbrdp_encoder *enc = hbrdp_enc_create(&ecfg);
  CHECK(enc != NULL, "enc create");

  const uint32_t target_dims[3][2] = { {1600, 900}, {800, 600}, {1920, 1080} };
  uint64_t last_seq = 0;
  for (int t = 0; t < 3; t++) {
    uint32_t tw = target_dims[t][0], th = target_dims[t][1];
    CHECK(hbrdp_cap_set_content_size(cap, tw, th) == 0, "set mock content size");
    struct hbrdp_cap_frame fr;
    int got_target = 0;
    for (int tries = 0; tries < 20; tries++) {
      CHECK(hbrdp_cap_wait_frame(cap, last_seq, 500, &fr) == 1, "wait resized frame");
      last_seq = fr.seq;
      if (fr.width == tw && fr.height == th) {
        got_target = 1;
        break;
      }
    }
    CHECK(got_target == 1, "mock capture produced resized frame");
    CHECK(hbrdp_enc_load_bgra(enc, fr.bgra, (int)fr.stride, fr.width, fr.height, 1, 1) == 0,
          "enc load resized bgra");
    struct hbrdp_enc_out hout;
    CHECK(hbrdp_enc_encode_h264(enc, fr.timestamp_us, 1, &hout) == 0, "encode resized h264");
    CHECK(hout.is_keyframe == 1 && find_nal(hout.data, hout.len, 7) &&
          find_nal(hout.data, hout.len, 5), "resized h264 has SPS+IDR");

    struct hbrdp_enc_out jout;
    CHECK(hbrdp_enc_encode_mjpeg(enc, &jout) == 0, "encode resized mjpeg");
    struct hbrdp_mjpeg_slices_hdr sh;
    memcpy(&sh, jout.data, sizeof(sh));
    uint32_t s0_len = 0;
    memcpy(&s0_len, jout.data + sizeof(sh), sizeof(s0_len));
    const uint8_t *jp = jout.data + sizeof(sh) + sh.num_slices * sizeof(uint32_t);
    tjhandle tjd = tjInitDecompress();
    CHECK(tjd != NULL, "tjInitDecompress resize");
    int jw = 0, jh = 0, js = 0, jc = 0;
    CHECK(tjDecompressHeader3(tjd, jp, s0_len, &jw, &jh, &js, &jc) == 0, "valid resized jpeg");
    CHECK((uint32_t)jw == tw, "resized jpeg slice width matches target");
    tjDestroy(tjd);
  }

  hbrdp_enc_destroy(enc);
  hbrdp_cap_close(cap);
  return 0;
}

static int test_audio_resampler_and_opus(void) {
  printf("[test] Audio resampler + Opus low-delay encoder (opus=%d)...\n",
         hbrdp_audio_has_opus());

  /* 1. Mono -> stereo upmix @ 48 kHz */
  int16_t mono[480];
  int16_t stereo[480 * 2];
  for (int i = 0; i < 480; i++) mono[i] = (int16_t)(i * 17 - 4000);
  int n = hbrdp_audio_resample_s16(mono, 480, 48000, 1, stereo, 480, 48000);
  CHECK(n == 480, "mono->stereo 480 frames");
  for (int i = 0; i < 480; i++) {
    CHECK(stereo[2 * i] == mono[i] && stereo[2 * i + 1] == mono[i], "mono->stereo sample");
  }

  /* 2. 44.1 kHz -> 48 kHz resample of 1000 Hz tone preserves frequency */
  int16_t in44[441 * 2];
  for (int i = 0; i < 441; i++) {
    int16_t s = (int16_t)(16000.0 * sin(2.0 * 3.14159265358979323846 * 1000.0 * i / 44100.0));
    in44[2 * i] = s;
    in44[2 * i + 1] = s;
  }
  int16_t out48[512 * 2];
  int n48 = hbrdp_audio_resample_s16(in44, 441, 44100, 2, out48, 512, 48000);
  CHECK(n48 == 480, "441@44.1kHz -> 480@48kHz");
  int zc = 0;
  for (int i = 1; i < n48; i++) {
    if (out48[2 * (i - 1)] <= 0 && out48[2 * i] > 0) zc++;
  }
  CHECK(zc >= 9 && zc <= 11, "1000Hz in 10ms has ~10 rising zero crossings");

  /* 3. Opus 10 ms 128 kbps encode round-trip check */
  struct hbrdp_audio_enc *aenc = hbrdp_audio_enc_create(128);
  CHECK(aenc != NULL, "audio enc create");
  if (hbrdp_audio_has_opus()) {
    int16_t pcm48[480 * 2];
    uint8_t opus_pkt[1500];
    size_t total_bytes = 0;
    double phase = 0.0;
    for (int f = 0; f < 50; f++) {
      for (int i = 0; i < 480; i++) {
        int16_t s = (int16_t)(16000.0 * sin(phase));
        pcm48[2 * i] = s;
        pcm48[2 * i + 1] = s;
        phase += 2.0 * 3.14159265358979323846 * 1000.0 / 48000.0;
      }
      int nb = hbrdp_audio_enc_opus(aenc, pcm48, 480, opus_pkt, (int)sizeof(opus_pkt));
      CHECK(nb > 10 && nb < 500, "valid 10ms Opus packet size");
      total_bytes += (size_t)nb;
    }
    double kbps = ((double)total_bytes * 8.0) / (0.5 * 1000.0);
    printf("  -> 50x10ms Opus packets: avg %zu B, %.1f kbps\n", total_bytes / 50u, kbps);
    CHECK(kbps > 30.0 && kbps < 220.0, "Opus bitrate in expected range");
    hbrdp_audio_enc_reset(aenc);
  }
  hbrdp_audio_enc_destroy(aenc);
  return 0;
}

static int test_chrome_full_window_diff_and_parallel_mjpeg(void) {
  printf("[test] Chrome full-window AVX2 diff, sparse tile_mask & 1080p parallel MJPEG...\n");

  /* 1. Sparse >16 runs in tile_mask must stay partial (bounded merge, not is_full). */
  uint64_t tmask[9];
  memset(tmask, 0, sizeof(tmask));
  uint32_t tcols = 30, trows = 17; /* 1920x1080 @ 64px tiles */
  for (uint32_t i = 0; i < 20; i++) {
    uint32_t tx = (i * 3u) % tcols;
    uint32_t ty = (i * 2u) % trows;
    uint32_t bit = ty * tcols + tx;
    tmask[bit >> 6] |= (1ull << (bit & 63u));
  }
  struct hbrdp_dirty_set tds;
  hbrdp_dirty_from_tile_mask(&tds, tmask, tcols, trows, 64u, 1920u, 1080u);
  CHECK(!tds.is_full && tds.count > 0 && tds.count <= HBRDP_DIRTY_MAX_RECTS,
        "20 sparse tiles stay partial with <=16 rects");

  /* 2. 1920x1080 Chrome-style full-window 2D damage over MJPEG-only path */
  const uint32_t w = 1920, h = 1080, stride = w * 4u;
  uint8_t *fb = aligned_alloc(64, (size_t)stride * h);
  CHECK(fb != NULL, "alloc 1080p fb");
  for (uint32_t y = 0; y < h; y++) {
    uint32_t *row = (uint32_t *)(fb + (size_t)y * stride);
    for (uint32_t x = 0; x < w; x++) {
      uint8_t r = (uint8_t)((x * 3u + y) & 0xffu);
      uint8_t g = (uint8_t)((y * 2u + (x >> 2)) & 0xffu);
      uint8_t b = (uint8_t)(((x ^ y) + 40u) & 0xffu);
      row[x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    }
  }

  struct hbrdp_enc_cfg ecfg = {
    .width = w, .height = h, .fps = 60, .bitrate_mbps = 20,
    .jpeg_quality = 80, .mjpeg_slices = 4,
  };
  struct hbrdp_encoder *enc = hbrdp_enc_create(&ecfg);
  CHECK(enc != NULL, "create 1080p enc");

  struct hbrdp_dirty_set full_ds;
  hbrdp_dirty_set_full(&full_ds, w, h);
  struct hbrdp_load_result lr;
  struct hbrdp_enc_out jout;
  int is_part = 0;

  /* Frame 0: cold seed (BGRA only, as on HTTP :8080) */
  CHECK(hbrdp_enc_load_dirty(enc, fb, (int)stride, w, h, 0, 0, &full_ds, 0, 1, &lr) == 0,
        "1080p cold load");
  CHECK(lr.any_changed == 1 && lr.used_partial == 0, "1080p cold is full");
  CHECK(hbrdp_enc_encode_mjpeg_dirty(enc, 1, &jout, &is_part) == 0 && is_part == 0,
        "1080p cold mjpeg full");
  size_t full_len = jout.len;
  CHECK(full_len > 20000u, "non-trivial 1080p full mjpeg");

  /* Frame 1: pixel-identical full-window damage -> idle skip! */
  CHECK(hbrdp_enc_load_dirty(enc, fb, (int)stride, w, h, 0, 0, &full_ds, 0, 1, &lr) == 0,
        "1080p identical full-window load");
  CHECK(lr.any_changed == 0 && lr.dirty_mbs == 0 && lr.used_partial == 1,
        "identical full-window 2D frame skipped");

  /* Frame 2: small 128x128 UI update inside full-window PresentPixmap */
  for (uint32_t y = 160; y < 288; y++) {
    uint32_t *row = (uint32_t *)(fb + (size_t)y * stride);
    for (uint32_t x = 320; x < 448; x++)
      row[x] ^= 0x0055AA33u;
  }
  CHECK(hbrdp_enc_load_dirty(enc, fb, (int)stride, w, h, 0, 0, &full_ds, 0, 1, &lr) == 0,
        "1080p small-change full-window load");
  CHECK(lr.used_partial == 1 && lr.any_changed == 1 && lr.dirty_mbs == 64u,
        "exact 8x8=64 changed MBs recovered from full-window damage");
  CHECK(hbrdp_enc_encode_mjpeg_dirty(enc, 1, &jout, &is_part) == 0 && is_part == 1,
        "Chrome full-window small change emits partial MJPEG");
  CHECK(jout.len < full_len / 8u, "partial MJPEG < 1/8 of full 1080p payload");

  /* Frame 3: large tall repaint (1200x400) -> splits into parallel strips */
  for (uint32_t y = 256; y < 656; y++) {
    uint32_t *row = (uint32_t *)(fb + (size_t)y * stride);
    for (uint32_t x = 128; x < 1328; x++)
      row[x] ^= 0x003377BBu;
  }
  CHECK(hbrdp_enc_load_dirty(enc, fb, (int)stride, w, h, 0, 0, &full_ds, 0, 1, &lr) == 0,
        "1080p large-rect full-window load");
  CHECK(lr.used_partial == 1 && lr.any_changed == 1, "large repaint still partial");
  CHECK(hbrdp_enc_encode_mjpeg_dirty(enc, 1, &jout, &is_part) == 0 && is_part == 1,
        "large repaint emits partial MJPEG");
  struct hbrdp_mjpeg_rects_hdr rh;
  memcpy(&rh, jout.data, sizeof(rh));
  CHECK(rh.num_rects >= 2 && rh.num_rects <= 4,
        "tall 1200x400 rect split into 2..4 parallel strips");

  tjhandle tjd = tjInitDecompress();
  CHECK(tjd != NULL, "tjInitDecompress strips");
  const uint8_t *jp = jout.data + sizeof(rh) +
                      (size_t)rh.num_rects * sizeof(struct hbrdp_mjpeg_rect_entry);
  for (uint32_t i = 0; i < rh.num_rects; i++) {
    struct hbrdp_mjpeg_rect_entry re;
    memcpy(&re, jout.data + sizeof(rh) + (size_t)i * sizeof(re), sizeof(re));
    int jw = 0, jh = 0, js = 0, jc = 0;
    CHECK(tjDecompressHeader3(tjd, jp, re.jpeg_len, &jw, &jh, &js, &jc) == 0,
          "valid parallel strip jpeg");
    CHECK(jw == (int)re.w && jh == (int)re.h, "parallel strip dims match");
    jp += re.jpeg_len;
  }
  tjDestroy(tjd);

  /* 3. 1080p 4-worker parallel full-frame MJPEG throughput + adaptive quality check */
  hbrdp_enc_mjpeg_reset_quality(enc);
  CHECK(hbrdp_enc_mjpeg_quality(enc) == 80u, "initial dynamic quality is 80");
  const int N = 30;
  uint64_t t0 = now_us();
  size_t mjpeg_bytes = 0;
  size_t first_len = 0, last_len = 0;
  for (int i = 0; i < N; i++) {
    CHECK(hbrdp_enc_encode_mjpeg(enc, &jout) == 0 && jout.len > 0, "1080p parallel mjpeg");
    if (i == 0) first_len = jout.len;
    last_len = jout.len;
    mjpeg_bytes += jout.len;
  }
  uint64_t dt_us = now_us() - t0;
  double mfps = (double)N / ((double)dt_us / 1e6);
  uint32_t dyn_q = hbrdp_enc_mjpeg_quality(enc);
  printf("  -> 1080p 4-worker MJPEG: %d frames in %.2f ms (%.1f FPS, %.2f ms/f, avg=%zu B, first=%zu B -> adapted=%zu B @ Q%u)\n",
         N, (double)dt_us / 1000.0, mfps, ((double)dt_us / 1000.0) / N,
         mjpeg_bytes / (size_t)N, first_len, last_len, dyn_q);
  CHECK(mfps >= 60.0, "1080p 4-worker MJPEG >= 60 FPS");
  CHECK(dyn_q < 80u && dyn_q >= 35u, "adaptive MJPEG quality stepped down under sustained full-screen motion");
  CHECK(last_len < first_len / 2u, "adaptive MJPEG cut full-motion payload >2x");
  CHECK(hbrdp_enc_mjpeg_needs_sharp_refresh(enc, now_us() + 200000ull) == 1,
        "idle sharp refresh triggered after motion pause");
  hbrdp_enc_mjpeg_reset_quality(enc);
  CHECK(hbrdp_enc_mjpeg_quality(enc) == 80u, "reset restores full Q80");
  CHECK(hbrdp_enc_encode_mjpeg(enc, &jout) == 0 && jout.len >= (first_len * 9u) / 10u,
        "post-reset refresh restores crisp Q80 payload");

  hbrdp_enc_destroy(enc);
  free(fb);
  return 0;
}

static int test_x11_wraparound_and_retry(void) {
  printf("[test] X11 bridge 16-bit seq wraparound & retry wait monotonicity...\n");
  CHECK(hbrdp_x11_calc_retry_wait_ms(1000, 1000) == 100, "retry wait equal -> 100ms");
  CHECK(hbrdp_x11_calc_retry_wait_ms(999, 1000) == 100, "retry wait past -> 100ms (no underflow)");
  CHECK(hbrdp_x11_calc_retry_wait_ms(0, 1000000) == 100, "retry wait zero vs large now -> 100ms");
  CHECK(hbrdp_x11_calc_retry_wait_ms(1001, 1000) == 1, "retry wait +1ms -> 1ms");
  CHECK(hbrdp_x11_calc_retry_wait_ms(1250, 1000) == 250, "retry wait +250ms -> 250ms");
  CHECK(hbrdp_x11_calc_retry_wait_ms(9000, 1000) == 500, "retry wait clamped to 500ms");
  CHECK(hbrdp_x11_selftest_seq_wrap() == 0, "X11 16-bit seq wrap 0xFFFF -> 0 -> 1 succeeds");
  return 0;
}

static int connect_loopback(uint16_t port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  struct sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_port = htons(port);
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static int send_all_fd(int fd, const void *buf, size_t len) {
  const uint8_t *p = (const uint8_t *)buf;
  size_t off = 0;
  while (off < len) {
    ssize_t w = send(fd, p + off, len - off, MSG_NOSIGNAL);
    if (w > 0) {
      off += (size_t)w;
      continue;
    }
    if (w < 0 && errno == EINTR) continue;
    return -1;
  }
  return 0;
}

static int ws_handshake_loopback(uint16_t port, const char *sid,
                                 uint8_t *extra_buf, size_t extra_cap,
                                 size_t *extra_len_out) {
  if (extra_len_out) *extra_len_out = 0;
  int fd = connect_loopback(port);
  if (fd < 0) return -1;

  char req[512];
  int n = snprintf(req, sizeof(req),
                   "GET /ws HTTP/1.1\r\n"
                   "Host: 127.0.0.1:%u\r\n"
                   "Upgrade: websocket\r\n"
                   "Connection: Upgrade\r\n"
                   "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                   "Sec-WebSocket-Version: 13\r\n"
                   "Cookie: hbrdp_sid=%s\r\n\r\n",
                   (unsigned)port, sid);
  if (n <= 0 || send_all_fd(fd, req, (size_t)n) != 0) {
    close(fd);
    return -1;
  }

  char resp[2048];
  size_t rlen = 0;
  char *hdr_end = NULL;
  uint64_t dl = now_us() + 2000000ull;
  while (now_us() < dl && rlen + 1 < sizeof(resp)) {
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int pr = poll(&pfd, 1, 100);
    if (pr <= 0) continue;
    ssize_t r = recv(fd, resp + rlen, sizeof(resp) - 1 - rlen, 0);
    if (r <= 0) {
      close(fd);
      return -1;
    }
    rlen += (size_t)r;
    resp[rlen] = '\0';
    hdr_end = strstr(resp, "\r\n\r\n");
    if (hdr_end) break;
  }
  if (!hdr_end || strstr(resp, " 101 ") == NULL) {
    close(fd);
    return -1;
  }
  size_t hdr_bytes = (size_t)((hdr_end + 4) - resp);
  if (rlen > hdr_bytes && extra_buf && extra_len_out) {
    size_t rem = rlen - hdr_bytes;
    if (rem > extra_cap) rem = extra_cap;
    memcpy(extra_buf, resp + hdr_bytes, rem);
    *extra_len_out = rem;
  }
  return fd;
}

static int ws_send_masked_ctrl_or_bin(int fd, uint8_t opcode,
                                      const uint8_t *payload, size_t len) {
  if (len > 125) return -1;
  uint8_t frame[131];
  const uint8_t mask[4] = { 0x37, 0xFA, 0x21, 0x3D };
  frame[0] = (uint8_t)(0x80u | (opcode & 0x0fu));
  frame[1] = (uint8_t)(0x80u | (uint8_t)len);
  memcpy(frame + 2, mask, 4);
  for (size_t i = 0; i < len; i++)
    frame[6 + i] = payload[i] ^ mask[i & 3u];
  return send_all_fd(fd, frame, 6 + len);
}

/* Parse complete unmasked server WS frames from buf[0..*len]; calls back on
 * Ping (0x09) and detects Close (0x08). */
static void ws_consume_server_frames(int fd, uint8_t *buf, size_t *len,
                                     int reply_pong, int *got_ping,
                                     int *got_close) {
  size_t pos = 0;
  while (*len - pos >= 2) {
    const uint8_t *f = buf + pos;
    uint8_t op = f[0] & 0x0fu;
    uint64_t plen = f[1] & 0x7fu;
    size_t hlen = 2;
    if (plen == 126) {
      if (*len - pos < 4) break;
      plen = ((uint64_t)f[2] << 8) | f[3];
      hlen = 4;
    } else if (plen == 127) {
      if (*len - pos < 10) break;
      plen = 0;
      for (int i = 0; i < 8; i++) plen = (plen << 8) | f[2 + i];
      hlen = 10;
    }
    if (*len - pos < hlen + (size_t)plen) break;
    const uint8_t *pay = f + hlen;
    if (op == 0x09) {
      *got_ping = 1;
      if (reply_pong && plen <= 125)
        (void)ws_send_masked_ctrl_or_bin(fd, 0x0A, pay, (size_t)plen);
    } else if (op == 0x08) {
      *got_close = 1;
    }
    pos += hlen + (size_t)plen;
  }
  if (pos > 0) {
    if (pos < *len) memmove(buf, buf + pos, *len - pos);
    *len -= pos;
  }
}

struct tls_client_arg {
  uint16_t port;
  int      ok;
};

static void *tls_concurrent_client_fn(void *arg) {
  struct tls_client_arg *a = (struct tls_client_arg *)arg;
  a->ok = 0;

  mbedtls_net_context net;
  mbedtls_ssl_context ssl;
  mbedtls_ssl_config conf;
  mbedtls_entropy_context entropy;
  mbedtls_ctr_drbg_context drbg;
  mbedtls_net_init(&net);
  mbedtls_ssl_init(&ssl);
  mbedtls_ssl_config_init(&conf);
  mbedtls_entropy_init(&entropy);
  mbedtls_ctr_drbg_init(&drbg);

  char port_s[16];
  snprintf(port_s, sizeof(port_s), "%u", (unsigned)a->port);
  const char *pers = "hbrdp_test_tls_cli";
  if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy,
                            (const unsigned char *)pers, strlen(pers)) != 0)
    goto cleanup;
  if (mbedtls_net_connect(&net, "127.0.0.1", port_s, MBEDTLS_NET_PROTO_TCP) != 0)
    goto cleanup;
  if (mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT,
                                  MBEDTLS_SSL_TRANSPORT_STREAM,
                                  MBEDTLS_SSL_PRESET_DEFAULT) != 0)
    goto cleanup;
  mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);
  mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
  if (mbedtls_ssl_setup(&ssl, &conf) != 0)
    goto cleanup;
  mbedtls_ssl_set_bio(&ssl, &net, mbedtls_net_send, mbedtls_net_recv, NULL);

  int ret;
  while ((ret = mbedtls_ssl_handshake(&ssl)) != 0) {
    if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE)
      goto cleanup;
  }

  const char *req = "GET /api/auth/status HTTP/1.1\r\n"
                    "Host: localhost\r\nConnection: close\r\n\r\n";
  size_t off = 0, req_len = strlen(req);
  while (off < req_len) {
    ret = mbedtls_ssl_write(&ssl, (const unsigned char *)req + off, req_len - off);
    if (ret > 0) off += (size_t)ret;
    else if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE)
      goto cleanup;
  }

  char resp[1024];
  size_t rlen = 0;
  while (rlen + 1 < sizeof(resp)) {
    ret = mbedtls_ssl_read(&ssl, (unsigned char *)resp + rlen,
                           sizeof(resp) - 1 - rlen);
    if (ret > 0) {
      rlen += (size_t)ret;
    } else if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
      continue;
    } else {
      break;
    }
  }
  resp[rlen] = '\0';
  if (strstr(resp, "200 OK") != NULL && strstr(resp, "\"initialized\":true") != NULL)
    a->ok = 1;

cleanup:
  mbedtls_ssl_close_notify(&ssl);
  mbedtls_net_free(&net);
  mbedtls_ssl_free(&ssl);
  mbedtls_ssl_config_free(&conf);
  mbedtls_ctr_drbg_free(&drbg);
  mbedtls_entropy_free(&entropy);
  return NULL;
}

static int test_http_ws_hardening(void) {
  printf("[test] HTTP slowloris deadline, WS RX ping/evict, WS TX stall + IDR rate limit, slot reuse, concurrent TLS...\n");
  signal(SIGPIPE, SIG_IGN);

  char db_path[160], tls_dir[160];
  snprintf(db_path, sizeof(db_path), "/tmp/hbrdp_hard_auth_%ld.db", (long)getpid());
  snprintf(tls_dir, sizeof(tls_dir), "/tmp/hbrdp_hard_tls_%ld", (long)getpid());
  unlink(db_path);

  CHECK(hbrdp_auth_init(db_path) == 0, "hardening auth_init");
  char sid[HBRDP_SID_HEX_LEN + 1];
  CHECK(hbrdp_auth_setup("tester", "hardening-pass", sid, sizeof(sid)) == HBRDP_AUTH_OK,
        "hardening auth_setup");

  struct hbrdp_cap_cfg ccfg = {
    .mock_mode = 1,
    .mock_width = 640,
    .mock_height = 360,
    .mock_fps = 60,
  };
  struct hbrdp_cap_ctx *cap = hbrdp_cap_open(&ccfg);
  CHECK(cap != NULL, "hardening mock cap open");

  uint16_t http_port = (uint16_t)(19100 + (getpid() % 1000));
  uint16_t https_port = (uint16_t)(20100 + (getpid() % 1000));

  struct hbrdp_srv_cfg scfg;
  memset(&scfg, 0, sizeof(scfg));
  scfg.http_port = http_port;
  scfg.https_port = https_port;
  scfg.www_dir = "/tmp";
  scfg.tls_cfg.tls_dir = tls_dir;
  scfg.tls_cfg.https_port = https_port;
  scfg.cap = cap;
  scfg.target_fps = 60;
  scfg.bitrate_mbps = 10;
  scfg.http_hdr_timeout_ms = 250;
  scfg.ws_ping_idle_ms = 120;
  scfg.ws_rx_timeout_ms = 380;
  scfg.ws_tx_stall_ms = 300;

  struct hbrdp_srv *srv = hbrdp_srv_start(&scfg);
  CHECK(srv != NULL, "hardening hbrdp_srv_start");

  /* 1. Slowloris total HTTP header deadline */
  {
    int fd = connect_loopback(http_port);
    CHECK(fd >= 0, "slowloris connect");
    const char *pfx = "GET /api/auth/status HTTP/1.1\r\nX-Slow: ";
    CHECK(send_all_fd(fd, pfx, strlen(pfx)) == 0, "slowloris initial send");
    uint64_t t0 = now_us();
    int closed_by_srv = 0;
    while (now_us() - t0 < 1500000ull) {
      struct pollfd pfd = { .fd = fd, .events = POLLIN };
      if (poll(&pfd, 1, 40) > 0) {
        char tmp[64];
        ssize_t r = recv(fd, tmp, sizeof(tmp), 0);
        if (r <= 0) {
          closed_by_srv = 1;
          break;
        }
      }
      if (send(fd, "a", 1, MSG_NOSIGNAL) <= 0) {
        closed_by_srv = 1;
        break;
      }
    }
    uint64_t elapsed_ms = (now_us() - t0) / 1000ull;
    close(fd);
    CHECK(closed_by_srv == 1, "slowloris connection closed by total header deadline");
    CHECK(elapsed_ms < 1200ull, "slowloris closed promptly");
    for (int i = 0; i < 40 && hbrdp_srv_active_conns(srv) > 0; i++)
      usleep(25000);
    CHECK(hbrdp_srv_active_conns(srv) == 0, "active_conns returned to 0 after slowloris");
  }

  /* 2. WS RX liveness: server Ping + Pong keepalive + silent peer eviction */
  {
    uint8_t buf_a[4096], buf_d[4096];
    size_t len_a = 0, len_d = 0;
    int fd_alive = ws_handshake_loopback(http_port, sid, buf_a, sizeof(buf_a), &len_a);
    int fd_dead  = ws_handshake_loopback(http_port, sid, buf_d, sizeof(buf_d), &len_d);
    CHECK(fd_alive >= 0 && fd_dead >= 0, "ws liveness handshakes");

    struct hbrdp_c2s_hello hello = {
      .type = HBRDP_C2S_CLIENT_HELLO,
      .pref_codec = HBRDP_CODEC_H264_ANNEXB,
      .target_fps = 60,
      .max_bitrate_mbps = 10,
      .caps = HBRDP_CAP_WEBCODECS,
    };
    CHECK(ws_send_masked_ctrl_or_bin(fd_alive, 0x02, (const uint8_t *)&hello, sizeof(hello)) == 0,
          "send hello alive");
    CHECK(ws_send_masked_ctrl_or_bin(fd_dead, 0x02, (const uint8_t *)&hello, sizeof(hello)) == 0,
          "send hello dead");

    int got_ping_a = 0, got_close_a = 0;
    int got_ping_d = 0, got_close_d = 0;
    int dead_closed = 0, alive_closed = 0;
    uint64_t t0 = now_us();
    while (now_us() - t0 < 1200000ull) {
      ws_consume_server_frames(fd_alive, buf_a, &len_a, 1, &got_ping_a, &got_close_a);
      ws_consume_server_frames(fd_dead, buf_d, &len_d, 0, &got_ping_d, &got_close_d);
      if (dead_closed && got_ping_a && (now_us() - t0) >= 600000ull)
        break;
      struct pollfd pfds[2] = {
        { .fd = alive_closed ? -1 : fd_alive, .events = POLLIN },
        { .fd = dead_closed  ? -1 : fd_dead,  .events = POLLIN },
      };
      int pr = poll(pfds, 2, 20);
      if (pr > 0) {
        if (!alive_closed && (pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
          ssize_t r = recv(fd_alive, buf_a + len_a, sizeof(buf_a) - len_a, 0);
          if (r <= 0) alive_closed = 1;
          else len_a += (size_t)r;
        }
        if (!dead_closed && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
          ssize_t r = recv(fd_dead, buf_d + len_d, sizeof(buf_d) - len_d, 0);
          if (r <= 0) dead_closed = 1;
          else len_d += (size_t)r;
        }
      }
    }
    CHECK(got_ping_d == 1, "silent ws peer received server RFC6455 Ping");
    CHECK(dead_closed == 1, "silent ws peer evicted after rx timeout");
    CHECK(got_ping_a == 1 && !alive_closed && !got_close_a,
          "pong-replying ws peer stayed connected past rx timeout");
    for (int i = 0; i < 40 && hbrdp_srv_num_clients(srv) != 1; i++)
      usleep(25000);
    CHECK(hbrdp_srv_num_clients(srv) == 1, "exactly 1 live ws client remains");
    close(fd_alive);
    close(fd_dead);
    for (int i = 0; i < 40 && hbrdp_srv_num_clients(srv) != 0; i++)
      usleep(25000);
    CHECK(hbrdp_srv_num_clients(srv) == 0, "all ws clients cleaned up");
  }

  /* 3. WS TX stall eviction + drop_force_idr rate-limiting */
  {
    int fd_stall = ws_handshake_loopback(http_port, sid, NULL, 0, NULL);
    CHECK(fd_stall >= 0, "tx stall ws handshake");
    int small_rcv = 4096;
    (void)setsockopt(fd_stall, SOL_SOCKET, SO_RCVBUF, &small_rcv, sizeof(small_rcv));

    struct hbrdp_c2s_hello hello = {
      .type = HBRDP_C2S_CLIENT_HELLO,
      .pref_codec = HBRDP_CODEC_H264_ANNEXB,
      .target_fps = 60,
      .max_bitrate_mbps = 10,
      .caps = HBRDP_CAP_WEBCODECS,
    };
    CHECK(ws_send_masked_ctrl_or_bin(fd_stall, 0x02, (const uint8_t *)&hello, sizeof(hello)) == 0,
          "send hello stall");
    usleep(40000); /* let server ingest CLIENT_HELLO */

    /* Drain initial CLIENT_HELLO force_idr before measuring drop-induced IDRs. */
    int want_h264 = 0, want_mjpeg = 0, force_idr = 0;
    (void)hbrdp_srv_active_codecs(srv, &want_h264, &want_mjpeg, &force_idr, NULL, NULL);

    const uint32_t frame_sz = 512u * 1024u;
    uint8_t *big = calloc(1, frame_sz);
    CHECK(big != NULL, "alloc stall frame");

    uint64_t t0 = now_us();
    uint64_t last_pong_us = t0;
    uint32_t seq = 1;
    int idr_triggers = 0;
    int broadcasts = 0;
    while (now_us() - t0 < 3000000ull && hbrdp_srv_num_clients(srv) > 0) {
      /* Keep RX alive via periodic Pong so ONLY TX stall can trigger eviction. */
      uint64_t cur = now_us();
      if (cur - last_pong_us >= 100000ull) {
        (void)ws_send_masked_ctrl_or_bin(fd_stall, 0x0A, NULL, 0);
        last_pong_us = cur;
      }
      uint8_t flags = (seq == 1) ? HBRDP_FLAG_KEYFRAME : 0;
      hbrdp_srv_broadcast_frame(srv, HBRDP_CODEC_H264_ANNEXB,
                                flags, seq, 640, 360, cur, big, frame_sz);
      seq++;
      broadcasts++;
      force_idr = 0;
      (void)hbrdp_srv_active_codecs(srv, &want_h264, &want_mjpeg, &force_idr, NULL, NULL);
      if (force_idr) idr_triggers++;
      usleep(10000);
    }
    free(big);
    close(fd_stall);
    CHECK(hbrdp_srv_num_clients(srv) == 0, "tx-stalled ws client evicted cleanly");
    CHECK(idr_triggers <= 6 && (broadcasts < 10 || idr_triggers < broadcasts / 2),
          "drop_force_idr rate-limited / suppressed during TX stall");
  }

  /* 4. Rapid WS slot-reuse safety across >16 connections (3-phase teardown) */
  {
    uint8_t dummy[256];
    memset(dummy, 0xAB, sizeof(dummy));
    for (int round = 0; round < 24; round++) {
      int fd = ws_handshake_loopback(http_port, sid, NULL, 0, NULL);
      CHECK(fd >= 0, "slot reuse handshake");
      hbrdp_srv_broadcast_frame(srv, HBRDP_CODEC_MJPEG_SLICES, HBRDP_FLAG_KEYFRAME,
                                (uint32_t)(100 + round), 640, 360, now_us(),
                                dummy, sizeof(dummy));
      close(fd);
    }
    for (int i = 0; i < 80 && (hbrdp_srv_num_clients(srv) > 0 ||
                               hbrdp_srv_active_conns(srv) > 0); i++) {
      usleep(25000);
    }
    CHECK(hbrdp_srv_num_clients(srv) == 0, "zero ws clients after 24 rapid reconnects");
    CHECK(hbrdp_srv_active_conns(srv) == 0, "zero active conns after 24 rapid reconnects");
  }

  /* 5. Concurrent TLS handshakes (verifies mbedTLS pthread locking) */
  {
    pthread_t thrs[4];
    struct tls_client_arg args[4];
    for (int i = 0; i < 4; i++) {
      args[i].port = https_port;
      args[i].ok = 0;
      CHECK(pthread_create(&thrs[i], NULL, tls_concurrent_client_fn, &args[i]) == 0,
            "spawn tls client thread");
    }
    for (int i = 0; i < 4; i++) {
      pthread_join(thrs[i], NULL);
      CHECK(args[i].ok == 1, "concurrent TLS handshake + HTTPS GET succeeded");
    }
    for (int i = 0; i < 40 && hbrdp_srv_active_conns(srv) > 0; i++)
      usleep(25000);
    CHECK(hbrdp_srv_active_conns(srv) == 0, "active_conns returned to 0 after TLS burst");
  }

  /* 6. Partial MJPEG drop coherence (Root Cause C) + CE wait-flag preference */
  {
    CHECK(hbrdp_cap_select_wait_flags(HBRDP_KCAP_GPU_CE_DMA | HBRDP_KCAP_ZC_BO,
                                      0, 0, 0) == HBRDP_WAIT_F_PREFER_CE,
          "capture wait_flags prefer CE over live ZC BO");
    CHECK(hbrdp_cap_select_wait_flags(HBRDP_KCAP_DIRTY_RECTS, 0, 0, 0) == 0u,
          "capture wait_flags stay 0 without ZC/CE kcap");

    uint8_t rxbuf[65536];
    size_t rxlen = 0;
    int fd_mj = ws_handshake_loopback(http_port, sid, rxbuf, sizeof(rxbuf), &rxlen);
    CHECK(fd_mj >= 0, "mjpeg partial tear ws handshake");
    struct hbrdp_c2s_hello hello = {
      .type = HBRDP_C2S_CLIENT_HELLO,
      .pref_codec = HBRDP_CODEC_MJPEG_SLICES,
      .target_fps = 60,
      .max_bitrate_mbps = 10,
      .caps = HBRDP_CAP_DIRTY_RECTS,
    };
    CHECK(ws_send_masked_ctrl_or_bin(fd_mj, 0x02, (const uint8_t *)&hello, sizeof(hello)) == 0,
          "send hello mjpeg dirty");
    usleep(40000);

    uint8_t pl[32768];
    uint8_t canvas[32];
    memset(canvas, 0, sizeof(canvas));
    uint32_t canvas_fid = 0;
    uint32_t torn = 0;
    uint32_t rx_video = 0;

    for (uint32_t f = 1u; f <= 180u; f++) {
      int all_p = 0, need_f = 0;
      hbrdp_srv_mjpeg_dirty_mode(srv, &all_p, &need_f);
      int partial = (f > 1u && all_p && !need_f);
      int burst = (f >= 10u && (f % 15u) == 0u);
      int nsend = burst ? 3 : 1;
      for (int k = 0; k < nsend && f + (uint32_t)k <= 180u; k++) {
        uint32_t fid = f + (uint32_t)k;
        int is_p = (k > 0) ? 1 : partial;
        memset(pl, 0, sizeof(pl));
        pl[0] = is_p ? 2u : 1u;
        pl[1] = (uint8_t)((fid - 1u) & 31u);
        pl[2] = (uint8_t)(fid & 31u);
        memcpy(pl + 4, &fid, 4);
        uint32_t base = is_p ? (fid - 1u) : 0u;
        memcpy(pl + 8, &base, 4);
        hbrdp_srv_broadcast_frame(srv, HBRDP_CODEC_MJPEG_SLICES,
                                  is_p ? HBRDP_FLAG_PARTIAL : HBRDP_FLAG_KEYFRAME,
                                  fid, 640, 360, now_us(), pl, sizeof(pl));
      }
      if (burst) f += 2u;

      struct pollfd pfd = { .fd = fd_mj, .events = POLLIN };
      while (poll(&pfd, 1, 10) > 0) {
        if (rxlen >= sizeof(rxbuf)) break;
        ssize_t r = recv(fd_mj, rxbuf + rxlen, sizeof(rxbuf) - rxlen, 0);
        if (r <= 0) break;
        rxlen += (size_t)r;
        size_t pos = 0;
        while (pos + 2 <= rxlen) {
          uint8_t op = rxbuf[pos] & 0x0Fu;
          uint64_t plen = rxbuf[pos + 1] & 0x7Fu;
          size_t hlen = 2;
          if (plen == 126) {
            if (pos + 4 > rxlen) break;
            plen = ((uint64_t)rxbuf[pos + 2] << 8) | rxbuf[pos + 3];
            hlen = 4;
          } else if (plen == 127) {
            if (pos + 10 > rxlen) break;
            plen = 0;
            for (int b = 0; b < 8; b++) plen = (plen << 8) | rxbuf[pos + 2 + b];
            hlen = 10;
          }
          if (pos + hlen + plen > rxlen) break;
          if (op == 0x02 && plen >= sizeof(struct hbrdp_ws_hdr) + 12) {
            struct hbrdp_ws_hdr wh;
            memcpy(&wh, rxbuf + pos + hlen, sizeof(wh));
            if (wh.type == HBRDP_MSG_VIDEO_FRAME &&
                wh.codec == HBRDP_CODEC_MJPEG_SLICES) {
              const uint8_t *vp = rxbuf + pos + hlen + sizeof(wh);
              uint32_t fid = 0, base = 0;
              memcpy(&fid, vp + 4, 4);
              memcpy(&base, vp + 8, 4);
              if (wh.flags & HBRDP_FLAG_PARTIAL) {
                if (base != canvas_fid) torn++;
                canvas[vp[1] & 31u] = 0;
                canvas[vp[2] & 31u] = 1;
              } else {
                memset(canvas, 0, sizeof(canvas));
                canvas[vp[2] & 31u] = 1;
              }
              canvas_fid = fid;
              rx_video++;
              uint32_t pop = 0;
              for (int c_i = 0; c_i < 32; c_i++) pop += canvas[c_i];
              if (pop != 1u || canvas[vp[2] & 31u] != 1u) torn++;
            }
          }
          pos += hlen + (size_t)plen;
        }
        if (pos > 0) {
          memmove(rxbuf, rxbuf + pos, rxlen - pos);
          rxlen -= pos;
        }
      }
    }
    close(fd_mj);
    for (int i = 0; i < 40 && hbrdp_srv_num_clients(srv) > 0; i++)
      usleep(25000);
    CHECK(rx_video >= 30u, "mjpeg partial tear test delivered frames");
    CHECK(torn == 0u, "zero torn/orphaned partial MJPEG frames delivered");
  }

  hbrdp_srv_stop(srv);
  hbrdp_cap_close(cap);
  hbrdp_auth_shutdown();

  char p[220];
  snprintf(p, sizeof(p), "%s/ca.crt", tls_dir); unlink(p);
  snprintf(p, sizeof(p), "%s/ca.key", tls_dir); unlink(p);
  snprintf(p, sizeof(p), "%s/server.crt", tls_dir); unlink(p);
  snprintf(p, sizeof(p), "%s/server.key", tls_dir); unlink(p);
  rmdir(tls_dir);
  unlink(db_path);
  return 0;
}

int main(void) {
  if (test_proto_layout() != 0) return 1;
  if (test_auth_lifecycle() != 0) return 1;
  if (test_avx2_bgra_to_i420() != 0) return 1;
  if (test_dirty_rect_and_partial_encode() != 0) return 1;
  if (test_chrome_full_window_diff_and_parallel_mjpeg() != 0) return 1;
  if (test_encoders_and_throughput() != 0) return 1;
  if (test_tls_provisioning() != 0) return 1;
  if (test_qol_clipboard_and_resize() != 0) return 1;
  if (test_audio_resampler_and_opus() != 0) return 1;
  if (test_x11_wraparound_and_retry() != 0) return 1;
  if (test_http_ws_hardening() != 0) return 1;
  printf("ALL hbrdp_test CHECKS PASSED\n");
  return 0;
}
