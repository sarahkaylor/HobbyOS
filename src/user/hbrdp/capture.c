/* src/user/hbrdp/capture.c — /dev/hbrdp driver client + --mock-capture. */
#define _GNU_SOURCE
#include "capture.h"
#include "hbrdp_dev.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#ifndef EV_SYN
#define EV_SYN 0x00
#define EV_KEY 0x01
#define EV_REL 0x02
#define EV_ABS 0x03
#endif
#ifndef SYN_REPORT
#define SYN_REPORT 0
#endif
#ifndef REL_X
#define REL_X 0x00
#define REL_Y 0x01
#define REL_WHEEL 0x08
#endif
#ifndef ABS_X
#define ABS_X 0x00
#define ABS_Y 0x01
#endif
#ifndef BTN_LEFT
#define BTN_LEFT   0x110
#define BTN_RIGHT  0x111
#define BTN_MIDDLE 0x112
#define BTN_SIDE   0x113
#define BTN_EXTRA  0x114
#endif

#define ZC_BO_CACHE_SIZE 8

struct zc_bo_cache_entry {
  uint64_t bo_id;
  int      fd;
  uint8_t *map;
  uint32_t size;
  uint64_t lru;
};

struct hbrdp_cap_ctx {
  struct hbrdp_cap_cfg cfg;
  int                  fd;
  struct hbrdp_info    info;
  uint32_t             kcaps;
  int                  has_wait_ex;
  uint8_t             *map_base;
  int                  started;

  /* Zero-copy PRIME BO mmap LRU cache */
  struct zc_bo_cache_entry zc_cache[ZC_BO_CACHE_SIZE];
  uint64_t                 zc_lru_clock;

  /* Mock mode state */
  uint8_t             *mock_fb;
  uint32_t             mock_max_w;
  uint32_t             mock_max_h;
  uint32_t             mock_stride;
  uint64_t             mock_seq;
  uint64_t             mock_next_ns;
  uint32_t             prev_box_x;
  uint32_t             prev_box_y;

  pthread_mutex_t      dim_mu;
  uint32_t             cur_w;
  uint32_t             cur_h;
  uint32_t             pending_mock_w;
  uint32_t             pending_mock_h;
  int                  mock_bg_dirty;

  pthread_mutex_t      input_mu;
  uint64_t             input_events;
};

static void zc_cache_init(struct hbrdp_cap_ctx *ctx) {
  for (int i = 0; i < ZC_BO_CACHE_SIZE; i++) {
    ctx->zc_cache[i].bo_id = 0;
    ctx->zc_cache[i].fd = -1;
    ctx->zc_cache[i].map = NULL;
    ctx->zc_cache[i].size = 0;
    ctx->zc_cache[i].lru = 0;
  }
}

static void zc_cache_flush(struct hbrdp_cap_ctx *ctx) {
  for (int i = 0; i < ZC_BO_CACHE_SIZE; i++) {
    /* Always munmap BEFORE closing prime_fd so kernel BO backing stays pinned. */
    if (ctx->zc_cache[i].map) {
      munmap(ctx->zc_cache[i].map, ctx->zc_cache[i].size);
      ctx->zc_cache[i].map = NULL;
    }
    if (ctx->zc_cache[i].fd >= 0) {
      close(ctx->zc_cache[i].fd);
      ctx->zc_cache[i].fd = -1;
    }
    ctx->zc_cache[i].bo_id = 0;
    ctx->zc_cache[i].size = 0;
    ctx->zc_cache[i].lru = 0;
  }
}

static uint8_t *zc_cache_get(struct hbrdp_cap_ctx *ctx, uint64_t bo_id,
                             uint32_t *size_out) {
  if (!ctx || bo_id == 0 || ctx->fd < 0) return NULL;
  int victim = 0;
  uint64_t oldest = UINT64_MAX;
  for (int i = 0; i < ZC_BO_CACHE_SIZE; i++) {
    if (ctx->zc_cache[i].bo_id == bo_id && ctx->zc_cache[i].map != NULL) {
      ctx->zc_cache[i].lru = ++ctx->zc_lru_clock;
      if (size_out) *size_out = ctx->zc_cache[i].size;
      return ctx->zc_cache[i].map;
    }
    if (ctx->zc_cache[i].bo_id == 0) {
      victim = i;
      oldest = 0;
    } else if (ctx->zc_cache[i].lru < oldest) {
      oldest = ctx->zc_cache[i].lru;
      victim = i;
    }
  }

  struct hbrdp_export_bo eb;
  memset(&eb, 0, sizeof(eb));
  eb.bo_id = bo_id;
  eb.fd = -1;
  if (ioctl(ctx->fd, HBRDP_IOC_EXPORT_BO, &eb) != 0 || eb.fd < 0 || eb.size == 0)
    return NULL;

  void *m = mmap(NULL, eb.size, PROT_READ, MAP_SHARED, eb.fd, 0);
  if (m == MAP_FAILED) {
    close(eb.fd);
    return NULL;
  }

  /* Evict victim only after the new mapping succeeded. */
  if (ctx->zc_cache[victim].map) {
    munmap(ctx->zc_cache[victim].map, ctx->zc_cache[victim].size);
    ctx->zc_cache[victim].map = NULL;
  }
  if (ctx->zc_cache[victim].fd >= 0) {
    close(ctx->zc_cache[victim].fd);
    ctx->zc_cache[victim].fd = -1;
  }

  ctx->zc_cache[victim].bo_id = bo_id;
  ctx->zc_cache[victim].fd = eb.fd;
  ctx->zc_cache[victim].map = (uint8_t *)m;
  ctx->zc_cache[victim].size = eb.size;
  ctx->zc_cache[victim].lru = ++ctx->zc_lru_clock;
  if (size_out) *size_out = eb.size;
  return ctx->zc_cache[victim].map;
}

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void draw_mock_bg(uint8_t *fb, uint32_t w, uint32_t h, uint32_t stride) {
  for (uint32_t y = 0; y < h; y++) {
    uint32_t *row = (uint32_t *)(fb + (size_t)y * stride);
    uint8_t g = (uint8_t)((y * 180u) / h + 20u);
    for (uint32_t x = 0; x < w; x++) {
      uint8_t b = (uint8_t)((x * 200u) / w + 30u);
      uint8_t r = (uint8_t)(((x ^ y) & 0xff) / 3u + 16u);
      row[x] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    }
  }
}

static void fill_rect_bgra(uint8_t *fb, uint32_t stride, uint32_t x0, uint32_t y0,
                           uint32_t rw, uint32_t rh, uint32_t color) {
  for (uint32_t dy = 0; dy < rh; dy++) {
    uint32_t *row = (uint32_t *)(fb + (size_t)(y0 + dy) * stride) + x0;
    for (uint32_t dx = 0; dx < rw; dx++)
      row[dx] = color;
  }
}

static void restore_bg_rect(uint8_t *fb, uint32_t w, uint32_t h, uint32_t stride,
                            uint32_t x0, uint32_t y0, uint32_t rw, uint32_t rh) {
  for (uint32_t dy = 0; dy < rh; dy++) {
    uint32_t y = y0 + dy;
    if (y >= h) break;
    uint32_t *row = (uint32_t *)(fb + (size_t)y * stride);
    uint8_t g = (uint8_t)((y * 180u) / h + 20u);
    for (uint32_t dx = 0; dx < rw; dx++) {
      uint32_t x = x0 + dx;
      if (x >= w) break;
      uint8_t b = (uint8_t)((x * 200u) / w + 30u);
      uint8_t r = (uint8_t)(((x ^ y) & 0xff) / 3u + 16u);
      row[x] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    }
  }
}

struct hbrdp_cap_ctx *hbrdp_cap_open(const struct hbrdp_cap_cfg *cfg) {
  if (!cfg) return NULL;
  struct hbrdp_cap_ctx *ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;
  ctx->cfg = *cfg;
  ctx->fd = -1;
  zc_cache_init(ctx);
  pthread_mutex_init(&ctx->dim_mu, NULL);
  pthread_mutex_init(&ctx->input_mu, NULL);

  if (cfg->mock_mode) {
    uint32_t w = cfg->mock_width ? cfg->mock_width : 1280;
    uint32_t h = cfg->mock_height ? cfg->mock_height : 720;
    if (w < 64) w = 64;
    if (h < 64) h = 64;
    w &= ~1u;
    h &= ~1u;
    uint32_t max_w = w > 1920u ? w : 1920u;
    uint32_t max_h = h > 1080u ? h : 1080u;
    ctx->info.version = HBRDP_ABI_VERSION;
    ctx->info.width = max_w;
    ctx->info.height = max_h;
    ctx->info.stride = max_w * 4u;
    ctx->info.format = HBRDP_FMT_BGRA32;
    ctx->info.num_slots = 1;
    ctx->info.slot_size = ctx->info.stride * max_h;
    ctx->info.map_size = ctx->info.slot_size;
    ctx->kcaps = HBRDP_KCAP_DIRTY_RECTS;
    ctx->has_wait_ex = 1;
    ctx->mock_max_w = max_w;
    ctx->mock_max_h = max_h;
    ctx->cur_w = w;
    ctx->cur_h = h;
    ctx->pending_mock_w = w;
    ctx->pending_mock_h = h;
    ctx->mock_stride = w * 4u;
    ctx->mock_fb = aligned_alloc(64, (size_t)max_w * 4u * (size_t)max_h + 64u);
    if (!ctx->mock_fb) {
      pthread_mutex_destroy(&ctx->dim_mu);
      pthread_mutex_destroy(&ctx->input_mu);
      free(ctx);
      return NULL;
    }
    draw_mock_bg(ctx->mock_fb, w, h, ctx->mock_stride);
    ctx->mock_next_ns = now_ns();
    return ctx;
  }

  ctx->fd = open(HBRDP_DEV_PATH, O_RDWR);
  if (ctx->fd < 0) {
    fprintf(stderr, "[hbrdpd] open(%s) failed: %s\n", HBRDP_DEV_PATH,
            strerror(errno));
    pthread_mutex_destroy(&ctx->dim_mu);
    pthread_mutex_destroy(&ctx->input_mu);
    free(ctx);
    return NULL;
  }

  if (ioctl(ctx->fd, HBRDP_IOC_GET_INFO, &ctx->info) != 0) {
    fprintf(stderr, "[hbrdpd] HBRDP_IOC_GET_INFO failed: %s\n",
            strerror(errno));
    close(ctx->fd);
    pthread_mutex_destroy(&ctx->dim_mu);
    pthread_mutex_destroy(&ctx->input_mu);
    free(ctx);
    return NULL;
  }

  if (ctx->info.version != HBRDP_ABI_VERSION || ctx->info.map_size == 0 ||
      ctx->info.num_slots == 0) {
    fprintf(stderr, "[hbrdpd] invalid /dev/hbrdp info (ver=%u slots=%u map=%u)\n",
            ctx->info.version, ctx->info.num_slots, ctx->info.map_size);
    close(ctx->fd);
    pthread_mutex_destroy(&ctx->dim_mu);
    pthread_mutex_destroy(&ctx->input_mu);
    free(ctx);
    return NULL;
  }

  /* Probe kernel dirty-rect / zero-copy / CE capabilities (graceful fallback on older kernel). */
  struct hbrdp_cap_caps kcaps;
  memset(&kcaps, 0, sizeof(kcaps));
  if (ioctl(ctx->fd, HBRDP_IOC_GET_CAPS, &kcaps) == 0) {
    ctx->kcaps = kcaps.caps;
    ctx->has_wait_ex = 1;
  } else {
    ctx->kcaps = 0;
    ctx->has_wait_ex = 0;
  }

  ctx->cur_w = ctx->info.width;
  ctx->cur_h = ctx->info.height;
  /* ring_obj is allocated on HBRDP_IOC_START_CAPTURE; mmap happens in hbrdp_cap_start(). */
  return ctx;
}

void hbrdp_cap_close(struct hbrdp_cap_ctx *ctx) {
  if (!ctx) return;
  hbrdp_cap_stop(ctx);
  zc_cache_flush(ctx);
  if (ctx->map_base)
    munmap(ctx->map_base, ctx->info.map_size);
  if (ctx->fd >= 0)
    close(ctx->fd);
  free(ctx->mock_fb);
  pthread_mutex_destroy(&ctx->dim_mu);
  pthread_mutex_destroy(&ctx->input_mu);
  free(ctx);
}

void hbrdp_cap_get_dims(struct hbrdp_cap_ctx *ctx, uint32_t *w, uint32_t *h) {
  if (!ctx) return;
  pthread_mutex_lock(&ctx->dim_mu);
  if (w) *w = ctx->cur_w ? ctx->cur_w : ctx->info.width;
  if (h) *h = ctx->cur_h ? ctx->cur_h : ctx->info.height;
  pthread_mutex_unlock(&ctx->dim_mu);
}

void hbrdp_cap_get_max_dims(struct hbrdp_cap_ctx *ctx, uint32_t *max_w, uint32_t *max_h) {
  if (!ctx) return;
  if (max_w) *max_w = ctx->info.width;
  if (max_h) *max_h = ctx->info.height;
}

int hbrdp_cap_is_mock(struct hbrdp_cap_ctx *ctx) {
  return ctx ? (ctx->cfg.mock_mode ? 1 : 0) : 0;
}

int hbrdp_cap_set_content_size(struct hbrdp_cap_ctx *ctx, uint32_t w, uint32_t h) {
  if (!ctx) return -1;
  uint32_t max_w = ctx->info.width ? ctx->info.width : 1920u;
  uint32_t max_h = ctx->info.height ? ctx->info.height : 1080u;
  if (w < 64u || h < 64u || w > max_w || h > max_h || (w & 1u) || (h & 1u))
    return -1;

  if (ctx->cfg.mock_mode) {
    pthread_mutex_lock(&ctx->dim_mu);
    ctx->pending_mock_w = w;
    ctx->pending_mock_h = h;
    ctx->cur_w = w;
    ctx->cur_h = h;
    ctx->mock_bg_dirty = 1;
    pthread_mutex_unlock(&ctx->dim_mu);
    return 0;
  }

  if (ctx->fd < 0) return -1;
  struct hbrdp_content_size sz = { .width = w, .height = h };
  if (ioctl(ctx->fd, HBRDP_IOC_SET_CONTENT_SIZE, &sz) != 0) {
    fprintf(stderr, "[hbrdpd] HBRDP_IOC_SET_CONTENT_SIZE(%ux%u) failed: %s\n",
            w, h, strerror(errno));
    return -1;
  }
  pthread_mutex_lock(&ctx->dim_mu);
  ctx->cur_w = w;
  ctx->cur_h = h;
  pthread_mutex_unlock(&ctx->dim_mu);
  return 0;
}

uint32_t hbrdp_cap_get_kcaps(struct hbrdp_cap_ctx *ctx) {
  return ctx ? ctx->kcaps : 0u;
}

uint32_t hbrdp_cap_select_wait_flags(uint32_t kcaps, int prefer_ce,
                                     int disable_zc, int force_cur) {
  uint32_t wf = 0;
  /* Prefer synchronous RTX Copy Engine DMA into triple-buffered ring slots
   * over live zero-copy swapchain BO export to avoid mid-scan tearing. */
  int use_ce = prefer_ce || ((kcaps & HBRDP_KCAP_GPU_CE_DMA) != 0);
  if (use_ce)
    wf |= HBRDP_WAIT_F_PREFER_CE;
  else if (!disable_zc && ((kcaps & HBRDP_KCAP_ZC_BO) != 0))
    wf |= HBRDP_WAIT_F_ALLOW_ZC;
  if (force_cur)
    wf |= HBRDP_WAIT_F_FORCE_CUR;
  return wf;
}

int hbrdp_cap_start(struct hbrdp_cap_ctx *ctx) {
  if (!ctx) return -1;
  if (ctx->started) return 0;
  if (!ctx->cfg.mock_mode) {
    if (ioctl(ctx->fd, HBRDP_IOC_START_CAPTURE) != 0) {
      fprintf(stderr, "[hbrdpd] HBRDP_IOC_START_CAPTURE failed: %s\n",
              strerror(errno));
      return -1;
    }
    if (ioctl(ctx->fd, HBRDP_IOC_GET_INFO, &ctx->info) != 0 ||
        ctx->info.map_size == 0 || ctx->info.num_slots == 0) {
      fprintf(stderr, "[hbrdpd] HBRDP_IOC_GET_INFO after START failed: %s\n",
              strerror(errno));
      (void)ioctl(ctx->fd, HBRDP_IOC_STOP_CAPTURE);
      return -1;
    }
    ctx->map_base = mmap(NULL, ctx->info.map_size, PROT_READ, MAP_SHARED,
                         ctx->fd, 0);
    if (ctx->map_base == MAP_FAILED) {
      fprintf(stderr, "[hbrdpd] mmap(/dev/hbrdp, %u) failed: %s\n",
              ctx->info.map_size, strerror(errno));
      ctx->map_base = NULL;
      (void)ioctl(ctx->fd, HBRDP_IOC_STOP_CAPTURE);
      return -1;
    }
  } else {
    ctx->mock_next_ns = now_ns();
  }
  ctx->started = 1;
  return 0;
}

void hbrdp_cap_stop(struct hbrdp_cap_ctx *ctx) {
  if (!ctx || !ctx->started) return;
  if (!ctx->cfg.mock_mode) {
    zc_cache_flush(ctx);
    if (ctx->map_base) {
      munmap(ctx->map_base, ctx->info.map_size);
      ctx->map_base = NULL;
    }
    if (ctx->fd >= 0)
      (void)ioctl(ctx->fd, HBRDP_IOC_STOP_CAPTURE);
  }
  ctx->started = 0;
}

int hbrdp_cap_wait_frame_ex(struct hbrdp_cap_ctx *ctx, uint64_t last_seq,
                            uint32_t timeout_ms, int force_cur,
                            struct hbrdp_cap_frame *out) {
  if (!ctx || !out) return -1;
  memset(out, 0, sizeof(*out));
  out->slot_idx = -1;

  if (ctx->cfg.mock_mode) {
    uint32_t fps = ctx->cfg.mock_fps ? ctx->cfg.mock_fps : 90;
    uint64_t period_ns = 1000000000ull / fps;
    uint64_t cur = now_ns();
    if (!force_cur && cur < ctx->mock_next_ns) {
      uint64_t wait_ns = ctx->mock_next_ns - cur;
      uint64_t max_ns = (uint64_t)timeout_ms * 1000000ull;
      if (timeout_ms > 0 && wait_ns > max_ns) {
        struct timespec ts = {
          .tv_sec = (time_t)(max_ns / 1000000000ull),
          .tv_nsec = (long)(max_ns % 1000000000ull),
        };
        nanosleep(&ts, NULL);
        return 0;
      }
      struct timespec ts = {
        .tv_sec = (time_t)(wait_ns / 1000000000ull),
        .tv_nsec = (long)(wait_ns % 1000000000ull),
      };
      nanosleep(&ts, NULL);
      cur = now_ns();
    }
    if (!force_cur) {
      ctx->mock_next_ns += period_ns;
      if (ctx->mock_next_ns + period_ns * 4 < cur)
        ctx->mock_next_ns = cur + period_ns;
    }

    uint32_t w = 0, h = 0;
    int bg_dirty = 0;
    pthread_mutex_lock(&ctx->dim_mu);
    w = ctx->pending_mock_w;
    h = ctx->pending_mock_h;
    bg_dirty = ctx->mock_bg_dirty;
    ctx->mock_bg_dirty = 0;
    pthread_mutex_unlock(&ctx->dim_mu);

    int resized = (bg_dirty || ctx->mock_stride != w * 4u) ? 1 : 0;
    if (resized) {
      ctx->mock_stride = w * 4u;
      draw_mock_bg(ctx->mock_fb, w, h, ctx->mock_stride);
      ctx->prev_box_x = 0;
      ctx->prev_box_y = 0;
    }

    uint64_t seq = (force_cur && !resized && ctx->mock_seq > 0)
                       ? ctx->mock_seq
                       : ++ctx->mock_seq;

    if (ctx->cfg.mock_desktop) {
      /* Realistic partial-damage desktop mode: 64x64 cursor/caret + periodic idle frames. */
      uint32_t bw = w >= 128 ? 64u : 32u;
      uint32_t bh = h >= 128 ? 64u : 32u;
      if (seq == 1 || force_cur || resized) {
        uint32_t bx0 = (w > bw + 64u) ? 64u : 0u;
        uint32_t by0 = (h > bh + 64u) ? 64u : 0u;
        fill_rect_bgra(ctx->mock_fb, ctx->mock_stride, bx0, by0, bw, bh, 0xFF33CCFFu);
        ctx->prev_box_x = bx0;
        ctx->prev_box_y = by0;
        hbrdp_dirty_set_full(&out->dirty, w, h);
        out->frame_flags = HBRDP_FFLAG_FULL_FRAME;
      } else if ((seq % 4u) == 0u) {
        /* Simulated idle re-flush: dirty rect reported but pixels unchanged. */
        hbrdp_dirty_add_rect(&out->dirty, ctx->prev_box_x, ctx->prev_box_y, bw, bh);
        out->frame_flags = 0;
      } else {
        uint32_t old_x = ctx->prev_box_x, old_y = ctx->prev_box_y;
        restore_bg_rect(ctx->mock_fb, w, h, ctx->mock_stride, old_x, old_y, bw, bh);
        uint32_t bx = (uint32_t)(((seq * 16u) % (w - bw)) & ~15u);
        uint32_t by = (uint32_t)(((seq * 16u) % (h - bh)) & ~15u);
        uint32_t color = 0xFF000000u |
                         (uint32_t)(((seq * 37u) & 0xff) << 16) |
                         (uint32_t)(((seq * 71u + 40u) & 0xff) << 8) |
                         (uint32_t)((seq * 113u + 120u) & 0xff);
        fill_rect_bgra(ctx->mock_fb, ctx->mock_stride, bx, by, bw, bh, color);
        ctx->prev_box_x = bx;
        ctx->prev_box_y = by;
        hbrdp_dirty_add_rect(&out->dirty, old_x, old_y, bw, bh);
        hbrdp_dirty_add_rect(&out->dirty, bx, by, bw, bh);
        out->frame_flags = 0;
      }
      out->is_3d = 0;
    } else {
      uint32_t bw = w >= 256 ? 128u : 32u;
      uint32_t bh = h >= 256 ? 128u : 32u;
      if (!force_cur || seq == 1 || resized) {
        if (!resized) {
          restore_bg_rect(ctx->mock_fb, w, h, ctx->mock_stride,
                          ctx->prev_box_x, ctx->prev_box_y, bw, bh);
        }
        uint32_t bx = (uint32_t)((seq * 11u) % (w - bw));
        uint32_t by = (uint32_t)((seq * 7u) % (h - bh));
        uint32_t color = 0xFF000000u |
                         (uint32_t)(((seq * 23u) & 0xff) << 16) |
                         (uint32_t)(((seq * 53u + 80u) & 0xff) << 8) |
                         (uint32_t)((seq * 97u + 160u) & 0xff);
        fill_rect_bgra(ctx->mock_fb, ctx->mock_stride, bx, by, bw, bh, color);
        fill_rect_bgra(ctx->mock_fb, ctx->mock_stride, (uint32_t)((seq * 16u) % (w - 32u)),
                       8, 32, 16, 0xFFFFFFFFu);
        ctx->prev_box_x = bx;
        ctx->prev_box_y = by;
      }
      hbrdp_dirty_set_full(&out->dirty, w, h);
      out->frame_flags = HBRDP_FFLAG_FULL_FRAME;
      out->is_3d = 1;
    }

    out->bgra = ctx->mock_fb;
    out->width = w;
    out->height = h;
    out->stride = ctx->mock_stride;
    out->seq = seq;
    out->timestamp_us = cur / 1000ull;
    out->slot_idx = -1;
    return 1;
  }

  if (ctx->has_wait_ex) {
    struct hbrdp_frame_ex req;
    memset(&req, 0, sizeof(req));
    req.last_seq = last_seq;
    req.timeout_ms = timeout_ms;
    req.wait_flags = hbrdp_cap_select_wait_flags(
        ctx->kcaps, ctx->cfg.prefer_ce, ctx->cfg.disable_zc, force_cur);

    int rc = ioctl(ctx->fd, HBRDP_IOC_WAIT_FRAME_EX, &req);
    if (rc != 0) {
      if (errno == EAGAIN || errno == ETIMEDOUT || errno == EINTR)
        return 0;
      if (errno == ENOTTY) {
        ctx->has_wait_ex = 0;
        /* Fall through to legacy HBRDP_IOC_WAIT_FRAME below. */
      } else {
        return -1;
      }
    } else {
      if (!force_cur && req.seq == last_seq)
        return 0;
      uint32_t w = req.width ? req.width : ctx->info.width;
      uint32_t h = req.height ? req.height : ctx->info.height;
      uint32_t stride = req.stride ? req.stride : ctx->info.stride;

      out->width = w;
      out->height = h;
      out->stride = stride;
      out->seq = req.seq;
      out->timestamp_us = req.timestamp_ns / 1000ull;
      out->is_3d = req.is_3d ? 1 : 0;
      out->frame_flags = req.frame_flags;
      out->is_rgba = (req.frame_flags & HBRDP_FFLAG_RGBA_ORDER) ? 1 : 0;
      out->is_gpu_ce = (req.frame_flags & HBRDP_FFLAG_GPU_CE_DMA) ? 1 : 0;

      if (req.frame_flags & HBRDP_FFLAG_ZERO_COPY_BO) {
        uint32_t map_sz = 0;
        uint8_t *base = zc_cache_get(ctx, req.zc_bo_id, &map_sz);
        if (!base ||
            (uint64_t)req.zc_bo_offset + (uint64_t)h * (uint64_t)stride > (uint64_t)map_sz) {
          struct hbrdp_release_bo rb = { .bo_id = req.zc_bo_id, .reserved = 0 };
          (void)ioctl(ctx->fd, HBRDP_IOC_RELEASE_BO, &rb);
          return 0;
        }
        out->bgra = base + req.zc_bo_offset;
        out->slot_idx = -1;
        out->is_zero_copy = 1;
        out->zc_bo_id = req.zc_bo_id;
        hbrdp_dirty_set_full(&out->dirty, w, h);
        return 1;
      }

      if (!ctx->map_base || req.slot_idx >= ctx->info.num_slots)
        return 0;
      out->bgra = ctx->map_base + (size_t)req.slot_idx * (size_t)ctx->info.slot_size;
      out->slot_idx = (int)req.slot_idx;

      if ((req.frame_flags & HBRDP_FFLAG_FULL_FRAME) || req.is_3d) {
        hbrdp_dirty_set_full(&out->dirty, w, h);
      } else if (req.rect_count > 0) {
        uint32_t n = req.rect_count;
        if (n > HBRDP_MAX_DIRTY_RECTS) n = HBRDP_MAX_DIRTY_RECTS;
        for (uint32_t i = 0; i < n; i++) {
          hbrdp_dirty_add_rect(&out->dirty,
                               req.rects[i].x, req.rects[i].y,
                               req.rects[i].w, req.rects[i].h);
        }
      } else {
        hbrdp_dirty_from_tile_mask(&out->dirty, req.tile_mask,
                                   req.tile_cols, req.tile_rows,
                                   HBRDP_TILE_SIZE, w, h);
      }
      return 1;
    }
  }

  struct hbrdp_frame_req req;
  memset(&req, 0, sizeof(req));
  req.last_seq = last_seq;
  req.timeout_ms = timeout_ms;

  int rc = ioctl(ctx->fd, HBRDP_IOC_WAIT_FRAME, &req);
  if (rc != 0) {
    if (errno == EAGAIN || errno == ETIMEDOUT || errno == EINTR)
      return 0;
    return -1;
  }
  if (!ctx->map_base || req.slot_idx >= ctx->info.num_slots || req.seq == last_seq)
    return 0;

  uint32_t w = req.width ? req.width : ctx->info.width;
  uint32_t h = req.height ? req.height : ctx->info.height;
  out->bgra = ctx->map_base + (size_t)req.slot_idx * (size_t)ctx->info.slot_size;
  out->width = w;
  out->height = h;
  out->stride = req.stride ? req.stride : ctx->info.stride;
  pthread_mutex_lock(&ctx->dim_mu);
  ctx->cur_w = out->width;
  ctx->cur_h = out->height;
  pthread_mutex_unlock(&ctx->dim_mu);
  out->seq = req.seq;
  out->timestamp_us = req.timestamp_ns / 1000ull;
  out->slot_idx = (int)req.slot_idx;
  out->is_3d = req.is_3d ? 1 : 0;
  out->frame_flags = HBRDP_FFLAG_FULL_FRAME;
  hbrdp_dirty_set_full(&out->dirty, w, h);
  return 1;
}

int hbrdp_cap_wait_frame(struct hbrdp_cap_ctx *ctx, uint64_t last_seq,
                         uint32_t timeout_ms, struct hbrdp_cap_frame *out) {
  return hbrdp_cap_wait_frame_ex(ctx, last_seq, timeout_ms, 0, out);
}

void hbrdp_cap_release_frame(struct hbrdp_cap_ctx *ctx,
                             const struct hbrdp_cap_frame *frame) {
  if (!ctx || !frame || ctx->cfg.mock_mode)
    return;
  if (frame->is_zero_copy && frame->zc_bo_id != 0) {
    struct hbrdp_release_bo rb = { .bo_id = frame->zc_bo_id, .reserved = 0 };
    (void)ioctl(ctx->fd, HBRDP_IOC_RELEASE_BO, &rb);
    return;
  }
  if (frame->slot_idx < 0)
    return;
  uint32_t slot = (uint32_t)frame->slot_idx;
  (void)ioctl(ctx->fd, HBRDP_IOC_RELEASE_FRAME, &slot);
}

static void submit_batch(struct hbrdp_cap_ctx *ctx,
                         const struct hbrdp_input_batch *batch) {
  if (!ctx || !batch || batch->count == 0) return;

  pthread_mutex_lock(&ctx->input_mu);
  ctx->input_events += batch->count;
  if (!ctx->cfg.mock_mode && ctx->fd >= 0) {
    if (ioctl(ctx->fd, HBRDP_IOC_INJECT_EVENTS, batch) != 0) {
      /* Ignore transient errors on closed fd during shutdown. */
    }
  } else if (ctx->cfg.log_input) {
    for (uint32_t i = 0; i < batch->count; i++) {
      printf("[hbrdpd:input] type=%u code=0x%x val=%d\n",
             batch->evs[i].type, batch->evs[i].code, batch->evs[i].value);
    }
    fflush(stdout);
  }
  pthread_mutex_unlock(&ctx->input_mu);
}

static void append_btn_diffs(struct hbrdp_input_batch *b, uint8_t cur,
                             uint8_t prev) {
  static const uint16_t btn_codes[5] = {
    BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA
  };
  uint8_t diff = cur ^ prev;
  for (int i = 0; i < 5 && b->count < HBRDP_MAX_EVENTS - 1; i++) {
    if (diff & (1u << i)) {
      b->evs[b->count].type = EV_KEY;
      b->evs[b->count].code = btn_codes[i];
      b->evs[b->count].value = (cur & (1u << i)) ? 1 : 0;
      b->count++;
    }
  }
}

void hbrdp_cap_inject_key(struct hbrdp_cap_ctx *ctx, uint16_t linux_keycode,
                          uint8_t pressed) {
  struct hbrdp_input_batch b;
  memset(&b, 0, sizeof(b));
  b.evs[0].type = EV_KEY;
  b.evs[0].code = linux_keycode;
  b.evs[0].value = pressed ? 1 : 0;
  b.evs[1].type = EV_SYN;
  b.evs[1].code = SYN_REPORT;
  b.evs[1].value = 0;
  b.count = 2;
  submit_batch(ctx, &b);
}

void hbrdp_cap_inject_mouse_abs(struct hbrdp_cap_ctx *ctx, uint16_t x_norm,
                                uint16_t y_norm, uint8_t buttons_mask,
                                int8_t wheel, uint8_t *prev_buttons_mask) {
  if (x_norm > 32767) x_norm = 32767;
  if (y_norm > 32767) y_norm = 32767;
  struct hbrdp_input_batch b;
  memset(&b, 0, sizeof(b));
  b.evs[b.count++] = (struct hbrdp_input_event){EV_ABS, ABS_X, (int32_t)x_norm};
  b.evs[b.count++] = (struct hbrdp_input_event){EV_ABS, ABS_Y, (int32_t)y_norm};
  if (prev_buttons_mask) {
    append_btn_diffs(&b, buttons_mask, *prev_buttons_mask);
    *prev_buttons_mask = buttons_mask;
  }
  if (wheel != 0 && b.count < HBRDP_MAX_EVENTS - 1) {
    b.evs[b.count++] = (struct hbrdp_input_event){EV_REL, REL_WHEEL, (int32_t)wheel};
  }
  b.evs[b.count++] = (struct hbrdp_input_event){EV_SYN, SYN_REPORT, 0};
  submit_batch(ctx, &b);
}

void hbrdp_cap_inject_mouse_rel(struct hbrdp_cap_ctx *ctx, int16_t dx,
                                int16_t dy, uint8_t buttons_mask,
                                int8_t wheel, uint8_t *prev_buttons_mask) {
  struct hbrdp_input_batch b;
  memset(&b, 0, sizeof(b));
  if (dx != 0)
    b.evs[b.count++] = (struct hbrdp_input_event){EV_REL, REL_X, (int32_t)dx};
  if (dy != 0)
    b.evs[b.count++] = (struct hbrdp_input_event){EV_REL, REL_Y, (int32_t)dy};
  if (prev_buttons_mask) {
    append_btn_diffs(&b, buttons_mask, *prev_buttons_mask);
    *prev_buttons_mask = buttons_mask;
  }
  if (wheel != 0 && b.count < HBRDP_MAX_EVENTS - 1)
    b.evs[b.count++] = (struct hbrdp_input_event){EV_REL, REL_WHEEL, (int32_t)wheel};
  if (b.count == 0)
    return;
  b.evs[b.count++] = (struct hbrdp_input_event){EV_SYN, SYN_REPORT, 0};
  submit_batch(ctx, &b);
}

void hbrdp_cap_inject_mouse_btn(struct hbrdp_cap_ctx *ctx, uint16_t btn_code,
                                uint8_t pressed) {
  struct hbrdp_input_batch b;
  memset(&b, 0, sizeof(b));
  b.evs[0].type = EV_KEY;
  b.evs[0].code = btn_code;
  b.evs[0].value = pressed ? 1 : 0;
  b.evs[1].type = EV_SYN;
  b.evs[1].code = SYN_REPORT;
  b.evs[1].value = 0;
  b.count = 2;
  submit_batch(ctx, &b);
}

uint64_t hbrdp_cap_input_count(struct hbrdp_cap_ctx *ctx) {
  if (!ctx) return 0;
  pthread_mutex_lock(&ctx->input_mu);
  uint64_t v = ctx->input_events;
  pthread_mutex_unlock(&ctx->input_mu);
  return v;
}
