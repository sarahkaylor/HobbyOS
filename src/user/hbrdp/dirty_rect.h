/* src/user/hbrdp/dirty_rect.h — Dirty-rect normalization, coalescing, and MB-info helpers. */
#ifndef HBRDP_DIRTY_RECT_H
#define HBRDP_DIRTY_RECT_H

#include <stdint.h>

#define HBRDP_DIRTY_MAX_RECTS 16u
#define HBRDP_DIRTY_TILE_WORDS 8u

struct hbrdp_dirty_rect {
  uint16_t x;
  uint16_t y;
  uint16_t w;
  uint16_t h;
};

struct hbrdp_dirty_set {
  uint32_t                count;
  int                     is_full;
  struct hbrdp_dirty_rect rects[HBRDP_DIRTY_MAX_RECTS];
};

/* Initialize a dirty set covering the entire frame. */
void hbrdp_dirty_set_full(struct hbrdp_dirty_set *ds, uint32_t w, uint32_t h);

/* Add one rect (clamped later during normalize). Sets is_full on overflow. */
void hbrdp_dirty_add_rect(struct hbrdp_dirty_set *ds,
                          uint32_t x, uint32_t y, uint32_t w, uint32_t h);

/* Clamp to [0..frame_w, 0..frame_h], expand outward to `align` (power of 2,
 * e.g. 2 for I420 or 16 for JPEG MCU / H.264 MB), coalesce overlapping or
 * touching rects, and collapse to full-frame if dirty area >= full_thresh_pct%. */
void hbrdp_dirty_normalize(struct hbrdp_dirty_set *ds,
                           uint32_t frame_w, uint32_t frame_h,
                           uint32_t align, uint32_t full_thresh_pct);

/* Compute sum of rect areas in pixels. */
uint64_t hbrdp_dirty_area(const struct hbrdp_dirty_set *ds);

/* Build a dirty set from a 64x64 tile bitmap (up to 512 tiles). */
void hbrdp_dirty_from_tile_mask(struct hbrdp_dirty_set *ds,
                                const uint64_t tile_mask[HBRDP_DIRTY_TILE_WORDS],
                                uint32_t tile_cols, uint32_t tile_rows,
                                uint32_t tile_size,
                                uint32_t frame_w, uint32_t frame_h);

/* Build up to 16 tight, coalesced 16px-aligned dirty rects from a per-16x16-MB
 * changed map (1=changed, 0=unchanged). Collapses to full-frame if dirty area
 * meets full_thresh_pct%. */
void hbrdp_dirty_from_mb_mask(struct hbrdp_dirty_set *ds,
                              const uint8_t *mb_changed,
                              uint32_t mb_cols, uint32_t mb_rows,
                              uint32_t frame_w, uint32_t frame_h,
                              uint32_t full_thresh_pct);

/* Filter a normalized rect set down to rects that intersect at least one
 * actually-changed 16x16 macroblock in `mb_changed`. */
void hbrdp_dirty_filter_by_mb(struct hbrdp_dirty_set *ds,
                              const uint8_t *mb_changed,
                              uint32_t mb_cols, uint32_t mb_rows,
                              uint32_t frame_w, uint32_t frame_h);

/* Convert a per-16x16-MB changed map (1=changed, 0=unchanged) into libx264's
 * mb_info array (setting X264_MBINFO_CONSTANT = 1u on unchanged MBs).
 * Returns count of dirty MBs. */
uint32_t hbrdp_dirty_build_mb_info(uint8_t *mb_info,
                                   const uint8_t *mb_changed,
                                   uint32_t total_mbs);

#endif /* HBRDP_DIRTY_RECT_H */
