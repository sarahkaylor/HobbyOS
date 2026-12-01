#ifndef HBRDP_H
#define HBRDP_H

#include <stdint.h>

#define HBRDP_DEV_PATH         "/dev/hbrdp"
#define HBRDP_ABI_VERSION      1u
#define HBRDP_FMT_BGRA32       1u
#define HBRDP_NUM_SLOTS        3u
#define HBRDP_MAX_INPUT_EVENTS 32u

/* Linux-compatible _IOC encoding (magic 'H' = 0x48). */
#define HBRDP_IOC_MAGIC 0x48u

#define HBRDP_IOC(dir, type, nr, size)                     \
  (((uint32_t)(dir) << 30) |                               \
   ((uint32_t)(size) << 16) |                              \
   ((uint32_t)(type) << 8) |                               \
   ((uint32_t)(nr)))

#define HBRDP_IO(type, nr)       HBRDP_IOC(0u, (type), (nr), 0u)
#define HBRDP_IOW(type, nr, sz)  HBRDP_IOC(1u, (type), (nr), (uint32_t)sizeof(sz))
#define HBRDP_IOR(type, nr, sz)  HBRDP_IOC(2u, (type), (nr), (uint32_t)sizeof(sz))
#define HBRDP_IOWR(type, nr, sz) HBRDP_IOC(3u, (type), (nr), (uint32_t)sizeof(sz))

struct hbrdp_info {
  uint32_t version;
  uint32_t width;
  uint32_t height;
  uint32_t stride;
  uint32_t format;
  uint32_t num_slots;
  uint32_t slot_size;
  uint32_t map_size;
};

struct hbrdp_frame_req {
  uint64_t last_seq;
  uint32_t timeout_ms;
  uint32_t pad;
  uint64_t seq;
  uint64_t timestamp_ns;
  uint32_t slot_idx;
  uint32_t width;
  uint32_t height;
  uint32_t stride;
  uint32_t format;
  uint32_t dirty_x;
  uint32_t dirty_y;
  uint32_t dirty_w;
  uint32_t dirty_h;
  uint32_t is_3d;
  uint32_t pad2;
};

struct hbrdp_input_event {
  uint16_t type;
  uint16_t code;
  int32_t value;
};

struct hbrdp_input_batch {
  uint32_t count;
  uint32_t pad;
  struct hbrdp_input_event evs[HBRDP_MAX_INPUT_EVENTS];
};

#define HBRDP_IOC_GET_INFO      HBRDP_IOR(HBRDP_IOC_MAGIC, 1u, struct hbrdp_info)
#define HBRDP_IOC_START_CAPTURE HBRDP_IO(HBRDP_IOC_MAGIC, 2u)
#define HBRDP_IOC_STOP_CAPTURE  HBRDP_IO(HBRDP_IOC_MAGIC, 3u)
#define HBRDP_IOC_WAIT_FRAME    HBRDP_IOWR(HBRDP_IOC_MAGIC, 4u, struct hbrdp_frame_req)
#define HBRDP_IOC_RELEASE_FRAME HBRDP_IOW(HBRDP_IOC_MAGIC, 5u, uint32_t)
#define HBRDP_IOC_INJECT_EVENTS HBRDP_IOW(HBRDP_IOC_MAGIC, 6u, struct hbrdp_input_batch)

/* --- Capture / Dirty-Rect / Zero-Copy Extensions (ioctls 10..13u) ------- */
#define HBRDP_MAX_DIRTY_RECTS    16u
#define HBRDP_TILE_SIZE          64u
#define HBRDP_TILE_WORDS         8u  /* 512 tiles >= 30x17 @1920x1080 */

/* hbrdp_frame_ex.wait_flags (in) */
#define HBRDP_WAIT_F_ALLOW_ZC    (1u << 0)
#define HBRDP_WAIT_F_FORCE_CUR   (1u << 1)
#define HBRDP_WAIT_F_PREFER_CE   (1u << 2)

/* hbrdp_frame_ex.frame_flags (out) */
#define HBRDP_FFLAG_FULL_FRAME   (1u << 0)
#define HBRDP_FFLAG_ZERO_COPY_BO (1u << 1)
#define HBRDP_FFLAG_GPU_CE_DMA   (1u << 2)
#define HBRDP_FFLAG_RGBA_ORDER   (1u << 3)

/* hbrdp_cap_caps.caps (out) */
#define HBRDP_KCAP_DIRTY_RECTS   (1u << 0)
#define HBRDP_KCAP_ZC_BO         (1u << 1)
#define HBRDP_KCAP_GPU_CE_DMA    (1u << 2)
#define HBRDP_KCAP_NVENC_HW      (1u << 3)

struct hbrdp_rect {
  uint16_t x;
  uint16_t y;
  uint16_t w;
  uint16_t h;
};

struct hbrdp_frame_ex {
  /* Request (in) */
  uint64_t last_seq;
  uint32_t timeout_ms;
  uint32_t wait_flags;
  /* Response (out) */
  uint64_t seq;
  uint64_t timestamp_ns;
  uint32_t slot_idx;
  uint32_t width;
  uint32_t height;
  uint32_t stride;
  uint32_t format;
  uint32_t is_3d;
  uint32_t frame_flags;
  uint32_t zc_bo_size;
  uint64_t zc_bo_id;
  uint32_t zc_bo_offset;
  uint16_t rect_count;
  uint8_t  tile_cols;
  uint8_t  tile_rows;
  struct hbrdp_rect rects[HBRDP_MAX_DIRTY_RECTS];
  uint64_t tile_mask[HBRDP_TILE_WORDS];
};

struct hbrdp_export_bo {
  uint64_t bo_id;
  int32_t  fd;
  uint32_t size;
};

struct hbrdp_release_bo {
  uint64_t bo_id;
  uint64_t reserved;
};

struct hbrdp_cap_caps {
  uint32_t caps;
  uint32_t tile_size;
  uint32_t max_rects;
  uint32_t reserved;
};

#define HBRDP_IOC_WAIT_FRAME_EX  HBRDP_IOWR(HBRDP_IOC_MAGIC, 10u, struct hbrdp_frame_ex)
#define HBRDP_IOC_EXPORT_BO      HBRDP_IOWR(HBRDP_IOC_MAGIC, 11u, struct hbrdp_export_bo)
#define HBRDP_IOC_GET_CAPS       HBRDP_IOR(HBRDP_IOC_MAGIC, 12u, struct hbrdp_cap_caps)
#define HBRDP_IOC_RELEASE_BO     HBRDP_IOW(HBRDP_IOC_MAGIC, 13u, struct hbrdp_release_bo)

/* --- QoL Dynamic Resolution Resize (Locked Contract A, ioctl 20) -------- */
struct hbrdp_content_size {
  uint32_t width;   /* 0 = auto/reset; else even, [64..DISPLAY_WIDTH] */
  uint32_t height;  /* 0 = auto/reset; else even, [64..DISPLAY_HEIGHT] */
};

#define HBRDP_IOC_SET_CONTENT_SIZE \
  HBRDP_IOW(HBRDP_IOC_MAGIC, 20u, struct hbrdp_content_size)

/* --- Audio Streaming (Locked Contract A, ioctls 24..27) ----------------- */
#define HBRDP_AUDIO_FMT_S16LE       1u
#define HBRDP_AUDIO_FMT_F32LE       2u
#define HBRDP_AUDIO_RING_BYTES      (256u * 1024u)

/* Flags returned in struct hbrdp_audio_read.out_flags */
#define HBRDP_AUDIO_FLAG_DISCONT    (1u << 0)
#define HBRDP_AUDIO_FLAG_FMT_CHANGE (1u << 1)
#define HBRDP_AUDIO_FLAG_VIRTUAL    (1u << 2)

/* Flags returned in struct hbrdp_audio_info.flags */
#define HBRDP_AUDIO_INFO_HW_VSND    (1u << 0)
#define HBRDP_AUDIO_INFO_VIRT_SINK  (1u << 1)

struct hbrdp_audio_info {
  uint32_t version;
  uint32_t sample_rate;
  uint16_t channels;
  uint16_t format;
  uint32_t ring_bytes;
  uint32_t flags;
  uint32_t active_clients;
  uint64_t total_frames;
};

struct hbrdp_audio_read {
  uint64_t buf_ptr;       /* IN: userspace destination buffer */
  uint32_t buf_bytes;     /* IN: destination capacity in bytes */
  uint32_t min_bytes;     /* IN: wake threshold (0 = any available) */
  uint32_t timeout_ms;    /* IN: 0 = EAGAIN, 0xFFFFFFFF = forever */
  uint32_t in_flags;      /* IN: reserved (0) */
  uint32_t bytes_read;    /* OUT: PCM bytes copied to buf_ptr */
  uint32_t sample_rate;   /* OUT: Hz (e.g. 48000) */
  uint16_t channels;      /* OUT: channel count (e.g. 2) */
  uint16_t format;        /* OUT: HBRDP_AUDIO_FMT_* */
  uint32_t out_flags;     /* OUT: HBRDP_AUDIO_FLAG_* */
  uint64_t seq;           /* OUT: monotonic audio write sequence */
  uint64_t timestamp_ns;  /* OUT: CLOCK_MONOTONIC ns of first sample */
  uint64_t dropped_bytes; /* OUT: cumulative overrun bytes dropped */
};

#define HBRDP_IOC_AUDIO_GET_INFO HBRDP_IOR(HBRDP_IOC_MAGIC, 24u, struct hbrdp_audio_info)
#define HBRDP_IOC_AUDIO_START    HBRDP_IO(HBRDP_IOC_MAGIC, 25u)
#define HBRDP_IOC_AUDIO_STOP     HBRDP_IO(HBRDP_IOC_MAGIC, 26u)
#define HBRDP_IOC_AUDIO_READ     HBRDP_IOWR(HBRDP_IOC_MAGIC, 27u, struct hbrdp_audio_read)

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct hbrdp_rect) == 8, "hbrdp_rect must be 8 bytes");
_Static_assert(sizeof(struct hbrdp_frame_ex) == 272, "hbrdp_frame_ex must be 272 bytes");
_Static_assert(sizeof(struct hbrdp_export_bo) == 16, "hbrdp_export_bo must be 16 bytes");
_Static_assert(sizeof(struct hbrdp_release_bo) == 16, "hbrdp_release_bo must be 16 bytes");
_Static_assert(sizeof(struct hbrdp_cap_caps) == 16, "hbrdp_cap_caps must be 16 bytes");
_Static_assert(sizeof(struct hbrdp_content_size) == 8, "hbrdp_content_size must be 8 bytes");
_Static_assert(sizeof(struct hbrdp_audio_info) == 32, "hbrdp_audio_info must be 32 bytes");
_Static_assert(sizeof(struct hbrdp_audio_read) == 64, "hbrdp_audio_read must be 64 bytes");
#endif

/* Kernel park sentinel (distinct from Linux errnos and LSND/GPU_ABI_PARKED). */
#define HBRDP_PARKED (-100002)

struct process;
struct file;
struct vm_object;

int file_is_hbrdp(struct process *p, int fd);
int hbrdp_ioctl(struct process *p, int fd, unsigned long req, uint64_t arg);

int hbrdp_file_open(struct file *f, void **priv_out);
void hbrdp_file_release(void *priv);
struct vm_object *hbrdp_file_vm_object(void *priv);
void hbrdp_poll_probe(void *priv, int *r, int *w, int *e);
const void *hbrdp_poll_key(void);

int hbrdp_capture_active(void);
int hbrdp_get_content_size(uint32_t *w_out, uint32_t *h_out);
void hbrdp_capture_fb_rects(const uint32_t *fb, uint32_t w, uint32_t h,
                            uint32_t dirty_x, uint32_t dirty_y,
                            uint32_t dirty_w, uint32_t dirty_h);
void hbrdp_capture_fb_rects_batch(const uint32_t *fb, uint32_t w, uint32_t h,
                                  const struct hbrdp_rect *rects,
                                  uint32_t count);
uint32_t *hbrdp_begin_3d_slot(uint32_t w, uint32_t h, int *slot_out);
void hbrdp_write_3d_pixels(int slot, uint64_t byte_off, const uint32_t *src,
                           uint32_t count, int swap_rb);
void hbrdp_commit_3d_slot(int slot, uint32_t w, uint32_t h, uint64_t ts_ns);
void hbrdp_commit_3d_slot_ex(int slot, uint32_t w, uint32_t h, uint64_t ts_ns,
                             uint32_t frame_flags);
void hbrdp_abort_3d_slot(int slot);
int hbrdp_3d_slot_info(int slot, uint32_t *ring_gen_out,
                       uint64_t **frames_out, uint32_t *base_page_out,
                       uint32_t *num_pages_out);

/* GPU zero-copy & Copy Engine hooks (registered by nv_drm on x86_64). */
struct hbrdp_gpu_ops {
  int      (*bo_export_fd)(struct process *p, uint64_t bo_id,
                           int32_t *fd_out, uint32_t *size_out);
  void     (*bo_unref)(uint64_t bo_id);
  uint32_t (*get_caps)(void);
};

void hbrdp_register_gpu_ops(const struct hbrdp_gpu_ops *ops);
int  hbrdp_zc_capture_active(void);
int  hbrdp_prefer_ce_active(void);
int  hbrdp_bo_is_pinned(uint64_t bo_id);
int  hbrdp_publish_zc_bo(uint64_t bo_id, uint32_t bo_offset, uint32_t bo_size,
                         uint32_t w, uint32_t h, uint32_t stride,
                         int is_rgba, uint64_t ts_ns);

/* Audio kernel-internal hooks (src/kernel/hbrdp_audio.c) */
int  hbrdp_audio_active(void);
void hbrdp_audio_push_nowake(const void *pcm, uint32_t bytes,
                             uint32_t sample_rate, uint16_t channels,
                             uint16_t format, uint64_t ts_ns,
                             int is_virtual);
void hbrdp_audio_notify_reset(uint32_t sample_rate, uint16_t channels,
                              uint16_t format);
void hbrdp_audio_wake(void);
void hbrdp_audio_client_init(int client_idx);
void hbrdp_audio_client_release(int client_idx);
int  hbrdp_audio_client_readable(int client_idx);
int  hbrdp_audio_ioctl(struct process *p, int client_idx,
                       uint32_t req, uint64_t arg);
#ifdef HBRDP_HOST_TEST
void hbrdp_audio_host_reset(void);
#endif

#endif /* HBRDP_H */
