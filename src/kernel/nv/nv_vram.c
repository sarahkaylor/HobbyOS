/*
 * nv_vram.c - 48 GiB VRAM buddy allocator (4K / 64K / 2M+ aligned) and
 * coherent GART system-memory BO allocator for AD102 (RTX 6000 Ada).
 *
 * Design:
 *   - Two-tier buddy allocator covering up to 64 GiB of VRAM:
 *       Tier 1: 64 KiB .. 16 GiB hierarchical bitset buddy (orders 0..18).
 *               Exact-size tail trimming returns unused power-of-2 remainders
 *               immediately so large allocations (e.g. 300 MiB) do not waste
 *               memory, and frees coalesce back to 16 GiB.
 *       Tier 2: 4 KiB sub-page allocator carving 64 KiB chunks when
 *               size < 64 KiB and align <= 32 KiB. Full-free chunks return to
 *               Tier 1 and coalesce.
 *   - Coherent GART sysmem allocator backed by HobbyOS zeroed 4 KiB frames,
 *     supporting both physically contiguous buffers (GPFIFO/USERD/kpush) and
 *     scatter-gather 2-level page arrays up to 1 GiB per BO.
 */

#if defined(__x86_64__) || defined(NV_HOST_TEST)

#include "nv_core.h"
#include "errno.h"

#ifdef NV_HOST_TEST
#include <stdlib.h>
#include <string.h>
typedef volatile int spinlock_t;
static inline void spinlock_init(spinlock_t *l) { *l = 0; }
static inline uint64_t spinlock_acquire_irqsave(spinlock_t *l) { (void)l; return 0; }
static inline void spinlock_release_irqrestore(spinlock_t *l, uint64_t f) { (void)l; (void)f; }
extern uint64_t nv_host_frame_alloc_zeroed(void);
extern uint64_t nv_host_frame_alloc_contig(int n);
extern void nv_host_frame_free(uint64_t phys);
extern void *nv_host_phys_to_virt(uint64_t phys);
extern uint64_t nv_host_frame_free_bytes(void);
#define frame_alloc_zeroed() nv_host_frame_alloc_zeroed()
#define frame_alloc_contig(n) nv_host_frame_alloc_contig(n)
#define frame_free(p) nv_host_frame_free(p)
#define phys_to_virt(p) nv_host_phys_to_virt(p)
#else
#include "frame.h"
#include "kmem.h"
#include "lock.h"
#endif

/* ---- 64 GiB VRAM Buddy Constants ----------------------------------------- */
#define NV_VRAM_CHUNK_SHIFT 16
#define NV_VRAM_CHUNK_SIZE  (1ULL << NV_VRAM_CHUNK_SHIFT) /* 64 KiB */
#define NV_VRAM_MAX_ORDER   18 /* 64 KiB << 18 = 16 GiB max block */
#define NV_VRAM_MAX_CHUNKS  (1ULL << 20) /* 64 GiB / 64 KiB = 1M chunks */

/* Number of u64 words across all orders 0..18:
 * order 0: 16384, 1: 8192, ..., 13: 2, 14..18: 1 each => 32771 words. */
#define NV_BUDDY_L0_TOTAL 32776u
#define NV_BUDDY_L1_TOTAL 532u
#define NV_BUDDY_L2_WORDS 4u

#define NV_VRAM_SUB_MAX   4096u

struct vram_sub_chunk {
  uint32_t chunk_idx;
  uint16_t free_mask; /* bit i = 1 means 4K page i is free */
  uint16_t used;
};

struct vram_buddy_state {
  spinlock_t lock;
  int initialized;
  uint64_t usable_base;
  uint64_t usable_top;
  uint64_t total_bytes;
  uint64_t free_bytes;

  uint32_t l0_off[NV_VRAM_MAX_ORDER + 1];
  uint32_t l0_words[NV_VRAM_MAX_ORDER + 1];
  uint32_t l1_off[NV_VRAM_MAX_ORDER + 1];
  uint32_t l1_words[NV_VRAM_MAX_ORDER + 1];

  uint64_t l0[NV_BUDDY_L0_TOTAL];
  uint64_t l1[NV_BUDDY_L1_TOTAL];
  uint64_t l2[NV_VRAM_MAX_ORDER + 1][NV_BUDDY_L2_WORDS];

  /* 1 bit per 64 KiB chunk: 1 = carved into 4 KiB sub-pages */
  uint64_t sub_bmp[NV_VRAM_MAX_CHUNKS / 64];
  struct vram_sub_chunk subs[NV_VRAM_SUB_MAX];
  uint32_t sub_hint;
};

static struct vram_buddy_state g_vram;
static spinlock_t g_gart_lock;
static uint64_t g_gart_used_bytes;

static void vram_layout_init(void) {
  uint32_t o0 = 0, o1 = 0;
  for (int ord = 0; ord <= NV_VRAM_MAX_ORDER; ord++) {
    uint64_t bits = NV_VRAM_MAX_CHUNKS >> ord;
    uint32_t w0 = (uint32_t)((bits + 63) / 64);
    uint32_t w1 = (w0 + 63) / 64;
    g_vram.l0_off[ord] = o0;
    g_vram.l0_words[ord] = w0;
    g_vram.l1_off[ord] = o1;
    g_vram.l1_words[ord] = w1;
    o0 += w0;
    o1 += w1;
  }
}

static inline int buddy_test(int ord, uint64_t idx) {
  uint32_t w = (uint32_t)(idx >> 6);
  uint32_t b = (uint32_t)(idx & 63);
  return (g_vram.l0[g_vram.l0_off[ord] + w] & (1ULL << b)) != 0;
}

static inline void buddy_set(int ord, uint64_t idx) {
  uint32_t w0 = (uint32_t)(idx >> 6);
  uint32_t b0 = (uint32_t)(idx & 63);
  uint64_t *p0 = &g_vram.l0[g_vram.l0_off[ord] + w0];
  uint64_t old0 = *p0;
  *p0 = old0 | (1ULL << b0);
  if (old0 == 0) {
    uint32_t w1 = w0 >> 6;
    uint32_t b1 = w0 & 63;
    uint64_t *p1 = &g_vram.l1[g_vram.l1_off[ord] + w1];
    uint64_t old1 = *p1;
    *p1 = old1 | (1ULL << b1);
    if (old1 == 0) {
      uint32_t w2 = w1 >> 6;
      uint32_t b2 = w1 & 63;
      g_vram.l2[ord][w2] |= (1ULL << b2);
    }
  }
}

static inline void buddy_clear(int ord, uint64_t idx) {
  uint32_t w0 = (uint32_t)(idx >> 6);
  uint32_t b0 = (uint32_t)(idx & 63);
  uint64_t *p0 = &g_vram.l0[g_vram.l0_off[ord] + w0];
  *p0 &= ~(1ULL << b0);
  if (*p0 == 0) {
    uint32_t w1 = w0 >> 6;
    uint32_t b1 = w0 & 63;
    uint64_t *p1 = &g_vram.l1[g_vram.l1_off[ord] + w1];
    *p1 &= ~(1ULL << b1);
    if (*p1 == 0) {
      uint32_t w2 = w1 >> 6;
      uint32_t b2 = w1 & 63;
      g_vram.l2[ord][w2] &= ~(1ULL << b2);
    }
  }
}

static int buddy_find_free(int ord, uint64_t *idx_out) {
  for (uint32_t w2 = 0; w2 < NV_BUDDY_L2_WORDS; w2++) {
    uint64_t m2 = g_vram.l2[ord][w2];
    if (!m2) continue;
    int b2 = __builtin_ctzll(m2);
    uint32_t w1 = (w2 << 6) | (uint32_t)b2;
    uint64_t m1 = g_vram.l1[g_vram.l1_off[ord] + w1];
    if (!m1) continue;
    int b1 = __builtin_ctzll(m1);
    uint32_t w0 = (w1 << 6) | (uint32_t)b1;
    uint64_t m0 = g_vram.l0[g_vram.l0_off[ord] + w0];
    if (!m0) continue;
    int b0 = __builtin_ctzll(m0);
    *idx_out = ((uint64_t)w0 << 6) | (uint64_t)b0;
    return 1;
  }
  return 0;
}

/* Free one block of `1 << ord` chunks at chunk index `idx`, coalescing up. */
static void buddy_free_block(int ord, uint64_t idx) {
  while (ord < NV_VRAM_MAX_ORDER) {
    uint64_t buddy = idx ^ 1ULL;
    uint64_t max_idx = NV_VRAM_MAX_CHUNKS >> ord;
    if (buddy >= max_idx || !buddy_test(ord, buddy))
      break;
    buddy_clear(ord, buddy);
    idx >>= 1;
    ord++;
  }
  buddy_set(ord, idx);
}

/* Free an arbitrary contiguous span of 64 KiB chunks [start, start + count). */
static void buddy_free_chunks(uint64_t start, uint64_t count) {
  while (count > 0) {
    int ord = 0;
    while (ord < NV_VRAM_MAX_ORDER) {
      uint64_t next_sz = 1ULL << (ord + 1);
      if (next_sz > count || (start & (next_sz - 1)) != 0)
        break;
      ord++;
    }
    uint64_t blk_chunks = 1ULL << ord;
    buddy_free_block(ord, start >> ord);
    start += blk_chunks;
    count -= blk_chunks;
  }
}

/* Allocate `nchunks` aligned to `align_chunks` (power of 2) via Tier 1 buddy. */
static int buddy_alloc_chunks(uint64_t nchunks, uint64_t align_chunks,
                              uint64_t *chunk_out) {
  uint64_t target = nchunks > align_chunks ? nchunks : align_chunks;
  int req_ord = 0;
  while ((1ULL << req_ord) < target) {
    req_ord++;
    if (req_ord > NV_VRAM_MAX_ORDER)
      return -ENOMEM;
  }

  int found_ord = -1;
  uint64_t idx = 0;
  for (int o = req_ord; o <= NV_VRAM_MAX_ORDER; o++) {
    if (buddy_find_free(o, &idx)) {
      found_ord = o;
      break;
    }
  }
  if (found_ord < 0)
    return -ENOMEM;

  buddy_clear(found_ord, idx);
  while (found_ord > req_ord) {
    found_ord--;
    idx <<= 1;
    buddy_set(found_ord, idx | 1ULL);
  }

  uint64_t start = idx << req_ord;
  uint64_t got_chunks = 1ULL << req_ord;
  if (got_chunks > nchunks)
    buddy_free_chunks(start + nchunks, got_chunks - nchunks);

  *chunk_out = start;
  return 0;
}

static inline void sub_bmp_set(uint64_t cidx, int v) {
  uint32_t w = (uint32_t)(cidx >> 6);
  uint32_t b = (uint32_t)(cidx & 63);
  if (v)
    g_vram.sub_bmp[w] |= (1ULL << b);
  else
    g_vram.sub_bmp[w] &= ~(1ULL << b);
}

static inline int sub_bmp_test(uint64_t cidx) {
  uint32_t w = (uint32_t)(cidx >> 6);
  uint32_t b = (uint32_t)(cidx & 63);
  return (g_vram.sub_bmp[w] & (1ULL << b)) != 0;
}

static int vram_alloc_4k_locked(uint64_t n4k, uint64_t align_4k,
                                uint64_t *phys_out) {
  uint16_t run_mask = (uint16_t)((1u << n4k) - 1u);

  for (uint32_t i = 0; i < NV_VRAM_SUB_MAX; i++) {
    uint32_t idx = (g_vram.sub_hint + i) % NV_VRAM_SUB_MAX;
    struct vram_sub_chunk *sc = &g_vram.subs[idx];
    if (!sc->used || sc->free_mask == 0)
      continue;
    for (uint32_t bit = 0; bit + n4k <= 16u; bit += align_4k) {
      uint16_t m = (uint16_t)(run_mask << bit);
      if ((sc->free_mask & m) == m) {
        sc->free_mask &= (uint16_t)~m;
        g_vram.sub_hint = idx;
        g_vram.free_bytes -= n4k * 4096ULL;
        *phys_out = ((uint64_t)sc->chunk_idx << NV_VRAM_CHUNK_SHIFT) +
                    ((uint64_t)bit << 12);
        return 0;
      }
    }
  }

  /* Need a fresh 64 KiB chunk from Tier 1 */
  int free_slot = -1;
  for (uint32_t i = 0; i < NV_VRAM_SUB_MAX; i++) {
    if (!g_vram.subs[i].used) {
      free_slot = (int)i;
      break;
    }
  }
  uint64_t chunk_idx = 0;
  if (buddy_alloc_chunks(1, 1, &chunk_idx) != 0)
    return -ENOMEM;

  if (free_slot < 0) {
    /* Sub-chunk table full: hand out the full 64 KiB chunk directly */
    g_vram.free_bytes -= NV_VRAM_CHUNK_SIZE;
    *phys_out = chunk_idx << NV_VRAM_CHUNK_SHIFT;
    return 0;
  }

  struct vram_sub_chunk *sc = &g_vram.subs[free_slot];
  sc->used = 1;
  sc->chunk_idx = (uint32_t)chunk_idx;
  sc->free_mask = (uint16_t)(0xFFFFu & ~run_mask);
  sub_bmp_set(chunk_idx, 1);
  g_vram.sub_hint = (uint32_t)free_slot;
  g_vram.free_bytes -= n4k * 4096ULL;
  *phys_out = chunk_idx << NV_VRAM_CHUNK_SHIFT;
  return 0;
}

void nv_vram_reset(void) {
  spinlock_init(&g_vram.lock);
  spinlock_init(&g_gart_lock);
  g_vram.initialized = 0;
  g_vram.usable_base = 0;
  g_vram.usable_top = 0;
  g_vram.total_bytes = 0;
  g_vram.free_bytes = 0;
  g_vram.sub_hint = 0;
  for (uint32_t i = 0; i < NV_BUDDY_L0_TOTAL; i++) g_vram.l0[i] = 0;
  for (uint32_t i = 0; i < NV_BUDDY_L1_TOTAL; i++) g_vram.l1[i] = 0;
  for (int o = 0; o <= NV_VRAM_MAX_ORDER; o++)
    for (uint32_t w = 0; w < NV_BUDDY_L2_WORDS; w++)
      g_vram.l2[o][w] = 0;
  for (uint32_t i = 0; i < NV_VRAM_MAX_CHUNKS / 64; i++) g_vram.sub_bmp[i] = 0;
  for (uint32_t i = 0; i < NV_VRAM_SUB_MAX; i++) {
    g_vram.subs[i].used = 0;
    g_vram.subs[i].chunk_idx = 0;
    g_vram.subs[i].free_mask = 0;
  }
  vram_layout_init();
}

int nv_vram_init_regions(const struct nv_fb_region *regs, uint32_t count) {
  if (!regs || count == 0)
    return -EINVAL;
  nv_vram_reset();

  uint64_t max_cap = NV_VRAM_MAX_CHUNKS * NV_VRAM_CHUNK_SIZE;
  uint64_t min_base = ~0ULL, max_top = 0;
  uint64_t total = 0;

  for (uint32_t i = 0; i < count; i++) {
    uint64_t base = regs[i].base;
    uint64_t size = regs[i].size;
    /* Never hand out VRAM physical offset 0 so phys==0 remains a valid sentinel. */
    if (base < NV_VRAM_CHUNK_SIZE) {
      uint64_t skip = NV_VRAM_CHUNK_SIZE - base;
      if (size <= skip)
        continue;
      base = NV_VRAM_CHUNK_SIZE;
      size -= skip;
    }
    if (size < NV_VRAM_CHUNK_SIZE)
      continue;
    uint64_t top = base + size;
    if (top > max_cap)
      top = max_cap;
    base = (base + NV_VRAM_CHUNK_SIZE - 1ULL) & ~(NV_VRAM_CHUNK_SIZE - 1ULL);
    top &= ~(NV_VRAM_CHUNK_SIZE - 1ULL);
    if (top <= base)
      continue;

    uint64_t c0 = base >> NV_VRAM_CHUNK_SHIFT;
    uint64_t c1 = top >> NV_VRAM_CHUNK_SHIFT;
    buddy_free_chunks(c0, c1 - c0);
    total += (top - base);
    if (base < min_base) min_base = base;
    if (top > max_top) max_top = top;
  }

  if (total == 0)
    return -ENOMEM;

  g_vram.usable_base = min_base;
  g_vram.usable_top = max_top;
  g_vram.total_bytes = total;
  g_vram.free_bytes = total;
  g_vram.initialized = 1;
  return 0;
}

int nv_vram_init(uint64_t usable_base, uint64_t usable_size) {
  struct nv_fb_region reg = { usable_base, usable_size };
  return nv_vram_init_regions(&reg, 1);
}

int nv_vram_alloc(uint64_t size, uint64_t align, uint64_t *phys_out) {
  if (!phys_out || size == 0)
    return -EINVAL;
  if (align == 0)
    align = NV_PAGE_4K;
  /* Power-of-2 check on align */
  if (align & (align - 1))
    return -EINVAL;
  if (align < NV_PAGE_4K)
    align = NV_PAGE_4K;

  uint64_t fl = spinlock_acquire_irqsave(&g_vram.lock);
  if (!g_vram.initialized) {
    spinlock_release_irqrestore(&g_vram.lock, fl);
    return -ENODEV;
  }

  /* Sub-64 KiB allocations with <= 32 KiB alignment go through Tier 2 */
  if (size < NV_VRAM_CHUNK_SIZE && align < NV_VRAM_CHUNK_SIZE) {
    uint64_t aligned_sz = (size + 4095ULL) & ~4095ULL;
    if (aligned_sz < NV_VRAM_CHUNK_SIZE) {
      uint64_t n4k = aligned_sz >> 12;
      uint64_t a4k = align >> 12;
      int rc = vram_alloc_4k_locked(n4k, a4k, phys_out);
      spinlock_release_irqrestore(&g_vram.lock, fl);
      return rc;
    }
  }

  if (align < NV_VRAM_CHUNK_SIZE)
    align = NV_VRAM_CHUNK_SIZE;
  uint64_t nchunks = (size + NV_VRAM_CHUNK_SIZE - 1ULL) >> NV_VRAM_CHUNK_SHIFT;
  uint64_t achunks = align >> NV_VRAM_CHUNK_SHIFT;
  uint64_t chunk_idx = 0;
  int rc = buddy_alloc_chunks(nchunks, achunks, &chunk_idx);
  if (rc == 0) {
    g_vram.free_bytes -= nchunks * NV_VRAM_CHUNK_SIZE;
    *phys_out = chunk_idx << NV_VRAM_CHUNK_SHIFT;
  }
  spinlock_release_irqrestore(&g_vram.lock, fl);
  return rc;
}

void nv_vram_free(uint64_t phys, uint64_t size) {
  if (size == 0)
    return;
  uint64_t fl = spinlock_acquire_irqsave(&g_vram.lock);
  if (!g_vram.initialized) {
    spinlock_release_irqrestore(&g_vram.lock, fl);
    return;
  }

  uint64_t cidx = phys >> NV_VRAM_CHUNK_SHIFT;
  if (cidx < NV_VRAM_MAX_CHUNKS && sub_bmp_test(cidx) && size < NV_VRAM_CHUNK_SIZE) {
    uint64_t aligned_sz = (size + 4095ULL) & ~4095ULL;
    uint32_t n4k = (uint32_t)(aligned_sz >> 12);
    uint32_t bit0 = (uint32_t)((phys & (NV_VRAM_CHUNK_SIZE - 1ULL)) >> 12);
    if (bit0 + n4k <= 16u) {
      uint16_t m = (uint16_t)(((1u << n4k) - 1u) << bit0);
      for (uint32_t i = 0; i < NV_VRAM_SUB_MAX; i++) {
        struct vram_sub_chunk *sc = &g_vram.subs[i];
        if (sc->used && sc->chunk_idx == (uint32_t)cidx) {
          uint16_t newly_freed = (uint16_t)(m & ~sc->free_mask);
          sc->free_mask |= m;
          g_vram.free_bytes += (uint64_t)__builtin_popcount((unsigned)newly_freed) * 4096ULL;
          if (sc->free_mask == 0xFFFFu) {
            sc->used = 0;
            sc->chunk_idx = 0;
            sc->free_mask = 0;
            sub_bmp_set(cidx, 0);
            buddy_free_chunks(cidx, 1);
          }
          spinlock_release_irqrestore(&g_vram.lock, fl);
          return;
        }
      }
    }
  }

  uint64_t nchunks = (size + NV_VRAM_CHUNK_SIZE - 1ULL) >> NV_VRAM_CHUNK_SHIFT;
  if (cidx + nchunks <= NV_VRAM_MAX_CHUNKS) {
    buddy_free_chunks(cidx, nchunks);
    g_vram.free_bytes += nchunks * NV_VRAM_CHUNK_SIZE;
    if (g_vram.free_bytes > g_vram.total_bytes)
      g_vram.free_bytes = g_vram.total_bytes;
  }
  spinlock_release_irqrestore(&g_vram.lock, fl);
}

uint64_t nv_vram_total_bytes(void) {
  return g_vram.total_bytes;
}

uint64_t nv_vram_free_bytes(void) {
  uint64_t fl = spinlock_acquire_irqsave(&g_vram.lock);
  uint64_t v = g_vram.free_bytes;
  spinlock_release_irqrestore(&g_vram.lock, fl);
  return v;
}

uint64_t nv_vram_used_bytes(void) {
  uint64_t fl = spinlock_acquire_irqsave(&g_vram.lock);
  uint64_t v = g_vram.total_bytes > g_vram.free_bytes
                   ? g_vram.total_bytes - g_vram.free_bytes
                   : 0;
  spinlock_release_irqrestore(&g_vram.lock, fl);
  return v;
}

/* ---- Coherent GART System Memory Allocator ------------------------------- */
static void zero_phys_pages(uint64_t phys, uint64_t npages) {
  for (uint64_t i = 0; i < npages; i++) {
    volatile uint64_t *p = (volatile uint64_t *)phys_to_virt(phys + (i << 12));
    for (int k = 0; k < 512; k++)
      p[k] = 0;
  }
}

int nv_gart_alloc(uint64_t size, int contig, struct nv_gart_bo *bo) {
  if (!bo || size == 0)
    return -EINVAL;
  uint64_t aligned = (size + 4095ULL) & ~4095ULL;
  uint64_t npages = aligned >> 12;
  if (npages > (512ULL * 512ULL)) /* 1 GiB cap per single GART BO */
    return -ENOMEM;

  bo->size = aligned;
  bo->npages = npages;
  bo->contig = contig ? 1 : 0;
  bo->contig_phys = 0;
  bo->dir_phys = 0;
  for (int i = 0; i < 16; i++)
    bo->inline_pages[i] = 0;

  if (contig) {
    uint64_t phys = 0;
#ifndef NV_HOST_TEST
    if (npages >= 16 && npages <= 512) {
      /* 64K-align runs of >= 64 KiB so they can use 64K GPU PTEs: take 15
       * spare frames, then return the unaligned head and tail. */
      uint64_t extra = 15;
      uint64_t raw = frame_alloc_contig((int)(npages + extra));
      if (raw) {
        uint64_t al = (raw + 0xFFFFULL) & ~0xFFFFULL;
        for (uint64_t p = raw; p < al; p += 4096ULL)
          frame_free(p);
        for (uint64_t p = al + (npages << 12); p < raw + ((npages + extra) << 12);
             p += 4096ULL)
          frame_free(p);
        phys = al;
      }
    }
#endif
    if (!phys)
      phys = frame_alloc_contig((int)npages);
    if (!phys) {
      bo->npages = 0;
      bo->size = 0;
      return -ENOMEM;
    }
    zero_phys_pages(phys, npages);
    bo->contig_phys = phys;
  } else if (npages <= 16) {
    for (uint64_t i = 0; i < npages; i++) {
      uint64_t p = frame_alloc_zeroed();
      if (!p) {
        for (uint64_t j = 0; j < i; j++)
          frame_free(bo->inline_pages[j]);
        bo->npages = 0;
        bo->size = 0;
        return -ENOMEM;
      }
      bo->inline_pages[i] = p;
    }
  } else {
    uint64_t dir = frame_alloc_zeroed();
    if (!dir) {
      bo->npages = 0;
      bo->size = 0;
      return -ENOMEM;
    }
    bo->dir_phys = dir;
    uint64_t *dir_va = (uint64_t *)phys_to_virt(dir);
    uint64_t nleaves = (npages + 511ULL) >> 9;
    for (uint64_t l = 0; l < nleaves; l++) {
      uint64_t leaf = frame_alloc_zeroed();
      if (!leaf) {
        nv_gart_free(bo);
        return -ENOMEM;
      }
      dir_va[l] = leaf;
      uint64_t *leaf_va = (uint64_t *)phys_to_virt(leaf);
      uint64_t rem = npages - (l << 9);
      uint64_t cnt = rem > 512 ? 512 : rem;
      for (uint64_t j = 0; j < cnt; j++) {
        uint64_t p = frame_alloc_zeroed();
        if (!p) {
          nv_gart_free(bo);
          return -ENOMEM;
        }
        leaf_va[j] = p;
      }
    }
  }

  uint64_t fl = spinlock_acquire_irqsave(&g_gart_lock);
  g_gart_used_bytes += aligned;
  spinlock_release_irqrestore(&g_gart_lock, fl);
  return 0;
}

void nv_gart_free(struct nv_gart_bo *bo) {
  if (!bo || bo->npages == 0)
    return;

  uint64_t freed_bytes = bo->size;
  if (bo->contig) {
    if (bo->contig_phys) {
      for (uint64_t i = 0; i < bo->npages; i++)
        frame_free(bo->contig_phys + (i << 12));
    }
  } else if (bo->npages <= 16) {
    for (uint64_t i = 0; i < bo->npages; i++) {
      if (bo->inline_pages[i])
        frame_free(bo->inline_pages[i]);
      bo->inline_pages[i] = 0;
    }
  } else if (bo->dir_phys) {
    uint64_t *dir_va = (uint64_t *)phys_to_virt(bo->dir_phys);
    uint64_t nleaves = (bo->npages + 511ULL) >> 9;
    for (uint64_t l = 0; l < nleaves; l++) {
      if (!dir_va[l])
        continue;
      uint64_t *leaf_va = (uint64_t *)phys_to_virt(dir_va[l]);
      for (uint64_t j = 0; j < 512; j++) {
        if (leaf_va[j])
          frame_free(leaf_va[j]);
      }
      frame_free(dir_va[l]);
    }
    frame_free(bo->dir_phys);
  }

  bo->dir_phys = 0;
  bo->contig_phys = 0;
  bo->npages = 0;
  bo->size = 0;

  uint64_t fl = spinlock_acquire_irqsave(&g_gart_lock);
  if (g_gart_used_bytes >= freed_bytes)
    g_gart_used_bytes -= freed_bytes;
  else
    g_gart_used_bytes = 0;
  spinlock_release_irqrestore(&g_gart_lock, fl);
}

uint64_t nv_gart_page_phys(const struct nv_gart_bo *bo, uint64_t page_idx) {
  if (!bo || page_idx >= bo->npages)
    return 0;
  if (bo->contig)
    return bo->contig_phys + (page_idx << 12);
  if (bo->npages <= 16)
    return bo->inline_pages[page_idx];
  if (!bo->dir_phys)
    return 0;
  const uint64_t *dir_va = (const uint64_t *)phys_to_virt(bo->dir_phys);
  uint64_t leaf = dir_va[page_idx >> 9];
  if (!leaf)
    return 0;
  const uint64_t *leaf_va = (const uint64_t *)phys_to_virt(leaf);
  return leaf_va[page_idx & 511ULL];
}

uint64_t nv_gart_total_bytes(void) {
#ifdef NV_HOST_TEST
  return nv_host_frame_free_bytes();
#else
  return (uint64_t)frame_total_count() * FRAME_SIZE;
#endif
}

uint64_t nv_gart_used_bytes(void) {
  uint64_t fl = spinlock_acquire_irqsave(&g_gart_lock);
  uint64_t v = g_gart_used_bytes;
  spinlock_release_irqrestore(&g_gart_lock, fl);
  return v;
}

#endif /* __x86_64__ || NV_HOST_TEST */
