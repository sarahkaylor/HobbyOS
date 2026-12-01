/* src/user/hbrdp/proto.h — Locked Contract B wire protocol shared by hbrdpd and web-client.
 *
 * All multi-byte integers and IEEE-754 floats on the wire are little-endian
 * and all wire structs are __attribute__((packed)).
 */
#ifndef HBRDP_PROTO_H
#define HBRDP_PROTO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Default listen ports (overrideable via CLI flags for testing). */
#define HBRDP_DEFAULT_HTTP_PORT   8080
#define HBRDP_DEFAULT_HTTPS_PORT  8443

/* Default persistent paths on HobbyOS. */
#define HBRDP_DEFAULT_AUTH_DB     "/EXT/hbrdp/auth.db"
#define HBRDP_DEFAULT_WWW_DIR     "/EXT/hbrdp/www"
#define HBRDP_DEFAULT_TLS_DIR     "/EXT/hbrdp/certs"

/* Auth cookie name & token/hash hex lengths. */
#define HBRDP_SESSION_COOKIE      "hbrdp_sid"
#define HBRDP_SID_HEX_LEN         64
#define HBRDP_SALT_HEX_LEN        32
#define HBRDP_HASH_HEX_LEN        64
#define HBRDP_PBKDF2_ITERS        100000

/* Server -> Client message types (hbrdp_ws_hdr.type). */
enum hbrdp_s2c_type {
  HBRDP_MSG_VIDEO_FRAME    = 1,
  HBRDP_MSG_HELLO_ACK      = 2,
  HBRDP_MSG_PONG           = 3,
  HBRDP_MSG_STATS          = 4,
  HBRDP_MSG_AUDIO_FRAME    = 5,
  HBRDP_MSG_CLIPBOARD      = 6,
  HBRDP_MSG_DISPLAY_RESIZE = 7,
};

/* Audio codec IDs (hbrdp_ws_hdr.codec when type == HBRDP_MSG_AUDIO_FRAME). */
enum hbrdp_audio_codec_id {
  HBRDP_ACODEC_NONE      = 0,
  HBRDP_ACODEC_OPUS      = 1, /* Raw RFC 6716 Opus packet */
  HBRDP_ACODEC_PCM_S16LE = 2, /* Interleaved signed 16-bit little-endian PCM */
};

/* Audio frame flags (hbrdp_ws_hdr.flags when type == HBRDP_MSG_AUDIO_FRAME). */
#define HBRDP_AFLAG_DISCONT  (1u << 0)

/* Video codec IDs (hbrdp_ws_hdr.codec / CLIENT_HELLO.pref_codec). */
enum hbrdp_codec_id {
  HBRDP_CODEC_AUTO         = 0,
  HBRDP_CODEC_H264_ANNEXB  = 1,
  HBRDP_CODEC_MJPEG_SLICES = 2,
};

/* Video frame flags (hbrdp_ws_hdr.flags). */
#define HBRDP_FLAG_KEYFRAME   (1u << 0)
#define HBRDP_FLAG_IS_3D      (1u << 1)
/* Capture / Dirty-Rect / Zero-Copy flags (Locked Contract B). */
#define HBRDP_FLAG_PARTIAL    (1u << 2) /* MJPEG partial dirty-rect payload */
#define HBRDP_FLAG_ZERO_COPY  (1u << 3) /* telemetry: ZC BO or GPU CE capture */

/* Client capability bits (CLIENT_HELLO.caps, uint8_t). */
#define HBRDP_CAP_WEBCODECS   (1u << 0)
#define HBRDP_CAP_WASM_SIMD   (1u << 1)
#define HBRDP_CAP_AUDIO_OPUS  (1u << 2)
#define HBRDP_CAP_AUDIO_PCM   (1u << 3)
#define HBRDP_CAP_CLIPBOARD   (1u << 4)
#define HBRDP_CAP_RESIZE      (1u << 5)
#define HBRDP_CAP_DIRTY_RECTS (1u << 6)

/* Server capability bits (HELLO_ACK.server_caps, uint32_t). */
#define HBRDP_SCAP_H264        (1u << 0)
#define HBRDP_SCAP_MJPEG       (1u << 1)
#define HBRDP_SCAP_AUDIO_OPUS  (1u << 2)
#define HBRDP_SCAP_AUDIO_PCM   (1u << 3)
#define HBRDP_SCAP_CLIPBOARD   (1u << 4)
#define HBRDP_SCAP_RESIZE      (1u << 5)
#define HBRDP_SCAP_DIRTY_RECTS (1u << 6)
#define HBRDP_SCAP_ZERO_COPY   (1u << 7)
#define HBRDP_SCAP_GPU_CE      (1u << 8)
#define HBRDP_SCAP_NVENC_HW    (1u << 9)

/* --- QoL Constants (Clipboard & Dynamic Resize, Locked Contract B) --- */
#define HBRDP_CLIP_MAX_BYTES     65536u
#define HBRDP_CLIP_FMT_UTF8      0u
#define HBRDP_CLIP_SEL_CLIPBOARD 0u
#define HBRDP_CLIP_SEL_PRIMARY   1u

#define HBRDP_RESIZE_MIN_W       320u
#define HBRDP_RESIZE_MIN_H       200u
#define HBRDP_RESIZE_OK          0u
#define HBRDP_RESIZE_CLAMPED     1u
#define HBRDP_RESIZE_UNSUPPORTED 2u
#define HBRDP_RESIZE_FAILED      3u
#define HBRDP_RESIZE_FLAG_AUTO   (1u << 0)

/* Server -> Client 24-byte binary WebSocket frame header. */
struct __attribute__((packed)) hbrdp_ws_hdr {
  uint8_t  type;           /* [0]    enum hbrdp_s2c_type */
  uint8_t  codec;          /* [1]    enum hbrdp_codec_id */
  uint8_t  flags;          /* [2]    HBRDP_FLAG_* */
  uint8_t  reserved;       /* [3]    0 */
  uint32_t seq;            /* [4..7] frame/message sequence */
  uint16_t width;          /* [8..9]  pixels */
  uint16_t height;         /* [10..11] pixels */
  uint64_t capture_ts_us;  /* [12..19] CLOCK_MONOTONIC microseconds */
  uint32_t payload_len;    /* [20..23] bytes immediately following header */
};

/* Payload for HBRDP_MSG_HELLO_ACK (8 bytes). */
struct __attribute__((packed)) hbrdp_hello_ack {
  uint8_t  codec;            /* [0]    negotiated HBRDP_CODEC_* */
  uint8_t  target_fps;       /* [1]    negotiated target FPS */
  uint16_t max_bitrate_mbps; /* [2..3] negotiated max bitrate (Mbps) */
  uint32_t server_caps;      /* [4..7] HBRDP_SCAP_* */
};

/* Payload for HBRDP_MSG_PONG (8 bytes). */
struct __attribute__((packed)) hbrdp_pong_payload {
  uint64_t client_ts_us;     /* [0..7] echoed from CLIENT_PING */
};

/* Payload for HBRDP_MSG_STATS (32 bytes). */
struct __attribute__((packed)) hbrdp_ws_stats {
  float    server_fps;       /* [0..3] */
  float    encode_ms;        /* [4..7] */
  float    capture_fps;      /* [8..11] */
  float    bitrate_mbps;     /* [12..15] */
  uint32_t frames_sent;      /* [16..19] */
  uint32_t input_events;     /* [20..23] */
  uint8_t  codec;            /* [24] */
  uint8_t  clients;          /* [25] */
  uint16_t reserved;         /* [26..27] */
  uint32_t dropped_frames;   /* [28..31] */
};

/* Payload prefix for HBRDP_CODEC_MJPEG_SLICES video frames:
 *   struct hbrdp_mjpeg_slices_hdr hdr;
 *   uint32_t slice_len[hdr.num_slices];
 *   uint8_t  jpeg_bytes[sum(slice_len)];
 * Each slice is an independent baseline JPEG strip of dimensions
 * width x slice_h (last slice height = height - (num_slices - 1) * slice_h).
 */
struct __attribute__((packed)) hbrdp_mjpeg_slices_hdr {
  uint16_t num_slices;
  uint16_t slice_h;
};

/* Payload prefix for HBRDP_CODEC_MJPEG_SLICES when HBRDP_FLAG_PARTIAL is set:
 *   struct hbrdp_mjpeg_rects_hdr  hdr;
 *   struct hbrdp_mjpeg_rect_entry entries[hdr.num_rects];
 *   uint8_t                       jpeg_bytes[sum(entries[i].jpeg_len)];
 * Each rect is a baseline YUV420 JPEG of dimensions (w x h) placed at (x, y)
 * in the persistent frame canvas (x, y even; aligned to 16px MCU boundaries).
 */
struct __attribute__((packed)) hbrdp_mjpeg_rects_hdr {
  uint16_t num_rects;
  uint16_t reserved;
};

struct __attribute__((packed)) hbrdp_mjpeg_rect_entry {
  uint16_t x;
  uint16_t y;
  uint16_t w;
  uint16_t h;
  uint32_t jpeg_len;
};

/* Payload prefix for HBRDP_MSG_AUDIO_FRAME (8 bytes), followed immediately
 * by (payload_len - 8) bytes of raw Opus packet or interleaved S16LE PCM. */
struct __attribute__((packed)) hbrdp_audio_hdr {
  uint32_t sample_rate;   /* [0..3] Hz (e.g. 48000) */
  uint16_t frame_samples; /* [4..5] samples per channel in this packet (e.g. 480) */
  uint8_t  channels;      /* [6]    channel count (1 or 2) */
  uint8_t  bits_per_samp; /* [7]    16 */
};

/* Client -> Server message types. */
enum hbrdp_c2s_type {
  HBRDP_C2S_CLIENT_HELLO     = 0x10,
  HBRDP_C2S_KEY_EVENT        = 0x11,
  HBRDP_C2S_MOUSE_ABS        = 0x12,
  HBRDP_C2S_MOUSE_REL        = 0x13,
  HBRDP_C2S_MOUSE_BTN        = 0x14,
  HBRDP_C2S_REQUEST_KEYFRAME = 0x15,
  HBRDP_C2S_PING             = 0x16,
  HBRDP_C2S_AUDIO_CTL        = 0x17,
  HBRDP_C2S_CLIPBOARD        = 0x18,
  HBRDP_C2S_CLIENT_RESIZE    = 0x19,
};

/* 0x10 CLIENT_HELLO (6 bytes). */
struct __attribute__((packed)) hbrdp_c2s_hello {
  uint8_t  type;             /* 0x10 */
  uint8_t  pref_codec;       /* 0=auto, 1=h264, 2=mjpeg */
  uint8_t  target_fps;       /* 60..90 */
  uint16_t max_bitrate_mbps; /* e.g. 25 */
  uint8_t  caps;             /* bit0=webcodecs, bit1=wasm_simd */
};

/* 0x11 KEY_EVENT (5 bytes). */
struct __attribute__((packed)) hbrdp_c2s_key {
  uint8_t  type;             /* 0x11 */
  uint16_t linux_keycode;    /* Linux evdev KEY_* */
  uint8_t  pressed;          /* 1=down, 0=up */
  uint8_t  pad;
};

/* 0x12 MOUSE_ABS (7 bytes). */
struct __attribute__((packed)) hbrdp_c2s_mouse_abs {
  uint8_t  type;             /* 0x12 */
  uint16_t x_norm;           /* 0..32767 */
  uint16_t y_norm;           /* 0..32767 */
  uint8_t  buttons_mask;     /* bit0=left, bit1=right, bit2=middle, bit3=side, bit4=extra */
  int8_t   wheel;            /* vertical wheel delta (+up / -down) */
};

/* 0x13 MOUSE_REL (7 bytes). */
struct __attribute__((packed)) hbrdp_c2s_mouse_rel {
  uint8_t  type;             /* 0x13 */
  int16_t  dx;
  int16_t  dy;
  uint8_t  buttons_mask;     /* bit0=left, bit1=right, bit2=middle, bit3=side, bit4=extra */
  int8_t   wheel;
};

/* 0x14 MOUSE_BTN (5 bytes). */
struct __attribute__((packed)) hbrdp_c2s_mouse_btn {
  uint8_t  type;             /* 0x14 */
  uint16_t linux_btn_code;   /* BTN_LEFT=0x110, BTN_RIGHT=0x111, BTN_MIDDLE=0x112, etc. */
  uint8_t  pressed;          /* 1=down, 0=up */
  uint8_t  pad;
};

/* 0x15 REQUEST_KEYFRAME (1 byte). */
struct __attribute__((packed)) hbrdp_c2s_req_keyframe {
  uint8_t  type;             /* 0x15 */
};

/* 0x16 PING (9 bytes). */
struct __attribute__((packed)) hbrdp_c2s_ping {
  uint8_t  type;             /* 0x16 */
  uint64_t client_ts_us;
};

/* 0x17 AUDIO_CTL (4 bytes): client audio enable/mute & codec preference. */
#define HBRDP_AUDIO_CTL_ENABLE (1u << 0)
struct __attribute__((packed)) hbrdp_c2s_audio_ctl {
  uint8_t  type;             /* [0] 0x17 */
  uint8_t  flags;            /* [1] HBRDP_AUDIO_CTL_* */
  uint8_t  pref_codec;       /* [2] 0=auto, 1=opus, 2=pcm */
  uint8_t  reserved;         /* [3] 0 */
};

/* --- QoL Wire Structs (Locked Contract B) --- */

/* S2C payload for HBRDP_MSG_CLIPBOARD (8-byte header + UTF-8 payload). */
struct __attribute__((packed)) hbrdp_clip_hdr {
  uint8_t  format;           /* [0]    HBRDP_CLIP_FMT_UTF8 (0) */
  uint8_t  selection;        /* [1]    HBRDP_CLIP_SEL_CLIPBOARD (0) | PRIMARY (1) */
  uint16_t flags;            /* [2..3] reserved (0) */
  uint32_t clip_seq;         /* [4..7] monotonic server clipboard sequence */
};

/* S2C payload for HBRDP_MSG_DISPLAY_RESIZE (12 bytes). */
struct __attribute__((packed)) hbrdp_display_resize_ack {
  uint16_t req_id;           /* [0..1] echoed from CLIENT_RESIZE (0 if unsolicited) */
  uint8_t  status;           /* [2]    HBRDP_RESIZE_OK/CLAMPED/UNSUPPORTED/FAILED */
  uint8_t  flags;            /* [3]    reserved (0) */
  uint16_t width;            /* [4..5] active desktop width */
  uint16_t height;           /* [6..7] active desktop height */
  uint16_t max_width;        /* [8..9] maximum supported width */
  uint16_t max_height;       /* [10..11] maximum supported height */
};

/* C2S 0x18 CLIPBOARD (12-byte header + text_len UTF-8 bytes). */
struct __attribute__((packed)) hbrdp_c2s_clipboard {
  uint8_t  type;             /* [0]    0x18 HBRDP_C2S_CLIPBOARD */
  uint8_t  format;           /* [1]    HBRDP_CLIP_FMT_UTF8 (0) */
  uint8_t  selection;        /* [2]    HBRDP_CLIP_SEL_CLIPBOARD (0) | PRIMARY (1) */
  uint8_t  flags;            /* [3]    reserved (0) */
  uint32_t clip_seq;         /* [4..7] client sequence */
  uint32_t text_len;         /* [8..11] UTF-8 length (<= HBRDP_CLIP_MAX_BYTES) */
};

/* C2S 0x19 CLIENT_RESIZE (8 bytes). */
struct __attribute__((packed)) hbrdp_c2s_resize {
  uint8_t  type;             /* [0]    0x19 HBRDP_C2S_CLIENT_RESIZE */
  uint8_t  flags;            /* [1]    HBRDP_RESIZE_FLAG_* */
  uint16_t req_id;           /* [2..3] client correlation ID */
  uint16_t width;            /* [4..5] requested desktop width */
  uint16_t height;           /* [6..7] requested desktop height */
};

/* Compile-time layout assertions (C11 / C++11). */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct hbrdp_ws_hdr) == 24, "hbrdp_ws_hdr must be 24 bytes");
_Static_assert(sizeof(struct hbrdp_hello_ack) == 8, "hbrdp_hello_ack must be 8 bytes");
_Static_assert(sizeof(struct hbrdp_pong_payload) == 8, "hbrdp_pong_payload must be 8 bytes");
_Static_assert(sizeof(struct hbrdp_ws_stats) == 32, "hbrdp_ws_stats must be 32 bytes");
_Static_assert(sizeof(struct hbrdp_mjpeg_slices_hdr) == 4, "hbrdp_mjpeg_slices_hdr must be 4 bytes");
_Static_assert(sizeof(struct hbrdp_mjpeg_rects_hdr) == 4, "hbrdp_mjpeg_rects_hdr must be 4 bytes");
_Static_assert(sizeof(struct hbrdp_mjpeg_rect_entry) == 12, "hbrdp_mjpeg_rect_entry must be 12 bytes");
_Static_assert(sizeof(struct hbrdp_audio_hdr) == 8, "hbrdp_audio_hdr must be 8 bytes");
_Static_assert(sizeof(struct hbrdp_c2s_hello) == 6, "hbrdp_c2s_hello must be 6 bytes");
_Static_assert(sizeof(struct hbrdp_c2s_key) == 5, "hbrdp_c2s_key must be 5 bytes");
_Static_assert(sizeof(struct hbrdp_c2s_mouse_abs) == 7, "hbrdp_c2s_mouse_abs must be 7 bytes");
_Static_assert(sizeof(struct hbrdp_c2s_mouse_rel) == 7, "hbrdp_c2s_mouse_rel must be 7 bytes");
_Static_assert(sizeof(struct hbrdp_c2s_mouse_btn) == 5, "hbrdp_c2s_mouse_btn must be 5 bytes");
_Static_assert(sizeof(struct hbrdp_c2s_req_keyframe) == 1, "hbrdp_c2s_req_keyframe must be 1 byte");
_Static_assert(sizeof(struct hbrdp_c2s_ping) == 9, "hbrdp_c2s_ping must be 9 bytes");
_Static_assert(sizeof(struct hbrdp_c2s_audio_ctl) == 4, "hbrdp_c2s_audio_ctl must be 4 bytes");
_Static_assert(sizeof(struct hbrdp_clip_hdr) == 8, "hbrdp_clip_hdr must be 8 bytes");
_Static_assert(sizeof(struct hbrdp_display_resize_ack) == 12, "hbrdp_display_resize_ack must be 12 bytes");
_Static_assert(sizeof(struct hbrdp_c2s_clipboard) == 12, "hbrdp_c2s_clipboard must be 12 bytes");
_Static_assert(sizeof(struct hbrdp_c2s_resize) == 8, "hbrdp_c2s_resize must be 8 bytes");
#endif

#ifdef __cplusplus
}
#endif

#endif /* HBRDP_PROTO_H */
