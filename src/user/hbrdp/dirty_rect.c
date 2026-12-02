/* src/user/hbrdp/dirty_rect.c — Dirty-rect clamping, MCU alignment, coalescing & MB info. */
#include "dirty_rect.h"

#include <string.h>

#ifndef X264_MBINFO_CONSTANT
#define X264_MBINFO_CONSTANT (1u << 0)
#endif

void hbrdp_dirty_set_full(struct hbrdp_dirty_set *ds, uint32_t w, uint32_t h) {
  if (!ds) return;
  memset(ds, 0, sizeof(*ds));
  ds->is_full = 1;
  if (w > 0 && h > 0) {
    ds->count = 1;
    ds->rects[0].x = 0;
    ds->rects[0].y = 0;
    ds->rects[0].w = (uint16_t)w;
    ds->rects[0].h = (uint16_t)h;
  }
}

void hbrdp_dirty_add_rect(struct hbrdp_dirty_set *ds,
                          uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
  if (!ds || ds->is_full || w == 0 || h == 0) return;
  if (ds->count < HBRDP_DIRTY_MAX_RECTS) {
    ds->rects[ds->count].x = (uint16_t)x;
    ds->rects[ds->count].y = (uint16_t)y;
    ds->rects[ds->count].w = (uint16_t)w;
    ds->rects[ds->count].h = (uint16_t)h;
    ds->count++;
  } else {
    ds->is_full = 1;
  }
}

static int rects_overlap_or_touch(const struct hbrdp_dirty_rect *a,
                                  const struct hbrdp_dirty_rect *b,
                                  uint32_t pad) {
  uint32_t ax0 = a->x, ay0 = a->y;
  uint32_t ax1 = ax0 + a->w, ay1 = ay0 + a->h;
  uint32_t bx0 = b->x, by0 = b->y;
  uint32_t bx1 = bx0 + b->w, by1 = by0 + b->h;
  return (ax0 <= bx1 + pad && bx0 <= ax1 + pad &&
          ay0 <= by1 + pad && by0 <= ay1 + pad);
}

static struct hbrdp_dirty_rect rect_union(const struct hbrdp_dirty_rect *a,
                                          const struct hbrdp_dirty_rect *b) {
  uint32_t x0 = a->x < b->x ? a->x : b->x;
  uint32_t y0 = a->y < b->y ? a->y : b->y;
  uint32_t ax1 = (uint32_t)a->x + a->w, bx1 = (uint32_t)b->x + b->w;
  uint32_t ay1 = (uint32_t)a->y + a->h, by1 = (uint32_t)b->y + b->h;
  uint32_t x1 = ax1 > bx1 ? ax1 : bx1;
  uint32_t y1 = ay1 > by1 ? ay1 : by1;
  struct hbrdp_dirty_rect r = {
    (uint16_t)x0, (uint16_t)y0, (uint16_t)(x1 - x0), (uint16_t)(y1 - y0)
  };
  return r;
}

uint64_t hbrdp_dirty_area(const struct hbrdp_dirty_set *ds) {
  if (!ds) return 0;
  uint64_t area = 0;
  for (uint32_t i = 0; i < ds->count && i < HBRDP_DIRTY_MAX_RECTS; i++)
    area += (uint64_t)ds->rects[i].w * (uint64_t)ds->rects[i].h;
  return area;
}

void hbrdp_dirty_normalize(struct hbrdp_dirty_set *ds,
                           uint32_t frame_w, uint32_t frame_h,
                           uint32_t align, uint32_t full_thresh_pct) {
  if (!ds || frame_w == 0 || frame_h == 0) return;
  if (ds->is_full) {
    hbrdp_dirty_set_full(ds, frame_w, frame_h);
    return;
  }
  if (align == 0) align = 2;

  /* 1. Clamp and align each rect outward to `align` (ensuring even boundaries). */
  uint32_t out_n = 0;
  for (uint32_t i = 0; i < ds->count && i < HBRDP_DIRTY_MAX_RECTS; i++) {
    uint32_t x0 = ds->rects[i].x;
    uint32_t y0 = ds->rects[i].y;
    uint32_t rw = ds->rects[i].w;
    uint32_t rh = ds->rects[i].h;
    if (x0 >= frame_w || y0 >= frame_h || rw == 0 || rh == 0)
      continue;
    uint32_t x1 = x0 + rw;
    uint32_t y1 = y0 + rh;
    if (x1 > frame_w) x1 = frame_w;
    if (y1 > frame_h) y1 = frame_h;

    /* Expand outward to `align` multiple, clamped to frame edges (frame_w/h are even). */
    x0 = (x0 / align) * align;
    y0 = (y0 / align) * align;
    x1 = ((x1 + align - 1u) / align) * align;
    y1 = ((y1 + align - 1u) / align) * align;
    if (x1 > frame_w) x1 = frame_w;
    if (y1 > frame_h) y1 = frame_h;
    if (x1 <= x0 || y1 <= y0) continue;

    ds->rects[out_n].x = (uint16_t)x0;
    ds->rects[out_n].y = (uint16_t)y0;
    ds->rects[out_n].w = (uint16_t)(x1 - x0);
    ds->rects[out_n].h = (uint16_t)(y1 - y0);
    out_n++;
  }
  ds->count = out_n;

  if (ds->count == 0)
    return;

  /* 2. Transitive coalescing of overlapping/touching rects (<= 16 rects -> fast). */
  int merged = 1;
  while (merged && ds->count > 1) {
    merged = 0;
    for (uint32_t i = 0; i < ds->count && !merged; i++) {
      for (uint32_t j = i + 1; j < ds->count; j++) {
        if (rects_overlap_or_touch(&ds->rects[i], &ds->rects[j], 0)) {
          ds->rects[i] = rect_union(&ds->rects[i], &ds->rects[j]);
          ds->rects[j] = ds->rects[ds->count - 1];
          ds->count--;
          merged = 1;
          break;
        }
      }
    }
  }

  /* 3. Collapse to full-frame if dirty area meets threshold or single rect == full. */
  uint64_t frame_area = (uint64_t)frame_w * (uint64_t)frame_h;
  uint64_t dirty_area = hbrdp_dirty_area(ds);
  if (full_thresh_pct > 0 && full_thresh_pct <= 100 &&
      dirty_area * 100ull >= frame_area * (uint64_t)full_thresh_pct) {
    hbrdp_dirty_set_full(ds, frame_w, frame_h);
    return;
  }
  if (ds->count == 1 &&
      ds->rects[0].x == 0 && ds->rects[0].y == 0 &&
      ds->rects[0].w == frame_w && ds->rects[0].h == frame_h) {
    ds->is_full = 1;
  }
}

static uint64_t rect_union_waste(const struct hbrdp_dirty_rect *a,
                                 const struct hbrdp_dirty_rect *b) {
  struct hbrdp_dirty_rect u = rect_union(a, b);
  uint64_t ua = (uint64_t)u.w * (uint64_t)u.h;
  uint64_t aa = (uint64_t)a->w * (uint64_t)a->h;
  uint64_t ba = (uint64_t)b->w * (uint64_t)b->h;
  return ua > (aa + ba) ? (ua - (aa + ba)) : 0ull;
}

/* Insert a rect into ds without exploding to is_full on >16 disjoint runs:
 * try vertical continuation, overlap/nearby merge, else greedy min-waste pair merge. */
static void dirty_add_rect_bounded(struct hbrdp_dirty_set *ds,
                                   uint32_t x0, uint32_t y0,
                                   uint32_t rw, uint32_t rh) {
  if (!ds || ds->is_full || rw == 0 || rh == 0) return;
  uint32_t y1 = y0 + rh;
  /* 1. Exact vertical continuation (same [x0, x0+rw], touching y0). */
  for (uint32_t i = 0; i < ds->count; i++) {
    if (ds->rects[i].x == x0 && ds->rects[i].w == rw &&
        (uint32_t)ds->rects[i].y + ds->rects[i].h == y0) {
      ds->rects[i].h = (uint16_t)(y1 - ds->rects[i].y);
      return;
    }
  }
  struct hbrdp_dirty_rect nr = {
    (uint16_t)x0, (uint16_t)y0, (uint16_t)rw, (uint16_t)rh
  };
  /* 2. Overlap or touch existing rect. */
  for (uint32_t i = 0; i < ds->count; i++) {
    if (rects_overlap_or_touch(&ds->rects[i], &nr, 0)) {
      ds->rects[i] = rect_union(&ds->rects[i], &nr);
      return;
    }
  }
  if (ds->count < HBRDP_DIRTY_MAX_RECTS) {
    ds->rects[ds->count++] = nr;
    return;
  }
  /* 3. All 16 slots full: merge the pair (existing+nr or existing+existing)
   * with the smallest added bounding-box waste so sparse updates stay partial. */
  uint64_t best_waste = UINT64_MAX;
  int best_i = 0, best_j = -1; /* best_j == -1 means merge nr into rects[best_i] */
  for (uint32_t i = 0; i < ds->count; i++) {
    uint64_t w = rect_union_waste(&ds->rects[i], &nr);
    if (w < best_waste) {
      best_waste = w;
      best_i = (int)i;
      best_j = -1;
    }
  }
  for (uint32_t i = 0; i < ds->count; i++) {
    for (uint32_t j = i + 1; j < ds->count; j++) {
      uint64_t w = rect_union_waste(&ds->rects[i], &ds->rects[j]);
      if (w < best_waste) {
        best_waste = w;
        best_i = (int)i;
        best_j = (int)j;
      }
    }
  }
  if (best_j < 0) {
    ds->rects[best_i] = rect_union(&ds->rects[best_i], &nr);
  } else {
    ds->rects[best_i] = rect_union(&ds->rects[best_i], &ds->rects[best_j]);
    ds->rects[best_j] = nr;
  }
}

void hbrdp_dirty_from_tile_mask(struct hbrdp_dirty_set *ds,
                                const uint64_t tile_mask[HBRDP_DIRTY_TILE_WORDS],
                                uint32_t tile_cols, uint32_t tile_rows,
                                uint32_t tile_size,
                                uint32_t frame_w, uint32_t frame_h) {
  if (!ds || !tile_mask || tile_cols == 0 || tile_rows == 0 || tile_size == 0)
    return;
  memset(ds, 0, sizeof(*ds));

  for (uint32_t ty = 0; ty < tile_rows && !ds->is_full; ty++) {
    uint32_t tx = 0;
    while (tx < tile_cols && !ds->is_full) {
      uint32_t idx = ty * tile_cols + tx;
      if (idx >= HBRDP_DIRTY_TILE_WORDS * 64u ||
          ((tile_mask[idx >> 6] >> (idx & 63u)) & 1ull) == 0ull) {
        tx++;
        continue;
      }
      uint32_t tx0 = tx;
      while (tx < tile_cols) {
        uint32_t cidx = ty * tile_cols + tx;
        if (cidx >= HBRDP_DIRTY_TILE_WORDS * 64u ||
            ((tile_mask[cidx >> 6] >> (cidx & 63u)) & 1ull) == 0ull)
          break;
        tx++;
      }
      uint32_t x0 = tx0 * tile_size;
      uint32_t y0 = ty * tile_size;
      uint32_t x1 = tx * tile_size;
      uint32_t y1 = (ty + 1u) * tile_size;
      if (x1 > frame_w) x1 = frame_w;
      if (y1 > frame_h) y1 = frame_h;
      if (x1 <= x0 || y1 <= y0) continue;

      dirty_add_rect_bounded(ds, x0, y0, x1 - x0, y1 - y0);
    }
  }
  hbrdp_dirty_normalize(ds, frame_w, frame_h, 16u, 75u);
}

void hbrdp_dirty_from_mb_mask(struct hbrdp_dirty_set *ds,
                              const uint8_t *mb_changed,
                              uint32_t mb_cols, uint32_t mb_rows,
                              uint32_t frame_w, uint32_t frame_h,
                              uint32_t full_thresh_pct) {
  if (!ds || !mb_changed || mb_cols == 0 || mb_rows == 0 ||
      frame_w == 0 || frame_h == 0)
    return;
  memset(ds, 0, sizeof(*ds));

  for (uint32_t my = 0; my < mb_rows; my++) {
    const uint8_t *row = mb_changed + (size_t)my * mb_cols;
    uint32_t mx = 0;
    while (mx < mb_cols) {
      if (!row[mx]) {
        mx++;
        continue;
      }
      uint32_t mx0 = mx;
      while (mx < mb_cols) {
        if (row[mx]) {
          mx++;
        } else if (mx + 1u < mb_cols && row[mx + 1u]) {
          /* Bridge a 1-MB (16px) horizontal gap to avoid fragmenting text lines. */
          mx += 2u;
        } else {
          break;
        }
      }
      uint32_t x0 = mx0 << 4;
      uint32_t y0 = my << 4;
      uint32_t x1 = mx << 4;
      uint32_t y1 = (my + 1u) << 4;
      if (x1 > frame_w) x1 = frame_w;
      if (y1 > frame_h) y1 = frame_h;
      if (x1 <= x0 || y1 <= y0) continue;

      dirty_add_rect_bounded(ds, x0, y0, x1 - x0, y1 - y0);
    }
  }
  hbrdp_dirty_normalize(ds, frame_w, frame_h, 16u, full_thresh_pct);
}

void hbrdp_dirty_filter_by_mb(struct hbrdp_dirty_set *ds,
                              const uint8_t *mb_changed,
                              uint32_t mb_cols, uint32_t mb_rows,
                              uint32_t frame_w, uint32_t frame_h) {
  if (!ds || !mb_changed || mb_cols == 0 || mb_rows == 0 || ds->is_full)
    return;

  uint32_t out_n = 0;
  for (uint32_t i = 0; i < ds->count && i < HBRDP_DIRTY_MAX_RECTS; i++) {
    uint32_t mx0 = ds->rects[i].x >> 4;
    uint32_t my0 = ds->rects[i].y >> 4;
    uint32_t mx1 = ((uint32_t)ds->rects[i].x + ds->rects[i].w + 15u) >> 4;
    uint32_t my1 = ((uint32_t)ds->rects[i].y + ds->rects[i].h + 15u) >> 4;
    if (mx1 > mb_cols) mx1 = mb_cols;
    if (my1 > mb_rows) my1 = mb_rows;

    /* Shrink rect tightly to the changed 16x16 MB bounding box within it. */
    uint32_t min_mx = mx1, max_mx = 0, min_my = my1, max_my = 0;
    int any = 0;
    for (uint32_t my = my0; my < my1; my++) {
      const uint8_t *row = mb_changed + (size_t)my * mb_cols;
      for (uint32_t mx = mx0; mx < mx1; mx++) {
        if (row[mx]) {
          if (mx < min_mx) min_mx = mx;
          if (mx + 1u > max_mx) max_mx = mx + 1u;
          if (my < min_my) min_my = my;
          if (my + 1u > max_my) max_my = my + 1u;
          any = 1;
        }
      }
    }
    if (!any) continue;
    uint32_t nx0 = min_mx << 4;
    uint32_t ny0 = min_my << 4;
    uint32_t nx1 = max_mx << 4;
    uint32_t ny1 = max_my << 4;
    if (nx1 > frame_w) nx1 = frame_w;
    if (ny1 > frame_h) ny1 = frame_h;
    ds->rects[out_n].x = (uint16_t)nx0;
    ds->rects[out_n].y = (uint16_t)ny0;
    ds->rects[out_n].w = (uint16_t)(nx1 - nx0);
    ds->rects[out_n].h = (uint16_t)(ny1 - ny0);
    out_n++;
  }
  ds->count = out_n;
}

uint32_t hbrdp_dirty_build_mb_info(uint8_t *mb_info,
                                   const uint8_t *mb_changed,
                                   uint32_t total_mbs) {
  if (!mb_info || !mb_changed) return 0;
  uint32_t dirty = 0;
  for (uint32_t i = 0; i < total_mbs; i++) {
    if (mb_changed[i]) {
      mb_info[i] = 0u;
      dirty++;
    } else {
      mb_info[i] = X264_MBINFO_CONSTANT;
    }
  }
  return dirty;
}
