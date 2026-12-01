/*
 * nv_capture.c - Asynchronous GPU Copy Engine (CE) 2D capture for HBRDP.
 *
 * Zero impact on non-HBRDP workloads: the kernel VMM, CE channel, and GPU VA
 * caches are lazily initialized only on the first CE capture request. Uses a
 * yielding lock (ylock_t) so interrupts remain enabled across GPU DMA submits
 * and semaphore waits (respecting docs/lock-scope.md).
 */

#ifdef __x86_64__

#include "nv_capture.h"
#include "nv_core.h"
#include "hbrdp.h"
#include "errno.h"
#include "lock.h"
#include "vm.h"

extern void uart_puts(const char *s);
extern void uart_print_hex(uint64_t v);
extern void print_int(int v);

/* ---- Copy Engine Class, Method & Bitfield Constants ---------------------- */

static constexpr uint32_t NV_CAP_ENGINE_COPY0        = 0x00000009U; /* NV2080_ENGINE_TYPE_COPY0 */
static constexpr uint32_t NV_CAP_CE_RM_HANDLE        = 0xC2E00001U;

static constexpr uint32_t NV_CAP_CLS_AMPERE_CE_B     = 0x0000C7B5U;
static constexpr uint32_t NV_CAP_CLS_HOPPER_CE_A     = 0x0000C8B5U;
static constexpr uint32_t NV_CAP_CLS_BLACKWELL_CE_A  = 0x0000C9B5U;
static constexpr uint32_t NV_CAP_CLS_BLACKWELL_CE_B  = 0x0000CAB5U;

static constexpr uint32_t NV_CAP_PUSH_SEC_INC        = 1U;
static constexpr uint32_t NV_CAP_PUSH_SEC_SHIFT      = 29U;
static constexpr uint32_t NV_CAP_PUSH_CNT_SHIFT      = 16U;
static constexpr uint32_t NV_CAP_PUSH_SUBC_SHIFT     = 13U;
static constexpr uint32_t NV_CAP_PUSH_CNT_MASK       = 0x1FFFU;
static constexpr uint32_t NV_CAP_PUSH_SUBC_MASK      = 0x7U;
static constexpr uint32_t NV_CAP_PUSH_MTHD_MASK      = 0xFFFU;

static constexpr uint32_t NV_CAP_MTHD_SET_OBJECT     = 0x0000U;
static constexpr uint32_t NV_CAP_MTHD_LAUNCH_DMA     = 0x0300U;
static constexpr uint32_t NV_CAP_MTHD_OFFSET_IN_HI   = 0x0400U;
static constexpr uint32_t NV_CAP_MTHD_REMAP_CONST_A  = 0x0700U; /* +4=CONST_B, +8=REMAP_COMPONENTS */

static constexpr uint32_t NV_CAP_DMA_NON_PIPELINED   = 2U;
static constexpr uint32_t NV_CAP_DMA_FLUSH_EN        = (1U << 2);
static constexpr uint32_t NV_CAP_DMA_SRC_PITCH       = (1U << 7);
static constexpr uint32_t NV_CAP_DMA_DST_PITCH       = (1U << 8);
static constexpr uint32_t NV_CAP_DMA_REMAP_EN        = (1U << 10);

/*
 * NVA0B5/NVC7B5_SET_REMAP_COMPONENTS (0x0708) for RGBA -> BGRA:
 *   DST_X [2:0]   = SRC_Z (2)  (B)
 *   DST_Y [6:4]   = SRC_Y (1)  (G)
 *   DST_Z [10:8]  = SRC_X (0)  (R)
 *   DST_W [14:12] = SRC_W (3)  (A)
 *   COMPONENT_SIZE [17:16]     = ONE (0 = 1 byte)
 *   NUM_SRC_COMPONENTS [21:20] = FOUR (3)
 *   NUM_DST_COMPONENTS [25:24] = FOUR (3)
 */
static constexpr uint32_t NV_CAP_REMAP_RGBA_TO_BGRA =
    (2U << 0) | (1U << 4) | (0U << 8) | (3U << 12) |
    (0U << 16) | (3U << 20) | (3U << 24);

/* ---- Dedicated Kernel Capture GPU VA Layout ------------------------------ */
/*
 * Keep clear of channel/sync/GR reserved GPU VAs in this VMM:
 *   0x20000000ULL: NV_CHAN_RESERVE_VA (GPFIFO + kpush + gpget_sem, nv_chan.c)
 *   0x30000000ULL: NV_SYNC_SEM_GPU_VA (semaphore pool, nv_core.h)
 *   0x40000000ULL: NV_GR_CTX_VA_DEFAULT_BASE (GR context window, nv_chan.c)
 */
static constexpr uint64_t NV_CAP_PB_VA         = 0x10000000ULL;
static constexpr uint64_t NV_CAP_TEST_VA       = 0x10100000ULL;
static constexpr uint64_t NV_CAP_RING_VA_BASE  = 0x80000000ULL;
static constexpr uint64_t NV_CAP_SLOT_VA_STRIDE = 0x01000000ULL; /* 16 MiB/slot (> 8.3 MiB) */
static constexpr uint64_t NV_CAP_SRC_VA_BASE   = 0x90000000ULL;
static constexpr uint64_t NV_CAP_SRC_VA_STRIDE = 0x04000000ULL; /* 64 MiB/BO */
static constexpr uint32_t NV_CAP_SRC_CACHE_SZ  = 8U;

static constexpr uint64_t NV_CAP_DMA_TIMEOUT_US = 50000ULL; /* 50 ms cap */

struct nv_cap_src_entry {
  uint64_t bo_id;
  uint64_t mapped_size;
  uint64_t lru_tick;
};

static struct {
  int lock_inited;
  ylock_t lock;
  volatile int inited;      /* 0=uninit, 1=ready, -1=failed */
  int remap_ok;
  struct nv_vmm vmm;
  struct nv_channel *ch;
  uint32_t ce_cls;
  struct nv_gart_bo pb_bo;
  uint64_t sem_va;
  uint32_t sem_slot;
  uint64_t sem_seq;
  uint32_t mapped_ring_gen;
  uint8_t  ring_slot_mapped[HBRDP_NUM_SLOTS];
  uint64_t ring_slot_size[HBRDP_NUM_SLOTS];
  struct nv_cap_src_entry src_cache[NV_CAP_SRC_CACHE_SZ];
  uint64_t lru_clock;
} g_cap;

static inline uint32_t cap_push_inc(uint32_t subc, uint32_t mthd, uint32_t cnt) {
  return (NV_CAP_PUSH_SEC_INC << NV_CAP_PUSH_SEC_SHIFT) |
         ((cnt & NV_CAP_PUSH_CNT_MASK) << NV_CAP_PUSH_CNT_SHIFT) |
         ((subc & NV_CAP_PUSH_SUBC_MASK) << NV_CAP_PUSH_SUBC_SHIFT) |
         ((mthd >> 2) & NV_CAP_PUSH_MTHD_MASK);
}

static void cap_ensure_lock(void) {
  if (__atomic_load_n(&g_cap.lock_inited, __ATOMIC_ACQUIRE))
    return;
  ylock_init(&g_cap.lock);
  __atomic_store_n(&g_cap.lock_inited, 1, __ATOMIC_RELEASE);
}

int nv_capture_is_available(void) {
  const struct nv_hw_info *hw = nv_get_hw_info();
  return (hw && hw->ready && hw->gsp_ready) ? 1 : 0;
}

static uint32_t cap_emit_2d_copy(uint32_t *pb, uint32_t ce_cls,
                                 uint64_t src_va, uint64_t dst_va,
                                 uint32_t pitch_in, uint32_t pitch_out,
                                 uint32_t w, uint32_t h, int do_remap) {
  uint32_t n = 0;
  pb[n++] = cap_push_inc(NV_SUBCH_CE, NV_CAP_MTHD_SET_OBJECT, 1U);
  pb[n++] = ce_cls;
  if (do_remap) {
    pb[n++] = cap_push_inc(NV_SUBCH_CE, NV_CAP_MTHD_REMAP_CONST_A, 3U);
    pb[n++] = 0xFFU; /* CONST_A */
    pb[n++] = 0U;    /* CONST_B */
    pb[n++] = NV_CAP_REMAP_RGBA_TO_BGRA;
  }
  /* Contiguous INC_METHOD block: OFFSET_IN_HI/LO, OFFSET_OUT_HI/LO,
   * PITCH_IN, PITCH_OUT, LINE_LENGTH_IN, LINE_COUNT. */
  pb[n++] = cap_push_inc(NV_SUBCH_CE, NV_CAP_MTHD_OFFSET_IN_HI, 8U);
  pb[n++] = (uint32_t)(src_va >> 32);
  pb[n++] = (uint32_t)(src_va & 0xFFFFFFFFULL);
  pb[n++] = (uint32_t)(dst_va >> 32);
  pb[n++] = (uint32_t)(dst_va & 0xFFFFFFFFULL);
  pb[n++] = pitch_in;
  pb[n++] = pitch_out;
  pb[n++] = do_remap ? w : (w * 4U);
  pb[n++] = h;

  uint32_t flags = NV_CAP_DMA_NON_PIPELINED | NV_CAP_DMA_FLUSH_EN |
                   NV_CAP_DMA_SRC_PITCH | NV_CAP_DMA_DST_PITCH;
  if (do_remap) flags |= NV_CAP_DMA_REMAP_EN;
  pb[n++] = cap_push_inc(NV_SUBCH_CE, NV_CAP_MTHD_LAUNCH_DMA, 1U);
  pb[n++] = flags;
  return n;
}

static int cap_selftest_remap_locked(void) {
  struct nv_gart_bo test_bo;
  if (nv_gart_alloc(NV_PAGE_4K, 1, &test_bo) != 0)
    return 0;

  if (nv_mmu_map_range(&g_cap.vmm, NV_CAP_TEST_VA, NV_PAGE_4K, NV_PAGE_4K,
                       NV_MEM_TARGET_SYSMEM, test_bo.contig_phys, &test_bo,
                       0, 0, 0, 0) != 0) {
    nv_gart_free(&test_bo);
    return 0;
  }
  nv_mmu_flush_tlb(&g_cap.vmm);

  volatile uint32_t *src = (volatile uint32_t *)phys_to_virt(test_bo.contig_phys);
  volatile uint32_t *dst = src + 512; /* +2048 bytes */
  static const uint32_t pat_in[4]  = { 0xAA112233U, 0xBB445566U, 0xCC778899U, 0xDDAABBCCU };
  static const uint32_t pat_exp[4] = { 0xAA332211U, 0xBB665544U, 0xCC998877U, 0xDDCCBBAAU };
  for (uint32_t i = 0; i < 4; i++) {
    src[i] = pat_in[i];
    dst[i] = 0U;
  }

  uint32_t *pb = (uint32_t *)phys_to_virt(g_cap.pb_bo.contig_phys);
  uint32_t nw = cap_emit_2d_copy(pb, g_cap.ce_cls,
                                 NV_CAP_TEST_VA, NV_CAP_TEST_VA + 2048ULL,
                                 16U, 16U, 4U, 1U, 1);
  uint32_t pb_bytes = nw * 4U;
  uint64_t pb_va = NV_CAP_PB_VA;
  uint64_t tgt = ++g_cap.sem_seq;
  int ok = 0;
  if (nv_chan_submit(g_cap.ch, &pb_va, &pb_bytes, 1, 0, 0,
                     g_cap.sem_va, tgt, 1, 0) == 0 &&
      nv_sync_wait_sem_slot(g_cap.sem_slot, tgt, NV_CAP_DMA_TIMEOUT_US) == 0) {
    ok = 1;
    for (uint32_t i = 0; i < 4; i++) {
      if (dst[i] != pat_exp[i]) {
        ok = 0;
        break;
      }
    }
  }

  nv_mmu_unmap_range(&g_cap.vmm, NV_CAP_TEST_VA, NV_PAGE_4K);
  nv_mmu_flush_tlb(&g_cap.vmm);
  nv_gart_free(&test_bo);
  return ok;
}

static int cap_init_locked(void) {
  int st = __atomic_load_n(&g_cap.inited, __ATOMIC_ACQUIRE);
  if (st == 1) return 0;
  if (st < 0) return -ENODEV;

  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!hw || !hw->ready || !hw->gsp_ready)
    return -ENODEV;

  if (nv_sync_init() != 0 || nv_chan_init_subsystem() != 0)
    goto fail;

  if (nv_mmu_create_vmm(&g_cap.vmm, 0, 1, 0, 0) != 0)
    goto fail;

  if (nv_gart_alloc(NV_PAGE_4K, 1, &g_cap.pb_bo) != 0)
    goto fail_vmm;

  if (nv_mmu_map_range(&g_cap.vmm, NV_CAP_PB_VA, NV_PAGE_4K, NV_PAGE_4K,
                       NV_MEM_TARGET_SYSMEM, g_cap.pb_bo.contig_phys,
                       &g_cap.pb_bo, 0, 0, 0, 0) != 0)
    goto fail_pb;

  if (nv_chan_create(&g_cap.vmm, NV_CAP_ENGINE_COPY0, &g_cap.ch) != 0)
    goto fail_pb;

  uint32_t want_cls = hw->ce_class ? hw->ce_class : NV_CAP_CLS_AMPERE_CE_B;
  uint32_t got_cls = want_cls;
  int rc = nv_chan_alloc_engine_obj(g_cap.ch, NV_CAP_CE_RM_HANDLE, want_cls);
  if (rc != 0) {
    static const uint32_t fallbacks[] = {
      NV_CAP_CLS_BLACKWELL_CE_B,
      NV_CAP_CLS_BLACKWELL_CE_A,
      NV_CAP_CLS_HOPPER_CE_A,
      NV_CAP_CLS_AMPERE_CE_B,
    };
    for (uint32_t i = 0; i < sizeof(fallbacks) / sizeof(fallbacks[0]); i++) {
      if (fallbacks[i] == want_cls) continue;
      got_cls = fallbacks[i];
      rc = nv_chan_alloc_engine_obj(g_cap.ch, NV_CAP_CE_RM_HANDLE, got_cls);
      if (rc == 0) break;
    }
  }
  if (rc != 0)
    goto fail_ch;

  if (nv_sync_alloc_sem_slot(&g_cap.sem_va, &g_cap.sem_slot) != 0)
    goto fail_ch;

  g_cap.ce_cls = got_cls;
  g_cap.sem_seq = 0xC0000000ULL;
  g_cap.remap_ok = cap_selftest_remap_locked();
  __atomic_store_n(&g_cap.inited, 1, __ATOMIC_RELEASE);

  uart_puts("[NV CAP] async CE ready eng=");
  print_int((int)g_cap.ch->engine_type);
  uart_puts(" cls=0x");
  uart_print_hex(g_cap.ce_cls);
  uart_puts(" hw_remap=");
  print_int(g_cap.remap_ok);
  uart_puts("\n");
  return 0;

fail_ch:
  nv_chan_destroy(g_cap.ch);
  g_cap.ch = 0;
fail_pb:
  nv_gart_free(&g_cap.pb_bo);
fail_vmm:
  nv_mmu_destroy_vmm(&g_cap.vmm);
fail:
  __atomic_store_n(&g_cap.inited, -1, __ATOMIC_RELEASE);
  uart_puts("[NV CAP] async CE init failed (falling back to CPU/ZC)\n");
  return -ENODEV;
}

static int cap_ensure_ring_slot_locked(int slot, int *need_flush) {
  uint32_t ring_gen = 0, base_page = 0, num_pages = 0;
  uint64_t *frames = 0;
  int rc = hbrdp_3d_slot_info(slot, &ring_gen, &frames, &base_page, &num_pages);
  if (rc != 0 || !frames || num_pages == 0)
    return rc ? rc : -ENODEV;

  uint64_t slot_bytes = (uint64_t)num_pages * NV_PAGE_4K;
  if (slot_bytes > NV_CAP_SLOT_VA_STRIDE)
    return -ENOMEM;

  if (g_cap.mapped_ring_gen != ring_gen) {
    for (uint32_t s = 0; s < HBRDP_NUM_SLOTS; s++) {
      if (g_cap.ring_slot_mapped[s]) {
        uint64_t va = NV_CAP_RING_VA_BASE + (uint64_t)s * NV_CAP_SLOT_VA_STRIDE;
        nv_mmu_unmap_range(&g_cap.vmm, va, g_cap.ring_slot_size[s]);
        g_cap.ring_slot_mapped[s] = 0;
        g_cap.ring_slot_size[s] = 0;
        *need_flush = 1;
      }
    }
    g_cap.mapped_ring_gen = ring_gen;
  }

  if (g_cap.ring_slot_mapped[slot])
    return 0;

  /* Coalesce physically contiguous page runs for fast single-call mapping. */
  uint64_t slot_va = NV_CAP_RING_VA_BASE + (uint64_t)slot * NV_CAP_SLOT_VA_STRIDE;
  uint32_t p = 0;
  while (p < num_pages) {
    uint64_t run_pa = frames[base_page + p];
    if (!run_pa) {
      if (p > 0) {
        nv_mmu_unmap_range(&g_cap.vmm, slot_va, (uint64_t)p * NV_PAGE_4K);
        *need_flush = 1;
      }
      return -ENOMEM;
    }
    uint32_t run_len = 1;
    while (p + run_len < num_pages &&
           frames[base_page + p + run_len] == run_pa + (uint64_t)run_len * NV_PAGE_4K) {
      run_len++;
    }
    rc = nv_mmu_map_range(&g_cap.vmm, slot_va + (uint64_t)p * NV_PAGE_4K,
                          (uint64_t)run_len * NV_PAGE_4K, NV_PAGE_4K,
                          NV_MEM_TARGET_SYSMEM, run_pa, 0, 0, 0, 0, 0);
    if (rc != 0) {
      if (p > 0)
        nv_mmu_unmap_range(&g_cap.vmm, slot_va, (uint64_t)p * NV_PAGE_4K);
      *need_flush = 1;
      return rc;
    }
    p += run_len;
  }

  g_cap.ring_slot_mapped[slot] = 1;
  g_cap.ring_slot_size[slot] = slot_bytes;
  *need_flush = 1;
  return 0;
}

static int cap_ensure_src_bo_locked(uint64_t bo_id, int is_vram,
                                    uint64_t vram_phys,
                                    const struct nv_gart_bo *gart,
                                    uint64_t bo_size, uint64_t *va_out,
                                    int *need_flush) {
  if (bo_id == 0 || bo_size == 0 || bo_size > NV_CAP_SRC_VA_STRIDE)
    return -EINVAL;
  uint64_t map_size = (bo_size + (NV_PAGE_4K - 1ULL)) & ~(NV_PAGE_4K - 1ULL);

  int victim = 0;
  uint64_t oldest = UINT64_MAX;
  for (uint32_t i = 0; i < NV_CAP_SRC_CACHE_SZ; i++) {
    if (g_cap.src_cache[i].bo_id == bo_id &&
        g_cap.src_cache[i].mapped_size >= map_size) {
      g_cap.src_cache[i].lru_tick = ++g_cap.lru_clock;
      *va_out = NV_CAP_SRC_VA_BASE + (uint64_t)i * NV_CAP_SRC_VA_STRIDE;
      return 0;
    }
    if (g_cap.src_cache[i].bo_id == 0) {
      victim = (int)i;
      oldest = 0;
    } else if (g_cap.src_cache[i].lru_tick < oldest) {
      oldest = g_cap.src_cache[i].lru_tick;
      victim = (int)i;
    }
  }

  uint64_t va = NV_CAP_SRC_VA_BASE + (uint64_t)victim * NV_CAP_SRC_VA_STRIDE;
  if (g_cap.src_cache[victim].bo_id != 0) {
    nv_mmu_unmap_range(&g_cap.vmm, va, g_cap.src_cache[victim].mapped_size);
    g_cap.src_cache[victim].bo_id = 0;
    g_cap.src_cache[victim].mapped_size = 0;
    *need_flush = 1;
  }

  int rc;
  if (is_vram) {
    rc = nv_mmu_map_range(&g_cap.vmm, va, map_size, NV_PAGE_4K,
                          NV_MEM_TARGET_VRAM, vram_phys, 0, 0, 0, 1, 0);
  } else {
    if (!gart || gart->npages == 0) return -EINVAL;
    rc = nv_mmu_map_range(&g_cap.vmm, va, map_size, NV_PAGE_4K,
                          NV_MEM_TARGET_SYSMEM, gart->contig_phys, gart,
                          0, 0, 1, 0);
  }
  if (rc != 0)
    return rc;

  g_cap.src_cache[victim].bo_id = bo_id;
  g_cap.src_cache[victim].mapped_size = map_size;
  g_cap.src_cache[victim].lru_tick = ++g_cap.lru_clock;
  *va_out = va;
  *need_flush = 1;
  return 0;
}

int nv_capture_copy_bo_to_slot(uint64_t bo_id, int is_vram, uint64_t vram_phys,
                               const struct nv_gart_bo *gart, uint64_t bo_size,
                               uint32_t bo_offset, uint32_t w, uint32_t h,
                               uint32_t src_stride, int swap_rb, int slot,
                               int *used_hw_remap_out) {
  if (used_hw_remap_out) *used_hw_remap_out = 0;
  if (slot < 0 || slot >= (int)HBRDP_NUM_SLOTS || w == 0 || h == 0)
    return -EINVAL;
  if ((uint64_t)bo_offset + (uint64_t)h * (uint64_t)src_stride > bo_size)
    return -EINVAL;

  cap_ensure_lock();
  ylock_acquire(&g_cap.lock);

  int rc = cap_init_locked();
  if (rc != 0) {
    ylock_release(&g_cap.lock);
    return rc;
  }

  int need_flush = 0;
  uint64_t src_va_base = 0;
  rc = cap_ensure_ring_slot_locked(slot, &need_flush);
  if (rc == 0)
    rc = cap_ensure_src_bo_locked(bo_id, is_vram, vram_phys, gart, bo_size,
                                  &src_va_base, &need_flush);
  if (rc != 0) {
    if (need_flush) nv_mmu_flush_tlb(&g_cap.vmm);
    ylock_release(&g_cap.lock);
    return rc;
  }

  if (need_flush)
    nv_mmu_flush_tlb(&g_cap.vmm);

  int do_remap = (swap_rb && g_cap.remap_ok) ? 1 : 0;
  uint64_t dst_va = NV_CAP_RING_VA_BASE + (uint64_t)slot * NV_CAP_SLOT_VA_STRIDE;
  uint32_t *pb = (uint32_t *)phys_to_virt(g_cap.pb_bo.contig_phys);
  uint32_t nw = cap_emit_2d_copy(pb, g_cap.ce_cls,
                                 src_va_base + (uint64_t)bo_offset, dst_va,
                                 src_stride, w * 4U, w, h, do_remap);
  uint32_t pb_bytes = nw * 4U;
  uint64_t pb_va = NV_CAP_PB_VA;
  uint64_t tgt = ++g_cap.sem_seq;

  rc = nv_chan_submit(g_cap.ch, &pb_va, &pb_bytes, 1, 0, 0,
                      g_cap.sem_va, tgt, 1, 0);
  if (rc == 0)
    rc = nv_sync_wait_sem_slot(g_cap.sem_slot, tgt, NV_CAP_DMA_TIMEOUT_US);

  ylock_release(&g_cap.lock);

  if (rc == 0 && used_hw_remap_out)
    *used_hw_remap_out = do_remap;
  return rc;
}

void nv_capture_on_bo_free(uint64_t bo_id) {
  if (bo_id == 0) return;
  if (__atomic_load_n(&g_cap.inited, __ATOMIC_ACQUIRE) != 1)
    return;

  ylock_acquire(&g_cap.lock);
  if (__atomic_load_n(&g_cap.inited, __ATOMIC_RELAXED) == 1) {
    int flushed = 0;
    for (uint32_t i = 0; i < NV_CAP_SRC_CACHE_SZ; i++) {
      if (g_cap.src_cache[i].bo_id == bo_id) {
        uint64_t va = NV_CAP_SRC_VA_BASE + (uint64_t)i * NV_CAP_SRC_VA_STRIDE;
        nv_mmu_unmap_range(&g_cap.vmm, va, g_cap.src_cache[i].mapped_size);
        g_cap.src_cache[i].bo_id = 0;
        g_cap.src_cache[i].mapped_size = 0;
        flushed = 1;
      }
    }
    if (flushed)
      nv_mmu_flush_tlb(&g_cap.vmm);
  }
  ylock_release(&g_cap.lock);
}

#endif /* __x86_64__ */
