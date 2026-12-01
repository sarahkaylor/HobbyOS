/* src/host/hbrdp_audio_test.c — Host golden unit & integration tests for
 * /dev/hbrdp audio ring (hbrdp_audio.c) + ALSA tap & virtual HBRDP sink
 * (linux_snd.c + linux_snd_params.c).
 */
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "hbrdp.h"
#include "linux_snd.h"
#include "linux_snd_params.h"
#include "virtio_snd.h"

/* External host hooks in hbrdp.c / hbrdp_audio.c */
extern void hbrdp_host_bind_fd(int fd, void *priv);
extern void hbrdp_host_reset(void);

struct virtio_input_event {
  uint16_t type;
  uint16_t code;
  uint32_t value;
};

/* --- Mock Kernel Services for hbrdp.c + linux_snd.c --------------------- */
static uint32_t g_fake_fb[64];
static int g_poll_notifies = 0;
static uint64_t g_fake_clock_us = 0; /* 0 = use CLOCK_MONOTONIC */

uint32_t *hbrdp_host_get_fb(void) { return g_fake_fb; }
void hbrdp_host_poll_notify(void) { __atomic_add_fetch(&g_poll_notifies, 1, __ATOMIC_RELAXED); }
int hbrdp_host_inject_events(const struct virtio_input_event *evs, int count) {
  (void)evs;
  (void)count;
  return 0;
}

/* Kernel services referenced by linux_snd.c (LSND_HOST_TEST) */
typedef struct { int x; } spinlock_t;
spinlock_t proc_lock;
struct process { int pid; int state; };
static struct process g_host_proc = {1, 0};

struct process *current_process(void) { return &g_host_proc; }
int process_try_wake_locked(int pid) { (void)pid; return 1; }
void sched_wake_idle_cpu(void) {}
void poll_notify_obj(const void *obj) { (void)obj; hbrdp_host_poll_notify(); }
uint64_t timer_get_us(void) {
  uint64_t f = __atomic_load_n(&g_fake_clock_us, __ATOMIC_RELAXED);
  if (f) return f;
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000ULL + (uint64_t)t.tv_nsec / 1000ULL;
}
int vm_user_read(struct process *p, uint64_t va, void *dst, int len) {
  (void)p;
  if (!va) return -1;
  memcpy(dst, (const void *)(uintptr_t)va, (size_t)len);
  return 0;
}
int vm_kwrite(struct process *p, uint64_t va, const void *src, int len) {
  (void)p;
  if (!va) return -1;
  memcpy((void *)(uintptr_t)va, src, (size_t)len);
  return 0;
}
void uart_puts(const char *s) { (void)s; }
void away_audio_writer(int pid) { (void)pid; }
void away_dump_since(uint64_t from_ms) { (void)from_ms; }

/* Controllable mock virtio-sound device */
int virtio_snd_irq_vector = -1;
static int g_mock_vsnd_present = 0;
static int g_mock_vsnd_posted = 0;
static uint32_t g_mock_vsnd_bytes = 0;
static int g_mock_vsnd_slot_used[32];

int virtio_snd_init(void) { return g_mock_vsnd_present ? 0 : -1; }
int virtio_snd_present(void) { return g_mock_vsnd_present; }
int virtio_snd_caps(struct vsnd_stream_caps *out) {
  if (!g_mock_vsnd_present) return -ENODEV;
  memset(out, 0, sizeof(*out));
  out->stream_id = 0;
  out->formats = 1ULL << VSND_PCM_FMT_S16;
  out->rates = (1ULL << VSND_PCM_RATE_48000) | (1ULL << VSND_PCM_RATE_44100);
  out->ch_min = 1;
  out->ch_max = 2;
  out->n_streams = 1;
  return 0;
}
int virtio_snd_set_params(uint32_t b, uint32_t p, uint8_t c, uint8_t f, uint8_t r, uint32_t *st) {
  (void)b; (void)p; (void)c; (void)f; (void)r;
  if (st) *st = VSND_S_OK;
  return g_mock_vsnd_present ? 0 : -ENODEV;
}
int virtio_snd_pcm_cmd(uint32_t code, uint32_t *st) {
  (void)code;
  if (st) *st = VSND_S_OK;
  return g_mock_vsnd_present ? 0 : -ENODEV;
}
int virtio_snd_tx_post(uint64_t data_pa, uint32_t len) {
  (void)data_pa;
  if (!g_mock_vsnd_present) return -1;
  for (int i = 0; i < 32; i++) {
    if (!g_mock_vsnd_slot_used[i]) {
      g_mock_vsnd_slot_used[i] = 1;
      g_mock_vsnd_posted++;
      g_mock_vsnd_bytes += len;
      return i;
    }
  }
  return -1;
}
int virtio_snd_tx_reap(void (*cb)(int slot, uint32_t status, void *ctx), void *ctx) {
  if (!g_mock_vsnd_present) return 0;
  int n = 0;
  for (int i = 0; i < 32; i++) {
    if (g_mock_vsnd_slot_used[i]) {
      g_mock_vsnd_slot_used[i] = 0;
      n++;
      if (cb) cb(i, VSND_S_OK, ctx);
    }
  }
  return n;
}
int virtio_snd_tx_slots(void) { return 32; }
int virtio_snd_tx_inflight(void) { return 0; }
void virtio_snd_handle_irq(void) {}
void virtio_snd_stats(struct vsnd_stats *out) {
  if (out) memset(out, 0, sizeof(*out));
}

/* ALSA ioctl constants matching linux_snd.c */
#define PCM_HW_REFINE 0xC2604110u
#define PCM_HW_PARAMS 0xC2604111u
#define PCM_SW_PARAMS 0xC0884113u
#define PCM_STATUS    0x80984120u
#define PCM_PREPARE   0x00004140u
#define PCM_START     0x00004142u
#define PCM_DROP      0x00004143u
#define PCM_DRAIN     0x00004144u
#define PCM_PAUSE     0x40044145u
#define PCM_WRITEI    0x40184150u

static void reset_all(void) {
  hbrdp_host_reset();
  g_poll_notifies = 0;
  g_fake_clock_us = 0;
  g_mock_vsnd_present = 0;
  g_mock_vsnd_posted = 0;
  g_mock_vsnd_bytes = 0;
  memset(g_mock_vsnd_slot_used, 0, sizeof(g_mock_vsnd_slot_used));
}

static void test_contract_a_abi(void) {
  printf("[test] Contract A audio ABI layout & ioctl encodings...\n");
  assert(sizeof(struct hbrdp_audio_info) == 32);
  assert(sizeof(struct hbrdp_audio_read) == 64);
  assert(HBRDP_IOC_AUDIO_GET_INFO == ((2u << 30) | (32u << 16) | (0x48u << 8) | 24u));
  assert(HBRDP_IOC_AUDIO_START == ((0x48u << 8) | 25u));
  assert(HBRDP_IOC_AUDIO_STOP == ((0x48u << 8) | 26u));
  assert(HBRDP_IOC_AUDIO_READ == ((3u << 30) | (64u << 16) | (0x48u << 8) | 27u));
}

static void test_ring_lifecycle_wrap_overrun_fmt(void) {
  printf("[test] Audio ring lifecycle, wraparound, overrun, format change...\n");
  reset_all();
  void *p1 = NULL, *p2 = NULL;
  assert(hbrdp_file_open(NULL, &p1) == 0);
  assert(hbrdp_file_open(NULL, &p2) == 0);
  hbrdp_host_bind_fd(0, p1);
  hbrdp_host_bind_fd(1, p2);

  assert(hbrdp_audio_active() == 0);

  uint8_t dummy[1920];
  struct hbrdp_audio_read rd = {0};
  rd.buf_ptr = (uint64_t)(uintptr_t)dummy;
  rd.buf_bytes = sizeof(dummy);
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_READ, (uint64_t)(uintptr_t)&rd) == -ENODEV);
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_STOP, 0) == -EINVAL);

  /* Push while inactive must be a complete no-op */
  int16_t sample_chunk[480 * 2];
  for (int i = 0; i < 960; i++) sample_chunk[i] = (int16_t)(i - 480);
  hbrdp_audio_push_nowake(sample_chunk, sizeof(sample_chunk), 48000, 2,
                          HBRDP_AUDIO_FMT_S16LE, 1000000ULL, 0);

  /* Start client 0 */
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_START, 0) == 0);
  assert(hbrdp_audio_active() == 1);

  struct hbrdp_audio_info info;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_GET_INFO, (uint64_t)(uintptr_t)&info) == 0);
  assert(info.version == HBRDP_ABI_VERSION);
  assert(info.ring_bytes == HBRDP_AUDIO_RING_BYTES);
  assert(info.active_clients == 1);
  assert(info.total_frames == 0);

  /* Non-blocking read on empty ring -> -EAGAIN */
  rd.timeout_ms = 0;
  rd.min_bytes = 0;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_READ, (uint64_t)(uintptr_t)&rd) == -EAGAIN);

  /* Push & read > 400 KiB across the 256 KiB ring wraparound boundary */
  int16_t tx[480 * 2];
  int16_t rx[480 * 2];
  uint32_t total_pushed = 0;
  for (int iter = 0; iter < 220; iter++) {
    for (int i = 0; i < 960; i++)
      tx[i] = (int16_t)(((iter * 960 + i) * 13) & 0x7FFF);
    hbrdp_audio_push_nowake(tx, sizeof(tx), 48000, 2, HBRDP_AUDIO_FMT_S16LE,
                            (uint64_t)(iter + 1) * 10000000ULL, 1);
    total_pushed += (uint32_t)sizeof(tx);

    memset(&rd, 0, sizeof(rd));
    rd.buf_ptr = (uint64_t)(uintptr_t)rx;
    rd.buf_bytes = sizeof(rx);
    rd.min_bytes = sizeof(rx);
    rd.timeout_ms = 0;
    assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_READ, (uint64_t)(uintptr_t)&rd) == 0);
    assert(rd.bytes_read == sizeof(rx));
    assert(rd.sample_rate == 48000 && rd.channels == 2 && rd.format == HBRDP_AUDIO_FMT_S16LE);
    assert((rd.out_flags & HBRDP_AUDIO_FLAG_DISCONT) == 0);
    assert((rd.out_flags & HBRDP_AUDIO_FLAG_VIRTUAL) != 0);
    assert(rd.dropped_bytes == 0);
    assert(memcmp(tx, rx, sizeof(tx)) == 0);
  }
  assert(total_pushed > HBRDP_AUDIO_RING_BYTES + 100000u);

  /* Overrun test: push 300 KiB without reading -> DISCONT + exact dropped_bytes */
  uint32_t overrun_chunks = (HBRDP_AUDIO_RING_BYTES / sizeof(tx)) + 20u;
  for (uint32_t iter = 0; iter < overrun_chunks; iter++) {
    for (int i = 0; i < 960; i++) tx[i] = (int16_t)(0x2000 + (int)iter);
    hbrdp_audio_push_nowake(tx, sizeof(tx), 48000, 2, HBRDP_AUDIO_FMT_S16LE,
                            1000000000ULL + (uint64_t)iter * 10000000ULL, 0);
  }
  memset(&rd, 0, sizeof(rd));
  rd.buf_ptr = (uint64_t)(uintptr_t)rx;
  rd.buf_bytes = sizeof(rx);
  rd.min_bytes = 0;
  rd.timeout_ms = 0;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_READ, (uint64_t)(uintptr_t)&rd) == 0);
  assert((rd.out_flags & HBRDP_AUDIO_FLAG_DISCONT) != 0);
  assert(rd.dropped_bytes == (uint64_t)overrun_chunks * sizeof(tx) - HBRDP_AUDIO_RING_BYTES);

  /* Format change 48000 -> 44100 Hz sets FMT_CHANGE | DISCONT and discards old rate */
  for (int i = 0; i < 960; i++) tx[i] = (int16_t)(0x4410 + (i & 15));
  hbrdp_audio_push_nowake(tx, sizeof(tx), 44100, 2, HBRDP_AUDIO_FMT_S16LE,
                          5000000000ULL, 0);
  memset(&rd, 0, sizeof(rd));
  rd.buf_ptr = (uint64_t)(uintptr_t)rx;
  rd.buf_bytes = sizeof(rx);
  rd.min_bytes = 0;
  rd.timeout_ms = 0;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_READ, (uint64_t)(uintptr_t)&rd) == 0);
  assert(rd.sample_rate == 44100);
  assert((rd.out_flags & HBRDP_AUDIO_FLAG_FMT_CHANGE) != 0);
  assert((rd.out_flags & HBRDP_AUDIO_FLAG_DISCONT) != 0);
  assert(rd.bytes_read == sizeof(tx));
  assert(memcmp(tx, rx, sizeof(tx)) == 0);

  /* Multi-client refcount & release cleanup */
  assert(hbrdp_ioctl(NULL, 1, HBRDP_IOC_AUDIO_START, 0) == 0);
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_STOP, 0) == 0);
  assert(hbrdp_audio_active() == 1);
  hbrdp_file_release(p2);
  hbrdp_host_bind_fd(1, NULL);
  assert(hbrdp_audio_active() == 0);

  hbrdp_file_release(p1);
  hbrdp_host_bind_fd(0, NULL);
}

struct mt_args {
  int chunks;
};

static void *mt_audio_producer(void *arg) {
  struct mt_args *a = (struct mt_args *)arg;
  int16_t chunk[480 * 2];
  for (int c = 0; c < a->chunks; c++) {
    for (int i = 0; i < 960; i++) chunk[i] = (int16_t)((c * 31 + i) & 0x7FFF);
    hbrdp_audio_push_nowake(chunk, sizeof(chunk), 48000, 2, HBRDP_AUDIO_FMT_S16LE,
                            (uint64_t)(c + 1) * 10000000ULL, 0);
    hbrdp_audio_wake();
    usleep(1000);
  }
  return NULL;
}

static void test_mt_blocking_read(void) {
  printf("[test] Multithreaded blocking AUDIO_READ + tail flush...\n");
  reset_all();
  void *priv = NULL;
  assert(hbrdp_file_open(NULL, &priv) == 0);
  hbrdp_host_bind_fd(0, priv);
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_START, 0) == 0);

  struct mt_args ma = { .chunks = 25 };
  pthread_t th;
  assert(pthread_create(&th, NULL, mt_audio_producer, &ma) == 0);

  int16_t rx[960 * 2]; /* read 20 ms at a time (min_bytes = 3840) */
  uint32_t got_bytes = 0;
  uint32_t expected_bytes = (uint32_t)ma.chunks * 1920u;
  while (got_bytes < expected_bytes) {
    struct hbrdp_audio_read rd = {0};
    rd.buf_ptr = (uint64_t)(uintptr_t)rx;
    rd.buf_bytes = sizeof(rx);
    rd.min_bytes = sizeof(rx); /* 3840 B: last chunk (1920 B) must tail-flush on timeout! */
    rd.timeout_ms = 50;
    int rc = hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_READ, (uint64_t)(uintptr_t)&rd);
    assert(rc == 0);
    assert(rd.bytes_read > 0);
    got_bytes += rd.bytes_read;
  }
  pthread_join(th, NULL);
  assert(got_bytes == expected_bytes);

  hbrdp_file_release(priv);
  hbrdp_host_bind_fd(0, NULL);
}

static void setup_alsa_pcm(uint32_t period_fr, uint32_t periods) {
  struct lsnd_hw_params hp;
  memset(&hp, 0, sizeof(hp));
  for (int k = 0; k < 3; k++) memset(&hp.masks[k], 0xff, sizeof(hp.masks[k]));
  for (int k = 0; k < 12; k++) { hp.intervals[k].min = 0; hp.intervals[k].max = 0xFFFFFFFFu; }
  hp.rmask = 0xFFFFFFFFu;
  hp.info = 0xFFFFFFFFu;
  memset(&hp.masks[LSND_PARAM_ACCESS], 0, 32);
  hp.masks[LSND_PARAM_ACCESS].bits[0] = 1u << LSND_ACCESS_RW_INTERLEAVED;
  memset(&hp.masks[LSND_PARAM_FORMAT], 0, 32);
  hp.masks[LSND_PARAM_FORMAT].bits[0] = 1u << LSND_FORMAT_S16_LE;
  lsnd_iv(&hp, LSND_PARAM_CHANNELS)->min = lsnd_iv(&hp, LSND_PARAM_CHANNELS)->max = 2;
  lsnd_iv(&hp, LSND_PARAM_RATE)->min = lsnd_iv(&hp, LSND_PARAM_RATE)->max = 48000;
  lsnd_iv(&hp, LSND_PARAM_PERIOD_SIZE)->min = lsnd_iv(&hp, LSND_PARAM_PERIOD_SIZE)->max = period_fr;
  lsnd_iv(&hp, LSND_PARAM_PERIODS)->min = lsnd_iv(&hp, LSND_PARAM_PERIODS)->max = periods;
  assert(linux_snd_ioctl(&g_host_proc, LSND_MINOR_PCM_PLAY, 0, PCM_HW_PARAMS,
                         (uint64_t)(uintptr_t)&hp) == 0);
  assert(linux_snd_ioctl(&g_host_proc, LSND_MINOR_PCM_PLAY, 0, PCM_PREPARE, 0) == 0);
}

static void test_alsa_gate2_virtual_sink_and_hw_tap(void) {
  printf("[test] ALSA Gate-2 ENOENT, Virtual HBRDP Sink, and HW tap...\n");
  reset_all();
  g_fake_clock_us = 1000000ULL;

  /* 1. Gate 2: no virtio-sound AND no HBRDP audio -> ENOENT! */
  assert(linux_snd_present() == 0);
  assert(linux_snd_open(LSND_MINOR_CONTROL, 0) == -ENOENT);
  assert(linux_snd_open(LSND_MINOR_PCM_PLAY, 0) == -ENOENT);

  /* 2. Virtual HBRDP ALSA Sink: start HBRDP audio -> /dev/snd appears! */
  void *priv = NULL;
  assert(hbrdp_file_open(NULL, &priv) == 0);
  hbrdp_host_bind_fd(0, priv);
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_START, 0) == 0);
  assert(linux_snd_present() == 1);
  assert(linux_snd_open(LSND_MINOR_CONTROL, 0) == 0);
  assert(linux_snd_open(LSND_MINOR_PCM_PLAY, 0) == 0);
  setup_alsa_pcm(480, 4);

  /* Write 4 periods (40 ms) of 1000 Hz stereo S16LE sine wave */
  int16_t tone[480 * 2];
  for (int i = 0; i < 480; i++) {
    int16_t s = (int16_t)(16000.0 * sin(2.0 * 3.14159265358979323846 * 1000.0 * i / 48000.0));
    tone[2 * i] = s;
    tone[2 * i + 1] = s;
  }
  struct { int64_t result; void *buf; uint64_t frames; } xfer;
  for (int p = 0; p < 4; p++) {
    xfer.result = 0; xfer.buf = tone; xfer.frames = 480;
    assert(linux_snd_ioctl(&g_host_proc, LSND_MINOR_PCM_PLAY, 0, PCM_WRITEI,
                           (uint64_t)(uintptr_t)&xfer) == 0);
    assert(xfer.result == 480);
  }

  /* Verify non-blocking 5th write returns -EAGAIN (buffer full at t=0) */
  xfer.result = 0; xfer.buf = tone; xfer.frames = 480;
  assert(linux_snd_ioctl(&g_host_proc, LSND_MINOR_PCM_PLAY, 0x800u, PCM_WRITEI,
                         (uint64_t)(uintptr_t)&xfer) == -EAGAIN);

  /* Verify HBRDP audio ring captured exact bit-identical 4 periods (7680 B) */
  int16_t cap[4 * 480 * 2];
  struct hbrdp_audio_read rd = {0};
  rd.buf_ptr = (uint64_t)(uintptr_t)cap;
  rd.buf_bytes = sizeof(cap);
  rd.min_bytes = sizeof(cap);
  rd.timeout_ms = 0;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_READ, (uint64_t)(uintptr_t)&rd) == 0);
  assert(rd.bytes_read == sizeof(cap));
  assert(rd.sample_rate == 48000 && rd.channels == 2 && rd.format == HBRDP_AUDIO_FMT_S16LE);
  assert((rd.out_flags & HBRDP_AUDIO_FLAG_VIRTUAL) != 0);
  for (int p = 0; p < 4; p++)
    assert(memcmp(cap + p * 960, tone, sizeof(tone)) == 0);

  /* Advance fake wall clock by 10 ms -> 480 frames consumed -> 5th write fits! */
  g_fake_clock_us += 10000ULL;
  xfer.result = 0; xfer.buf = tone; xfer.frames = 480;
  assert(linux_snd_ioctl(&g_host_proc, LSND_MINOR_PCM_PLAY, 0x800u, PCM_WRITEI,
                         (uint64_t)(uintptr_t)&xfer) == 0);
  assert(xfer.result == 480);

  /* PAUSE freezes virtual hw_ptr even as clock advances 100 ms */
  assert(linux_snd_ioctl(&g_host_proc, LSND_MINOR_PCM_PLAY, 0, PCM_PAUSE, 1) == 0);
  g_fake_clock_us += 100000ULL;
  uint8_t st_buf[152];
  assert(linux_snd_ioctl(&g_host_proc, LSND_MINOR_PCM_PLAY, 0, PCM_STATUS,
                         (uint64_t)(uintptr_t)st_buf) == 0);
  int32_t state_val = 0;
  uint64_t hw_val = 0;
  memcpy(&state_val, st_buf, 4);
  memcpy(&hw_val, st_buf + 48, 8);
  assert(state_val == 6 /* ST_PAUSED */ && hw_val == 480);

  /* Unpause + advance 200 ms without writing -> XRUN */
  assert(linux_snd_ioctl(&g_host_proc, LSND_MINOR_PCM_PLAY, 0, PCM_PAUSE, 0) == 0);
  g_fake_clock_us += 200000ULL;
  assert(linux_snd_ioctl(&g_host_proc, LSND_MINOR_PCM_PLAY, 0, PCM_STATUS,
                         (uint64_t)(uintptr_t)st_buf) == 0);
  memcpy(&state_val, st_buf, 4);
  assert(state_val == 4 /* ST_XRUN */);

  linux_snd_release(LSND_MINOR_PCM_PLAY);
  linux_snd_release(LSND_MINOR_CONTROL);
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_STOP, 0) == 0);
  assert(linux_snd_present() == 0);

  /* 3. Hardware virtio-sound mode + HBRDP tap */
  g_mock_vsnd_present = 1;
  assert(linux_snd_present() == 1);
  assert(linux_snd_open(LSND_MINOR_PCM_PLAY, 0) == 0);
  setup_alsa_pcm(480, 4);
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_START, 0) == 0);

  xfer.result = 0; xfer.buf = tone; xfer.frames = 480;
  assert(linux_snd_ioctl(&g_host_proc, LSND_MINOR_PCM_PLAY, 0, PCM_WRITEI,
                         (uint64_t)(uintptr_t)&xfer) == 0);
  assert(g_mock_vsnd_posted == 1 && g_mock_vsnd_bytes == 1920u);

  memset(&rd, 0, sizeof(rd));
  rd.buf_ptr = (uint64_t)(uintptr_t)cap;
  rd.buf_bytes = 1920u;
  rd.min_bytes = 1920u;
  rd.timeout_ms = 0;
  assert(hbrdp_ioctl(NULL, 0, HBRDP_IOC_AUDIO_READ, (uint64_t)(uintptr_t)&rd) == 0);
  assert(rd.bytes_read == 1920u);
  assert((rd.out_flags & HBRDP_AUDIO_FLAG_VIRTUAL) == 0);
  assert(memcmp(cap, tone, 1920u) == 0);

  linux_snd_release(LSND_MINOR_PCM_PLAY);
  hbrdp_file_release(priv);
  hbrdp_host_bind_fd(0, NULL);
}

int main(void) {
  test_contract_a_abi();
  test_ring_lifecycle_wrap_overrun_fmt();
  test_mt_blocking_read();
  test_alsa_gate2_virtual_sink_and_hw_tap();
  printf("hbrdp_audio_test_host: ALL PASSED\n");
  return 0;
}
