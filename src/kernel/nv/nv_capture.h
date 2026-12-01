#ifndef NV_CAPTURE_H
#define NV_CAPTURE_H

/*
 * nv_capture.h - Asynchronous GPU Copy Engine (CE) capture helper for HBRDP.
 *
 * Uses an independent async Copy Engine channel (NV2080_ENGINE_TYPE_COPY0 ->
 * AMPERE_DMA_COPY_B 0xC7B5 on Ada AD102 / BLACKWELL_DMA_COPY_B 0xCAB5 on GB202)
 * with its own kernel GPU VMM to DMA-copy VRAM or GART scanout BOs directly
 * into HBRDP's shared triple-buffered ring slots with optional hardware
 * RGBA->BGRA component remapping (NVA0B5_SET_REMAP_COMPONENTS).
 *
 * Strictly x86_64-only at runtime; compiles cleanly as empty unit on ARM64.
 */

#include <stdint.h>

#ifdef __x86_64__

struct nv_gart_bo;

/* Returns 1 when GSP-RM + Copy Engine capture hardware is ready. */
int nv_capture_is_available(void);

/*
 * Copy a linear 2D scanout BO (VRAM or GART) into HBRDP ring slot `slot`
 * (which must already be acquired via hbrdp_begin_3d_slot()).
 *
 * If `swap_rb != 0` and hardware SET_REMAP_COMPONENTS self-test passed,
 * performs hardware RGBA->BGRA swizzle during DMA and sets
 * `*used_hw_remap_out = 1`. Otherwise performs a raw pitched 2D copy and sets
 * `*used_hw_remap_out = 0` (caller sets HBRDP_FFLAG_RGBA_ORDER when swap_rb=1).
 *
 * Returns 0 on success, negative errno on failure (caller falls back to CPU).
 */
int nv_capture_copy_bo_to_slot(uint64_t bo_id, int is_vram, uint64_t vram_phys,
                               const struct nv_gart_bo *gart, uint64_t bo_size,
                               uint32_t bo_offset, uint32_t w, uint32_t h,
                               uint32_t src_stride, int swap_rb, int slot,
                               int *used_hw_remap_out);

/*
 * Invalidate any cached GPU VA mapping for `bo_id` in the CE capture VMM.
 * Must be called from bo_put_unlocked() BEFORE freeing VRAM/GART backing pages
 * and strictly OUTSIDE g_drm_lock. Fast lock-free no-op if CE never inited.
 */
void nv_capture_on_bo_free(uint64_t bo_id);

#endif /* __x86_64__ */

#endif /* NV_CAPTURE_H */
