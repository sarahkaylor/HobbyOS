#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
extern uint64_t hbrdp_host_last_copy_bytes(void);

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

/* --- Mock GPU ops for Zero-Copy BO lifecycle host tests ----------------- */
static uint64_t g_mock_last_export_id = 0;
static uint64_t g_mock_last_unref_id = 0;
static int g_mock_unref_count = 0;
static int g_mock_export_count = 0;

static int mock_gpu_export_fd(struct process *p, uint64_t bo_id,
                              int32_t *fd_out, uint32_t *size_out) {
  (void)p;
  g_mock_last_export_id = bo_id;
  g_mock_export_count++;
  *fd_out = 42;
  *size_out = 1280u * 720u * 4u;
  return 0;
}

static void mock_gpu_bo_unref(uint64_t bo_id) {
  g_mock_last_unref_id = bo_id;
  g_mock_unref_count++;
}

static uint32_t mock_gpu_get_caps(void) {
  return HBRDP_KCAP_ZC_BO | HBRDP_KCAP_GPU_CE_DMA | HBRDP_KCAP_NVENC_HW;
}

static uint32_t mock_gpu_get_caps_ce_only(void) {
  return HBRDP_KCAP_GPU_CE_DMA | HBRDP_KCAP_NVENC_HW;
}

static void test_contract_a_extensions(void) {
  assert(sizeof(struct hbrdp_rect) == 8);
  assert(sizeof(struct hbrdp_frame_ex) == 272);
  assert(sizeof(struct hbrdp_export_bo) == 16);
  assert(sizeof(struct hbrdp_release_bo) == 16);
  assert(sizeof(struct hbrdp_cap_caps) == 16);

  assert(HBRDP_IOC_WAIT_FRAME_EX == ((3u << 30) | (272u << 16) | (0x48u << 8) | 10u));
  assert(HBRDP_IOC_EXPORT_BO == ((3u << 30) | (16u << 16) | (0x48u << 8) | 11u));
  assert(HBRDP_IOC_GET_CAPS == ((2u << 30) | (16u << 16) | (0x48u << 8) | 12u));
  assert(HBRDP_IOC_RELEASE_BO == ((1u << 30) | (16u << 16) | (0x48u << 8) | 13u));
}

static void test_dirty_rect_tile_catchup_and_accumulation(void) {
  reset_all();
  void *priv = NULL;
  assert(hbrdp_file_open(NULL, &priv) == 0);
  hbrdp_host_bind_fd(0, priv);

  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_START_CAPTURE, 0) == 0);
  struct vm_object *obj = hbrdp_file_vm_object(priv);
  assert(obj != NULL);
  uint32_t slot_sz = 1920u * 1080u * 4u;

  /* Frame 1 (seed): WAIT_FRAME_EX returns full frame */
  struct hbrdp_frame_ex ex = {0};
  ex.last_seq = 0;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME_EX, (uint64_t)(uintptr_t)&ex) == 0);
  assert(ex.seq == 1);
  assert((ex.frame_flags & HBRDP_FFLAG_FULL_FRAME) != 0);
  assert(ex.tile_cols == 30 && ex.tile_rows == 17);

  /* Warm up all 3 ring slots with 2 small updates (slots 1 and 2 start cold -> full copy) */
  uint32_t rel = ex.slot_idx;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_RELEASE_FRAME, (uint64_t)(uintptr_t)&rel) == 0);

  struct hbrdp_rect warm = {64, 64, 32, 32};
  hbrdp_capture_fb_rects_batch(g_fake_fb, 1920, 1080, &warm, 1); /* slot 1 */
  hbrdp_capture_fb_rects_batch(g_fake_fb, 1920, 1080, &warm, 1); /* slot 2 */
  /* Consume accumulated frames before testing warm partial copy */
  ex.last_seq = 1;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME_EX, (uint64_t)(uintptr_t)&ex) == 0);
  assert(ex.seq == 3);
  rel = ex.slot_idx;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_RELEASE_FRAME, (uint64_t)(uintptr_t)&rel) == 0);

  /* Now all 3 slots are warm! Issue 2 disjoint small rects BEFORE client wakes up. */
  g_fake_fb[128 * 1920 + 128] = 0xFFCAFE01u;
  struct hbrdp_rect rA = {128, 128, 32, 32};
  hbrdp_capture_fb_rects_batch(g_fake_fb, 1920, 1080, &rA, 1);
  /* Warm slot copy must be <= 64*64*4 (16 KiB) + warmup tile (at most 2 tiles = 32 KiB << 8.3 MiB)! */
  assert(hbrdp_host_last_copy_bytes() <= 64u * 64u * 4u * 2u);

  g_fake_fb[512 * 1920 + 1024] = 0xFFBEEF02u;
  struct hbrdp_rect rB = {1024, 512, 48, 48};
  hbrdp_capture_fb_rects_batch(g_fake_fb, 1920, 1080, &rB, 1);
  /* Second warm slot catches up both rA and rB (at most 3 tiles = 48 KiB << 8.3 MiB)! */
  assert(hbrdp_host_last_copy_bytes() <= 64u * 64u * 4u * 3u);

  /* Client wakes up: MUST receive BOTH rA and rB accumulated without losing rA! */
  memset(&ex, 0, sizeof(ex));
  ex.last_seq = 3;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME_EX, (uint64_t)(uintptr_t)&ex) == 0);
  assert(ex.seq == 5);
  assert((ex.frame_flags & HBRDP_FFLAG_FULL_FRAME) == 0);
  assert(ex.rect_count == 2);
  /* Verify both dirty pixels are coherent in the pinned slot! */
  uint32_t *slot_ptr = (uint32_t *)(obj->backing + (uint64_t)ex.slot_idx * slot_sz);
  assert(slot_ptr[128 * 1920 + 128] == 0xFFCAFE01u);
  assert(slot_ptr[512 * 1920 + 1024] == 0xFFBEEF02u);

  /* FORCE_CUR returns same seq immediately as full frame */
  memset(&ex, 0, sizeof(ex));
  ex.last_seq = 5;
  ex.wait_flags = HBRDP_WAIT_F_FORCE_CUR;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME_EX, (uint64_t)(uintptr_t)&ex) == 0);
  assert(ex.seq == 5);
  assert((ex.frame_flags & HBRDP_FFLAG_FULL_FRAME) != 0);
  rel = ex.slot_idx;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_RELEASE_FRAME, (uint64_t)(uintptr_t)&rel) == 0);

  /* Transitive rect coalescing: A=(100,100,32,32) and B=(160,100,32,32) are disjoint,
   * then C=(132,100,28,32) bridges A and B -> must merge down to 1 single rect! */
  struct hbrdp_rect bridge[3] = {
    {100, 100, 32, 32},
    {160, 100, 32, 32},
    {132, 100, 28, 32},
  };
  hbrdp_capture_fb_rects_batch(g_fake_fb, 1920, 1080, bridge, 3);
  memset(&ex, 0, sizeof(ex));
  ex.last_seq = 5;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME_EX, (uint64_t)(uintptr_t)&ex) == 0);
  assert(ex.seq == 6);
  assert((ex.frame_flags & HBRDP_FFLAG_FULL_FRAME) == 0);
  assert(ex.rect_count == 1);
  assert(ex.rects[0].x == 100 && ex.rects[0].y == 100 &&
         ex.rects[0].w == 92 && ex.rects[0].h == 32);
  rel = ex.slot_idx;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_RELEASE_FRAME, (uint64_t)(uintptr_t)&rel) == 0);

  /* >16 disjoint small rects must NOT explode to full-frame copy or FULL_FRAME flag;
   * kernel copies only dirty 64x64 tiles and returns rect_count==0 + exact tile_mask! */
  struct hbrdp_rect many[20];
  for (uint32_t i = 0; i < 20; i++) {
    uint32_t col = (i % 10u) * 192u;
    uint32_t row = (i / 10u) * 256u;
    many[i].x = (uint16_t)col;
    many[i].y = (uint16_t)row;
    many[i].w = 32;
    many[i].h = 32;
    g_fake_fb[row * 1920u + col] = 0xFF770000u + i;
  }
  hbrdp_capture_fb_rects_batch(g_fake_fb, 1920, 1080, many, 20);
  /* Copy bytes must be tiny (<= ~25 tiles = 400 KiB), NOT 8.3 MiB full frame! */
  assert(hbrdp_host_last_copy_bytes() < 64u * 64u * 4u * 32u);
  memset(&ex, 0, sizeof(ex));
  ex.last_seq = 6;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME_EX, (uint64_t)(uintptr_t)&ex) == 0);
  assert(ex.seq == 7);
  assert((ex.frame_flags & HBRDP_FFLAG_FULL_FRAME) == 0);
  assert(ex.rect_count == 0);
  uint32_t set_tiles = 0;
  for (uint32_t w_i = 0; w_i < HBRDP_TILE_WORDS; w_i++)
    set_tiles += (uint32_t)__builtin_popcountll(ex.tile_mask[w_i]);
  assert(set_tiles == 20u);
  uint32_t *slot_many = (uint32_t *)(obj->backing + (uint64_t)ex.slot_idx * slot_sz);
  for (uint32_t i = 0; i < 20; i++) {
    uint32_t col = (i % 10u) * 192u;
    uint32_t row = (i / 10u) * 256u;
    assert(slot_many[row * 1920u + col] == 0xFF770000u + i);
  }

  hbrdp_file_release(priv);
  hbrdp_host_bind_fd(0, NULL);
}

static void test_zero_copy_bo_lifecycle(void) {
  reset_all();
  g_mock_last_export_id = 0;
  g_mock_last_unref_id = 0;
  g_mock_unref_count = 0;
  g_mock_export_count = 0;

  struct hbrdp_gpu_ops ops = {
    .bo_export_fd = mock_gpu_export_fd,
    .bo_unref = mock_gpu_bo_unref,
    .get_caps = mock_gpu_get_caps,
  };
  hbrdp_register_gpu_ops(&ops);

  void *priv = NULL;
  assert(hbrdp_file_open(NULL, &priv) == 0);
  hbrdp_host_bind_fd(0, priv);

  /* GET_CAPS advertises dirty rects + GPU ZC + CE + NVENC probe */
  struct hbrdp_cap_caps caps = {0};
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_GET_CAPS, (uint64_t)(uintptr_t)&caps) == 0);
  assert((caps.caps & HBRDP_KCAP_DIRTY_RECTS) != 0);
  assert((caps.caps & HBRDP_KCAP_ZC_BO) != 0);
  assert((caps.caps & HBRDP_KCAP_GPU_CE_DMA) != 0);
  assert((caps.caps & HBRDP_KCAP_NVENC_HW) != 0);
  assert(caps.tile_size == 64u && caps.max_rects == 16u);

  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_START_CAPTURE, 0) == 0);

  /* First WAIT_FRAME_EX(ALLOW_ZC) consumes seed frame and enables ZC capture */
  struct hbrdp_frame_ex ex = {0};
  ex.wait_flags = HBRDP_WAIT_F_ALLOW_ZC;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME_EX, (uint64_t)(uintptr_t)&ex) == 0);
  assert(hbrdp_zc_capture_active() == 1);
  assert(hbrdp_prefer_ce_active() == 0);

  /* Publish zero-copy RGBA BO #1 */
  uint64_t bo1 = (1ULL << 32) | 7ULL;
  assert(hbrdp_publish_zc_bo(bo1, 0, 1280u * 720u * 4u, 1280, 720, 1280 * 4, 1, 99999ULL) == 0);
  assert(hbrdp_bo_is_pinned(bo1) == 0); /* not yet pinned by client */

  memset(&ex, 0, sizeof(ex));
  ex.last_seq = 1;
  ex.wait_flags = HBRDP_WAIT_F_ALLOW_ZC;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME_EX, (uint64_t)(uintptr_t)&ex) == 0);
  assert(ex.seq == 2 && ex.is_3d == 1);
  assert((ex.frame_flags & HBRDP_FFLAG_ZERO_COPY_BO) != 0);
  assert((ex.frame_flags & HBRDP_FFLAG_RGBA_ORDER) != 0);
  assert(ex.zc_bo_id == bo1);
  assert(hbrdp_bo_is_pinned(bo1) == 1);

  /* EXPORT_BO succeeds for active bo1 and rejects unknown bo */
  struct hbrdp_export_bo eb = { .bo_id = bo1, .fd = -1, .size = 0 };
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_EXPORT_BO, (uint64_t)(uintptr_t)&eb) == 0);
  assert(eb.fd == 42 && eb.size == 1280u * 720u * 4u && g_mock_export_count == 1);

  struct hbrdp_export_bo eb_bad = { .bo_id = (9ULL << 32) | 99ULL, .fd = -1, .size = 0 };
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_EXPORT_BO, (uint64_t)(uintptr_t)&eb_bad) == -ENOENT);

  /* Publish BO #2 while client still pins BO #1: bo1 must stay alive until RELEASE_BO */
  uint64_t bo2 = (2ULL << 32) | 8ULL;
  assert(hbrdp_publish_zc_bo(bo2, 0, 1280u * 720u * 4u, 1280, 720, 1280 * 4, 0, 100000ULL) == 0);
  assert(g_mock_unref_count == 0);

  struct hbrdp_release_bo rb = { .bo_id = bo1, .reserved = 0 };
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_RELEASE_BO, (uint64_t)(uintptr_t)&rb) == 0);
  assert(hbrdp_bo_is_pinned(bo1) == 0);
  assert(g_mock_unref_count == 1 && g_mock_last_unref_id == bo1);

  /* PREFER_CE switches mode cleanly */
  memset(&ex, 0, sizeof(ex));
  ex.last_seq = 3;
  ex.wait_flags = HBRDP_WAIT_F_PREFER_CE;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME_EX, (uint64_t)(uintptr_t)&ex) == -EAGAIN);
  assert(hbrdp_prefer_ce_active() == 1);
  assert(hbrdp_zc_capture_active() == 0);

  /* Releasing client drops bo2 ref cleanly with zero leaks */
  hbrdp_file_release(priv);
  hbrdp_host_bind_fd(0, NULL);
  assert(g_mock_unref_count == 2 && g_mock_last_unref_id == bo2);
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

  /* Active capture immediately produces a full frame at 1600x900 (stale tiles invalidated) */
  struct hbrdp_frame_ex ex = {0};
  ex.last_seq = 1;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME_EX, (uint64_t)(uintptr_t)&ex) == 0);
  assert(ex.seq == 2 && ex.width == 1600 && ex.height == 900 && ex.stride == 1600 * 4);
  assert((ex.frame_flags & HBRDP_FFLAG_FULL_FRAME) != 0);
  struct vm_object *obj = hbrdp_file_vm_object(priv);
  uint32_t slot_sz = 1920u * 1080u * 4u;
  uint32_t *ptr = (uint32_t *)(obj->backing + (uint64_t)ex.slot_idx * slot_sz);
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

/*
 * Rapid-motion vertical-bar tearing regression test (Root Cause A):
 * Simulates a 3-image Vulkan swapchain recycling BOs immediately on present
 * return (Mesa wsi_queue_push) while hbrdpd scans frames top-to-bottom via
 * HBRDP_IOC_WAIT_FRAME_EX(ALLOW_ZC).
 *
 * Pre-fix: hbrdp.c enabled zc_active even when the GPU did not advertise
 * HBRDP_KCAP_ZC_BO, allowing live recycled swapchain BOs to be published via
 * hbrdp_publish_zc_bo() and overwritten mid-scan -> horizontal tearing.
 * Post-fix: zc_active stays disabled without HBRDP_KCAP_ZC_BO and frames are
 * synchronously snapshotted into unpinned triple-buffered ring slots ->
 * 0 torn frames across >=120 captured rapid-motion frames.
 */
#define TEAR_W 640u
#define TEAR_H 360u
#define TEAR_BAR_W 16u
#define TEAR_SWAP_N 3u
#define TEAR_TARGET_CAPTURED 140u

struct swap_tear_ctx {
  uint32_t *swap_bo[TEAR_SWAP_N];
  uint64_t  swap_id[TEAR_SWAP_N];
  volatile int stop;
  volatile uint32_t produced;
};

static inline uint32_t tear_tag_pixel(uint32_t frame_id, uint32_t bar_x) {
  return 0xFF000000u | ((frame_id & 0xFFFu) << 12) | (bar_x & 0xFFFu);
}

static inline uint32_t tear_bar_pixel(uint32_t frame_id) {
  return 0xFFF00000u | (frame_id & 0xFFFFFu);
}

static void *swap_tear_producer(void *arg) {
  struct swap_tear_ctx *ctx = (struct swap_tear_ctx *)arg;
  uint32_t frame = 1;
  while (!__atomic_load_n(&ctx->stop, __ATOMIC_ACQUIRE) && frame <= 100000u) {
    uint32_t idx = frame % TEAR_SWAP_N;
    uint32_t *bo = ctx->swap_bo[idx];
    uint64_t bo_id = ctx->swap_id[idx];
    uint32_t bar_x = 1u + ((frame * 7u) % (TEAR_W - TEAR_BAR_W - 2u));
    uint32_t bg_px = tear_tag_pixel(frame, bar_x);
    uint32_t bar_px = tear_bar_pixel(frame);

    /* Render complete rapid-motion frame into recycled swapchain BO. */
    for (uint32_t y = 0; y < TEAR_H; y++) {
      uint32_t *row = bo + (size_t)y * TEAR_W;
      for (uint32_t x = 0; x < TEAR_W; x++)
        row[x] = (x >= bar_x && x < bar_x + TEAR_BAR_W) ? bar_px : bg_px;
    }

    int zc = hbrdp_zc_capture_active();
    int pref_ce = hbrdp_prefer_ce_active();
    int pinned = hbrdp_bo_is_pinned(bo_id);
    if (zc && !pref_ce && !pinned) {
      /* Unsafe Tier 1 live-BO zero-copy path (triggers tearing on recycle). */
      (void)hbrdp_publish_zc_bo(bo_id, 0, TEAR_W * TEAR_H * 4u,
                                TEAR_W, TEAR_H, TEAR_W * 4u, 0,
                                (uint64_t)frame * 16666667ULL);
    } else {
      /* Tear-free Tier 2/3 synchronous snapshot into unpinned ring slot. */
      int slot = -1;
      uint32_t *dst = hbrdp_begin_3d_slot(TEAR_W, TEAR_H, &slot);
      if (slot >= 0) {
        if (dst) {
          memcpy(dst, bo, (size_t)TEAR_W * TEAR_H * 4u);
        } else {
          hbrdp_write_3d_pixels(slot, 0, bo, TEAR_W * TEAR_H, 0);
        }
        hbrdp_commit_3d_slot_ex(slot, TEAR_W, TEAR_H,
                                (uint64_t)frame * 16666667ULL,
                                HBRDP_FFLAG_GPU_CE_DMA);
      }
    }
    __atomic_store_n(&ctx->produced, frame, __ATOMIC_RELEASE);
    frame++;
  }
  return NULL;
}

static void test_3d_swapchain_rapid_motion_no_tearing(void) {
  reset_all();
  struct hbrdp_gpu_ops ops = {
    .bo_export_fd = mock_gpu_export_fd,
    .bo_unref = mock_gpu_bo_unref,
    .get_caps = mock_gpu_get_caps_ce_only,
  };
  hbrdp_register_gpu_ops(&ops);

  void *priv = NULL;
  assert(hbrdp_file_open(NULL, &priv) == 0);
  hbrdp_host_bind_fd(0, priv);
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_START_CAPTURE, 0) == 0);
  struct vm_object *obj = hbrdp_file_vm_object(priv);
  assert(obj != NULL);

  /* Seed WAIT_FRAME_EX with default hbrdpd flags (ALLOW_ZC). */
  struct hbrdp_frame_ex ex = {0};
  ex.wait_flags = HBRDP_WAIT_F_ALLOW_ZC;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME_EX, (uint64_t)(uintptr_t)&ex) == 0);
  uint64_t last_seq = ex.seq;
  uint32_t rel = ex.slot_idx;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_RELEASE_FRAME, (uint64_t)(uintptr_t)&rel) == 0);

  struct swap_tear_ctx ctx;
  memset(&ctx, 0, sizeof(ctx));
  for (uint32_t i = 0; i < TEAR_SWAP_N; i++) {
    ctx.swap_bo[i] = (uint32_t *)calloc((size_t)TEAR_W * TEAR_H, sizeof(uint32_t));
    assert(ctx.swap_bo[i] != NULL);
    ctx.swap_id[i] = ((uint64_t)(i + 1u) << 32) | (uint64_t)(i + 10u);
  }

  pthread_t prod;
  assert(pthread_create(&prod, NULL, swap_tear_producer, &ctx) == 0);

  uint32_t slot_sz = 1920u * 1080u * 4u;
  uint32_t captured = 0;
  uint32_t torn = 0;
  uint32_t zc_seen = 0;

  while (captured < TEAR_TARGET_CAPTURED) {
    memset(&ex, 0, sizeof(ex));
    ex.last_seq = last_seq;
    ex.wait_flags = HBRDP_WAIT_F_ALLOW_ZC;
    int rc = hbrdp_ioctl(NULL, 0, HBRDP_IOC_WAIT_FRAME_EX, (uint64_t)(uintptr_t)&ex);
    if (rc != 0) {
      if (__atomic_load_n(&ctx.produced, __ATOMIC_ACQUIRE) >= 100000u)
        break;
      continue;
    }
    assert(ex.seq > last_seq);
    last_seq = ex.seq;

    const uint32_t *fb = NULL;
    if (ex.frame_flags & HBRDP_FFLAG_ZERO_COPY_BO) {
      zc_seen++;
      for (uint32_t i = 0; i < TEAR_SWAP_N; i++) {
        if (ctx.swap_id[i] == ex.zc_bo_id) {
          fb = ctx.swap_bo[i];
          break;
        }
      }
      assert(fb != NULL);
    } else {
      fb = (const uint32_t *)(obj->backing + (uint64_t)ex.slot_idx * slot_sz);
    }

    if (ex.is_3d) {
      captured++;
      /* Top-to-bottom scan (simulating hbrdp_enc_load_dirty BGRA->I420 CSC):
       * every row must match the exact same frame_id and vertical bar_x! */
      uint32_t row0_tag = fb[0];
      uint32_t exp_frame = (row0_tag >> 12) & 0xFFFu;
      uint32_t exp_bar_x = row0_tag & 0xFFFu;
      uint32_t exp_bar_px = tear_bar_pixel(exp_frame);
      if ((row0_tag & 0xFF000000u) != 0xFF000000u ||
          exp_bar_x + TEAR_BAR_W > TEAR_W) {
        torn++;
      } else {
        int frame_torn = 0;
        for (uint32_t y = 0; y < TEAR_H; y++) {
          if (y == TEAR_H / 2u)
            usleep(300); /* realistic mid-frame BGRA->I420 / MJPEG scan window */
          const uint32_t *row = fb + (size_t)y * TEAR_W;
          if (row[0] != row0_tag || row[exp_bar_x] != exp_bar_px ||
              row[exp_bar_x + TEAR_BAR_W - 1u] != exp_bar_px) {
            frame_torn = 1;
            break;
          }
        }
        if (frame_torn)
          torn++;
      }
    }

    if (ex.frame_flags & HBRDP_FFLAG_ZERO_COPY_BO) {
      struct hbrdp_release_bo rb = { .bo_id = ex.zc_bo_id, .reserved = 0 };
      assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_RELEASE_BO, (uint64_t)(uintptr_t)&rb) == 0);
    } else {
      rel = ex.slot_idx;
      assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_RELEASE_FRAME, (uint64_t)(uintptr_t)&rel) == 0);
    }
  }

  __atomic_store_n(&ctx.stop, 1, __ATOMIC_RELEASE);
  pthread_join(prod, NULL);

  for (uint32_t i = 0; i < TEAR_SWAP_N; i++)
    free(ctx.swap_bo[i]);
  hbrdp_file_release(priv);
  hbrdp_host_bind_fd(0, NULL);

  printf("test_3d_swapchain_rapid_motion_no_tearing: captured=%u torn=%u zc_seen=%u\n",
         captured, torn, zc_seen);
  assert(captured >= 120u);
  assert(torn == 0u);
  assert(zc_seen == 0u);
}

int main(void) {
  test_abi_contract();
  test_contract_a_extensions();
  test_lifecycle_and_refcount();
  test_triple_buffer_pinning_and_3d_swizzle();
  test_dirty_rect_tile_catchup_and_accumulation();
  test_zero_copy_bo_lifecycle();
  test_input_injection();
  test_content_size_resize();
  test_mt_no_tear();
  test_3d_swapchain_rapid_motion_no_tearing();
  printf("hbrdp_test_host: ALL PASSED\n");
  return 0;
}
