/*
 * nv_vram.c - 48 GiB VRAM buddy allocator (4K / 64K / 2M+ aligned) and
 * coherent GART system-memory BO allocator for AD102 (RTX 6000 Ada).
 *
 * Design:
 *   - Multi-region two-tier buddy allocator covering up to 64 GiB of VRAM:
 *       Tier 1: 64 KiB .. 16 GiB 3-level hierarchical bitset buddy (orders
 *               0..18). Each order tracks free blocks in `l0`, summarized by
 *               `l1` and `l2` for O(1) lowest-free lookup via `__builtin_ctzll`.
 *               `nv_vram_init_regions()` seeds arbitrary disjoint usable FB
 *               extents reported by GSP-RM while skipping `[0, 64 KiB)` so
 *               `phys == 0` remains an unambiguous null sentinel. Exact-size
 *               tail trimming returns unused power-of-2 remainders immediately
 *               so large allocations (e.g. 300 MiB) do not waste memory, and
 *               frees coalesce back up to 16 GiB.
 *       Tier 2: 4 KiB sub-page allocator carving 64 KiB chunks into 16x4 KiB
 *               slots when `size < 64 KiB` and `align <= 32 KiB`. Once all 16
 *               slots are freed, the chunk returns to Tier 1 and coalesces.
 *   - Coherent GART sysmem allocator backed by zeroed 4 KiB host frames:
 *       * Contiguous BOs (`contig != 0`) for GPFIFO/USERD/kpush; runs of
 *         64 KiB..2 MiB over-allocate 15 spare frames and trim unaligned head
 *         and tail frames to guarantee 64 KiB alignment for 64 KiB GPU PTEs.
 *       * Scatter-gather BOs store up to `NV_GART_INLINE_PAGES` (16 = 64 KiB)
 *         page physical addresses inline inside `struct nv_gart_bo`, switching
 *         to a 2-level 512x512 directory (<= 1 GiB) and a 3-level
 *         root->mid->leaf directory (> 1 GiB, up to 16 GiB per BO).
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

/* ---- Shared bitset / page constants -------------------------------------- */
static constexpr uint32_t NV_U64_BITS      = 64U;
static constexpr uint32_t NV_U64_BIT_SHIFT = 6U;
static constexpr uint32_t NV_U64_BIT_MASK  = NV_U64_BITS - 1U;

static constexpr uint32_t NV_PAGE_4K_SHIFT  = 12U;
static constexpr uint64_t NV_PAGE_4K_MASK   = NV_PAGE_4K - 1ULL;
static constexpr uint32_t NV_PAGE_4K_QWORDS =
    (uint32_t)(NV_PAGE_4K / sizeof(uint64_t));

/* ---- 64 GiB VRAM Buddy Constants ----------------------------------------- */
static constexpr uint32_t NV_VRAM_CHUNK_SHIFT     = 16U;
static constexpr uint64_t NV_VRAM_CHUNK_SIZE      = (1ULL << NV_VRAM_CHUNK_SHIFT); /* 64 KiB */
static constexpr uint64_t NV_VRAM_CHUNK_MASK      = NV_VRAM_CHUNK_SIZE - 1ULL;
static constexpr int      NV_VRAM_MAX_ORDER       = 18;  /* 64 KiB << 18 = 16 GiB max block */
static constexpr uint32_t NV_VRAM_MAX_CHUNK_SHIFT = 20U; /* 64 GiB / 64 KiB = 1M chunks */
static constexpr uint64_t NV_VRAM_MAX_CHUNKS      = (1ULL << NV_VRAM_MAX_CHUNK_SHIFT);
static constexpr uint64_t NV_VRAM_ADDR_MAX        = ~0ULL;

/*
 * Total u64 words across buddy orders 0..18:
 *   l0: order 0 = 16384, order 1 = 8192, ..., order 13 = 2, orders 14..18 = 1
 *       => 32771 words (padded to 32776).
 *   l1: 1 summary bit per l0 word => 532 words.
 *   l2: 1 summary bit per l1 word (at most 256 l1 words at order 0 => 4 words).
 */
static constexpr uint32_t NV_BUDDY_L0_TOTAL = 32776U;
static constexpr uint32_t NV_BUDDY_L1_TOTAL = 532U;
static constexpr uint32_t NV_BUDDY_L2_WORDS = 4U;

/* ---- Tier 2 4 KiB Sub-Chunk Constants ------------------------------------ */
static constexpr uint32_t NV_VRAM_SUB_MAX             = 4096U;
static constexpr uint32_t NV_VRAM_SUB_BMP_WORDS       =
    (uint32_t)(NV_VRAM_MAX_CHUNKS / NV_U64_BITS);
static constexpr uint32_t NV_VRAM_SUB_PAGES_PER_CHUNK =
    (uint32_t)(NV_VRAM_CHUNK_SIZE / NV_PAGE_4K); /* 16 x 4 KiB pages */
static constexpr uint16_t NV_VRAM_SUB_ALL_FREE_MASK   = 0xFFFFU;

/* ---- Coherent GART 2-Level / 3-Level Page Directory Constants ------------ */
static constexpr uint32_t NV_GART_LEAF_SHIFT   = 9U; /* 512 uint64_t entries per 4 KiB page */
static constexpr uint64_t NV_GART_LEAF_ENTRIES = (1ULL << NV_GART_LEAF_SHIFT);
static constexpr uint64_t NV_GART_LEAF_MASK    = NV_GART_LEAF_ENTRIES - 1ULL;
static constexpr uint32_t NV_GART_L2_SHIFT     = NV_GART_LEAF_SHIFT * 2U; /* 18: 262,144 pages = 1 GiB */
static constexpr uint64_t NV_GART_L2_MAX_PAGES =
    NV_GART_LEAF_ENTRIES * NV_GART_LEAF_ENTRIES; /* 512 x 512 = 262,144 pages = 1 GiB */
static constexpr uint64_t NV_GART_MAX_PAGES    =
    16ULL * NV_GART_L2_MAX_PAGES; /* 4,194,304 pages = 16 GiB (matches 16 GiB VRAM max order) */

#ifndef NV_HOST_TEST
/* Contiguous GART runs in [64 KiB, 2 MiB] are over-allocated by 15 frames and
 * trimmed to a 64 KiB boundary so they can back 64 KiB GPU LPT entries. */
static constexpr uint64_t NV_GART_ALIGN64K_MIN_PAGES   = NV_PAGE_64K / NV_PAGE_4K;
static constexpr uint64_t NV_GART_ALIGN64K_MAX_PAGES   = 512ULL; /* 2 MiB */
static constexpr uint64_t NV_GART_ALIGN64K_EXTRA_PAGES =
    NV_GART_ALIGN64K_MIN_PAGES - 1ULL;
static constexpr uint64_t NV_PAGE_64K_MASK             = NV_PAGE_64K - 1ULL;
#endif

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
  uint64_t sub_bmp[NV_VRAM_SUB_BMP_WORDS];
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
    uint32_t w0 = (uint32_t)((bits + NV_U64_BIT_MASK) / NV_U64_BITS);
    uint32_t w1 = (w0 + NV_U64_BIT_MASK) / NV_U64_BITS;
    g_vram.l0_off[ord] = o0;
    g_vram.l0_words[ord] = w0;
    g_vram.l1_off[ord] = o1;
    g_vram.l1_words[ord] = w1;
    o0 += w0;
    o1 += w1;
  }
}

static inline int buddy_test(int ord, uint64_t idx) {
  uint32_t w = (uint32_t)(idx >> NV_U64_BIT_SHIFT);
  uint32_t b = (uint32_t)(idx & NV_U64_BIT_MASK);
  return (g_vram.l0[g_vram.l0_off[ord] + w] & (1ULL << b)) != 0;
}

static inline void buddy_set(int ord, uint64_t idx) {
  uint32_t w0 = (uint32_t)(idx >> NV_U64_BIT_SHIFT);
  uint32_t b0 = (uint32_t)(idx & NV_U64_BIT_MASK);
  uint64_t *p0 = &g_vram.l0[g_vram.l0_off[ord] + w0];
  uint64_t old0 = *p0;
  *p0 = old0 | (1ULL << b0);
  if (old0 == 0) {
    uint32_t w1 = w0 >> NV_U64_BIT_SHIFT;
    uint32_t b1 = w0 & NV_U64_BIT_MASK;
    uint64_t *p1 = &g_vram.l1[g_vram.l1_off[ord] + w1];
    uint64_t old1 = *p1;
    *p1 = old1 | (1ULL << b1);
    if (old1 == 0) {
      uint32_t w2 = w1 >> NV_U64_BIT_SHIFT;
      uint32_t b2 = w1 & NV_U64_BIT_MASK;
      g_vram.l2[ord][w2] |= (1ULL << b2);
    }
  }
}

static inline void buddy_clear(int ord, uint64_t idx) {
  uint32_t w0 = (uint32_t)(idx >> NV_U64_BIT_SHIFT);
  uint32_t b0 = (uint32_t)(idx & NV_U64_BIT_MASK);
  uint64_t *p0 = &g_vram.l0[g_vram.l0_off[ord] + w0];
  *p0 &= ~(1ULL << b0);
  if (*p0 == 0) {
    uint32_t w1 = w0 >> NV_U64_BIT_SHIFT;
    uint32_t b1 = w0 & NV_U64_BIT_MASK;
    uint64_t *p1 = &g_vram.l1[g_vram.l1_off[ord] + w1];
    *p1 &= ~(1ULL << b1);
    if (*p1 == 0) {
      uint32_t w2 = w1 >> NV_U64_BIT_SHIFT;
      uint32_t b2 = w1 & NV_U64_BIT_MASK;
      g_vram.l2[ord][w2] &= ~(1ULL << b2);
    }
  }
}

static int buddy_find_free(int ord, uint64_t *idx_out) {
  for (uint32_t w2 = 0; w2 < NV_BUDDY_L2_WORDS; w2++) {
    uint64_t m2 = g_vram.l2[ord][w2];
    if (!m2) continue;
    int b2 = __builtin_ctzll(m2);
    uint32_t w1 = (w2 << NV_U64_BIT_SHIFT) | (uint32_t)b2;
    uint64_t m1 = g_vram.l1[g_vram.l1_off[ord] + w1];
    if (!m1) continue;
    int b1 = __builtin_ctzll(m1);
    uint32_t w0 = (w1 << NV_U64_BIT_SHIFT) | (uint32_t)b1;
    uint64_t m0 = g_vram.l0[g_vram.l0_off[ord] + w0];
    if (!m0) continue;
    int b0 = __builtin_ctzll(m0);
    *idx_out = ((uint64_t)w0 << NV_U64_BIT_SHIFT) | (uint64_t)b0;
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

  /* Return unused tail chunks immediately to avoid power-of-2 internal waste. */
  uint64_t start = idx << req_ord;
  uint64_t got_chunks = 1ULL << req_ord;
  if (got_chunks > nchunks)
    buddy_free_chunks(start + nchunks, got_chunks - nchunks);

  *chunk_out = start;
  return 0;
}

static inline void sub_bmp_set(uint64_t cidx, int v) {
  uint32_t w = (uint32_t)(cidx >> NV_U64_BIT_SHIFT);
  uint32_t b = (uint32_t)(cidx & NV_U64_BIT_MASK);
  if (v)
    g_vram.sub_bmp[w] |= (1ULL << b);
  else
    g_vram.sub_bmp[w] &= ~(1ULL << b);
}

static inline int sub_bmp_test(uint64_t cidx) {
  uint32_t w = (uint32_t)(cidx >> NV_U64_BIT_SHIFT);
  uint32_t b = (uint32_t)(cidx & NV_U64_BIT_MASK);
  return (g_vram.sub_bmp[w] & (1ULL << b)) != 0;
}

static int vram_alloc_4k_locked(uint64_t n4k, uint64_t align_4k,
                                uint64_t *phys_out) {
  uint16_t run_mask = (uint16_t)((1U << n4k) - 1U);

  for (uint32_t i = 0; i < NV_VRAM_SUB_MAX; i++) {
    uint32_t idx = (g_vram.sub_hint + i) % NV_VRAM_SUB_MAX;
    struct vram_sub_chunk *sc = &g_vram.subs[idx];
    if (!sc->used || sc->free_mask == 0)
      continue;
    for (uint32_t bit = 0; bit + n4k <= NV_VRAM_SUB_PAGES_PER_CHUNK;
         bit += align_4k) {
      uint16_t m = (uint16_t)(run_mask << bit);
      if ((sc->free_mask & m) == m) {
        sc->free_mask &= (uint16_t)~m;
        g_vram.sub_hint = idx;
        g_vram.free_bytes -= n4k * NV_PAGE_4K;
        *phys_out = ((uint64_t)sc->chunk_idx << NV_VRAM_CHUNK_SHIFT) +
                    ((uint64_t)bit << NV_PAGE_4K_SHIFT);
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
  sc->free_mask = (uint16_t)(NV_VRAM_SUB_ALL_FREE_MASK & ~run_mask);
  sub_bmp_set(chunk_idx, 1);
  g_vram.sub_hint = (uint32_t)free_slot;
  g_vram.free_bytes -= n4k * NV_PAGE_4K;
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
  for (uint32_t i = 0; i < NV_VRAM_SUB_BMP_WORDS; i++) g_vram.sub_bmp[i] = 0;
  for (uint32_t i = 0; i < NV_VRAM_SUB_MAX; i++) {
    g_vram.subs[i].used = 0;
    g_vram.subs[i].chunk_idx = 0;
    g_vram.subs[i].free_mask = 0;
  }
  vram_layout_init();
}

/*
 * Seed the buddy allocator from one or more disjoint usable FB regions
 * reported by GSP-RM (e.g. split around reserved firmware/display carveouts on
 * 48 GiB AD102). The first 64 KiB chunk `[0, NV_VRAM_CHUNK_SIZE)` is always
 * excluded so `phys == 0` stays reserved as a null/unallocated sentinel.
 */
int nv_vram_init_regions(const struct nv_fb_region *regs, uint32_t count) {
  if (!regs || count == 0)
    return -EINVAL;
  nv_vram_reset();

  uint64_t max_cap = NV_VRAM_MAX_CHUNKS * NV_VRAM_CHUNK_SIZE;
  uint64_t min_base = NV_VRAM_ADDR_MAX, max_top = 0;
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
    base = (base + NV_VRAM_CHUNK_MASK) & ~NV_VRAM_CHUNK_MASK;
    top &= ~NV_VRAM_CHUNK_MASK;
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
  if (size > NV_VRAM_MAX_CHUNKS * NV_VRAM_CHUNK_SIZE)
    return -ENOMEM;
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
    uint64_t aligned_sz = (size + NV_PAGE_4K_MASK) & ~NV_PAGE_4K_MASK;
    if (aligned_sz < NV_VRAM_CHUNK_SIZE) {
      uint64_t n4k = aligned_sz >> NV_PAGE_4K_SHIFT;
      uint64_t a4k = align >> NV_PAGE_4K_SHIFT;
      int rc = vram_alloc_4k_locked(n4k, a4k, phys_out);
      spinlock_release_irqrestore(&g_vram.lock, fl);
      return rc;
    }
  }

  if (align < NV_VRAM_CHUNK_SIZE)
    align = NV_VRAM_CHUNK_SIZE;
  uint64_t nchunks = (size + NV_VRAM_CHUNK_MASK) >> NV_VRAM_CHUNK_SHIFT;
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
    uint64_t aligned_sz = (size + NV_PAGE_4K_MASK) & ~NV_PAGE_4K_MASK;
    uint32_t n4k = (uint32_t)(aligned_sz >> NV_PAGE_4K_SHIFT);
    uint32_t bit0 = (uint32_t)((phys & NV_VRAM_CHUNK_MASK) >> NV_PAGE_4K_SHIFT);
    if (bit0 + n4k <= NV_VRAM_SUB_PAGES_PER_CHUNK) {
      uint16_t m = (uint16_t)(((1U << n4k) - 1U) << bit0);
      for (uint32_t i = 0; i < NV_VRAM_SUB_MAX; i++) {
        struct vram_sub_chunk *sc = &g_vram.subs[i];
        if (sc->used && sc->chunk_idx == (uint32_t)cidx) {
          uint16_t newly_freed = (uint16_t)(m & ~sc->free_mask);
          sc->free_mask |= m;
          g_vram.free_bytes +=
              (uint64_t)__builtin_popcount((unsigned)newly_freed) * NV_PAGE_4K;
          if (sc->free_mask == NV_VRAM_SUB_ALL_FREE_MASK) {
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

  uint64_t nchunks = (size + NV_VRAM_CHUNK_MASK) >> NV_VRAM_CHUNK_SHIFT;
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
static constexpr uint64_t NV_GART_TLB_POLL_MASK = 63ULL; /* service TLB shootdowns every 64 pages */

static inline void nv_vram_tlb_poll(void) {
#ifndef NV_HOST_TEST
  extern void vm_arch_tlb_poll(void);
  vm_arch_tlb_poll();
#endif
}

static void zero_phys_pages(uint64_t phys, uint64_t npages) {
  for (uint64_t i = 0; i < npages; i++) {
    if ((i & NV_GART_TLB_POLL_MASK) == 0ULL && i != 0ULL)
      nv_vram_tlb_poll();
    volatile uint64_t *p =
        (volatile uint64_t *)phys_to_virt(phys + (i << NV_PAGE_4K_SHIFT));
    for (uint32_t k = 0; k < NV_PAGE_4K_QWORDS; k++)
      p[k] = 0;
  }
}

static void gart_free_l2_dir(uint64_t dir_phys, uint64_t npages) {
  if (!dir_phys)
    return;
  uint64_t *dir_va = (uint64_t *)phys_to_virt(dir_phys);
  uint64_t nleaves = (npages + NV_GART_LEAF_MASK) >> NV_GART_LEAF_SHIFT;
  if (nleaves > NV_GART_LEAF_ENTRIES)
    nleaves = NV_GART_LEAF_ENTRIES;
  for (uint64_t l = 0; l < nleaves; l++) {
    if (!dir_va[l])
      continue;
    uint64_t *leaf_va = (uint64_t *)phys_to_virt(dir_va[l]);
    for (uint64_t j = 0; j < NV_GART_LEAF_ENTRIES; j++) {
      if ((j & NV_GART_TLB_POLL_MASK) == 0ULL)
        nv_vram_tlb_poll();
      if (leaf_va[j])
        frame_free(leaf_va[j]);
    }
    frame_free(dir_va[l]);
  }
  frame_free(dir_phys);
}

static int gart_alloc_l2_dir(uint64_t npages, uint64_t *dir_out) {
  uint64_t dir = frame_alloc_zeroed();
  if (!dir)
    return -ENOMEM;
  uint64_t *dir_va = (uint64_t *)phys_to_virt(dir);
  uint64_t nleaves = (npages + NV_GART_LEAF_MASK) >> NV_GART_LEAF_SHIFT;
  for (uint64_t l = 0; l < nleaves; l++) {
    uint64_t leaf = frame_alloc_zeroed();
    if (!leaf) {
      gart_free_l2_dir(dir, npages);
      return -ENOMEM;
    }
    dir_va[l] = leaf;
    uint64_t *leaf_va = (uint64_t *)phys_to_virt(leaf);
    uint64_t rem = npages - (l << NV_GART_LEAF_SHIFT);
    uint64_t cnt = rem > NV_GART_LEAF_ENTRIES ? NV_GART_LEAF_ENTRIES : rem;
    for (uint64_t j = 0; j < cnt; j++) {
      if ((j & NV_GART_TLB_POLL_MASK) == 0ULL)
        nv_vram_tlb_poll();
      uint64_t p = frame_alloc_zeroed();
      if (!p) {
        gart_free_l2_dir(dir, npages);
        return -ENOMEM;
      }
      leaf_va[j] = p;
    }
  }
  *dir_out = dir;
  return 0;
}

static void gart_free_backing(struct nv_gart_bo *bo) {
  if (!bo || bo->npages == 0)
    return;

  if (bo->contig) {
    if (bo->contig_phys) {
      for (uint64_t i = 0; i < bo->npages; i++) {
        if ((i & NV_GART_TLB_POLL_MASK) == 0ULL && i != 0ULL)
          nv_vram_tlb_poll();
        frame_free(bo->contig_phys + (i << NV_PAGE_4K_SHIFT));
      }
    }
  } else if (bo->npages <= NV_GART_INLINE_PAGES) {
    for (uint64_t i = 0; i < bo->npages; i++) {
      if (bo->inline_pages[i])
        frame_free(bo->inline_pages[i]);
      bo->inline_pages[i] = 0;
    }
  } else if (bo->dir_phys) {
    if (bo->npages <= NV_GART_L2_MAX_PAGES) {
      gart_free_l2_dir(bo->dir_phys, bo->npages);
    } else {
      uint64_t *root_va = (uint64_t *)phys_to_virt(bo->dir_phys);
      uint64_t nmids = (bo->npages + (NV_GART_L2_MAX_PAGES - 1ULL)) >>
                       NV_GART_L2_SHIFT;
      if (nmids > NV_GART_LEAF_ENTRIES)
        nmids = NV_GART_LEAF_ENTRIES;
      for (uint64_t m = 0; m < nmids; m++) {
        if (!root_va[m])
          continue;
        uint64_t rem = bo->npages - (m << NV_GART_L2_SHIFT);
        uint64_t cnt = rem > NV_GART_L2_MAX_PAGES ? NV_GART_L2_MAX_PAGES : rem;
        gart_free_l2_dir(root_va[m], cnt);
      }
      frame_free(bo->dir_phys);
    }
  }

  bo->dir_phys = 0;
  bo->contig_phys = 0;
  bo->npages = 0;
  bo->size = 0;
}

/*
 * Allocate a zeroed coherent system-memory BO backed by 4 KiB physical frames:
 *   1. `contig != 0`: single physically contiguous span; for runs in
 *      [64 KiB, 2 MiB], over-allocates by 15 spare frames and frees the
 *      unaligned head/tail frames to yield a 64 KiB-aligned base suitable for
 *      64 KiB GPU PTEs (falling back to plain 4 KiB alignment if fragmented).
 *   2. `!contig && npages <= 16`: stores frame addresses inline in `bo` with
 *      zero metadata overhead.
 *   3. `!contig && npages <= 262,144`: allocates a 2-level 512x512 page
 *      directory (`dir_phys -> leaf[512] -> page_phys`, <= 1 GiB).
 *   4. `!contig && npages > 262,144`: allocates a 3-level page directory
 *      (`dir_phys -> mid[512] -> leaf[512] -> page_phys`, up to 16 GiB).
 */
int nv_gart_alloc(uint64_t size, int contig, struct nv_gart_bo *bo) {
  if (!bo || size == 0)
    return -EINVAL;
  if (size > NV_GART_MAX_PAGES * NV_PAGE_4K)
    return -ENOMEM;
  uint64_t aligned = (size + NV_PAGE_4K_MASK) & ~NV_PAGE_4K_MASK;
  uint64_t npages = aligned >> NV_PAGE_4K_SHIFT;
  if (npages > NV_GART_MAX_PAGES)
    return -ENOMEM;

  bo->size = aligned;
  bo->npages = npages;
  bo->contig = contig ? 1 : 0;
  bo->contig_phys = 0;
  bo->dir_phys = 0;
  for (uint32_t i = 0; i < NV_GART_INLINE_PAGES; i++)
    bo->inline_pages[i] = 0;

  if (contig) {
    uint64_t phys = 0;
    int skip_retry = 0;
#ifndef NV_HOST_TEST
    if (npages >= NV_GART_ALIGN64K_MIN_PAGES &&
        npages <= NV_GART_ALIGN64K_MAX_PAGES) {
      /* Over-allocate by 15 frames and trim unaligned head/tail so runs of
       * 64 KiB..2 MiB start on a 64 KiB boundary for 64 KiB GPU PTEs. */
      uint64_t raw =
          frame_alloc_contig((int)(npages + NV_GART_ALIGN64K_EXTRA_PAGES));
      if (raw) {
        uint64_t al = (raw + NV_PAGE_64K_MASK) & ~NV_PAGE_64K_MASK;
        for (uint64_t p = raw; p < al; p += NV_PAGE_4K)
          frame_free(p);
        for (uint64_t p = al + (npages << NV_PAGE_4K_SHIFT);
             p < raw + ((npages + NV_GART_ALIGN64K_EXTRA_PAGES)
                        << NV_PAGE_4K_SHIFT);
             p += NV_PAGE_4K)
          frame_free(p);
        phys = al;
      } else if (npages > NV_GART_ALIGN64K_MIN_PAGES) {
        /* Avoid a second full-RAM bitmap scan under IF=0 frame_lock for >64K
         * optional contiguous GART hints; callers fall back to scattered 4K. */
        skip_retry = 1;
      }
    }
#endif
    if (!phys && !skip_retry)
      phys = frame_alloc_contig((int)npages);
    if (!phys) {
      bo->npages = 0;
      bo->size = 0;
      return -ENOMEM;
    }
    zero_phys_pages(phys, npages);
    bo->contig_phys = phys;
  } else if (npages <= NV_GART_INLINE_PAGES) {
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
  } else if (npages <= NV_GART_L2_MAX_PAGES) {
    uint64_t dir = 0;
    if (gart_alloc_l2_dir(npages, &dir) != 0) {
      bo->npages = 0;
      bo->size = 0;
      return -ENOMEM;
    }
    bo->dir_phys = dir;
  } else {
    uint64_t root = frame_alloc_zeroed();
    if (!root) {
      bo->npages = 0;
      bo->size = 0;
      return -ENOMEM;
    }
    bo->dir_phys = root;
    uint64_t *root_va = (uint64_t *)phys_to_virt(root);
    uint64_t nmids = (npages + (NV_GART_L2_MAX_PAGES - 1ULL)) >>
                     NV_GART_L2_SHIFT;
    for (uint64_t m = 0; m < nmids; m++) {
      uint64_t rem = npages - (m << NV_GART_L2_SHIFT);
      uint64_t cnt = rem > NV_GART_L2_MAX_PAGES ? NV_GART_L2_MAX_PAGES : rem;
      uint64_t mid = 0;
      if (gart_alloc_l2_dir(cnt, &mid) != 0) {
        gart_free_backing(bo);
        return -ENOMEM;
      }
      root_va[m] = mid;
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
  gart_free_backing(bo);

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
    return bo->contig_phys + (page_idx << NV_PAGE_4K_SHIFT);
  if (bo->npages <= NV_GART_INLINE_PAGES)
    return bo->inline_pages[page_idx];
  if (!bo->dir_phys)
    return 0;
  if (bo->npages <= NV_GART_L2_MAX_PAGES) {
    const uint64_t *dir_va = (const uint64_t *)phys_to_virt(bo->dir_phys);
    uint64_t leaf = dir_va[page_idx >> NV_GART_LEAF_SHIFT];
    if (!leaf)
      return 0;
    const uint64_t *leaf_va = (const uint64_t *)phys_to_virt(leaf);
    return leaf_va[page_idx & NV_GART_LEAF_MASK];
  }
  const uint64_t *root_va = (const uint64_t *)phys_to_virt(bo->dir_phys);
  uint64_t mid = root_va[page_idx >> NV_GART_L2_SHIFT];
  if (!mid)
    return 0;
  const uint64_t *mid_va = (const uint64_t *)phys_to_virt(mid);
  uint64_t leaf = mid_va[(page_idx >> NV_GART_LEAF_SHIFT) & NV_GART_LEAF_MASK];
  if (!leaf)
    return 0;
  const uint64_t *leaf_va = (const uint64_t *)phys_to_virt(leaf);
  return leaf_va[page_idx & NV_GART_LEAF_MASK];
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
