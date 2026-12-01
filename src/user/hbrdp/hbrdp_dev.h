/* src/user/hbrdp/hbrdp_dev.h — /dev/hbrdp userspace ABI (Locked Contract A).
 *
 * Includes src/include/hbrdp.h when present in the tree; otherwise provides the
 * exact locked ABI definitions so hbrdpd builds cleanly standalone.
 */
#ifndef HBRDP_DEV_H
#define HBRDP_DEV_H

#include <stdint.h>
#include <sys/ioctl.h>

#if defined(__has_include)
#if __has_include("../../include/hbrdp.h")
#include "../../include/hbrdp.h"
#define HBRDP_HAVE_KERNEL_HEADER 1
#endif
#endif

#ifndef HBRDP_HAVE_KERNEL_HEADER

#define HBRDP_DEV_PATH    "/dev/hbrdp"
#define HBRDP_ABI_VERSION 1u
#define HBRDP_FMT_BGRA32  1u
#define HBRDP_MAX_SLOTS   3u
#define HBRDP_MAX_EVENTS  32u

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
  uint32_t pad0;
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
  uint32_t pad1;
};

struct hbrdp_input_event {
  uint16_t type;
  uint16_t code;
  int32_t  value;
};

struct hbrdp_input_batch {
  uint32_t count;
  uint32_t pad;
  struct hbrdp_input_event evs[HBRDP_MAX_EVENTS];
};

#define HBRDP_IOC_MAGIC         'H'
#define HBRDP_IOC_GET_INFO      _IOR(HBRDP_IOC_MAGIC, 1, struct hbrdp_info)
#define HBRDP_IOC_START_CAPTURE _IO(HBRDP_IOC_MAGIC, 2)
#define HBRDP_IOC_STOP_CAPTURE  _IO(HBRDP_IOC_MAGIC, 3)
#define HBRDP_IOC_WAIT_FRAME    _IOWR(HBRDP_IOC_MAGIC, 4, struct hbrdp_frame_req)
#define HBRDP_IOC_RELEASE_FRAME _IOW(HBRDP_IOC_MAGIC, 5, uint32_t)
#define HBRDP_IOC_INJECT_EVENTS _IOW(HBRDP_IOC_MAGIC, 6, struct hbrdp_input_batch)

/* --- Audio Streaming (Locked Contract A, ioctls 24..27) ----------------- */
#define HBRDP_AUDIO_FMT_S16LE       1u
#define HBRDP_AUDIO_FMT_F32LE       2u
#define HBRDP_AUDIO_RING_BYTES      (256u * 1024u)

#define HBRDP_AUDIO_FLAG_DISCONT    (1u << 0)
#define HBRDP_AUDIO_FLAG_FMT_CHANGE (1u << 1)
#define HBRDP_AUDIO_FLAG_VIRTUAL    (1u << 2)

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
  uint64_t buf_ptr;
  uint32_t buf_bytes;
  uint32_t min_bytes;
  uint32_t timeout_ms;
  uint32_t in_flags;
  uint32_t bytes_read;
  uint32_t sample_rate;
  uint16_t channels;
  uint16_t format;
  uint32_t out_flags;
  uint64_t seq;
  uint64_t timestamp_ns;
  uint64_t dropped_bytes;
};

#define HBRDP_IOC_AUDIO_GET_INFO _IOR(HBRDP_IOC_MAGIC, 24, struct hbrdp_audio_info)
#define HBRDP_IOC_AUDIO_START    _IO(HBRDP_IOC_MAGIC, 25)
#define HBRDP_IOC_AUDIO_STOP     _IO(HBRDP_IOC_MAGIC, 26)
#define HBRDP_IOC_AUDIO_READ     _IOWR(HBRDP_IOC_MAGIC, 27, struct hbrdp_audio_read)
/* --- End Audio Streaming (Contract A) ----------------------------------- */

#endif /* !HBRDP_HAVE_KERNEL_HEADER */

#ifndef HBRDP_MAX_EVENTS
#define HBRDP_MAX_EVENTS HBRDP_MAX_INPUT_EVENTS
#endif

#endif /* HBRDP_DEV_H */
