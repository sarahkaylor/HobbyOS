/* src/user/hbrdp/hbrdp_test.c — Unit tests for proto, auth, AVX2 YUV, H.264, MJPEG. */
#define _GNU_SOURCE
#include "auth.h"
#include "capture.h"
#include "enc.h"
#include "proto.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <turbojpeg.h>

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
  CHECK(sizeof(struct hbrdp_c2s_hello) == 6, "c2s_hello == 6");
  CHECK(sizeof(struct hbrdp_c2s_key) == 5, "c2s_key == 5");
  CHECK(sizeof(struct hbrdp_c2s_mouse_abs) == 7, "c2s_mouse_abs == 7");
  CHECK(sizeof(struct hbrdp_c2s_mouse_rel) == 7, "c2s_mouse_rel == 7");
  CHECK(sizeof(struct hbrdp_c2s_mouse_btn) == 5, "c2s_mouse_btn == 5");
  CHECK(sizeof(struct hbrdp_c2s_req_keyframe) == 1, "c2s_req_keyframe == 1");
  CHECK(sizeof(struct hbrdp_c2s_ping) == 9, "c2s_ping == 9");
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

int main(void) {
  if (test_proto_layout() != 0) return 1;
  if (test_auth_lifecycle() != 0) return 1;
  if (test_avx2_bgra_to_i420() != 0) return 1;
  if (test_encoders_and_throughput() != 0) return 1;
  printf("ALL hbrdp_test CHECKS PASSED\n");
  return 0;
}
