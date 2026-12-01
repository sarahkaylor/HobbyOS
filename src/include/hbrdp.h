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

/* --- QoL Dynamic Resolution Resize (Locked Contract A, ioctl 20) -------- */
struct hbrdp_content_size {
  uint32_t width;   /* 0 = auto/reset; else even, [64..DISPLAY_WIDTH] */
  uint32_t height;  /* 0 = auto/reset; else even, [64..DISPLAY_HEIGHT] */
};

#define HBRDP_IOC_SET_CONTENT_SIZE \
  HBRDP_IOW(HBRDP_IOC_MAGIC, 20u, struct hbrdp_content_size)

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
uint32_t *hbrdp_begin_3d_slot(uint32_t w, uint32_t h, int *slot_out);
void hbrdp_write_3d_pixels(int slot, uint64_t byte_off, const uint32_t *src,
                           uint32_t count, int swap_rb);
void hbrdp_commit_3d_slot(int slot, uint32_t w, uint32_t h, uint64_t ts_ns);
void hbrdp_abort_3d_slot(int slot);

#endif /* HBRDP_H */
