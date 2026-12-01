#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hbrdp.h"

struct vm_object {
  int refs;
  uint64_t size;
  uint64_t seals;
  int nr_frames;
  uint64_t *frames;
  uint8_t *backing;
};

struct virtio_input_event {
  uint16_t type;
  uint16_t code;
  uint32_t value;
};

#define EV_SYN 0x00
#define EV_KEY 0x01
#define EV_REL 0x02
#define EV_ABS 0x03

/* From src/kernel/hbrdp.c under -DHBRDP_HOST_TEST */
extern void hbrdp_host_bind_fd(int fd, void *priv);
extern void hbrdp_host_reset(void);
extern int hbrdp_host_slot_pins(int slot);

static uint32_t g_fake_fb[1920 * 1080];
static int g_poll_notifies = 0;

/* Mock virtio_input ring */
#define MOCK_RING_SZ 64
static struct virtio_input_event g_mock_ring[MOCK_RING_SZ];
static int g_mock_head = 0;
static int g_mock_tail = 0;
static int g_mock_reject_full = 0;

uint32_t *hbrdp_host_get_fb(void) { return g_fake_fb; }
void hbrdp_host_poll_notify(void) { __atomic_add_fetch(&g_poll_notifies, 1, __ATOMIC_RELAXED); }

int hbrdp_host_inject_events(const struct virtio_input_event *evs, int count) {
  if (!evs || count <= 0 || count > 32 || evs[count - 1].type != EV_SYN)
    return -EINVAL;
  int free_slots = (g_mock_tail - g_mock_head - 1 + MOCK_RING_SZ) % MOCK_RING_SZ;
  if (g_mock_reject_full || free_slots < count)
    return -EAGAIN;
  for (int i = 0; i < count; i++) {
    g_mock_ring[g_mock_head] = evs[i];
    g_mock_head = (g_mock_head + 1) % MOCK_RING_SZ;
  }
  return 0;
}

static void reset_all(void) {
  hbrdp_host_reset();
  memset(g_fake_fb, 0x22, sizeof(g_fake_fb));
  g_poll_notifies = 0;
  g_mock_head = g_mock_tail = 0;
  g_mock_reject_full = 0;
}

static void test_abi_contract(void) {
  assert(HBRDP_IOC_MAGIC == 0x48u);
  assert(sizeof(struct hbrdp_info) == 32);
  assert(sizeof(struct hbrdp_frame_req) == 80);
  assert(sizeof(struct hbrdp_input_event) == 8);
  assert(sizeof(struct hbrdp_input_batch) == 264);
  assert(sizeof(struct hbrdp_content_size) == 8);
  assert(HBRDP_PARKED < -4095);

  assert(HBRDP_IOC_GET_INFO == ((2u << 30) | (32u << 16) | (0x48u << 8) | 1u));
  assert(HBRDP_IOC_START_CAPTURE == ((0x48u << 8) | 2u));
  assert(HBRDP_IOC_STOP_CAPTURE == ((0x48u << 8) | 3u));
  assert(HBRDP_IOC_WAIT_FRAME == ((3u << 30) | (80u << 16) | (0x48u << 8) | 4u));
  assert(HBRDP_IOC_RELEASE_FRAME == ((1u << 30) | (4u << 16) | (0x48u << 8) | 5u));
  assert(HBRDP_IOC_INJECT_EVENTS == ((1u << 30) | (264u << 16) | (0x48u << 8) | 6u));
  assert(HBRDP_IOC_SET_CONTENT_SIZE == ((1u << 30) | (8u << 16) | (0x48u << 8) | 20u));
}

static void test_lifecycle_and_refcount(void) {
  reset_all();
  void *p1 = NULL, *p2 = NULL;
  assert(hbrdp_file_open(NULL, &p1) == 0);
  assert(hbrdp_file_open(NULL, &p2) == 0);
  hbrdp_host_bind_fd(0, p1);
  hbrdp_host_bind_fd(1, p2);

  assert(hbrdp_capture_active() == 0);
  assert(hbrdp_file_vm_object(p1) == NULL);

  struct hbrdp_info info;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_GET_INFO, (uint64_t)(uintptr_t)&info) == 0);
  assert(info.version == 1);
  assert(info.width == 1920);
  assert(info.height == 1080);
  assert(info.stride == 1920 * 4);
  assert(info.format == HBRDP_FMT_BGRA32);
  assert(info.num_slots == 3);
  assert(info.slot_size == 1920u * 1080u * 4u);
  assert(info.map_size == info.slot_size * 3u);

  struct hbrdp_frame_req req = {0};
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME, (uint64_t)(uintptr_t)&req) == -ENODEV);
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_STOP_CAPTURE, 0) == -EINVAL);

  /* First START_CAPTURE allocates ring and seeds desktop frame 1 */
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_START_CAPTURE, 0) == 0);
  assert(hbrdp_capture_active() == 1);
  struct vm_object *obj = hbrdp_file_vm_object(p1);
  assert(obj != NULL);
  assert((obj->seals & 0x0008u) != 0); /* VM_SEAL_WRITE */

  /* Second client increments refcount */
  assert(hbrdp_ioctl(NULL, 1, HBRDP_IOC_START_CAPTURE, 0) == 0);
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_STOP_CAPTURE, 0) == 0);
  assert(hbrdp_capture_active() == 1);

  /* Closing second client drops remaining refcount and frees ring */
  hbrdp_file_release(p2);
  hbrdp_host_bind_fd(1, NULL);
  assert(hbrdp_capture_active() == 0);
  assert(hbrdp_file_vm_object(p1) == NULL);

  hbrdp_file_release(p1);
  hbrdp_host_bind_fd(0, NULL);
}

static void test_triple_buffer_pinning_and_3d_swizzle(void) {
  reset_all();
  void *priv = NULL;
  assert(hbrdp_file_open(NULL, &priv) == 0);
  hbrdp_host_bind_fd(0, priv);

  g_fake_fb[0] = 0xFF010203u;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_START_CAPTURE, 0) == 0);
  struct vm_object *obj = hbrdp_file_vm_object(priv);
  assert(obj != NULL);

  int r = 0, w = 0, e = 0;
  hbrdp_poll_probe(priv, &r, &w, &e);
  assert(r == 1);

  struct hbrdp_frame_req req = {.last_seq = 0, .timeout_ms = 0};
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME, (uint64_t)(uintptr_t)&req) == 0);
  assert(req.seq == 1);
  assert(req.is_3d == 0);
  assert(req.width == 1920 && req.height == 1080 && req.stride == 1920 * 4);
  uint32_t pinned0 = req.slot_idx;
  assert(pinned0 < 3);
  assert(hbrdp_host_slot_pins((int)pinned0) == 1);

  hbrdp_poll_probe(priv, &r, &w, &e);
  assert(r == 0);
  req.last_seq = req.seq;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME, (uint64_t)(uintptr_t)&req) == -EAGAIN);
  /* Wait: WAIT_FRAME unpinned pinned0 when re-entered; re-seed and re-pin! */
  assert(hbrdp_host_slot_pins((int)pinned0) == 0);

  g_fake_fb[0] = 0xFF112233u;
  hbrdp_capture_fb_rects(g_fake_fb, 1920, 1080, 10, 20, 300, 200);
  req.last_seq = 1;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME, (uint64_t)(uintptr_t)&req) == 0);
  assert(req.seq == 2);
  assert(req.dirty_x == 10 && req.dirty_y == 20 && req.dirty_w == 300 && req.dirty_h == 200);
  pinned0 = req.slot_idx;
  assert(hbrdp_host_slot_pins((int)pinned0) == 1);

  uint32_t slot_sz = 1920u * 1080u * 4u;
  uint32_t *pinned_ptr = (uint32_t *)(obj->backing + (uint64_t)pinned0 * slot_sz);
  assert(pinned_ptr[0] == 0xFF112233u);

  /* Push 12 frames while pinned0 stays pinned: pinned0 MUST NEVER be overwritten */
  for (uint32_t f = 0; f < 12; f++) {
    int s3 = -1;
    uint32_t *p3 = hbrdp_begin_3d_slot(1280, 720, &s3);
    assert(p3 != NULL && s3 >= 0 && (uint32_t)s3 != pinned0);
    uint32_t rgba_px[4] = {0xAA102030u + f, 0xBB405060u, 0xCC708090u, 0xDDAABBCCu};
    hbrdp_write_3d_pixels(s3, 0, rgba_px, 4, 1); /* swap_rb = 1 */
    hbrdp_commit_3d_slot(s3, 1280, 720, 1000000ULL + f);
    assert(pinned_ptr[0] == 0xFF112233u);
  }

  hbrdp_poll_probe(priv, &r, &w, &e);
  assert(r == 1);

  req.last_seq = 2;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME, (uint64_t)(uintptr_t)&req) == 0);
  assert(req.seq == 14);
  assert(req.is_3d == 1);
  assert(req.width == 1280 && req.height == 720 && req.stride == 1280 * 4);
  assert(req.slot_idx != pinned0);
  assert(hbrdp_host_slot_pins((int)pinned0) == 0);
  assert(hbrdp_host_slot_pins((int)req.slot_idx) == 1);

  uint32_t *latest_ptr = (uint32_t *)(obj->backing + (uint64_t)req.slot_idx * slot_sz);
  /* 0xAA102030 + 11 = 0xAA10203B -> R/B swap -> 0xAA3B2010 */
  assert(latest_ptr[0] == 0xAA3B2010u);
  assert(latest_ptr[1] == 0xBB605040u);

  uint32_t rel = req.slot_idx;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_RELEASE_FRAME, (uint64_t)(uintptr_t)&rel) == 0);
  assert(hbrdp_host_slot_pins((int)rel) == 0);

  hbrdp_file_release(priv);
  hbrdp_host_bind_fd(0, NULL);
}

static void test_input_injection(void) {
  reset_all();
  void *priv = NULL;
  assert(hbrdp_file_open(NULL, &priv) == 0);
  hbrdp_host_bind_fd(0, priv);

  struct hbrdp_input_batch bad = {0};
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_INJECT_EVENTS, (uint64_t)(uintptr_t)&bad) == -EINVAL);
  bad.count = 33;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_INJECT_EVENTS, (uint64_t)(uintptr_t)&bad) == -EINVAL);
  bad.count = 1;
  bad.evs[0].type = EV_KEY;
  bad.evs[0].code = 30;
  bad.evs[0].value = 1;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_INJECT_EVENTS, (uint64_t)(uintptr_t)&bad) == -EINVAL);

  struct hbrdp_input_batch ok = {0};
  ok.count = 4;
  ok.evs[0] = (struct hbrdp_input_event){EV_REL, 0, -42};
  ok.evs[1] = (struct hbrdp_input_event){EV_REL, 8, -1};
  ok.evs[2] = (struct hbrdp_input_event){EV_KEY, 0x110, 1};
  ok.evs[3] = (struct hbrdp_input_event){EV_SYN, 0, 0};
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_INJECT_EVENTS, (uint64_t)(uintptr_t)&ok) == 0);
  assert((g_mock_head - g_mock_tail + MOCK_RING_SZ) % MOCK_RING_SZ == 4);
  assert(g_mock_ring[0].type == EV_REL && (int32_t)g_mock_ring[0].value == -42);
  assert(g_mock_ring[1].type == EV_REL && (int32_t)g_mock_ring[1].value == -1);
  assert(g_mock_ring[2].type == EV_KEY && g_mock_ring[2].code == 0x110 && g_mock_ring[2].value == 1);
  assert(g_mock_ring[3].type == EV_SYN);

  g_mock_reject_full = 1;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_INJECT_EVENTS, (uint64_t)(uintptr_t)&ok) == -EAGAIN);
  assert((g_mock_head - g_mock_tail + MOCK_RING_SZ) % MOCK_RING_SZ == 4);

  /* Verify ABS_X/ABS_Y scaling when latest frame is 1280x720 inside 1920x1080 */
  g_mock_reject_full = 0;
  g_mock_head = g_mock_tail = 0;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_START_CAPTURE, 0) == 0);
  int s3 = -1;
  assert(hbrdp_begin_3d_slot(1280, 720, &s3) != NULL);
  hbrdp_commit_3d_slot(s3, 1280, 720, 12345ULL);

  struct hbrdp_input_batch abs_b = {0};
  abs_b.count = 3;
  abs_b.evs[0] = (struct hbrdp_input_event){EV_ABS, 0, 16396}; /* center X of 1280 */
  abs_b.evs[1] = (struct hbrdp_input_event){EV_ABS, 1, 32767}; /* bottom Y of 720 */
  abs_b.evs[2] = (struct hbrdp_input_event){EV_SYN, 0, 0};
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_INJECT_EVENTS, (uint64_t)(uintptr_t)&abs_b) == 0);
  /* XHOBBY hbinput.c formula: (v * (1920 - 1) + 16383) / 32767 -> 640, 719 */
  uint32_t x_px = (g_mock_ring[0].value * 1919u + 16383u) / 32767u;
  uint32_t y_px = (g_mock_ring[1].value * 1079u + 16383u) / 32767u;
  assert(x_px == 640u);
  assert(y_px == 719u);

  hbrdp_file_release(priv);
  hbrdp_host_bind_fd(0, NULL);
}

struct stress_args {
  struct vm_object *obj;
  volatile int done;
};

static void *producer_thread(void *arg) {
  struct stress_args *st = (struct stress_args *)arg;
  uint32_t row[1280];
  for (uint32_t f = 1; f <= 150; f++) {
    int s = -1;
    uint32_t *base = hbrdp_begin_3d_slot(1280, 720, &s);
    if (s >= 0) {
      uint32_t magic = 0xA0000000u | f;
      if (base) {
        for (uint32_t y = 0; y < 720; y++) {
          base[(uint64_t)y * 1280u] = magic;
          base[(uint64_t)y * 1280u + 1279u] = magic ^ 0xFFFFu;
        }
      } else {
        for (uint32_t i = 0; i < 1280; i++) row[i] = magic;
        for (uint32_t y = 0; y < 720; y++)
          hbrdp_write_3d_pixels(s, (uint64_t)y * 1280u * 4u, row, 1280, 0);
      }
      hbrdp_commit_3d_slot(s, 1280, 720, (uint64_t)f * 1000000ULL);
    }
  }
  __atomic_store_n(&st->done, 1, __ATOMIC_RELEASE);
  return NULL;
}

static void test_mt_no_tear(void) {
  reset_all();
  void *priv = NULL;
  assert(hbrdp_file_open(NULL, &priv) == 0);
  hbrdp_host_bind_fd(0, priv);
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_START_CAPTURE, 0) == 0);
  struct vm_object *obj = hbrdp_file_vm_object(priv);
  assert(obj != NULL);

  struct stress_args st = {.obj = obj, .done = 0};
  pthread_t th;
  assert(pthread_create(&th, NULL, producer_thread, &st) == 0);

  uint64_t last_seq = 1;
  uint32_t slot_sz = 1920u * 1080u * 4u;
  int seen_frames = 0;
  int drained = 0;
  for (;;) {
    struct hbrdp_frame_req req = {.last_seq = last_seq, .timeout_ms = 0};
    int rc = hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME, (uint64_t)(uintptr_t)&req);
    if (rc == 0) {
      assert(req.seq > last_seq);
      last_seq = req.seq;
      seen_frames++;
      if (req.is_3d) {
        uint32_t *ptr = (uint32_t *)(obj->backing + (uint64_t)req.slot_idx * slot_sz);
        uint32_t first = ptr[0];
        uint32_t last = ptr[(uint64_t)719 * 1280u + 1279u];
        assert((first & 0xFFFF0000u) == 0xA0000000u);
        assert(last == (first ^ 0xFFFFu));
        for (uint32_t y = 0; y < 720; y++) {
          assert(ptr[(uint64_t)y * 1280u] == first);
        }
      }
      uint32_t rel = req.slot_idx;
      assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_RELEASE_FRAME, (uint64_t)(uintptr_t)&rel) == 0);
    } else if (__atomic_load_n(&st.done, __ATOMIC_ACQUIRE)) {
      if (drained)
        break;
      drained = 1;
    }
  }
  pthread_join(th, NULL);
  assert(seen_frames >= 1);

  hbrdp_file_release(priv);
  hbrdp_host_bind_fd(0, NULL);
}

static void test_content_size_resize(void) {
  reset_all();
  void *priv = NULL;
  assert(hbrdp_file_open(NULL, &priv) == 0);
  hbrdp_host_bind_fd(0, priv);

  uint32_t cw = 0, ch = 0;
  assert(hbrdp_get_content_size(&cw, &ch) == 0);

  /* Reject odd, too-small, or out-of-bounds sizes */
  struct hbrdp_content_size bad[] = {
    {63, 64}, {64, 62}, {1281, 720}, {1280, 721},
    {1922, 1080}, {1920, 1082}, {0, 720}, {1280, 0},
  };
  for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_SET_CONTENT_SIZE,
                       (uint64_t)(uintptr_t)&bad[i]) == -EINVAL);
  }
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_SET_CONTENT_SIZE, 0) == -EFAULT);

  /* Paint distinct marker pixels in row 0 and row 899 of 1920x1080 fb */
  g_fake_fb[0] = 0xFF102030u;
  g_fake_fb[1599] = 0xFF405060u;
  g_fake_fb[899u * 1920u + 1599u] = 0xFF708090u;

  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_START_CAPTURE, 0) == 0);
  struct hbrdp_frame_req req = {.last_seq = 0, .timeout_ms = 0};
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME, (uint64_t)(uintptr_t)&req) == 0);
  assert(req.seq == 1 && req.width == 1920 && req.height == 1080);

  /* Dynamically resize desktop capture crop to 1600x900 */
  struct hbrdp_content_size sz = {1600, 900};
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_SET_CONTENT_SIZE,
                     (uint64_t)(uintptr_t)&sz) == 0);
  assert(hbrdp_get_content_size(&cw, &ch) == 1 && cw == 1600 && ch == 900);

  /* Active capture immediately produces a new frame at 1600x900 */
  req.last_seq = 1;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME, (uint64_t)(uintptr_t)&req) == 0);
  assert(req.seq == 2 && req.width == 1600 && req.height == 900 && req.stride == 1600 * 4);
  struct vm_object *obj = hbrdp_file_vm_object(priv);
  uint32_t slot_sz = 1920u * 1080u * 4u;
  uint32_t *ptr = (uint32_t *)(obj->backing + (uint64_t)req.slot_idx * slot_sz);
  assert(ptr[0] == 0xFF102030u);
  assert(ptr[1599] == 0xFF405060u);
  assert(ptr[899u * 1600u + 1599u] == 0xFF708090u);

  /* EV_ABS scaling matches 1600x900 active crop inside 1920x1080 glass */
  g_mock_head = g_mock_tail = 0;
  struct hbrdp_input_batch abs_b = {0};
  abs_b.count = 3;
  abs_b.evs[0] = (struct hbrdp_input_event){EV_ABS, 0, 32767}; /* right edge of 1600 -> 1599 */
  abs_b.evs[1] = (struct hbrdp_input_event){EV_ABS, 1, 32767}; /* bottom edge of 900 -> 899 */
  abs_b.evs[2] = (struct hbrdp_input_event){EV_SYN, 0, 0};
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_INJECT_EVENTS, (uint64_t)(uintptr_t)&abs_b) == 0);
  uint32_t x_px = (g_mock_ring[0].value * 1919u + 16383u) / 32767u;
  uint32_t y_px = (g_mock_ring[1].value * 1079u + 16383u) / 32767u;
  assert(x_px == 1599u);
  assert(y_px == 899u);

  /* Reset to auto (0, 0) restores native 1920x1080 */
  struct hbrdp_content_size reset_sz = {0, 0};
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_SET_CONTENT_SIZE,
                     (uint64_t)(uintptr_t)&reset_sz) == 0);
  assert(hbrdp_get_content_size(&cw, &ch) == 0);
  req.last_seq = 2;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME, (uint64_t)(uintptr_t)&req) == 0);
  assert(req.seq == 3 && req.width == 1920 && req.height == 1080);

  /* Closing last fd also clears any content size override */
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_SET_CONTENT_SIZE,
                     (uint64_t)(uintptr_t)&sz) == 0);
  assert(hbrdp_get_content_size(&cw, &ch) == 1);
  hbrdp_file_release(priv);
  hbrdp_host_bind_fd(0, NULL);
  assert(hbrdp_get_content_size(&cw, &ch) == 0);
}

int main(void) {
  test_abi_contract();
  test_lifecycle_and_refcount();
  test_triple_buffer_pinning_and_3d_swizzle();
  test_input_injection();
  test_content_size_resize();
  test_mt_no_tear();
  printf("hbrdp_test_host: ALL PASSED\n");
  return 0;
}
