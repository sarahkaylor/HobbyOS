/*
 * nv_drm.c - /dev/dri/renderD128 & /dev/dri/card0 DRM char device with
 *            Nouveau VM_BIND UAPI for Mesa 26.2.6 NVK + DRM_IOCTL_HOBBYOS_PRESENT
 *            (fast zero-X-copy fullscreen present under XHOBBY F5 grant).
 */

#ifdef __x86_64__

#include "nv_core.h"
#include "nv_capture.h"
#include "nv_drm.h"
#include "errno.h"
#include "lock.h"
#include "frame.h"
#include "kmem.h"
#include "process.h"
#include "vm.h"
#include "fs.h"
#include "hbrdp.h"

extern void uart_puts(const char *s);
extern void uart_print_hex(uint64_t v);
extern void print_int(int v);
extern void nv_gsp_log_clocks(const char *tag);
extern int vm_user_read(struct process *p, uint64_t uaddr, void *kbuf, int len);
extern int vm_kwrite(struct process *p, uint64_t uaddr, const void *kbuf, int len);
extern uint64_t timer_get_us(void);
extern uint64_t timer_get_ns(void);
extern void *memcpy(void *dst, const void *src, unsigned long n);

static inline void nv_copy_pixels_fast(uint32_t *dst, const uint32_t *src,
                                       uint32_t px_count) {
#ifdef __x86_64__
  uint64_t qwords = (uint64_t)(px_count >> 1);
  if (qwords) {
    uint32_t *d = dst;
    const uint32_t *s = src;
    __asm__ volatile("rep movsq"
                     : "+D"(d), "+S"(s), "+c"(qwords)
                     :
                     : "memory");
  }
  if (px_count & 1U)
    dst[px_count - 1U] = src[px_count - 1U];
#else
  memcpy(dst, src, (uint64_t)px_count * NV_DRM_PRESENT_BPP);
#endif
}

/* F5 fullscreen arbitration hooks in virtio_gpu_x64.c */
extern int virtio_gpu_x64_nv_present_acquire(int pid, int fd, uint32_t handle,
                                             uint32_t window, uint32_t w,
                                             uint32_t h, uint64_t *seq_out,
                                             volatile uint32_t **fb_out,
                                             int *is_bga_out,
                                             uint32_t *fb_w_out,
                                             uint32_t *fb_h_out);
extern void virtio_gpu_x64_nv_present_release(int pid, int fd, uint32_t handle);
extern void virtio_gpu_x64_nv_present_flush_virtio(uint32_t w, uint32_t h);

static void drm_zero(void *dst, uint64_t len) {
  uint8_t *p = (uint8_t *)dst;
  while (len && (((uintptr_t)p & 7U) != 0U)) {
    *p++ = 0;
    len--;
  }
  uint64_t *q = (uint64_t *)p;
  while (len >= 8U) {
    *q++ = 0ULL;
    len -= 8U;
  }
  p = (uint8_t *)q;
  while (len--)
    *p++ = 0;
}

static void drm_copy_cstr(char *dst, uint64_t cap, const char *src) {
  if (!dst || cap == 0) return;
  uint64_t i = 0;
  if (src) {
    while (i + 1 < cap && src[i] != '\0') {
      dst[i] = src[i];
      i++;
    }
  }
  dst[i] = '\0';
}

static int copy_str_to_user(struct process *p, uint64_t uptr, uint64_t *ulen_io,
                            const char *str) {
  uint64_t slen = 0;
  while (str[slen]) slen++;
  uint64_t cap = *ulen_io;
  *ulen_io = slen;
  if (uptr && cap > 0) {
    uint64_t n = slen < cap ? slen : cap;
    if (n && vm_kwrite(p, uptr, str, (int)n) != 0)
      return -EFAULT;
    if (cap > n) {
      char z = '\0';
      if (vm_kwrite(p, uptr + n, &z, 1) != 0)
        return -EFAULT;
    }
  }
  return 0;
}

/* ---- Global GEM BO Pool, Limits & Driver Constants ----------------------- */

/* Pool capacities & per-ioctl batch ceilings. */
static constexpr uint32_t NV_DRM_BO_POOL_MAX       = 32768u; /* fits in uint16_t gem handle slots; slot 0 unused */
static constexpr uint32_t NV_DRM_CLIENT_MAX        = 128u;
static constexpr uint32_t NV_DRM_GEM_MAX           = 16384u;
static constexpr uint32_t NV_DRM_GEM_PAGE_SHIFT    = 11u; /* 2048 x uint16_t = 4 KiB */
static constexpr uint32_t NV_DRM_GEM_PER_PAGE      = (1u << NV_DRM_GEM_PAGE_SHIFT);
static constexpr uint32_t NV_DRM_GEM_PAGE_MASK     = NV_DRM_GEM_PER_PAGE - 1u;
static constexpr uint32_t NV_DRM_GEM_DIR_PAGES     = NV_DRM_GEM_MAX / NV_DRM_GEM_PER_PAGE;
static constexpr uint32_t NV_DRM_CLIENT_MAX_BYTES  = 4096u;
_Static_assert(NV_DRM_GEM_PER_PAGE * sizeof(uint16_t) == NV_PAGE_4K &&
               NV_DRM_GEM_DIR_PAGES * NV_DRM_GEM_PER_PAGE == NV_DRM_GEM_MAX,
               "GEM handle pages must partition NV_DRM_GEM_MAX cleanly into 4 KiB frames");
static constexpr uint32_t NV_DRM_CHAN_MAX          = 16u;
_Static_assert(NV_DRM_CHAN_MAX <= NV_SYNC_DRAIN_MAX,
               "NV_SYNC_DRAIN_MAX must cover every per-client DRM channel");
static constexpr uint32_t NV_DRM_NVIF_MAX          = 64u;
static constexpr uint32_t NV_DRM_PRIME_MAX         = 1024u;
static constexpr uint32_t NV_DRM_MAX_IOCTL_SYNCS   = 64u;
static constexpr uint32_t NV_DRM_MAX_VM_BIND_OPS   = 128u;
static constexpr uint32_t NV_DRM_MAX_EXEC_PUSHES   = 512u;
static constexpr uint32_t NV_DRM_EXEC_STACK_PUSHES = 64u;    /* stack fast-path before two O(1) frame_alloc() pages */
static constexpr uint32_t NV_DRM_EXEC_COPY_BATCH   = 64u;    /* userspace copy chunk for >64-push execs */
static constexpr uint32_t NV_DRM_GART_CONTIG_BACKOFF = 64u;  /* skip >64K contig GART probes briefly after frag fail */
static constexpr uint64_t NV_DRM_NS_PER_US         = 1000ULL;
static constexpr uint64_t NV_DRM_NS_PER_MS         = 1000000ULL;

/* Per-ioctl telemetry buckets logged every 5s in [NV IOCTL]. */
static constexpr uint32_t NV_DRM_STAT_EXEC  = 0u;
static constexpr uint32_t NV_DRM_STAT_VMB   = 1u;
static constexpr uint32_t NV_DRM_STAT_SWAIT = 2u;
static constexpr uint32_t NV_DRM_STAT_SQRY  = 3u;
static constexpr uint32_t NV_DRM_STAT_SOTH  = 4u;
static constexpr uint32_t NV_DRM_STAT_GEM   = 5u;
static constexpr uint32_t NV_DRM_STAT_PRES  = 6u;
static constexpr uint32_t NV_DRM_STAT_OTH   = 7u;
static constexpr uint32_t NV_DRM_STAT_CATS  = 8u;

/* Page shift/masks, mmap offset encoding, and GPU/CPU VA layout bounds. */
static constexpr uint32_t NV_DRM_PAGE_4K_SHIFT         = 12u;
static constexpr uint64_t NV_DRM_PAGE_4K_MASK          = NV_PAGE_4K - 1ULL;
static constexpr uint64_t NV_DRM_PAGE_64K_MASK         = NV_PAGE_64K - 1ULL;
static constexpr uint64_t NV_DRM_PAGE_2M_MASK          = NV_PAGE_2M - 1ULL;

/*
 * mmap(/dev/dri/renderD128) carries only a single 64-bit file offset, so each
 * BO encodes its 1-based global pool index in bits [63:32] and leaves bits
 * [31:0] for sub-BO byte offsets (up to 4 GiB per BO):
 *   map_handle = (uint64_t)bo_idx << 32.
 */
static constexpr uint32_t NV_DRM_MAP_HANDLE_BO_SHIFT   = 32u;
static constexpr uint64_t NV_DRM_MAP_HANDLE_OFF_MASK   = 0xFFFFFFFFULL;

/* VRAM 2 MiB alignment heuristic thresholds and contiguous GART size ceiling. */
static constexpr uint64_t NV_DRM_VRAM_2M_MIN_SIZE      = NV_PAGE_2M;     /* 2 MiB */
static constexpr uint64_t NV_DRM_VRAM_2M_FORCE_SIZE    = 8ULL << 20;     /* 8 MiB */
static constexpr uint64_t NV_DRM_GART_CONTIG_MAX_SIZE  = NV_PAGE_2M;     /* 2 MiB */
static constexpr uint64_t NV_DRM_GART_L2_MIN_SIZE      = 512ULL << 10;   /* 512 KiB */

/* 40-bit GPU virtual address boundary (1 TiB) and kernel-managed VA bounds. */
static constexpr uint32_t NV_DRM_GPU_VA_BITS           = 40u;
static constexpr uint64_t NV_DRM_GPU_VA_LIMIT          = 1ULL << NV_DRM_GPU_VA_BITS;
static constexpr uint64_t NV_DRM_KVA_MIN_SIZE          = 0x10000000ULL;  /* 256 MiB */
static constexpr uint64_t NV_DRM_KVA_MIN_ADDR          = 0x40000000ULL;  /* 1 GiB */
static constexpr uint32_t NV_DRM_VM_BIND_KIND_MASK     = 0xFFu;

/* Compat address-space mmap window and BAR1 write-combining cache mode. */
static constexpr uint64_t NV_DRM_COMPAT_MMAP_BASE      = 0x700000000000ULL;
static constexpr uint64_t NV_DRM_COMPAT_MMAP_LIMIT     = 0x7F0000000000ULL;
static constexpr int      NV_DRM_BAR1_CACHE_WC         = 1;              /* PAT4 WC */

/* Nouveau DRM 1.4.3 advertises VM_BIND + EXEC UAPI expected by Mesa 26.2.6 NVK. */
static constexpr int32_t  NV_DRM_VERSION_MAJOR         = 1;
static constexpr int32_t  NV_DRM_VERSION_MINOR         = 4;
static constexpr int32_t  NV_DRM_VERSION_PATCH         = 3;

/* Default AD102 (RTX 6000 Ada) hardware fallbacks when hw_info fields are 0. */
static constexpr uint64_t NV_DRM_BUS_TYPE_PCIE         = 2ULL;           /* NV_PCIE */
static constexpr uint64_t NV_DRM_DEFAULT_VENDOR_ID     = NV_VENDOR_NVIDIA;
static constexpr uint64_t NV_DRM_DEFAULT_DEVICE_ID     = NV_DEV_AD102_RTX6000_ADA;
static constexpr uint32_t NV_DRM_DEFAULT_CHIPSET_ID    = 0x192u;         /* AD102 */
static constexpr uint8_t  NV_DRM_DEFAULT_REVISION      = 0xA1u;
static constexpr uint64_t NV_DRM_DEFAULT_GPC_COUNT     = 12ULL;
static constexpr uint64_t NV_DRM_DEFAULT_TPC_COUNT     = 71ULL;
static constexpr uint32_t NV_DRM_GRAPH_UNITS_TPC_SHIFT = 8u;
static constexpr uint64_t NV_DRM_GRAPH_UNITS_GPC_MASK  = 0xFFULL;
static constexpr uint64_t NV_DRM_MIN_VRAM_USED_REPORT  = NV_PAGE_64K;    /* NVK asserts VRAM_USED > 0 */

/* Known Ada & Blackwell chipset IDs for NVIF DEVICE_V0_INFO chip strings. */
static constexpr uint32_t NV_DRM_CHIP_AD102            = NV_CHIPSET_AD102;
static constexpr uint32_t NV_DRM_CHIP_AD103            = 0x193u;
static constexpr uint32_t NV_DRM_CHIP_AD104            = 0x194u;
static constexpr uint32_t NV_DRM_CHIP_AD106            = 0x196u;
static constexpr uint32_t NV_DRM_CHIP_AD107            = 0x197u;
static constexpr uint32_t NV_DRM_CHIP_GB100            = 0x1A0u;
static constexpr uint32_t NV_DRM_CHIP_GB102            = 0x1A2u;
static constexpr uint32_t NV_DRM_CHIP_GB202            = NV_CHIPSET_GB202;
static constexpr uint32_t NV_DRM_CHIP_GB203            = 0x1B3u;
static constexpr uint32_t NV_DRM_CHIP_GB205            = 0x1B5u;
static constexpr uint32_t NV_DRM_CHIP_GB206            = 0x1B6u;
static constexpr uint32_t NV_DRM_CHIP_GB207            = 0x1B7u;

/* RM engine type IDs, Ada & Blackwell engine classes, and initial subchannel handles. */
static constexpr uint32_t NV_DRM_ENGINE_GRAPHICS       = 1u;             /* NV2080_ENGINE_TYPE_GRAPHICS */
static constexpr uint32_t NV_DRM_ENGINE_COPY0          = 0x09u;          /* NV2080_ENGINE_TYPE_COPY0 */
static constexpr uint32_t NV_DRM_DEFAULT_GR_CLASS      = 0xC997u;        /* ADA_A (3D) */
static constexpr uint32_t NV_DRM_DEFAULT_CE_CLASS      = 0xC7B5u;        /* AMPERE_DMA_COPY_B */
static constexpr uint32_t NV_DRM_DEFAULT_COMP_CLASS    = 0xC9C0u;        /* ADA_COMPUTE_A */
static constexpr uint32_t NV_DRM_BLACKWELL_A_GR_CLASS  = 0xCD97u;        /* BLACKWELL_A */
static constexpr uint32_t NV_DRM_BLACKWELL_B_GR_CLASS  = 0xCE97u;        /* BLACKWELL_B (GB202 conformant) */
static constexpr uint32_t NV_DRM_BLACKWELL_A_CE_CLASS  = 0xC9B5u;        /* BLACKWELL_DMA_COPY_A */
static constexpr uint32_t NV_DRM_BLACKWELL_B_CE_CLASS  = 0xCAB5u;        /* BLACKWELL_DMA_COPY_B */
static constexpr uint32_t NV_DRM_BLACKWELL_A_COMP_CLASS = 0xCDC0u;       /* BLACKWELL_COMPUTE_A */
static constexpr uint32_t NV_DRM_BLACKWELL_B_COMP_CLASS = 0xCEC0u;       /* BLACKWELL_COMPUTE_B */
static constexpr uint32_t NV_DRM_CLASS_I2M_KEPLER      = 0xA140u;        /* KEPLER_INLINE_TO_MEMORY_B */
static constexpr uint32_t NV_DRM_CLASS_I2M_BLACKWELL   = 0xCD40u;        /* BLACKWELL_INLINE_TO_MEMORY_A */
static constexpr uint32_t NV_DRM_CLASS_TWOD_FERMI      = 0x902Du;        /* FERMI_TWOD_A */
static constexpr uint32_t NV_DRM_SUBCH_HANDLE_GR       = 0x9001u;
static constexpr uint32_t NV_DRM_SUBCH_HANDLE_CE       = 0x9002u;
static constexpr uint32_t NV_DRM_DEFAULT_NR_SUBCHAN    = 2u;

/* NVIF dispatch limits, token base, synthetic RM handle range, and SCLASS table size. */
static constexpr uint64_t NV_DRM_NVIF_TOKEN_BASE       = 0x1000ULL;      /* distinct from channel IDs 1..CHAN_MAX */
static constexpr uint32_t NV_DRM_NVIF_MAX_IOCTL_SIZE   = 4096u;
static constexpr uint32_t NV_DRM_NVIF_BUF_SIZE         = 512u;
static constexpr uint32_t NV_DRM_NVIF_RM_HANDLE_BASE   = 0xC1E00000u;
static constexpr uint32_t NV_DRM_NVIF_RM_HANDLE_WRAP   = 0xC1E00001u;
static constexpr uint32_t NV_DRM_NVIF_SCLASS_COUNT     = 5u;

/* Sync wait timeout, sync-UNMAP drain cap, and periodic 3D telemetry cadence. */
static constexpr int64_t  NV_DRM_WAIT_INFINITE_NS        = 0x7FFFFFFFFFFFFFFFLL;
static constexpr uint64_t NV_DRM_DMABUF_SYNC_TIMEOUT_US  = 2000000ULL;    /* 2 s */
static constexpr uint64_t NV_DRM_SYNC_UNMAP_DRAIN_US     = 2000000ULL;    /* 2 s bounded cap */
static constexpr uint64_t NV_DRM_TELEMETRY_INTERVAL_US   = 5000000ULL;    /* 5 s */

/* Lock-free VM_BIND fault-history ring buffer (24 KiB .bss, 0 hot-path locks). */
static constexpr uint32_t NV_DRM_VMB_HIST_SIZE           = 512u;          /* power of 2 */
static constexpr uint32_t NV_DRM_VMB_HIST_MASK           = NV_DRM_VMB_HIST_SIZE - 1u;
static constexpr uint64_t NV_DRM_VMB_FAULT_WIN           = NV_PAGE_2M;    /* +-2 MiB match window */
static constexpr uint32_t NV_DRM_VMB_DUMP_HITS           = 16u;
static constexpr uint32_t NV_DRM_VMB_DUMP_TAIL           = 12u;

/* AD102 ZCULL geometry returned by NV_DRM_NOUVEAU_NR_GET_ZCULL_INFO. */
static constexpr uint32_t NV_DRM_ZCULL_WIDTH_ALIGN        = 64u;
static constexpr uint32_t NV_DRM_ZCULL_HEIGHT_ALIGN       = 64u;
static constexpr uint32_t NV_DRM_ZCULL_PIXELS_PER_ALIQUOT = 0x400u;
static constexpr uint32_t NV_DRM_ZCULL_ALIQUOT_TOTAL      = 0x800u;
static constexpr uint32_t NV_DRM_ZCULL_REGION_BYTE_MULT   = 0x20u;
static constexpr uint32_t NV_DRM_ZCULL_REGION_HDR_SIZE    = 0x20u;
static constexpr uint32_t NV_DRM_ZCULL_SUBREGION_HDR_SIZE = 0xC0u;
static constexpr uint32_t NV_DRM_ZCULL_SUBREGION_COUNT    = 16u;
static constexpr uint32_t NV_DRM_ZCULL_SUBREGION_W_ALIGN  = 32u;
static constexpr uint32_t NV_DRM_ZCULL_SUBREGION_H_ALIGN  = 32u;
static constexpr uint32_t NV_DRM_ZCULL_CTXSW_SIZE         = 0x1000u;
static constexpr uint32_t NV_DRM_ZCULL_CTXSW_ALIGN        = 0x100u;

/* Headless KMS virtual framebuffer dimension limit for loader probes. */
static constexpr uint32_t NV_DRM_KMS_MAX_DIM              = 16384u;

/* DRM_IOCTL_HOBBYOS_PRESENT 32-bpp linear scanout blit constants. */
static constexpr uint32_t  NV_DRM_PRESENT_BPP               = 4u;
static constexpr uint32_t  NV_DRM_PRESENT_BPP_SHIFT         = 2u;
static constexpr uint32_t  NV_DRM_PRESENT_STRIDE_ALIGN_MASK = NV_DRM_PRESENT_BPP - 1u;
static constexpr uintptr_t NV_DRM_PRESENT_QWORD_ALIGN_MASK  = sizeof(uint64_t) - 1u;
static constexpr uint32_t  NV_DRM_PIXEL_GA_MASK             = 0xFF00FF00u; /* A[31:24] | G[15:8] */
static constexpr uint32_t  NV_DRM_PIXEL_CH_MASK             = 0x000000FFu;
static constexpr uint32_t  NV_DRM_PIXEL_RB_SHIFT            = 16u;

/* Per-category serial diagnostic rate limits. */
static constexpr uint32_t NV_DRM_LOG_LIMIT_BRIEF       = 8u;
static constexpr uint32_t NV_DRM_LOG_LIMIT_ERR         = 16u;
static constexpr uint32_t NV_DRM_LOG_LIMIT_EXEC_DIAG   = 24u;
static constexpr uint32_t NV_DRM_LOG_LIMIT_EXEC_DUMP   = 2u;
static constexpr uint32_t NV_DRM_LOG_LIMIT_MMAP_ERR    = 32u;
static constexpr uint32_t NV_DRM_LOG_LIMIT_IOCTL_ERR   = 128u;

/*
 * DRM client / BO / GEM handle lifecycle:
 * - Global g_bos[1..NV_DRM_BO_POOL_MAX-1] holds refcounted backing objects
 *   (VRAM or GART sysmem); slot 0 is reserved as the free/invalid sentinel.
 * - Each open /dev/dri/{renderD128,card0} fd owns an nv_drm_client with its
 *   own GPU VMM (lazily initialized), syncobj table, channels, NVIF objects,
 *   and 1-based GEM handle table mapping (handle - 1) -> bo_idx.
 * - Every client GEM handle, PRIME fd, and active ioctl/mmap reference holds
 *   a ref on g_bos[bo_idx]; dropping the last ref in bo_put_unlocked clears
 *   the pool slot under g_drm_lock and frees BAR1/VRAM/GART outside the lock.
 */
struct nv_gem_bo {
  uint32_t in_use;
  uint32_t gen;            /* monotonic ABA-safe generation for HBRDP bo_id */
  int32_t  refs;
  uint32_t domain;
  uint32_t tile_mode;
  uint32_t tile_flags;
  uint64_t size;
  uint64_t map_handle;     /* (bo_idx << 32) for mmap(renderD128) dispatch */
  uint64_t vram_phys;      /* domain VRAM */
  uint64_t bar1_off;
  uint64_t bar1_cpu_phys;
  uint8_t  bar1_mapped;
  uint8_t  bar1_mapping;
  uint8_t  l2_cached;
  uint8_t  no_l2_gart;     /* Keep SYS_COH|VOL=1 for CPU-read shareable GART BOs */
  struct nv_gart_bo gart;  /* domain GART */
  uint32_t flink_name;
  int16_t  write_fence_idx; /* DMA-BUF imported GPU write fence (owned by nv_sync g_obj_lock) */
  int16_t  read_fence_idx;  /* DMA-BUF imported GPU read fence (owned by nv_sync g_obj_lock) */
};
_Static_assert(sizeof(struct nv_gem_bo) == 248,
               "nv_gem_bo must remain 248 bytes to avoid .bss growth under Limine");

struct nv_nvif_obj {
  uint32_t in_use;
  uint64_t object;
  uint64_t token;
  uint32_t handle;
  int32_t  oclass;
  int32_t  chan_slot;
};

struct nv_drm_client {
  uint32_t in_use;
  int      kind; /* NV_DRM_FD_RENDER or NV_DRM_FD_CARD */
  int      vm_initialized;
  spinlock_t vmm_init_lock;
  struct nv_vmm vmm;
  struct nv_syncobj_table *syncobjs;
  uint64_t gem_pages[NV_DRM_GEM_DIR_PAGES]; /* lazy 4 KiB frames of uint16_t 1-based bo_idx */
  uint32_t gem_hint;
  uint32_t gem_max_used; /* 1-based high-water mark: active indices are < gem_max_used */
  struct nv_channel *chans[NV_DRM_CHAN_MAX];
  struct nv_nvif_obj nvif[NV_DRM_NVIF_MAX];
  uint64_t next_nvif_token;
};
_Static_assert(sizeof(struct nv_drm_client) <= NV_DRM_CLIENT_MAX_BYTES,
               "nv_drm_client must remain <= 4 KiB so 128 clients shrink .bss under Limine");

struct nv_prime_priv {
  uint32_t in_use;
  uint32_t bo_idx;
};

static struct nv_gem_bo g_bos[NV_DRM_BO_POOL_MAX];
static struct nv_drm_client g_clients[NV_DRM_CLIENT_MAX];
static struct nv_prime_priv g_primes[NV_DRM_PRIME_MAX];
static spinlock_t g_drm_lock;
static uint32_t g_next_flink = 1;
static uint32_t g_bo_hint = 1;
static uint32_t g_bo_gen = 1;
static uint32_t g_prime_hint = 0;

static inline uint64_t bo_make_id(uint32_t gen, uint32_t bo_idx) {
  return (((uint64_t)gen) << 32) | (uint64_t)bo_idx;
}

static volatile uint64_t g_stat_exec = 0;
static volatile uint64_t g_stat_mw_hw = 0;
static volatile uint64_t g_stat_mw_sw = 0;
static volatile uint64_t g_stat_vmb_2m = 0;
static volatile uint64_t g_stat_vmb_64k = 0;
static volatile uint64_t g_stat_vmb_4k = 0;
static volatile uint64_t g_stat_vmb_sync_drains = 0;
static volatile uint64_t g_stat_vmb_sync_drain_to = 0;
static volatile uint64_t g_stat_exec_bigp = 0;
static volatile uint32_t g_stat_exec_maxp = 0;
static volatile uint64_t g_stat_l2g_bytes = 0;
static volatile uint64_t g_stat_share_gart = 0;
static volatile uint64_t g_stat_prime_vram_mmap = 0;
static volatile uint64_t g_stat_prime_gart_mmap = 0;
static volatile uint32_t g_gart_contig_skip = 0;
static volatile uint64_t g_ioctl_cnt[NV_DRM_STAT_CATS];
static volatile uint64_t g_ioctl_ns[NV_DRM_STAT_CATS];

struct nv_vmb_hist_entry {
  uint64_t seq;
  uint64_t exec_seq;
  uint64_t addr;
  uint64_t range;
  uint32_t handle;
  uint32_t op_flags;
  uint16_t client_idx; /* 1-based slot index into g_clients[] */
  uint8_t  op;
  uint8_t  vmb_flags;
  uint8_t  wait_cnt;
  uint8_t  sig_cnt;
  int16_t  rc;
};

static struct nv_vmb_hist_entry g_vmb_hist[NV_DRM_VMB_HIST_SIZE];
static volatile uint64_t g_vmb_hist_seq = 0;

static inline uint16_t drm_client_slot_id(const struct nv_drm_client *c) {
  if (!c || c < g_clients || c >= g_clients + NV_DRM_CLIENT_MAX)
    return 0U;
  return (uint16_t)((uint32_t)(c - g_clients) + 1U);
}

static inline uint16_t drm_vmm_to_client_id(const struct nv_vmm *vmm) {
  if (!vmm)
    return 0U;
  for (uint32_t i = 0; i < NV_DRM_CLIENT_MAX; i++) {
    if (&g_clients[i].vmm == vmm)
      return (uint16_t)(i + 1U);
  }
  return 0U;
}

static void vmb_hist_record(uint16_t client_idx,
                            const struct nv_drm_nouveau_vm_bind *vb,
                            const struct nv_drm_nouveau_vm_bind_op *op,
                            int rc) {
  uint64_t seq = __atomic_add_fetch(&g_vmb_hist_seq, 1ULL, __ATOMIC_RELAXED);
  struct nv_vmb_hist_entry *e =
      &g_vmb_hist[(seq - 1ULL) & NV_DRM_VMB_HIST_MASK];
  e->exec_seq = __atomic_load_n(&g_stat_exec, __ATOMIC_RELAXED);
  e->addr = op->addr;
  e->range = op->range;
  e->handle = op->handle;
  e->op_flags = op->flags;
  e->client_idx = client_idx;
  e->op = (uint8_t)op->op;
  e->vmb_flags = (uint8_t)(vb->flags & 0xFFU);
  e->wait_cnt = (uint8_t)(vb->wait_count > 0xFFU ? 0xFFU : vb->wait_count);
  e->sig_cnt = (uint8_t)(vb->sig_count > 0xFFU ? 0xFFU : vb->sig_count);
  e->rc = (int16_t)rc;
  __atomic_store_n(&e->seq, seq, __ATOMIC_RELEASE);
}

static int vmb_hist_overlaps(const struct nv_vmb_hist_entry *e,
                             uint64_t win_lo, uint64_t win_hi) {
  if (e->range == 0ULL)
    return 0;
  uint64_t end = e->addr + e->range;
  if (end < e->addr)
    return 0;
  return (e->addr < win_hi && end > win_lo) ? 1 : 0;
}

static void vmb_hist_print_entry(const char *tag,
                                 const struct nv_vmb_hist_entry *e,
                                 uint64_t fault_va) {
  int exact = (e->range > 0ULL && fault_va >= e->addr &&
               fault_va < e->addr + e->range);
  uart_puts("[NV VMB] "); uart_puts(tag);
  if (exact) uart_puts(" [HIT]");
  uart_puts(" #"); uart_print_hex(e->seq);
  uart_puts(" ex="); uart_print_hex(e->exec_seq);
  uart_puts(" c="); print_int((int)e->client_idx);
  uart_puts(e->op == NV_DRM_NOUVEAU_VM_BIND_OP_UNMAP ? " UNMAP" : " MAP");
  if (e->op_flags & NV_DRM_NOUVEAU_VM_BIND_SPARSE)
    uart_puts("|SP");
  uart_puts(" va="); uart_print_hex(e->addr);
  uart_puts(" len="); uart_print_hex(e->range);
  uart_puts(" h="); print_int((int)e->handle);
  uart_puts(" vf="); uart_print_hex(e->vmb_flags);
  uart_puts(" w/s="); print_int((int)e->wait_cnt);
  uart_puts("/"); print_int((int)e->sig_cnt);
  uart_puts(" rc="); print_int((int)e->rc);
  uart_puts("\n");
}

/*
 * Dump recent VM_BIND operations for the client VMM identified by pointer
 * equality (never dereferencing `vmm`) around `fault_va` (+-2 MiB) plus the
 * most recent client operations. Safe to call outside all locks on MMU fault.
 */
void nv_drm_dump_vmb_history(const struct nv_vmm *vmm, uint64_t fault_va) {
  uint16_t cid = drm_vmm_to_client_id(vmm);
  uint64_t head = __atomic_load_n(&g_vmb_hist_seq, __ATOMIC_ACQUIRE);
  uart_puts("[NV VMB] hist head="); uart_print_hex(head);
  uart_puts(" c="); print_int((int)cid);
  uart_puts(" drains="); print_int((int)__atomic_load_n(&g_stat_vmb_sync_drains, __ATOMIC_RELAXED));
  uart_puts(" to="); print_int((int)__atomic_load_n(&g_stat_vmb_sync_drain_to, __ATOMIC_RELAXED));
  uart_puts("\n");
  if (head == 0ULL)
    return;

  uint64_t win_lo = (fault_va > NV_DRM_VMB_FAULT_WIN)
                        ? (fault_va - NV_DRM_VMB_FAULT_WIN) : 0ULL;
  uint64_t win_hi = (fault_va <= ~0ULL - NV_DRM_VMB_FAULT_WIN)
                        ? (fault_va + NV_DRM_VMB_FAULT_WIN) : ~0ULL;
  uint64_t start = (head > NV_DRM_VMB_HIST_SIZE)
                       ? (head - NV_DRM_VMB_HIST_SIZE + 1ULL) : 1ULL;

  struct nv_vmb_hist_entry hits[NV_DRM_VMB_DUMP_HITS];
  uint32_t nhits = 0U;
  struct nv_vmb_hist_entry tail[NV_DRM_VMB_DUMP_TAIL];
  uint32_t ntail = 0U;

  for (uint64_t s = head; s >= start; s--) {
    const struct nv_vmb_hist_entry *src =
        &g_vmb_hist[(s - 1ULL) & NV_DRM_VMB_HIST_MASK];
    uint64_t got = __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE);
    if (got != s)
      continue;
    struct nv_vmb_hist_entry snap = *src;
    if (cid != 0U && snap.client_idx != cid)
      continue;
    if (nhits < NV_DRM_VMB_DUMP_HITS && vmb_hist_overlaps(&snap, win_lo, win_hi))
      hits[nhits++] = snap;
    if (ntail < NV_DRM_VMB_DUMP_TAIL)
      tail[ntail++] = snap;
    if (nhits >= NV_DRM_VMB_DUMP_HITS && ntail >= NV_DRM_VMB_DUMP_TAIL)
      break;
    if (s == 1ULL)
      break;
  }

  for (uint32_t i = nhits; i > 0U; i--)
    vmb_hist_print_entry("near", &hits[i - 1U], fault_va);
  for (uint32_t i = ntail; i > 0U; i--)
    vmb_hist_print_entry("last", &tail[i - 1U], fault_va);
}

static void bo_get_locked(uint32_t bo_idx) {
  if (bo_idx > 0 && bo_idx < NV_DRM_BO_POOL_MAX && g_bos[bo_idx].in_use)
    g_bos[bo_idx].refs++;
}

static void bo_put_unlocked(uint32_t bo_idx) {
  if (bo_idx == 0 || bo_idx >= NV_DRM_BO_POOL_MAX) return;
  struct nv_gem_bo copy;
  int drop = 0;
  uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
  if (g_bos[bo_idx].in_use && --g_bos[bo_idx].refs <= 0) {
    copy = g_bos[bo_idx];
    drm_zero(&g_bos[bo_idx], sizeof(g_bos[bo_idx]));
    drop = 1;
  }
  spinlock_release_irqrestore(&g_drm_lock, fl);

  if (drop) {
    /* Drop any attached DMA-BUF sync fences (outside g_drm_lock). */
    nv_sync_fence_slot_clear(&copy.write_fence_idx);
    nv_sync_fence_slot_clear(&copy.read_fence_idx);
    /* Invalidate CE GPU VA cache before releasing physical backing pages. */
    nv_capture_on_bo_free(bo_make_id(copy.gen, bo_idx));
    if (copy.l2_cached)
      __atomic_sub_fetch(&g_stat_l2g_bytes, copy.size, __ATOMIC_RELAXED);
    if (copy.bar1_mapped) {
      /* Include sub-64 KiB VRAM offset so straddling < 64 KiB BOs free all chunks. */
      nv_bar1_free_unmap(copy.bar1_off,
                         copy.size + (copy.vram_phys & NV_DRM_PAGE_64K_MASK));
    }
    if (copy.vram_phys)
      nv_vram_free(copy.vram_phys, copy.size);
    if (copy.gart.npages)
      nv_gart_free(&copy.gart);
  }
}

static inline uint16_t *client_gem_page_ptr_locked(const struct nv_drm_client *c,
                                                   uint32_t page) {
  if (!c || page >= NV_DRM_GEM_DIR_PAGES || !c->gem_pages[page])
    return 0;
  return (uint16_t *)phys_to_virt(c->gem_pages[page]);
}

static inline uint16_t client_gem_get_locked(const struct nv_drm_client *c,
                                             uint32_t idx) {
  uint16_t *pg = client_gem_page_ptr_locked(c, idx >> NV_DRM_GEM_PAGE_SHIFT);
  return pg ? pg[idx & NV_DRM_GEM_PAGE_MASK] : 0u;
}

static uint32_t client_lookup_bo(struct nv_drm_client *c, uint32_t handle) {
  if (!c || handle == 0 || handle > NV_DRM_GEM_MAX)
    return 0;
  uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
  uint32_t idx = client_gem_get_locked(c, handle - 1u);
  if (idx && idx < NV_DRM_BO_POOL_MAX && g_bos[idx].in_use)
    bo_get_locked(idx);
  else
    idx = 0;
  spinlock_release_irqrestore(&g_drm_lock, fl);
  return idx;
}

static int client_install_bo(struct nv_drm_client *c, uint32_t bo_idx,
                             uint32_t *handle_out) {
  for (uint32_t attempt = 0; attempt <= NV_DRM_GEM_DIR_PAGES; attempt++) {
    uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
    if (!c->in_use) {
      spinlock_release_irqrestore(&g_drm_lock, fl);
      return -EBADF;
    }
    uint32_t start = c->gem_hint % NV_DRM_GEM_MAX;
    int need_page = -1;
    for (uint32_t n = 0; n < NV_DRM_GEM_MAX; ) {
      uint32_t i = (start + n) % NV_DRM_GEM_MAX;
      uint32_t p = i >> NV_DRM_GEM_PAGE_SHIFT;
      uint32_t off = i & NV_DRM_GEM_PAGE_MASK;
      uint16_t *pg = client_gem_page_ptr_locked(c, p);
      if (!pg) {
        if (need_page < 0)
          need_page = (int)p;
        n += NV_DRM_GEM_PER_PAGE - off;
        continue;
      }
      if (pg[off] == 0u) {
        pg[off] = (uint16_t)bo_idx;
        c->gem_hint = (i + 1u) % NV_DRM_GEM_MAX;
        if (i + 1u > c->gem_max_used)
          c->gem_max_used = i + 1u;
        bo_get_locked(bo_idx);
        *handle_out = i + 1u;
        spinlock_release_irqrestore(&g_drm_lock, fl);
        return 0;
      }
      n++;
    }
    spinlock_release_irqrestore(&g_drm_lock, fl);

    if (need_page < 0)
      break;

    /* Allocate the new 4 KiB GEM handle page outside g_drm_lock. */
    uint64_t new_pa = frame_alloc_zeroed();
    if (!new_pa)
      return -ENOMEM;

    fl = spinlock_acquire_irqsave(&g_drm_lock);
    if (!c->in_use) {
      spinlock_release_irqrestore(&g_drm_lock, fl);
      frame_free(new_pa);
      return -EBADF;
    }
    if (c->gem_pages[need_page] == 0ULL) {
      c->gem_pages[need_page] = new_pa;
      uint32_t i = (uint32_t)need_page << NV_DRM_GEM_PAGE_SHIFT;
      uint16_t *pg = (uint16_t *)phys_to_virt(new_pa);
      pg[0] = (uint16_t)bo_idx;
      c->gem_hint = (i + 1u) % NV_DRM_GEM_MAX;
      if (i + 1u > c->gem_max_used)
        c->gem_max_used = i + 1u;
      bo_get_locked(bo_idx);
      *handle_out = i + 1u;
      spinlock_release_irqrestore(&g_drm_lock, fl);
      return 0;
    }
    spinlock_release_irqrestore(&g_drm_lock, fl);
    frame_free(new_pa);
  }
  {
    static uint32_t gem_full_cnt = 0;
    if (gem_full_cnt++ < NV_DRM_LOG_LIMIT_BRIEF) {
      uart_puts("[NV DRM] client gem_handles full (max=");
      print_int((int)NV_DRM_GEM_MAX); uart_puts(")\n");
    }
  }
  return -ENOSPC;
}

static struct nv_prime_priv *prime_alloc_locked(uint32_t bo_idx) {
  uint32_t start = g_prime_hint % NV_DRM_PRIME_MAX;
  for (uint32_t n = 0; n < NV_DRM_PRIME_MAX; n++) {
    uint32_t i = (start + n) % NV_DRM_PRIME_MAX;
    if (!g_primes[i].in_use) {
      g_primes[i].in_use = 1;
      g_primes[i].bo_idx = bo_idx;
      g_prime_hint = (i + 1u) % NV_DRM_PRIME_MAX;
      return &g_primes[i];
    }
  }
  return 0;
}

/* ---- HBRDP Zero-Copy BO Export & GPU Capability Hooks -------------------- */

static int nv_drm_hbrdp_export_bo(struct process *p, uint64_t bo_id,
                                  int32_t *fd_out, uint32_t *size_out) {
  if (!p || bo_id == 0 || !fd_out || !size_out)
    return -EINVAL;
  uint32_t bo_idx = (uint32_t)(bo_id & 0xFFFFFFFFULL);
  uint32_t gen = (uint32_t)(bo_id >> 32);
  if (bo_idx == 0 || bo_idx >= NV_DRM_BO_POOL_MAX || gen == 0)
    return -ENOENT;

  uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
  if (!g_bos[bo_idx].in_use || g_bos[bo_idx].gen != gen ||
      g_bos[bo_idx].gart.npages == 0) {
    spinlock_release_irqrestore(&g_drm_lock, fl);
    return -ENOENT;
  }
  struct nv_prime_priv *pp = prime_alloc_locked(bo_idx);
  if (!pp) {
    spinlock_release_irqrestore(&g_drm_lock, fl);
    return -ENOSPC;
  }
  bo_get_locked(bo_idx);
  uint32_t sz = (uint32_t)g_bos[bo_idx].size;
  spinlock_release_irqrestore(&g_drm_lock, fl);

  int fd = file_drm_install(p, NV_DRM_FD_PRIME, pp);
  if (fd < 0) {
    fl = spinlock_acquire_irqsave(&g_drm_lock);
    drm_zero(pp, sizeof(*pp));
    spinlock_release_irqrestore(&g_drm_lock, fl);
    bo_put_unlocked(bo_idx);
    return fd;
  }
  *fd_out = fd;
  *size_out = sz;
  return 0;
}

static void nv_drm_hbrdp_bo_unref(uint64_t bo_id) {
  uint32_t bo_idx = (uint32_t)(bo_id & 0xFFFFFFFFULL);
  if (bo_idx > 0 && bo_idx < NV_DRM_BO_POOL_MAX)
    bo_put_unlocked(bo_idx);
}

static uint32_t nv_drm_hbrdp_get_caps(void) {
  if (!nv_drm_present()) return 0u;
  /* Do not advertise HBRDP_KCAP_ZC_BO for recycled Vulkan swapchain BOs:
   * use synchronous Tier 2 RTX Copy Engine DMA into triple-buffered ring slots
   * (with Tier 3 CPU fallback) so HBRDP never reads a live BO mid-overwrite. */
  uint32_t caps = 0u;
  if (nv_capture_is_available())
    caps |= HBRDP_KCAP_GPU_CE_DMA;
  if (nv_chan_nvenc_count() > 0u)
    caps |= HBRDP_KCAP_NVENC_HW;
  return caps;
}

void nv_drm_register_hbrdp(void) {
  static volatile int registered = 0;
  if (__atomic_exchange_n(&registered, 1, __ATOMIC_ACQ_REL) != 0)
    return;
  struct hbrdp_gpu_ops ops = {
    .bo_export_fd = nv_drm_hbrdp_export_bo,
    .bo_unref = nv_drm_hbrdp_bo_unref,
    .get_caps = nv_drm_hbrdp_get_caps,
  };
  hbrdp_register_gpu_ops(&ops);
}

/* ---- Presence & File Lifecycle ------------------------------------------- */

int nv_drm_present(void) {
  const struct nv_hw_info *hw = nv_get_hw_info();
  return (hw && hw->ready) ? 1 : 0;
}

int nv_drm_open_node(struct file *f, int kind, uint32_t open_flags) {
  if (!f || !nv_drm_present())
    return -ENODEV;
  (void)nv_sync_init();
  (void)nv_chan_init_subsystem();
  nv_drm_register_hbrdp();

  uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
  int slot = -1;
  for (uint32_t i = 0; i < NV_DRM_CLIENT_MAX; i++) {
    if (!g_clients[i].in_use) {
      drm_zero(&g_clients[i], sizeof(g_clients[i]));
      spinlock_init(&g_clients[i].vmm_init_lock);
      g_clients[i].in_use = 1;
      g_clients[i].kind = kind;
      g_clients[i].next_nvif_token = NV_DRM_NVIF_TOKEN_BASE;
      slot = (int)i;
      break;
    }
  }
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (slot < 0) {
    static uint32_t cli_oom = 0;
    if (cli_oom++ < NV_DRM_LOG_LIMIT_BRIEF) {
      uart_puts("[NV DRM] open_node FAIL: g_clients full (max=");
      print_int((int)NV_DRM_CLIENT_MAX);
      uart_puts(", -ENOSPC)\n");
    }
    return -ENOSPC;
  }

  struct nv_drm_client *c = &g_clients[slot];
  c->syncobjs = nv_syncobj_table_create();
  if (!c->syncobjs) {
    fl = spinlock_acquire_irqsave(&g_drm_lock);
    drm_zero(c, sizeof(*c));
    spinlock_release_irqrestore(&g_drm_lock, fl);
    uart_puts("[NV DRM] open_node FAIL: syncobj_table OOM\n");
    return -ENOMEM;
  }

  f->type = FILE_TYPE_DRM;
  f->open_flags = open_flags;
  f->drm.kind = kind;
  f->drm.priv = c;
  return 0;
}

void nv_drm_release_priv(int kind, void *priv) {
  if (!priv || kind == NV_DRM_FD_NONE)
    return;

  if (kind == NV_DRM_FD_SYNCOBJ || kind == NV_DRM_FD_SYNCFILE) {
    nv_sync_fd_release(kind, priv);
    return;
  }

  if (kind == NV_DRM_FD_PRIME) {
    struct nv_prime_priv *pp = (struct nv_prime_priv *)priv;
    uint32_t bo_idx = pp->bo_idx;
    uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
    drm_zero(pp, sizeof(*pp));
    spinlock_release_irqrestore(&g_drm_lock, fl);
    if (bo_idx) bo_put_unlocked(bo_idx);
    return;
  }

  struct nv_drm_client *c = (struct nv_drm_client *)priv;
  for (uint32_t i = 0; i < NV_DRM_CHAN_MAX; i++) {
    if (c->chans[i]) {
      nv_chan_destroy(c->chans[i]);
      c->chans[i] = 0;
    }
  }
  uint32_t gem_lim = c->gem_max_used;
  if (gem_lim > NV_DRM_GEM_MAX) gem_lim = NV_DRM_GEM_MAX;
  for (uint32_t p = 0; p < NV_DRM_GEM_DIR_PAGES; p++) {
    uint64_t pa = c->gem_pages[p];
    if (!pa)
      continue;
    uint32_t base = p << NV_DRM_GEM_PAGE_SHIFT;
    if (base < gem_lim) {
      uint32_t end = gem_lim - base;
      if (end > NV_DRM_GEM_PER_PAGE) end = NV_DRM_GEM_PER_PAGE;
      uint16_t *pg = (uint16_t *)phys_to_virt(pa);
      for (uint32_t j = 0; j < end; j++) {
        if (pg[j]) {
          uint32_t bo_idx = pg[j];
          pg[j] = 0;
          bo_put_unlocked(bo_idx);
        }
      }
    }
    c->gem_pages[p] = 0;
    frame_free(pa);
  }
  if (c->vm_initialized) {
    nv_chan_unbind_vmm(&c->vmm);
    nv_mmu_destroy_vmm(&c->vmm);
    c->vm_initialized = 0;
  }
  if (c->syncobjs) {
    nv_syncobj_table_destroy(c->syncobjs);
    c->syncobjs = 0;
  }

  uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
  drm_zero(c, sizeof(*c));
  spinlock_release_irqrestore(&g_drm_lock, fl);
}

void nv_drm_file_release(struct file *f) {
  if (!f || f->type != FILE_TYPE_DRM || !f->drm.priv)
    return;
  int kind = f->drm.kind;
  void *priv = f->drm.priv;
  f->drm.priv = 0;
  f->drm.kind = NV_DRM_FD_NONE;
  nv_drm_release_priv(kind, priv);
}

int64_t nv_drm_file_size(struct file *f) {
  if (!f || f->type != FILE_TYPE_DRM || f->drm.kind != NV_DRM_FD_PRIME || !f->drm.priv)
    return 0;
  struct nv_prime_priv *pp = (struct nv_prime_priv *)f->drm.priv;
  uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
  uint64_t sz = (pp->bo_idx && pp->bo_idx < NV_DRM_BO_POOL_MAX && g_bos[pp->bo_idx].in_use)
                    ? g_bos[pp->bo_idx].size : 0;
  spinlock_release_irqrestore(&g_drm_lock, fl);
  return (int64_t)sz;
}

void nv_drm_poll_probe(struct file *f, int *r, int *w, int *e) {
  if (!f || f->type != FILE_TYPE_DRM || !f->drm.priv) {
    if (r) *r = 0;
    if (w) *w = 0;
    if (e) *e = 0;
    return;
  }
  if (f->drm.kind == NV_DRM_FD_SYNCOBJ || f->drm.kind == NV_DRM_FD_SYNCFILE) {
    nv_sync_fd_poll(f->drm.kind, f->drm.priv, r, w, e);
    return;
  }
  if (f->drm.kind == NV_DRM_FD_PRIME) {
    struct nv_prime_priv *pp = (struct nv_prime_priv *)f->drm.priv;
    uint32_t bo_idx = 0;
    int is_vram = 0;
    uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
    if (pp->in_use && pp->bo_idx > 0 && pp->bo_idx < NV_DRM_BO_POOL_MAX &&
        g_bos[pp->bo_idx].in_use) {
      bo_idx = pp->bo_idx;
      is_vram = (g_bos[bo_idx].vram_phys != 0ULL) ? 1 : 0;
      bo_get_locked(bo_idx);
    }
    spinlock_release_irqrestore(&g_drm_lock, fl);
    if (!bo_idx) {
      if (r) *r = 1;
      if (w) *w = 1;
      if (e) *e = 0;
      return;
    }
    /* Standard Linux dma_buf_poll semantics: POLLIN waits for GPU write fence
     * completion; POLLOUT waits for both write and read fences. */
    int r_ready = nv_sync_fence_slot_is_signaled(
        &g_bos[bo_idx].write_fence_idx, 0, 0);
    int w_ready = r_ready && nv_sync_fence_slot_is_signaled(
        &g_bos[bo_idx].write_fence_idx, &g_bos[bo_idx].read_fence_idx, 1);
    bo_put_unlocked(bo_idx);
    if (r_ready) {
      __asm__ volatile("mfence" ::: "memory");
      if (is_vram)
        nv_bar2_flush();
    }
    if (r) *r = r_ready;
    if (w) *w = w_ready;
    if (e) *e = 0;
    return;
  }
  if (r) *r = 1;
  if (w) *w = 0;
  if (e) *e = 0;
}

const void *nv_drm_poll_key(struct file *f) {
  if (!f || f->type != FILE_TYPE_DRM) return 0;
  if (f->drm.kind == NV_DRM_FD_SYNCOBJ || f->drm.kind == NV_DRM_FD_SYNCFILE ||
      f->drm.kind == NV_DRM_FD_PRIME)
    return nv_sync_poll_key();
  return 0;
}

/* ---- Core Nouveau / DRM IOCTL Handlers ----------------------------------- */

static uint32_t drm_gr_class(const struct nv_hw_info *hw) {
  if (hw && hw->gr_class) return hw->gr_class;
  if (hw && hw->arch >= NV_ARCH_BLACKWELL) return NV_DRM_BLACKWELL_B_GR_CLASS;
  if (hw && nv_arch_is_blackwell(hw->arch)) return NV_DRM_BLACKWELL_A_GR_CLASS;
  return NV_DRM_DEFAULT_GR_CLASS;
}

static uint32_t drm_ce_class(const struct nv_hw_info *hw) {
  if (hw && hw->ce_class) return hw->ce_class;
  if (hw && hw->arch >= NV_ARCH_BLACKWELL) return NV_DRM_BLACKWELL_B_CE_CLASS;
  if (hw && nv_arch_is_blackwell(hw->arch)) return NV_DRM_BLACKWELL_A_CE_CLASS;
  return NV_DRM_DEFAULT_CE_CLASS;
}

static uint32_t drm_comp_class(const struct nv_hw_info *hw) {
  if (hw && hw->comp_class) return hw->comp_class;
  if (hw && hw->arch >= NV_ARCH_BLACKWELL) return NV_DRM_BLACKWELL_B_COMP_CLASS;
  if (hw && nv_arch_is_blackwell(hw->arch)) return NV_DRM_BLACKWELL_A_COMP_CLASS;
  return NV_DRM_DEFAULT_COMP_CLASS;
}

static uint32_t drm_i2m_class(const struct nv_hw_info *hw) {
  if (hw && hw->i2m_class) return hw->i2m_class;
  if (hw && nv_arch_is_blackwell(hw->arch))
    return NV_DRM_CLASS_I2M_BLACKWELL;
  return NV_DRM_CLASS_I2M_KEPLER;
}

static uint8_t drm_device_family(const struct nv_hw_info *hw) {
  if (hw && nv_arch_is_blackwell(hw->arch))
    return NV_NVIF_DEVICE_INFO_BLACKWELL;
  if (hw && hw->arch == NV_ARCH_HOPPER)
    return NV_NVIF_DEVICE_INFO_HOPPER;
  return NV_NVIF_DEVICE_INFO_ADA;
}

static const char *drm_chip_name(uint32_t chipset) {
  switch (chipset) {
  case NV_DRM_CHIP_AD102: return "AD102";
  case NV_DRM_CHIP_AD103: return "AD103";
  case NV_DRM_CHIP_AD104: return "AD104";
  case NV_DRM_CHIP_AD106: return "AD106";
  case NV_DRM_CHIP_AD107: return "AD107";
  case NV_DRM_CHIP_GB100: return "GB100";
  case NV_DRM_CHIP_GB102: return "GB102";
  case NV_DRM_CHIP_GB202: return "GB202";
  case NV_DRM_CHIP_GB203: return "GB203";
  case NV_DRM_CHIP_GB205: return "GB205";
  case NV_DRM_CHIP_GB206: return "GB206";
  case NV_DRM_CHIP_GB207: return "GB207";
  default:                return "AD102";
  }
}

static int ensure_client_vmm(struct nv_drm_client *c) {
  if (__atomic_load_n(&c->vm_initialized, __ATOMIC_ACQUIRE))
    return 0;
  spinlock_acquire(&c->vmm_init_lock);
  if (__atomic_load_n(&c->vm_initialized, __ATOMIC_RELAXED)) {
    spinlock_release(&c->vmm_init_lock);
    return 0;
  }
  /* Create a user GPU VMM (VER2 5-level on Ada, VER3 6-level on Blackwell) in sysmem. */
  if (nv_mmu_create_vmm(&c->vmm, 0, 1, 0, 0) != 0) {
    spinlock_release(&c->vmm_init_lock);
    return -ENOMEM;
  }
  (void)nv_sync_map_into_vmm(&c->vmm);
  __atomic_store_n(&c->vm_initialized, 1, __ATOMIC_RELEASE);
  spinlock_release(&c->vmm_init_lock);
  return 0;
}

static int handle_drm_version(struct process *p, uint64_t arg) {
  struct nv_drm_version v;
  if (vm_user_read(p, arg, &v, sizeof(v)) != 0)
    return -EFAULT;
  v.version_major = NV_DRM_VERSION_MAJOR;
  v.version_minor = NV_DRM_VERSION_MINOR;
  v.version_patchlevel = NV_DRM_VERSION_PATCH;
  int rc;
  if ((rc = copy_str_to_user(p, v.name, &v.name_len, "nouveau")) != 0 ||
      (rc = copy_str_to_user(p, v.date, &v.date_len, "20120801")) != 0 ||
      (rc = copy_str_to_user(p, v.desc, &v.desc_len, "nVidia Ada/Blackwell")) != 0)
    return rc;
  return vm_kwrite(p, arg, &v, sizeof(v)) == 0 ? 0 : -EFAULT;
}

static int handle_drm_get_cap(struct process *p, uint64_t arg) {
  struct nv_drm_get_cap gc;
  if (vm_user_read(p, arg, &gc, sizeof(gc)) != 0)
    return -EFAULT;
  switch (gc.capability) {
  case NV_DRM_CAP_PRIME:               gc.value = NV_DRM_PRIME_CAP_IMPORT | NV_DRM_PRIME_CAP_EXPORT; break;
  case NV_DRM_CAP_TIMESTAMP_MONOTONIC: gc.value = 1; break;
  case NV_DRM_CAP_SYNCOBJ:             gc.value = 1; break;
  case NV_DRM_CAP_SYNCOBJ_TIMELINE:    gc.value = 1; break;
  case NV_DRM_CAP_DUMB_BUFFER:         gc.value = 0; break;
  case NV_DRM_CAP_ADDFB2_MODIFIERS:    gc.value = 0; break;
  case NV_DRM_CAP_CRTC_IN_VBLANK_EVENT:gc.value = 0; break;
  default:                             return -EINVAL;
  }
  return vm_kwrite(p, arg, &gc, sizeof(gc)) == 0 ? 0 : -EFAULT;
}

static int handle_nouveau_getparam(struct process *p, uint64_t arg) {
  struct nv_drm_nouveau_getparam gp;
  if (vm_user_read(p, arg, &gp, sizeof(gp)) != 0)
    return -EFAULT;
  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!hw || !hw->ready) return -ENODEV;

  switch (gp.param) {
  case NV_NOUVEAU_GETPARAM_PCI_VENDOR:    gp.value = hw->vendor_id ? hw->vendor_id : NV_DRM_DEFAULT_VENDOR_ID; break;
  case NV_NOUVEAU_GETPARAM_PCI_DEVICE:    gp.value = hw->device_id ? hw->device_id : NV_DRM_DEFAULT_DEVICE_ID; break;
  case NV_NOUVEAU_GETPARAM_BUS_TYPE:      gp.value = NV_DRM_BUS_TYPE_PCIE; break;
  case NV_NOUVEAU_GETPARAM_FB_SIZE:       gp.value = nv_vram_total_bytes() ? nv_vram_total_bytes() : hw->vram_total; break;
  case NV_NOUVEAU_GETPARAM_AGP_SIZE:      gp.value = 0ULL; break;
  case NV_NOUVEAU_GETPARAM_CHIPSET_ID:    gp.value = hw->chipset ? hw->chipset : (uint64_t)NV_DRM_DEFAULT_CHIPSET_ID; break;
  case NV_NOUVEAU_GETPARAM_VM_VRAM_BASE:  gp.value = 0ULL; break;
  case NV_NOUVEAU_GETPARAM_GRAPH_UNITS: {
      uint64_t gpc = hw->gpc_count ? hw->gpc_count : NV_DRM_DEFAULT_GPC_COUNT;
      uint64_t tpc = hw->tpc_count ? hw->tpc_count : NV_DRM_DEFAULT_TPC_COUNT;
      gp.value = (tpc << NV_DRM_GRAPH_UNITS_TPC_SHIFT) | (gpc & NV_DRM_GRAPH_UNITS_GPC_MASK);
      break;
    }
  case NV_NOUVEAU_GETPARAM_PTIMER_TIME:   gp.value = nv_ptimer_read(); break;
  case NV_NOUVEAU_GETPARAM_HAS_BO_USAGE:  gp.value = 1ULL; break;
  case NV_NOUVEAU_GETPARAM_HAS_PAGEFLIP:  gp.value = 1ULL; break;
  case NV_NOUVEAU_GETPARAM_EXEC_PUSH_MAX: gp.value = (uint64_t)NV_DRM_MAX_EXEC_PUSHES; break;
  case NV_NOUVEAU_GETPARAM_VRAM_BAR_SIZE: gp.value = nv_bar1_managed_bytes(); break;
  case NV_NOUVEAU_GETPARAM_VRAM_USED: {
      uint64_t u = nv_vram_used_bytes();
      gp.value = u ? u : NV_DRM_MIN_VRAM_USED_REPORT;
      break;
    }
  case NV_NOUVEAU_GETPARAM_HAS_VMA_TILEMODE: gp.value = 1ULL; break;
  default: return -EINVAL;
  }
  return vm_kwrite(p, arg, &gp, sizeof(gp)) == 0 ? 0 : -EFAULT;
}

static void fill_gem_info(uint32_t handle, const struct nv_gem_bo *bo,
                          struct nv_drm_nouveau_gem_info *info) {
  info->handle = handle;
  info->domain = bo->domain;
  info->size = bo->size;
  info->offset = 0;
  info->map_handle = bo->map_handle;
  info->tile_mode = bo->tile_mode;
  info->tile_flags = bo->tile_flags;
}

/*
 * Allocate a new GEM BO in VRAM or coherent GART sysmem and install it into
 * the client's handle table.
 *
 * Page-size / alignment heuristics:
 * - VRAM BOs >= 2 MiB that are already 2 MiB multiples or >= 8 MiB (capping
 *   rounding slack below 25%) promote to 2 MiB alignment so VM_BIND can emit
 *   2M GPU PTEs and cut TLB pressure; a 64K-aligned fallback is preserved in
 *   case fragmented VRAM cannot satisfy 2 MiB, and callers allowing both
 *   VRAM | GART spill cleanly to GART on VRAM exhaustion.
 * - GART-only BOs <= 2 MiB (without NONCONTIG) first try a physically
 *   contiguous 64K-aligned allocation so SYSMEM staging/upload heaps qualify
 *   for 64K PTEs, falling back seamlessly to scattered 4K pages.
 */
static int handle_gem_new(struct process *p, struct nv_drm_client *c, uint64_t arg) {
  struct nv_drm_nouveau_gem_new req;
  if (vm_user_read(p, arg, &req, sizeof(req)) != 0)
    return -EFAULT;
  if (req.info.size == 0)
    return -EINVAL;

  uint32_t domain = req.info.domain;
  if (!(domain & (NV_NOUVEAU_GEM_DOMAIN_VRAM | NV_NOUVEAU_GEM_DOMAIN_GART)))
    domain |= NV_NOUVEAU_GEM_DOMAIN_GART;

  if (req.align && (req.align & (req.align - 1u)) != 0)
    return -EINVAL;
  uint64_t base_align = req.align ? req.align : NV_PAGE_4K;
  if (base_align < NV_PAGE_4K) base_align = NV_PAGE_4K;
  int steer_share_gart = nv_drm_should_steer_share_to_gart(
      domain, req.info.tile_mode, req.info.tile_flags, req.info.size, base_align);
  uint64_t align = base_align;
  uint64_t vram_fb_align = 0;
  uint64_t vram_fb_size = 0;
  if (domain & NV_NOUVEAU_GEM_DOMAIN_VRAM) {
    if (align < NV_PAGE_2M && req.info.size >= NV_DRM_VRAM_2M_MIN_SIZE &&
        ((req.info.size & NV_DRM_PAGE_2M_MASK) == 0 ||
         req.info.size >= NV_DRM_VRAM_2M_FORCE_SIZE)) {
      vram_fb_align = (align < NV_PAGE_64K) ? NV_PAGE_64K : align;
      vram_fb_size = (req.info.size + vram_fb_align - 1ULL) & ~(vram_fb_align - 1ULL);
      align = NV_PAGE_2M;
    } else if (align < NV_PAGE_64K && req.info.size >= NV_PAGE_64K) {
      align = NV_PAGE_64K;
    }
  }
  uint64_t size = (req.info.size + align - 1ULL) & ~(align - 1ULL);
  uint64_t gart_size = (req.info.size + base_align - 1ULL) & ~(base_align - 1ULL);
  if (size < req.info.size || gart_size < req.info.size ||
      (vram_fb_align && vram_fb_size < req.info.size))
    return -EINVAL;

  uint32_t bo_idx = 0;
  uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
  uint32_t span = NV_DRM_BO_POOL_MAX - 1u;
  uint32_t start = (g_bo_hint >= 1u && g_bo_hint < NV_DRM_BO_POOL_MAX) ? (g_bo_hint - 1u) : 0u;
  for (uint32_t n = 0; n < span; n++) {
    uint32_t i = 1u + ((start + n) % span);
    if (!g_bos[i].in_use) {
      drm_zero(&g_bos[i], sizeof(g_bos[i]));
      uint32_t gen = g_bo_gen++;
      if (gen == 0) gen = g_bo_gen++;
      g_bos[i].in_use = 1;
      g_bos[i].gen = gen;
      g_bos[i].refs = 1;
      bo_idx = i;
      g_bo_hint = 1u + (i % span);
      break;
    }
  }
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (!bo_idx) {
    static uint32_t bo_full_cnt = 0;
    if (bo_full_cnt++ < NV_DRM_LOG_LIMIT_BRIEF) {
      uart_puts("[NV DRM] GEM_NEW g_bos pool full (max=");
      print_int((int)NV_DRM_BO_POOL_MAX); uart_puts(")\n");
    }
    return -ENOMEM;
  }

  struct nv_gem_bo *bo = &g_bos[bo_idx];
  bo->domain = domain;
  bo->size = size;
  bo->tile_mode = req.info.tile_mode;
  bo->tile_flags = req.info.tile_flags;
  /* Encode 1-based bo_idx in bits [63:32] so mmap(renderD128) can dispatch without a fake-offset allocator. */
  bo->map_handle = ((uint64_t)bo_idx) << NV_DRM_MAP_HANDLE_BO_SHIFT;

  int rc = 0;
  if (steer_share_gart) {
    /*
     * Exportable linear BO (e.g. X11 DRI3 swapchain image): back with coherent
     * WB GART sysmem so XHOBBY.BIN reads cached host RAM at GB/s instead of
     * uncached PCIe BAR1 WC (~5 MiB/s), falling back to VRAM on host-RAM OOM.
     */
    rc = nv_gart_alloc(gart_size, 0, &bo->gart);
    if (rc == 0) {
      size = gart_size;
      bo->size = gart_size;
      bo->domain = (domain & ~NV_NOUVEAU_GEM_DOMAIN_VRAM) | NV_NOUVEAU_GEM_DOMAIN_GART;
      bo->no_l2_gart = 1u;
      __atomic_add_fetch(&g_stat_share_gart, 1ULL, __ATOMIC_RELAXED);
    } else {
      steer_share_gart = 0;
    }
  }
  if (!steer_share_gart && (domain & NV_NOUVEAU_GEM_DOMAIN_VRAM)) {
    rc = nv_vram_alloc(size, align, &bo->vram_phys);
    if (rc != 0 && vram_fb_align) {
      rc = nv_vram_alloc(vram_fb_size, vram_fb_align, &bo->vram_phys);
      if (rc == 0) {
        size = vram_fb_size;
        bo->size = size;
      }
    }
    if (rc != 0 && (domain & NV_NOUVEAU_GEM_DOMAIN_GART)) {
      if (vram_fb_size) {
        size = vram_fb_size;
        bo->size = size;
      }
      bo->domain = (domain & ~NV_NOUVEAU_GEM_DOMAIN_VRAM) | NV_NOUVEAU_GEM_DOMAIN_GART;
      rc = nv_gart_alloc(size, 0, &bo->gart);
    }
  } else if (!steer_share_gart) {
    int want_contig = (size <= NV_DRM_GART_CONTIG_MAX_SIZE &&
                       !(req.info.tile_flags & NV_NOUVEAU_GEM_TILE_NONCONTIG));
    if (want_contig && size > NV_PAGE_64K) {
      /* After a >64K contiguous probe fails under fragmentation, briefly skip
       * large frame_alloc_contig() bitmap scans and fall straight to 4K GART. */
      uint32_t skip = __atomic_load_n(&g_gart_contig_skip, __ATOMIC_RELAXED);
      while (skip > 0u &&
             !__atomic_compare_exchange_n(&g_gart_contig_skip, &skip, skip - 1u, 0,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
      }
      if (skip > 0u)
        want_contig = 0;
    }
    rc = nv_gart_alloc(size, want_contig, &bo->gart);
    if (rc != 0 && want_contig) {
      if (size > NV_PAGE_64K)
        __atomic_store_n(&g_gart_contig_skip, NV_DRM_GART_CONTIG_BACKOFF,
                         __ATOMIC_RELAXED);
      rc = nv_gart_alloc(size, 0, &bo->gart);
    }
  }
  if (rc != 0) {
    static uint32_t alloc_fail_cnt = 0;
    if (alloc_fail_cnt++ < NV_DRM_LOG_LIMIT_ERR) {
      uart_puts("[NV DRM] GEM_NEW alloc FAIL dom=0x"); uart_print_hex(domain);
      uart_puts(" sz=0x"); uart_print_hex(size);
      uart_puts(" rc="); print_int(rc);
      uart_puts(" vram_free=0x"); uart_print_hex(nv_vram_free_bytes());
      uart_puts("\n");
    }
    bo_put_unlocked(bo_idx);
    return rc;
  }

  uint32_t handle = 0;
  rc = client_install_bo(c, bo_idx, &handle);
  bo_put_unlocked(bo_idx); /* client handle now holds the ref */
  if (rc != 0) return rc;

  fill_gem_info(handle, bo, &req.info);
  return vm_kwrite(p, arg, &req, sizeof(req)) == 0 ? 0 : -EFAULT;
}

static int handle_gem_info(struct process *p, struct nv_drm_client *c, uint64_t arg) {
  struct nv_drm_nouveau_gem_info info;
  if (vm_user_read(p, arg, &info, sizeof(info)) != 0)
    return -EFAULT;
  uint32_t bo_idx = client_lookup_bo(c, info.handle);
  if (!bo_idx) return -ENOENT;
  fill_gem_info(info.handle, &g_bos[bo_idx], &info);
  bo_put_unlocked(bo_idx);
  return vm_kwrite(p, arg, &info, sizeof(info)) == 0 ? 0 : -EFAULT;
}

static int handle_gem_close(struct process *p, struct nv_drm_client *c, uint64_t arg) {
  struct nv_drm_gem_close gc;
  if (vm_user_read(p, arg, &gc, sizeof(gc)) != 0)
    return -EFAULT;
  if (gc.handle == 0 || gc.handle > NV_DRM_GEM_MAX)
    return -EINVAL;
  uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
  uint32_t bo_idx = 0;
  uint32_t idx = gc.handle - 1u;
  uint16_t *pg = client_gem_page_ptr_locked(c, idx >> NV_DRM_GEM_PAGE_SHIFT);
  if (pg) {
    bo_idx = pg[idx & NV_DRM_GEM_PAGE_MASK];
    pg[idx & NV_DRM_GEM_PAGE_MASK] = 0;
  }
  if (gc.handle == c->gem_max_used) {
    while (c->gem_max_used > 0u) {
      uint32_t last = c->gem_max_used - 1u;
      uint32_t p = last >> NV_DRM_GEM_PAGE_SHIFT;
      if (!c->gem_pages[p]) {
        c->gem_max_used = p << NV_DRM_GEM_PAGE_SHIFT;
        continue;
      }
      if (client_gem_get_locked(c, last) != 0u)
        break;
      c->gem_max_used--;
    }
  }
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (!bo_idx) return -ENOENT;
  bo_put_unlocked(bo_idx);
  return 0;
}

static int handle_vm_init(struct process *p, struct nv_drm_client *c, uint64_t arg) {
  struct nv_drm_nouveau_vm_init vi;
  if (vm_user_read(p, arg, &vi, sizeof(vi)) != 0)
    return -EFAULT;
  int rc = ensure_client_vmm(c);
  if (rc != 0) return rc;
  c->vmm.kernel_managed_addr = vi.kernel_managed_addr;
  c->vmm.kernel_managed_size = vi.kernel_managed_size;
  if (vi.kernel_managed_size >= NV_DRM_KVA_MIN_SIZE &&
      vi.kernel_managed_addr >= NV_DRM_KVA_MIN_ADDR &&
      vi.kernel_managed_addr + NV_DRM_KVA_MIN_SIZE <= NV_DRM_GPU_VA_LIMIT) {
    c->vmm.gr_va_next = vi.kernel_managed_addr;
  }
  return 0;
}

/* Helper to copy wait/signal sync arrays and optionally wait before side effects. */
static int wait_sync_entries(struct process *p, struct nv_drm_client *c,
                             const struct nv_drm_nouveau_sync *syncs,
                             uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    uint32_t h = syncs[i].handle;
    uint64_t pt = ((syncs[i].flags & NV_DRM_NOUVEAU_SYNC_TYPE_MASK) ==
                   NV_DRM_NOUVEAU_SYNC_TIMELINE_SYNCOBJ)
                      ? syncs[i].timeline_value : 0ULL;
    /* Wait forever until satisfied (returns NV_DRM_PARKED if pending). */
    int rc = nv_sync_ioctl_wait(p, c->syncobjs, &h, &pt, 1,
                                NV_DRM_WAIT_INFINITE_NS,
                                NV_DRM_SYNCOBJ_WAIT_FOR_SUBMIT,
                                pt != 0, 0);
    if (rc != 0) return rc;
  }
  return 0;
}

static int wait_sync_array(struct process *p, struct nv_drm_client *c,
                           uint64_t ptr, uint32_t count) {
  if (count == 0) return 0;
  if (count > NV_DRM_MAX_IOCTL_SYNCS) return -EINVAL;
  struct nv_drm_nouveau_sync syncs[NV_DRM_MAX_IOCTL_SYNCS];
  if (vm_user_read(p, ptr, syncs, (int)(count * sizeof(syncs[0]))) != 0)
    return -EFAULT;
  return wait_sync_entries(p, c, syncs, count);
}

/*
 * Signal or attach a hardware semaphore fence to all `count` output syncobjs
 * under a single g_obj_lock acquisition. When use_hw_sem != 0, this function
 * always consumes the caller's initial ref on `sem_slot` (even on error).
 */
static int signal_sync_array(struct process *p, struct nv_drm_client *c,
                             uint64_t ptr, uint32_t count,
                             int use_hw_sem, uint32_t sem_slot, uint64_t sem_val) {
  if (count == 0) {
    if (use_hw_sem && sem_slot) nv_sync_free_sem_slot(sem_slot);
    return 0;
  }
  if (count > NV_DRM_MAX_IOCTL_SYNCS) {
    if (use_hw_sem && sem_slot) nv_sync_free_sem_slot(sem_slot);
    return -EINVAL;
  }
  struct nv_drm_nouveau_sync syncs[NV_DRM_MAX_IOCTL_SYNCS];
  if (vm_user_read(p, ptr, syncs, (int)(count * sizeof(syncs[0]))) != 0) {
    if (use_hw_sem && sem_slot) nv_sync_free_sem_slot(sem_slot);
    return -EFAULT;
  }

  uint32_t handles[NV_DRM_MAX_IOCTL_SYNCS];
  uint64_t pts[NV_DRM_MAX_IOCTL_SYNCS];
  for (uint32_t i = 0; i < count; i++) {
    handles[i] = syncs[i].handle;
    pts[i] = ((syncs[i].flags & NV_DRM_NOUVEAU_SYNC_TYPE_MASK) ==
              NV_DRM_NOUVEAU_SYNC_TIMELINE_SYNCOBJ)
                 ? syncs[i].timeline_value : 0ULL;
  }
  if (use_hw_sem)
    return nv_sync_attach_fences_batch(c->syncobjs, handles, pts, count,
                                       sem_slot, sem_val, 1);
  return nv_sync_ioctl_signal(c->syncobjs, handles, pts, count);
}

/*
 * Map a BO sub-range chunk-by-chunk at the largest GPU page size where VA, PA,
 * and remaining length all align (4K head -> 64K prefix -> 2M body -> 64K/4K
 * tail) rather than degrading an entire multi-MiB bind to 4K PTEs for one
 * unaligned edge:
 * - When VA and PA share the same 64K phase ((va ^ pa) & 64K_MASK == 0), a 4K
 *   head stops at the next 64K boundary so the next iteration promotes to 64K.
 * - Similarly, when VA and PA share the same 2M phase, a 64K prefix stops at
 *   the next 2M boundary to unlock 2M PTEs for the bulk of the mapping.
 * - Scatter GART BOs (!pa_known) let PA optimistically mirror VA and rely on
 *   nv_mmu_map_range to downgrade non-contiguous large pages to 4K.
 */
static int vm_bind_map_bo_chunked(struct nv_drm_client *c, uint64_t va,
                                  uint64_t boff, uint64_t rem,
                                  struct nv_gem_bo *bo, uint8_t kind) {
  int is_vram = bo->vram_phys != 0;
  int pa_known = is_vram || bo->gart.contig;
  uint64_t pa_base = is_vram ? bo->vram_phys
                             : (bo->gart.contig ? bo->gart.contig_phys : 0);
  int use_l2_gart = !is_vram && !bo->no_l2_gart && nv_gart_l2_cached_enabled() &&
                    (bo->size >= NV_DRM_GART_L2_MIN_SIZE);
  int sys_tgt = use_l2_gart ? NV_MEM_TARGET_SYSMEM_CACHED
                            : NV_MEM_TARGET_SYSMEM;
  while (rem) {
    uint64_t pa = pa_known ? pa_base + boff : va;
    uint64_t len;
    uint32_t pg;
    if (((va | pa) & NV_DRM_PAGE_2M_MASK) == 0 && rem >= NV_PAGE_2M) {
      pg = (uint32_t)NV_PAGE_2M;
      len = rem & ~NV_DRM_PAGE_2M_MASK;
    } else if (((va | pa) & NV_DRM_PAGE_64K_MASK) == 0 && rem >= NV_PAGE_64K) {
      pg = (uint32_t)NV_PAGE_64K;
      len = rem & ~NV_DRM_PAGE_64K_MASK;
      if (((va ^ pa) & NV_DRM_PAGE_2M_MASK) == 0) {
        uint64_t to2m = NV_PAGE_2M - (va & NV_DRM_PAGE_2M_MASK);
        if (to2m < len) len = to2m;
      }
    } else {
      pg = (uint32_t)NV_PAGE_4K;
      len = rem;
      if (((va ^ pa) & NV_DRM_PAGE_64K_MASK) == 0) {
        uint64_t to64 = NV_PAGE_64K - (va & NV_DRM_PAGE_64K_MASK);
        if (to64 < len) len = to64;
      }
    }
    int rc = is_vram
                 ? nv_mmu_map_range(&c->vmm, va, len, pg, NV_MEM_TARGET_VRAM, pa,
                                    0, 0, kind, 0, 0)
                 : nv_mmu_map_range(&c->vmm, va, len, pg, sys_tgt, 0,
                                    &bo->gart, boff, kind, 0, 0);
    if (rc != 0) return rc;
    if (use_l2_gart && !__atomic_exchange_n(&bo->l2_cached, 1u, __ATOMIC_RELAXED))
      __atomic_add_fetch(&g_stat_l2g_bytes, bo->size, __ATOMIC_RELAXED);
    uint32_t spg = pa_known ? pg : (uint32_t)NV_PAGE_4K;
    if (spg == NV_PAGE_2M)
      __atomic_add_fetch(&g_stat_vmb_2m, 1ULL, __ATOMIC_RELAXED);
    else if (spg == NV_PAGE_64K)
      __atomic_add_fetch(&g_stat_vmb_64k, 1ULL, __ATOMIC_RELAXED);
    else
      __atomic_add_fetch(&g_stat_vmb_4k, 1ULL, __ATOMIC_RELAXED);
    va += len;
    boff += len;
    rem -= len;
  }
  return 0;
}

/*
 * Drain all busy GPU channels on client `c` before executing a synchronous
 * VM_BIND(OP_UNMAP) (RUN_ASYNC == 0, wait_count == 0, sig_count == 0).
 *
 * Deadlock-free invariant:
 *   - handle_exec() never emits GPU HW waits for unsubmitted/future work.
 *   - sig_count == 0 ensures no GPU channel awaits this VM_BIND.
 *   - vkQueueBindSparse always sets RUN_ASYNC and bypasses this path.
 *   - Synchronous OP_MAP (no OP_UNMAP in vb->op_ptr) returns immediately.
 *   - Bounded NV_DRM_SYNC_UNMAP_DRAIN_US (2 s) guarantees teardown after an
 *     Xid 31 fault proceeds cleanly rather than hanging indefinitely.
 */
static int vm_bind_drain_sync_unmap(struct process *p, struct nv_drm_client *c,
                                    const struct nv_drm_nouveau_vm_bind *vb) {
  uint32_t slots[NV_DRM_CHAN_MAX];
  uint64_t seqs[NV_DRM_CHAN_MAX];
  uint32_t n = 0U;
  for (uint32_t i = 0; i < NV_DRM_CHAN_MAX; i++) {
    struct nv_channel *ch = __atomic_load_n(&c->chans[i], __ATOMIC_ACQUIRE);
    if (!ch)
      continue;
    uint32_t sl = 0U;
    uint64_t sq = 0ULL;
    if (nv_chan_get_done_sem(ch, &sl, &sq) == 0 && sl != 0U && sq != 0ULL &&
        nv_sync_read_sem(sl) < sq) {
      slots[n] = sl;
      seqs[n] = sq;
      n++;
    }
  }
  if (n == 0U) {
    (void)nv_sync_wait_sems_parked(p, 0, 0, 0U, 0ULL);
    return 0;
  }

  int has_unmap = 0;
  uint32_t scanned = 0U;
  while (scanned < vb->op_count && !has_unmap) {
    uint32_t batch = vb->op_count - scanned;
    if (batch > NV_DRM_MAX_VM_BIND_OPS)
      batch = NV_DRM_MAX_VM_BIND_OPS;
    struct nv_drm_nouveau_vm_bind_op ops[NV_DRM_MAX_VM_BIND_OPS];
    if (vm_user_read(p, vb->op_ptr + (uint64_t)scanned * sizeof(ops[0]),
                     ops, (int)(batch * sizeof(ops[0]))) != 0)
      return -EFAULT;
    for (uint32_t i = 0; i < batch; i++) {
      if (ops[i].op == NV_DRM_NOUVEAU_VM_BIND_OP_UNMAP) {
        has_unmap = 1;
        break;
      }
    }
    scanned += batch;
  }
  if (!has_unmap)
    return 0;

  int wrc = nv_sync_wait_sems_parked(p, slots, seqs, n, NV_DRM_SYNC_UNMAP_DRAIN_US);
  if (wrc == NV_DRM_PARKED)
    return NV_DRM_PARKED;
  if (wrc == 0) {
    __atomic_add_fetch(&g_stat_vmb_sync_drains, 1ULL, __ATOMIC_RELAXED);
    return 0;
  }
  if (wrc == -ETIME) {
    __atomic_add_fetch(&g_stat_vmb_sync_drain_to, 1ULL, __ATOMIC_RELAXED);
    static uint32_t drain_to_warns = 0U;
    if (drain_to_warns++ < NV_DRM_LOG_LIMIT_BRIEF) {
      int pid = p ? process_group(p)->pid : 0;
      uart_puts("[NV DRM] sync UNMAP drain timeout pid="); print_int(pid);
      uart_puts(" nch="); print_int((int)n);
      uart_puts(" slot0="); print_int((int)slots[0]);
      uart_puts(" cur=0x"); uart_print_hex(nv_sync_read_sem(slots[0]));
      uart_puts(" tgt=0x"); uart_print_hex(seqs[0]);
      uart_puts("\n");
    }
    return 0;
  }
  return wrc;
}

static int handle_vm_bind(struct process *p, struct nv_drm_client *c, uint64_t arg) {
  struct nv_drm_nouveau_vm_bind vb;
  if (vm_user_read(p, arg, &vb, sizeof(vb)) != 0)
    return -EFAULT;
  {
    int vrc = ensure_client_vmm(c);
    if (vrc != 0) return vrc;
  }

  /* Wait on input fences before mutating GPU page tables (safe for l_park restart). */
  int rc = wait_sync_array(p, c, vb.wait_ptr, vb.wait_count);
  if (rc != 0) return rc;

  /* Serialize synchronous OP_UNMAP against active GPU channels before clearing PTEs. */
  if (!(vb.flags & NV_DRM_NOUVEAU_VM_BIND_RUN_ASYNC) &&
      vb.wait_count == 0U && vb.sig_count == 0U && vb.op_count > 0U) {
    int drc = vm_bind_drain_sync_unmap(p, c, &vb);
    if (drc != 0)
      return drc;
  }

  uint16_t cid = drm_client_slot_id(c);
  uint32_t done = 0;
  int touched = 0;
  while (done < vb.op_count) {
    uint32_t batch = vb.op_count - done;
    if (batch > NV_DRM_MAX_VM_BIND_OPS) batch = NV_DRM_MAX_VM_BIND_OPS;
    struct nv_drm_nouveau_vm_bind_op ops[NV_DRM_MAX_VM_BIND_OPS];
    if (vm_user_read(p, vb.op_ptr + (uint64_t)done * sizeof(ops[0]),
                     ops, (int)(batch * sizeof(ops[0]))) != 0)
      return -EFAULT;

    for (uint32_t i = 0; i < batch; i++) {
      const struct nv_drm_nouveau_vm_bind_op *op = &ops[i];
      if ((op->addr & NV_DRM_PAGE_4K_MASK) || (op->range & NV_DRM_PAGE_4K_MASK) ||
          op->range == 0 || op->addr + op->range < op->addr) {
        vmb_hist_record(cid, &vb, op, -EINVAL);
        return -EINVAL;
      }
      if (op->op == NV_DRM_NOUVEAU_VM_BIND_OP_MAP &&
          (op->addr >> NV_DRM_GPU_VA_BITS) != 0) {
        static uint32_t vb_hi_warn = 0;
        if (vb_hi_warn++ < NV_DRM_LOG_LIMIT_BRIEF) {
          uart_puts("[NV DRM] NOTE VM_BIND addr>=1TiB: 0x");
          uart_print_hex(op->addr);
          uart_puts("\n");
        }
      }
      uint64_t op_end = op->addr + op->range;
      uint64_t sem_va_end =
          NV_SYNC_SEM_GPU_VA + (uint64_t)NV_SYNC_SEM_SLOTS * sizeof(uint64_t);
      if ((op->addr < NV_CHAN_RESERVE_VA + NV_CHAN_RESERVE_BYTES &&
           op_end > NV_CHAN_RESERVE_VA) ||
          (op->addr < sem_va_end && op_end > NV_SYNC_SEM_GPU_VA)) {
        static uint32_t vb_rsvd_warn = 0;
        if (vb_rsvd_warn++ < NV_DRM_LOG_LIMIT_BRIEF) {
          uart_puts("[NV DRM] WARN VM_BIND overlaps kernel VA! op=");
          print_int((int)op->op);
          uart_puts(" va=0x"); uart_print_hex(op->addr);
          uart_puts(" len=0x"); uart_print_hex(op->range);
          uart_puts("\n");
        }
      }
      if (op->op == NV_DRM_NOUVEAU_VM_BIND_OP_UNMAP) {
        if (op->flags & NV_DRM_NOUVEAU_VM_BIND_SPARSE)
          rc = nv_mmu_sparse_region_unmap(&c->vmm, op->addr, op->range);
        else
          rc = nv_mmu_unmap_preserve_sparse(&c->vmm, op->addr, op->range);
        vmb_hist_record(cid, &vb, op, rc);
        if (rc != 0) return rc;
        touched = 1;
      } else if (op->op == NV_DRM_NOUVEAU_VM_BIND_OP_MAP) {
        if (op->flags & NV_DRM_NOUVEAU_VM_BIND_SPARSE) {
          rc = nv_mmu_sparse_region_map(&c->vmm, op->addr, op->range);
          vmb_hist_record(cid, &vb, op, rc);
          if (rc != 0) return rc;
          touched = 1;
          continue;
        }
        if (op->handle == 0) {
          rc = nv_mmu_map_sparse(&c->vmm, op->addr, op->range);
          vmb_hist_record(cid, &vb, op, rc);
          if (rc != 0) return rc;
          touched = 1;
          continue;
        }
        uint32_t bo_idx = client_lookup_bo(c, op->handle);
        if (!bo_idx) {
          vmb_hist_record(cid, &vb, op, -ENOENT);
          return -ENOENT;
        }
        struct nv_gem_bo *bo = &g_bos[bo_idx];
        if ((op->bo_offset & NV_DRM_PAGE_4K_MASK) || op->bo_offset > bo->size ||
            op->range > bo->size - op->bo_offset) {
          bo_put_unlocked(bo_idx);
          vmb_hist_record(cid, &vb, op, -EINVAL);
          return -EINVAL;
        }
        uint8_t raw_kind = (uint8_t)(op->flags & NV_DRM_VM_BIND_KIND_MASK);
        uint8_t kind = nv_mmu_sanitize_kind(raw_kind, bo->vram_phys != 0);
        rc = vm_bind_map_bo_chunked(c, op->addr, op->bo_offset, op->range, bo, kind);
        bo_put_unlocked(bo_idx);
        vmb_hist_record(cid, &vb, op, rc);
        if (rc != 0) return rc;
        touched = 1;
      } else {
        vmb_hist_record(cid, &vb, op, -EINVAL);
        return -EINVAL;
      }
    }
    done += batch;
  }

  if (touched)
    nv_mmu_flush_tlb(&c->vmm);

  return signal_sync_array(p, c, vb.sig_ptr, vb.sig_count, 0, 0, 0);
}

static int handle_channel_alloc(struct process *p, struct nv_drm_client *c,
                                uint64_t arg) {
  struct nv_drm_nouveau_channel_alloc req;
  if (vm_user_read(p, arg, &req, sizeof(req)) != 0)
    return -EFAULT;
  int vrc = ensure_client_vmm(c);
  if (vrc != 0) {
    uart_puts("[NV DRM] CHANNEL_ALLOC ensure_client_vmm FAIL rc=");
    print_int(vrc); uart_puts("\n");
    return vrc;
  }

  int cslot = -1;
  for (uint32_t i = 0; i < NV_DRM_CHAN_MAX; i++) {
    if (!c->chans[i]) { cslot = (int)i; break; }
  }
  if (cslot < 0) {
    uart_puts("[NV DRM] CHANNEL_ALLOC FAIL: client chan table full (-ENOSPC)\n");
    return -ENOSPC;
  }

  /* Pick GR engine unless CE explicitly requested. */
  uint32_t eng_hint = NV_DRM_ENGINE_GRAPHICS;
  if (req.tt_ctxdma_handle == NV_NOUVEAU_FIFO_ENGINE_CE)
    eng_hint = NV_DRM_ENGINE_COPY0;

  struct nv_channel *ch = 0;
  int rc = nv_chan_create(&c->vmm, eng_hint, &ch);
  if (rc != 0) {
    static uint32_t challoc_err = 0;
    if (challoc_err++ < NV_DRM_LOG_LIMIT_ERR) {
      int pid = p ? process_group(p)->pid : 0;
      uart_puts("[NV DRM] CHANNEL_ALLOC FAIL pid="); print_int(pid);
      uart_puts(" eng=0x"); uart_print_hex(eng_hint);
      uart_puts(" rc="); print_int(rc);
      uart_puts("\n");
    }
    return rc;
  }

  __atomic_store_n(&c->chans[cslot], ch, __ATOMIC_RELEASE);
  req.channel = cslot + 1;
  req.pushbuf_domains = NV_NOUVEAU_GEM_DOMAIN_VRAM | NV_NOUVEAU_GEM_DOMAIN_GART;
  const struct nv_hw_info *hw = nv_get_hw_info();
  req.nr_subchan = 0;
  req.subchan[0].handle = NV_DRM_SUBCH_HANDLE_GR;
  req.subchan[0].grclass = drm_gr_class(hw);
  req.subchan[1].handle = NV_DRM_SUBCH_HANDLE_CE;
  req.subchan[1].grclass = drm_ce_class(hw);
  req.nr_subchan = NV_DRM_DEFAULT_NR_SUBCHAN;

  return vm_kwrite(p, arg, &req, sizeof(req)) == 0 ? 0 : -EFAULT;
}

static int handle_channel_free(struct process *p, struct nv_drm_client *c,
                               uint64_t arg) {
  struct nv_drm_nouveau_channel_free req;
  if (vm_user_read(p, arg, &req, sizeof(req)) != 0)
    return -EFAULT;
  if (req.channel <= 0 || (uint32_t)req.channel > NV_DRM_CHAN_MAX)
    return -EINVAL;
  struct nv_channel *ch = c->chans[req.channel - 1];
  if (!ch) return -ENOENT;
  for (uint32_t i = 0; i < NV_DRM_NVIF_MAX; i++) {
    if (c->nvif[i].in_use && c->nvif[i].chan_slot == (req.channel - 1))
      c->nvif[i].chan_slot = -1;
  }
  __atomic_store_n(&c->chans[req.channel - 1], (struct nv_channel *)0,
                   __ATOMIC_RELEASE);
  nv_chan_destroy(ch);
  return 0;
}

static int handle_grobj_alloc(struct process *p, struct nv_drm_client *c,
                              uint64_t arg) {
  struct nv_drm_nouveau_grobj_alloc req;
  if (vm_user_read(p, arg, &req, sizeof(req)) != 0)
    return -EFAULT;
  if (req.channel <= 0 || (uint32_t)req.channel > NV_DRM_CHAN_MAX ||
      !c->chans[req.channel - 1])
    return -ENOENT;
  return nv_chan_alloc_engine_obj(c->chans[req.channel - 1], req.handle, req.grclass);
}

static void copy_exec_pushes(const struct nv_drm_nouveau_exec_push *batch,
                             uint32_t n, uint64_t *pvas, uint32_t *plens) {
  for (uint32_t i = 0; i < n; i++) {
    if ((batch[i].va >> NV_DRM_GPU_VA_BITS) != 0) {
      static uint32_t pb_warn_cnt = 0;
      if (pb_warn_cnt++ < NV_DRM_LOG_LIMIT_ERR) {
        uart_puts("[NV DRM] WARN EXEC pb_va>=1TiB: 0x");
        uart_print_hex(batch[i].va);
        uart_puts("\n");
      }
    }
    pvas[i] = batch[i].va;
    plens[i] = (batch[i].va_len & ~NV_CHAN_PUSH_NO_PREFETCH) |
               ((batch[i].flags & NV_DRM_NOUVEAU_EXEC_PUSH_NO_PREFETCH)
                    ? NV_CHAN_PUSH_NO_PREFETCH
                    : 0U);
  }
}

/*
 * Emit a compact 5-second [NV STAT] + [NV IOCTL] telemetry pair.
 * Caller already serialized entry via CAS on g_last_clk_us, so static delta
 * snapshots require no lock and add zero contention to the hot EXEC path.
 */
static void drm_log_telemetry_window(void) {
  static const char *const cat_names[NV_DRM_STAT_CATS] = {
    "exec", "vmb", "swait", "sqry", "soth", "gem", "pres", "oth"
  };
  static uint64_t prev_cnt[NV_DRM_STAT_CATS];
  static uint64_t prev_ns[NV_DRM_STAT_CATS];
  static struct nv_chan_stats prev_cs;

  uint32_t maxp = __atomic_exchange_n(&g_stat_exec_maxp, 0u, __ATOMIC_RELAXED);
  nv_gsp_log_clocks("3d");
  uart_puts("[NV STAT] exec="); print_int((int)__atomic_load_n(&g_stat_exec, __ATOMIC_RELAXED));
  uart_puts(" mw_hw="); print_int((int)__atomic_load_n(&g_stat_mw_hw, __ATOMIC_RELAXED));
  uart_puts(" mw_sw="); print_int((int)__atomic_load_n(&g_stat_mw_sw, __ATOMIC_RELAXED));
  uart_puts(" vmb_2m="); print_int((int)__atomic_load_n(&g_stat_vmb_2m, __ATOMIC_RELAXED));
  uart_puts(" vmb_64k="); print_int((int)__atomic_load_n(&g_stat_vmb_64k, __ATOMIC_RELAXED));
  uart_puts(" vmb_4k="); print_int((int)__atomic_load_n(&g_stat_vmb_4k, __ATOMIC_RELAXED));
  uart_puts(" vmb_dr="); print_int((int)__atomic_load_n(&g_stat_vmb_sync_drains, __ATOMIC_RELAXED));
  uart_puts("/"); print_int((int)__atomic_load_n(&g_stat_vmb_sync_drain_to, __ATOMIC_RELAXED));
  uart_puts(" msi="); print_int((int)nv_sync_irq_count());
  uart_puts(" maxp="); print_int((int)maxp);
  uart_puts(" bigp="); print_int((int)__atomic_load_n(&g_stat_exec_bigp, __ATOMIC_RELAXED));
  uart_puts("\n[NV IOCTL]");

  for (uint32_t i = 0; i < NV_DRM_STAT_CATS; i++) {
    uint64_t cur_c = __atomic_load_n(&g_ioctl_cnt[i], __ATOMIC_RELAXED);
    uint64_t cur_n = __atomic_load_n(&g_ioctl_ns[i], __ATOMIC_RELAXED);
    uint64_t dc = cur_c - prev_cnt[i];
    uint64_t dn = cur_n - prev_ns[i];
    prev_cnt[i] = cur_c;
    prev_ns[i] = cur_n;
    uint64_t avg_us = dc ? (dn / (dc * NV_DRM_NS_PER_US)) : 0ULL;
    uart_puts(" ");
    uart_puts(cat_names[i]);
    uart_puts("=");
    print_int((int)dc);
    uart_puts("/");
    print_int((int)avg_us);
    uart_puts("us");
    if (i == NV_DRM_STAT_EXEC) {
      uart_puts("(");
      print_int((int)(dn / NV_DRM_NS_PER_MS));
      uart_puts("ms)");
    }
  }

  struct nv_chan_stats cs;
  nv_chan_get_stats(&cs);
  uint64_t dsub = cs.submit_cnt - prev_cs.submit_cnt;
  uint64_t dkick = cs.kick_ns - prev_cs.kick_ns;
  uint64_t dgpw = cs.gpfifo_waits - prev_cs.gpfifo_waits;
  uint64_t dgpw_ns = cs.gpfifo_wait_ns - prev_cs.gpfifo_wait_ns;
  prev_cs = cs;
  uint64_t kick_us = dsub ? (dkick / (dsub * NV_DRM_NS_PER_US)) : 0ULL;
  uart_puts(" kick="); print_int((int)kick_us);
  uart_puts("us gpw="); print_int((int)dgpw);
  uart_puts("/"); print_int((int)(dgpw_ns / NV_DRM_NS_PER_US));
  uart_puts("us vram_mib="); print_int((int)(nv_vram_used_bytes() >> 20));
  uart_puts(" gart_mib="); print_int((int)(nv_gart_used_bytes() >> 20));
  uart_puts(" l2g_mib="); print_int((int)(__atomic_load_n(&g_stat_l2g_bytes, __ATOMIC_RELAXED) >> 20));
  uart_puts(" l2g="); print_int(nv_gart_l2_cached_enabled());
  uart_puts(" pmap="); print_int((int)__atomic_load_n(&g_stat_prime_vram_mmap, __ATOMIC_RELAXED));
  uart_puts("/"); print_int((int)__atomic_load_n(&g_stat_prime_gart_mmap, __ATOMIC_RELAXED));
  uart_puts(" sgart="); print_int((int)__atomic_load_n(&g_stat_share_gart, __ATOMIC_RELAXED));
  uart_puts("\n");

  /* Drain pending GSP async events (MMU fault / RC / NOCAT / RUSD) so msgq
   * never stalls and fault diagnostics surface promptly without polling locks. */
  if (nv_gsp_has_pending_events())
    nv_gsp_drain_events();
}

/*
 * Submit one or more GPU command pushbuffers on a channel with syncobj waits
 * and completion signaling:
 * - Multi-wait resolution: when wait_count <= NV_CHAN_MAX_HW_WAITS (16),
 *   nv_sync_get_wait_sems_batch resolves every wait syncobj under a single
 *   g_obj_lock acquisition; if all are already signaled or backed by GPU HW
 *   semaphores, emit batched 64-bit HW ACQ_STRICT_GEQ acquires on PBDMA so
 *   GPU-to-GPU dependencies never stall the CPU. Otherwise fall back to CPU
 *   wait_sync_entries (safe for NV_DRM_PARKED restart before any GPU work).
 * - Pushbuf copy: <= 64 pushes use stack arrays; larger batches up to 512
 *   allocate two independent O(1) 4K frames via frame_alloc() (never
 *   frame_alloc_contig) and copy in 64-entry chunks.
 * - Completion signaling: nv_sync_alloc_sem_seq allocates a monotonic HW
 *   semaphore slot; after submission, signal_sync_array attaches one shared
 *   HW fence to all output syncobjs under one g_obj_lock acquisition, directly
 *   adopting the initial sem_slot ref with zero extra g_sem_lock traffic.
 */
static int handle_exec(struct process *p, struct nv_drm_client *c, uint64_t arg) {
  struct nv_drm_nouveau_exec ex;
  if (vm_user_read(p, arg, &ex, sizeof(ex)) != 0)
    return -EFAULT;
  if (ex.channel == 0 || ex.channel > NV_DRM_CHAN_MAX || !c->chans[ex.channel - 1])
    return -ENOENT;
  if (ex.push_count > NV_DRM_MAX_EXEC_PUSHES || ex.wait_count > NV_DRM_MAX_IOCTL_SYNCS ||
      ex.sig_count > NV_DRM_MAX_IOCTL_SYNCS)
    return -EINVAL;

  struct nv_channel *ch = c->chans[ex.channel - 1];

  uint32_t cur_maxp = __atomic_load_n(&g_stat_exec_maxp, __ATOMIC_RELAXED);
  while (ex.push_count > cur_maxp &&
         !__atomic_compare_exchange_n(&g_stat_exec_maxp, &cur_maxp, ex.push_count,
                                      0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
  }
  if (ex.push_count > NV_DRM_EXEC_STACK_PUSHES)
    __atomic_add_fetch(&g_stat_exec_bigp, 1ULL, __ATOMIC_RELAXED);

  uint64_t hw_wait_vas[NV_CHAN_MAX_HW_WAITS];
  uint64_t hw_wait_vals[NV_CHAN_MAX_HW_WAITS];
  uint32_t hw_wait_cnt = 0;
  if (ex.wait_count > 0) {
    struct nv_drm_nouveau_sync waits[NV_DRM_MAX_IOCTL_SYNCS];
    if (vm_user_read(p, ex.wait_ptr, waits,
                     (int)(ex.wait_count * sizeof(waits[0]))) != 0)
      return -EFAULT;
    int all_hw = 0;
    if (ex.wait_count <= NV_CHAN_MAX_HW_WAITS) {
      uint32_t wh[NV_CHAN_MAX_HW_WAITS];
      uint64_t wp[NV_CHAN_MAX_HW_WAITS];
      for (uint32_t i = 0; i < ex.wait_count; i++) {
        wh[i] = waits[i].handle;
        wp[i] = ((waits[i].flags & NV_DRM_NOUVEAU_SYNC_TYPE_MASK) ==
                 NV_DRM_NOUVEAU_SYNC_TIMELINE_SYNCOBJ)
                    ? waits[i].timeline_value : 0ULL;
      }
      if (nv_sync_get_wait_sems_batch(c->syncobjs, wh, wp, ex.wait_count,
                                      hw_wait_vas, hw_wait_vals,
                                      NV_CHAN_MAX_HW_WAITS,
                                      &hw_wait_cnt, &all_hw) != 0)
        all_hw = 0;
    }
    if (all_hw) {
      if (ex.wait_count > 1u)
        __atomic_add_fetch(&g_stat_mw_hw, 1ULL, __ATOMIC_RELAXED);
    } else {
      hw_wait_cnt = 0;
      if (ex.wait_count > 1u)
        __atomic_add_fetch(&g_stat_mw_sw, 1ULL, __ATOMIC_RELAXED);
      int wr = wait_sync_entries(p, c, waits, ex.wait_count);
      if (wr != 0) return wr;
    }
  }

  uint64_t pvas_stk[NV_DRM_EXEC_STACK_PUSHES];
  uint32_t plens_stk[NV_DRM_EXEC_STACK_PUSHES];
  uint64_t *pvas = 0;
  uint32_t *plens = 0;
  uint64_t pvas_pa = 0;
  uint64_t plens_pa = 0;
  if (ex.push_count > 0) {
    if (ex.push_count <= NV_DRM_EXEC_STACK_PUSHES) {
      pvas = pvas_stk;
      plens = plens_stk;
      struct nv_drm_nouveau_exec_push batch[NV_DRM_EXEC_STACK_PUSHES];
      if (vm_user_read(p, ex.push_ptr, batch,
                       (int)(ex.push_count * sizeof(batch[0]))) != 0)
        return -EFAULT;
      copy_exec_pushes(batch, ex.push_count, pvas, plens);
    } else {
      pvas_pa = frame_alloc();
      plens_pa = pvas_pa ? frame_alloc() : 0;
      if (!plens_pa) {
        if (pvas_pa) frame_free(pvas_pa);
        return -ENOMEM;
      }
      pvas = (uint64_t *)phys_to_virt(pvas_pa);   /* 512 * 8 = 4096 B */
      plens = (uint32_t *)phys_to_virt(plens_pa); /* 512 * 4 = 2048 B */
      struct nv_drm_nouveau_exec_push batch[NV_DRM_EXEC_COPY_BATCH];
      uint32_t off = 0;
      while (off < ex.push_count) {
        uint32_t n = ex.push_count - off;
        if (n > NV_DRM_EXEC_COPY_BATCH) n = NV_DRM_EXEC_COPY_BATCH;
        if (vm_user_read(p, ex.push_ptr + (uint64_t)off * sizeof(batch[0]),
                         batch, (int)(n * sizeof(batch[0]))) != 0) {
          frame_free(pvas_pa);
          frame_free(plens_pa);
          return -EFAULT;
        }
        copy_exec_pushes(batch, n, pvas + off, plens + off);
        off += n;
      }
    }
  }

  uint32_t sig_slot = 0;
  uint64_t sig_va = 0;
  uint64_t sig_val = 1ULL;
  if (ex.sig_count > 0) {
    int sr = nv_sync_alloc_sem_seq(&sig_va, &sig_slot, &sig_val);
    if (sr != 0) {
      if (pvas_pa) frame_free(pvas_pa);
      if (plens_pa) frame_free(plens_pa);
      return sr;
    }
  }

  int rc = nv_chan_submit_multi(ch, pvas, plens, ex.push_count,
                                hw_wait_vas, hw_wait_vals, hw_wait_cnt,
                                sig_va, sig_val, ex.sig_count > 0 ? 1 : 0, 0);
  {
    static uint32_t g_exec_diag_cnt = 0;
    if (g_exec_diag_cnt < NV_DRM_LOG_LIMIT_EXEC_DIAG) {
      g_exec_diag_cnt++;
      struct nv_drm_nouveau_sync w0 = {0}, s0 = {0};
      if (ex.wait_count > 0)
        (void)vm_user_read(p, ex.wait_ptr, &w0, sizeof(w0));
      if (ex.sig_count > 0)
        (void)vm_user_read(p, ex.sig_ptr, &s0, sizeof(s0));
      uart_puts("[NV EXEC #"); uart_print_hex(g_exec_diag_cnt);
      uart_puts("] ch="); uart_print_hex(ch->chid);
      uart_puts(" eng="); uart_print_hex(ch->engine_type);
      uart_puts(" np="); uart_print_hex(ex.push_count);
      uart_puts(" pb0="); uart_print_hex((ex.push_count && pvas) ? pvas[0] : 0ULL);
      uart_puts(" len0="); uart_print_hex((ex.push_count && plens) ? plens[0] : 0U);
      uart_puts(" wc="); uart_print_hex(ex.wait_count);
      uart_puts(" w0="); uart_print_hex(w0.handle);
      uart_puts(":"); uart_print_hex(w0.timeline_value);
      uart_puts(" hww="); uart_print_hex(hw_wait_cnt ? hw_wait_vas[0] : 0ULL);
      uart_puts(" sc="); uart_print_hex(ex.sig_count);
      uart_puts(" s0="); uart_print_hex(s0.handle);
      uart_puts(":"); uart_print_hex(s0.timeline_value);
      uart_puts(" slot="); uart_print_hex(sig_slot);
      uart_puts(" sva="); uart_print_hex(sig_va);
      uart_puts("\n");
    }
  }
  if (pvas_pa) frame_free(pvas_pa);
  if (plens_pa) frame_free(plens_pa);
  if (rc != 0) {
    static uint32_t exec_sub_err = 0;
    if (exec_sub_err++ < NV_DRM_LOG_LIMIT_ERR) {
      int pid = p ? process_group(p)->pid : 0;
      uart_puts("[NV DRM] EXEC submit FAIL pid="); print_int(pid);
      uart_puts(" ch="); print_int((int)ch->chid);
      uart_puts(" np="); print_int((int)ex.push_count);
      uart_puts(" rc="); print_int(rc); uart_puts("\n");
      if (exec_sub_err <= NV_DRM_LOG_LIMIT_EXEC_DUMP) nv_chan_dump_active_debug();
    }
    if (sig_slot) nv_sync_free_sem_slot(sig_slot);
    return rc;
  }

  if (ex.sig_count > 0) {
    /* Transfers initial sig_slot ref directly into the shared HW fence. */
    rc = signal_sync_array(p, c, ex.sig_ptr, ex.sig_count, 1, sig_slot, sig_val);
    if (rc != 0) {
      static uint32_t exec_sig_err = 0;
      if (exec_sig_err++ < NV_DRM_LOG_LIMIT_ERR) {
        int pid = p ? process_group(p)->pid : 0;
        uart_puts("[NV DRM] EXEC signal_sync FAIL pid="); print_int(pid);
        uart_puts(" sc="); print_int((int)ex.sig_count);
        uart_puts(" rc="); print_int(rc); uart_puts("\n");
      }
      return rc;
    }
  }
  __atomic_add_fetch(&g_stat_exec, 1ULL, __ATOMIC_RELAXED);
  if (ex.push_count > 0) {
    static uint64_t g_last_clk_us = 0;
    uint64_t prev = __atomic_load_n(&g_last_clk_us, __ATOMIC_RELAXED);
    uint64_t now = timer_get_us();
    if (now >= prev + NV_DRM_TELEMETRY_INTERVAL_US &&
        __atomic_compare_exchange_n(&g_last_clk_us, &prev, now, 0,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
      drm_log_telemetry_window();
    }
  }
  return 0;
}

/*
 * Minimal NVIF ioctl multiplexer backing Mesa NVK's device/engine setup:
 * - NVIF_IOCTL_V0_SCLASS: advertises the 5 supported Ada/Ampere engine classes
 *   (CE, Kepler I2M, Fermi 2D, Ada 3D, Ada Compute) using the two-step count
 *   probe / array fill protocol.
 * - NVIF_IOCTL_V0_NEW / DEL: tracks virtual client objects; when hdr->route is
 *   NVIF_IOCTL_V0_ROUTE_HIDDEN, hdr->token holds a 1-based DRM channel handle
 *   so userspace can allocate/bind an engine class directly onto that channel
 *   (synthesizing a non-zero RM handle in 0xC1E00000+ if nw->handle == 0) and
 *   symmetrically detach it on DEL.
 * - NVIF_IOCTL_V0_MTHD: services DEVICE_V0_INFO (AD102 metadata/VRAM) and
 *   DEVICE_V0_TIME (PTIMER nanoseconds).
 */
static int handle_nvif(struct process *p, struct nv_drm_client *c,
                       uint32_t sz, uint64_t arg) {
  if (sz < sizeof(struct nv_nvif_ioctl_v0) || sz > NV_DRM_NVIF_MAX_IOCTL_SIZE)
    return -EINVAL;
  uint8_t buf[NV_DRM_NVIF_BUF_SIZE];
  if (sz > sizeof(buf)) return -EINVAL;
  if (vm_user_read(p, arg, buf, (int)sz) != 0)
    return -EFAULT;

  struct nv_nvif_ioctl_v0 *hdr = (struct nv_nvif_ioctl_v0 *)buf;
  uint32_t off = (uint32_t)sizeof(*hdr);
  const struct nv_hw_info *hw = nv_get_hw_info();

  if (hdr->type == NVIF_IOCTL_V0_NEW) {
    if (sz < off + sizeof(struct nv_nvif_ioctl_new_v0)) return -EINVAL;
    struct nv_nvif_ioctl_new_v0 *nw = (struct nv_nvif_ioctl_new_v0 *)(buf + off);
    int free_i = -1;
    for (uint32_t i = 0; i < NV_DRM_NVIF_MAX; i++) {
      if (!c->nvif[i].in_use) { free_i = (int)i; break; }
    }
    if (free_i < 0) return -ENOSPC;

    int32_t chan_slot = -1;
    uint32_t rm_h = nw->handle;
    if (hdr->route == NVIF_IOCTL_V0_ROUTE_HIDDEN) {
      if (hdr->token == 0 || hdr->token > NV_DRM_CHAN_MAX ||
          !c->chans[hdr->token - 1])
        return -ENOENT;
      chan_slot = (int32_t)(hdr->token - 1);
      if (rm_h == 0) {
        static uint32_t g_next_nvif_rm_h = NV_DRM_NVIF_RM_HANDLE_BASE;
        rm_h = __atomic_add_fetch(&g_next_nvif_rm_h, 1, __ATOMIC_RELAXED);
        if (rm_h == 0) rm_h = NV_DRM_NVIF_RM_HANDLE_WRAP;
      }
      int rc = nv_chan_alloc_engine_obj(c->chans[chan_slot], rm_h,
                                        (uint32_t)nw->oclass);
      if (rc != 0) {
        uart_puts("[NV DRM] NVIF_NEW engine FAIL ch=0x");
        uart_print_hex(hdr->token);
        uart_puts(" oclass=0x"); uart_print_hex((uint32_t)nw->oclass);
        uart_puts(" h=0x"); uart_print_hex(rm_h);
        uart_puts(" rc=-0x"); uart_print_hex((uint64_t)(-rc));
        uart_puts("\n");
        return rc;
      }
    }

    c->nvif[free_i].in_use = 1;
    c->nvif[free_i].object = nw->object;
    c->nvif[free_i].token = c->next_nvif_token++;
    c->nvif[free_i].handle = rm_h;
    c->nvif[free_i].oclass = nw->oclass;
    c->nvif[free_i].chan_slot = chan_slot;
    nw->token = c->nvif[free_i].token;
    {
      static uint32_t g_nvif_diag_cnt = 0;
      if (g_nvif_diag_cnt < NV_DRM_LOG_LIMIT_ERR) {
        g_nvif_diag_cnt++;
        uart_puts("[NV NVIF NEW #"); uart_print_hex(g_nvif_diag_cnt);
        uart_puts("] route="); uart_print_hex(hdr->route);
        uart_puts(" tok="); uart_print_hex(hdr->token);
        uart_puts(" obj="); uart_print_hex(nw->object);
        uart_puts(" h="); uart_print_hex(rm_h);
        uart_puts(" cls="); uart_print_hex((uint32_t)nw->oclass);
        uart_puts(" cs="); uart_print_hex((uint64_t)(int64_t)chan_slot);
        uart_puts("\n");
      }
    }
  } else if (hdr->type == NVIF_IOCTL_V0_DEL) {
    for (uint32_t i = 0; i < NV_DRM_NVIF_MAX; i++) {
      if (c->nvif[i].in_use && c->nvif[i].object == hdr->object) {
        int32_t cs = c->nvif[i].chan_slot;
        uint32_t rm_h = c->nvif[i].handle;
        drm_zero(&c->nvif[i], sizeof(c->nvif[i]));
        c->nvif[i].chan_slot = -1;
        if (cs >= 0 && (uint32_t)cs < NV_DRM_CHAN_MAX && c->chans[cs] && rm_h)
          (void)nv_chan_free_engine_obj(c->chans[cs], rm_h);
        break;
      }
    }
  } else if (hdr->type == NVIF_IOCTL_V0_SCLASS) {
    if (sz < off + sizeof(struct nv_nvif_ioctl_sclass_v0)) return -EINVAL;
    struct nv_nvif_ioctl_sclass_v0 *sc = (struct nv_nvif_ioctl_sclass_v0 *)(buf + off);
    int32_t cls[NV_DRM_NVIF_SCLASS_COUNT] = {
      (int32_t)drm_ce_class(hw),
      (int32_t)drm_i2m_class(hw),
      (int32_t)NV_DRM_CLASS_TWOD_FERMI,
      (int32_t)drm_gr_class(hw),
      (int32_t)drm_comp_class(hw),
    };
    uint32_t max_entries = (sz - off - (uint32_t)sizeof(*sc)) /
                           (uint32_t)sizeof(struct nv_nvif_ioctl_sclass_oclass_v0);
    if (sc->count == 0 || max_entries == 0) {
      sc->count = (uint8_t)NV_DRM_NVIF_SCLASS_COUNT;
    } else {
      uint32_t n = max_entries < NV_DRM_NVIF_SCLASS_COUNT
                       ? max_entries : NV_DRM_NVIF_SCLASS_COUNT;
      struct nv_nvif_ioctl_sclass_oclass_v0 *arr =
          (struct nv_nvif_ioctl_sclass_oclass_v0 *)(buf + off + sizeof(*sc));
      for (uint32_t i = 0; i < n; i++) {
        arr[i].oclass = cls[i];
        arr[i].minver = 0;
        arr[i].maxver = 0;
      }
      sc->count = (uint8_t)n;
    }
  } else if (hdr->type == NVIF_IOCTL_V0_MTHD) {
    if (sz < off + sizeof(struct nv_nvif_ioctl_mthd_v0)) return -EINVAL;
    struct nv_nvif_ioctl_mthd_v0 *mt = (struct nv_nvif_ioctl_mthd_v0 *)(buf + off);
    uint32_t moff = off + (uint32_t)sizeof(*mt);
    if (mt->method == NV_NVIF_DEVICE_V0_INFO &&
        sz >= moff + sizeof(struct nv_nvif_device_info_v0)) {
      struct nv_nvif_device_info_v0 *di = (struct nv_nvif_device_info_v0 *)(buf + moff);
      drm_zero(di, sizeof(*di));
      uint32_t chipset = (hw && hw->chipset) ? hw->chipset : NV_DRM_DEFAULT_CHIPSET_ID;
      const char *chip_str = drm_chip_name(chipset);
      uint64_t usable_vram = nv_vram_total_bytes();
      di->version = 0;
      di->platform = NV_NVIF_DEVICE_INFO_PCIE;
      di->chipset = (uint16_t)chipset;
      di->revision = hw ? hw->revision : NV_DRM_DEFAULT_REVISION;
      di->family = drm_device_family(hw);
      di->ram_size = (hw && hw->vram_total) ? hw->vram_total : usable_vram;
      di->ram_user = usable_vram ? usable_vram : di->ram_size;
      drm_copy_cstr(di->chip, sizeof(di->chip), chip_str);
      drm_copy_cstr(di->name, sizeof(di->name),
                    (hw && hw->gpu_name[0]) ? hw->gpu_name : chip_str);
    } else if (mt->method == NV_NVIF_DEVICE_V0_TIME &&
               sz >= moff + sizeof(struct nv_nvif_device_time_v0)) {
      struct nv_nvif_device_time_v0 *dt = (struct nv_nvif_device_time_v0 *)(buf + moff);
      dt->time = nv_ptimer_read();
    }
  } else {
    return -EINVAL;
  }

  return vm_kwrite(p, arg, buf, (int)sz) == 0 ? 0 : -EFAULT;
}

/*
 * DRM_IOCTL_HOBBYOS_PRESENT: zero-X-copy fullscreen scanout handoff.
 *
 * When a window holds the XHOBBY F5 fullscreen scanout grant, Mesa WSI passes
 * its linear 32-bpp GART sysmem staging BO (or handle == 0 to drop the grant)
 * instead of pushing frames through X11 PutImage/MIT-SHM. We validate the
 * grant via virtio_gpu_x64_nv_present_acquire (which yields the target LFB
 * pointer and display dimensions), blit rows page-by-page directly from the
 * GART BO into the LFB with interrupts enabled (using 64-bit stores for
 * aligned native BGRA/BGRX or per-pixel R/B swizzle for RGBA/RGBX), and flush
 * the dirty rectangle on virtio-gpu (!is_bga).
 */
static int handle_hobbyos_present(struct process *p, struct nv_drm_client *c,
                                  int fd, uint64_t arg) {
  struct drm_hobbyos_present req;
  if (vm_user_read(p, arg, &req, sizeof(req)) != 0)
    return -EFAULT;

  int pid = process_group(p)->pid;
  if (req.handle == 0) {
    virtio_gpu_x64_nv_present_release(pid, fd, 0);
    return 0;
  }

  if (req.width == 0 || req.height == 0 ||
      (req.stride & NV_DRM_PRESENT_STRIDE_ALIGN_MASK) != 0 ||
      req.stride < req.width * NV_DRM_PRESENT_BPP)
    return -EINVAL;

  int swap_rb = 0;
  if (req.format == NV_DRM_HOBBYOS_PRESENT_FMT_B8G8R8A8 ||
      req.format == NV_DRM_HOBBYOS_PRESENT_FMT_B8G8R8X8) {
    swap_rb = 0;
  } else if (req.format == NV_DRM_HOBBYOS_PRESENT_FMT_R8G8B8A8 ||
             req.format == NV_DRM_HOBBYOS_PRESENT_FMT_R8G8B8X8) {
    swap_rb = 1;
  } else {
    return -EINVAL;
  }

  uint32_t bo_idx = client_lookup_bo(c, req.handle);
  if (!bo_idx) return -ENOENT;
  struct nv_gem_bo *bo = &g_bos[bo_idx];
  uint64_t needed = req.offset + (uint64_t)req.height * (uint64_t)req.stride;
  int bo_has_gart = (bo->gart.npages > 0);
  int bo_has_vram = (bo->vram_phys != 0);
  if (req.offset > bo->size || needed > bo->size ||
      (!bo_has_gart && !(bo_has_vram && hbrdp_capture_active() && nv_capture_is_available()))) {
    bo_put_unlocked(bo_idx);
    return -EINVAL;
  }

  /* Wait for any imported GPU write fence on this BO before reading pixels. */
  if (!nv_sync_fence_slot_is_signaled(&bo->write_fence_idx, 0, 0)) {
    int wrc = nv_sync_fence_slot_wait(p, &bo->write_fence_idx, 0, 0,
                                      NV_DRM_DMABUF_SYNC_TIMEOUT_US);
    if (wrc == NV_DRM_PARKED) {
      bo_put_unlocked(bo_idx);
      return NV_DRM_PARKED;
    }
  }

  uint64_t t0 = timer_get_us();
  uint64_t seq = 0;
  volatile uint32_t *fb_dst = 0;
  int is_bga = 0;
  uint32_t fb_w = 0, fb_h = 0;

  int rc = virtio_gpu_x64_nv_present_acquire(pid, fd, req.handle, req.window,
                                             req.width, req.height, &seq,
                                             &fb_dst, &is_bga, &fb_w, &fb_h);
  if (rc != 0 || !fb_dst) {
    if (rc != -EPERM) {
      static uint32_t pres_err = 0;
      if (pres_err++ < NV_DRM_LOG_LIMIT_ERR) {
        uart_puts("[NV DRM] PRESENT acquire FAIL pid="); print_int(pid);
        uart_puts(" h="); print_int((int)req.handle);
        uart_puts(" win=0x"); uart_print_hex(req.window);
        uart_puts(" rc="); print_int(rc);
        uart_puts(" fb="); print_int(fb_dst != 0); uart_puts("\n");
      }
    }
    bo_put_unlocked(bo_idx);
    return rc ? rc : -ENODEV;
  }
  uint64_t t1 = timer_get_us();

  /*
   * HBRDP 3D capture path selection (zero overhead when !hbrdp_capture_active()):
   *   Tier 2: Synchronous GPU Copy Engine DMA into an unpinned triple-buffered
   *           ring slot (~0.25 ms, HW RGBA->BGRA remap, bounded 50 ms timeout).
   *   Tier 3: Synchronous CPU copy into an unpinned triple-buffered ring slot.
   * Live Vulkan swapchain BOs are NEVER exposed via zero-copy export because
   * Mesa immediately recycles the swapchain image upon ioctl return.
   */
  uint32_t copy_w = req.width < fb_w ? req.width : fb_w;
  uint32_t copy_h = req.height < fb_h ? req.height : fb_h;
  uint64_t bo_id = bo_make_id(bo->gen, bo_idx);
  int cap_slot = -1;
  uint32_t *cap_base = 0;
  int hbrdp_done = 0;

  if (hbrdp_capture_active()) {
    int cap_mode = nv_present_select_capture_mode(
        bo_has_gart, hbrdp_zc_capture_active(), hbrdp_prefer_ce_active(),
        hbrdp_bo_is_pinned(bo_id), nv_capture_is_available());

    if (cap_mode == NV_PRESENT_CAP_CE_SLOT) {
      cap_base = hbrdp_begin_3d_slot(copy_w, copy_h, &cap_slot);
      if (cap_slot >= 0) {
        int used_hw_remap = 0;
        int ce_rc = nv_capture_copy_bo_to_slot(
            bo_id, !bo_has_gart, bo->vram_phys, bo_has_gart ? &bo->gart : 0,
            bo->size, (uint32_t)req.offset, copy_w, copy_h, req.stride,
            swap_rb, cap_slot, &used_hw_remap);
        if (ce_rc == 0) {
          uint32_t fflags = HBRDP_FFLAG_GPU_CE_DMA |
                            ((swap_rb && !used_hw_remap) ? HBRDP_FFLAG_RGBA_ORDER : 0u);
          hbrdp_commit_3d_slot_ex(cap_slot, copy_w, copy_h,
                                  timer_get_us() * NV_DRM_NS_PER_US, fflags);
          cap_slot = -1;
          cap_base = 0;
          hbrdp_done = 1;
        } else if (!bo_has_gart) {
          hbrdp_abort_3d_slot(cap_slot);
          cap_slot = -1;
          cap_base = 0;
        }
      }
    }

    if (!hbrdp_done && cap_slot < 0 && bo_has_gart) {
      cap_base = hbrdp_begin_3d_slot(copy_w, copy_h, &cap_slot);
    }
  }

  int skip_bga = (is_bga && (hbrdp_done || cap_slot >= 0) && (seq & 63ULL) != 1ULL);
  static constexpr uint32_t NV_DRM_TLB_POLL_MASK = 63U;
  if (bo_has_gart && !(skip_bga && hbrdp_done)) {
    for (uint32_t y = 0; y < copy_h; y++) {
      if ((y & NV_DRM_TLB_POLL_MASK) == 0U && y != 0U)
        vm_arch_tlb_poll();
      uint64_t row_off = req.offset + (uint64_t)y * req.stride;
      volatile uint32_t *d = skip_bga ? 0 : (fb_dst + (uint64_t)y * fb_w);
      uint32_t x = 0;
      while (x < copy_w) {
        uint64_t byte_pos = row_off + (uint64_t)x * NV_DRM_PRESENT_BPP;
        uint64_t pg_idx = byte_pos >> NV_DRM_PAGE_4K_SHIFT;
        uint64_t pg_off = byte_pos & NV_DRM_PAGE_4K_MASK;
        uint64_t pg_pa = nv_gart_page_phys(&bo->gart, pg_idx);
        uint32_t chunk_px = (uint32_t)((NV_PAGE_4K - pg_off) >> NV_DRM_PRESENT_BPP_SHIFT);
        if (chunk_px > copy_w - x) chunk_px = copy_w - x;
        const uint32_t *s = (const uint32_t *)((uint8_t *)phys_to_virt(pg_pa) + pg_off);
        if (!swap_rb) {
          if (cap_base) {
            nv_copy_pixels_fast(cap_base + (uint64_t)y * copy_w + x, s, chunk_px);
          } else if (cap_slot >= 0) {
            hbrdp_write_3d_pixels(cap_slot,
                                  ((uint64_t)y * copy_w + x) * NV_DRM_PRESENT_BPP,
                                  s, chunk_px, 0);
          }
          if (d) {
            uint32_t i = 0;
            /* Coalesce pairs of 32-bit pixels into 64-bit stores when both sides are 8B-aligned. */
            if ((((uintptr_t)(d + x) & NV_DRM_PRESENT_QWORD_ALIGN_MASK) == 0) &&
                (((uintptr_t)s & NV_DRM_PRESENT_QWORD_ALIGN_MASK) == 0)) {
              volatile uint64_t *d64 = (volatile uint64_t *)(d + x);
              const uint64_t *s64 = (const uint64_t *)s;
              for (; i + 1 < chunk_px; i += 2)
                d64[i >> 1] = s64[i >> 1];
            }
            for (; i < chunk_px; i++)
              d[x + i] = s[i];
          }
        } else {
          uint32_t *cd = cap_base ? (cap_base + (uint64_t)y * copy_w + x) : 0;
          if (d && cd) {
            for (uint32_t i = 0; i < chunk_px; i++) {
              uint32_t px = s[i];
              uint32_t sw = (px & NV_DRM_PIXEL_GA_MASK) |
                            ((px & NV_DRM_PIXEL_CH_MASK) << NV_DRM_PIXEL_RB_SHIFT) |
                            ((px >> NV_DRM_PIXEL_RB_SHIFT) & NV_DRM_PIXEL_CH_MASK);
              d[x + i] = sw;
              cd[i] = sw;
            }
          } else if (d) {
            for (uint32_t i = 0; i < chunk_px; i++) {
              uint32_t px = s[i];
              d[x + i] = (px & NV_DRM_PIXEL_GA_MASK) |
                         ((px & NV_DRM_PIXEL_CH_MASK) << NV_DRM_PIXEL_RB_SHIFT) |
                         ((px >> NV_DRM_PIXEL_RB_SHIFT) & NV_DRM_PIXEL_CH_MASK);
            }
          } else if (cd) {
            for (uint32_t i = 0; i < chunk_px; i++) {
              uint32_t px = s[i];
              cd[i] = (px & NV_DRM_PIXEL_GA_MASK) |
                      ((px & NV_DRM_PIXEL_CH_MASK) << NV_DRM_PIXEL_RB_SHIFT) |
                      ((px >> NV_DRM_PIXEL_RB_SHIFT) & NV_DRM_PIXEL_CH_MASK);
            }
          }
          if (!cd && cap_slot >= 0) {
            hbrdp_write_3d_pixels(cap_slot,
                                  ((uint64_t)y * copy_w + x) * NV_DRM_PRESENT_BPP,
                                  s, chunk_px, 1);
          }
        }
        x += chunk_px;
      }
    }
  }
  if (!skip_bga && is_bga && bo_has_gart)
    __asm__ volatile("sfence" ::: "memory");
  if (cap_slot >= 0)
    hbrdp_commit_3d_slot(cap_slot, copy_w, copy_h, timer_get_us() * NV_DRM_NS_PER_US);
  if (!is_bga && bo_has_gart)
    virtio_gpu_x64_nv_present_flush_virtio(copy_w, copy_h);

  uint64_t t2 = timer_get_us();
  bo_put_unlocked(bo_idx);

  req.seqno = seq;
  req.set_us = (uint32_t)(t1 - t0);
  req.flush_us = (uint32_t)(t2 - t1);
  return vm_kwrite(p, arg, &req, sizeof(req)) == 0 ? 0 : -EFAULT;
}

static int handle_syncobj_dispatch(struct process *p, struct nv_drm_client *c,
                                   uint32_t nr, uint32_t ioc_sz, uint64_t arg) {
  switch (nr) {
  case NV_DRM_NR_SYNCOBJ_CREATE: {
      struct nv_drm_syncobj_create sc = {0};
      uint32_t cp = ioc_sz < sizeof(sc) ? ioc_sz : (uint32_t)sizeof(sc);
      if (vm_user_read(p, arg, &sc, (int)cp) != 0) return -EFAULT;
      int rc = nv_sync_ioctl_create(c->syncobjs, sc.flags, &sc.handle);
      if (rc != 0) return rc;
      return vm_kwrite(p, arg, &sc, (int)cp) == 0 ? 0 : -EFAULT;
    }
  case NV_DRM_NR_SYNCOBJ_DESTROY: {
      struct nv_drm_syncobj_destroy sd = {0};
      uint32_t cp = ioc_sz < sizeof(sd) ? ioc_sz : (uint32_t)sizeof(sd);
      if (vm_user_read(p, arg, &sd, (int)cp) != 0) return -EFAULT;
      return nv_sync_ioctl_destroy(c->syncobjs, sd.handle);
    }
  case NV_DRM_NR_SYNCOBJ_HANDLE_TO_FD: {
      struct nv_drm_syncobj_handle sh = {0};
      uint32_t cp = ioc_sz < sizeof(sh) ? ioc_sz : (uint32_t)sizeof(sh);
      if (vm_user_read(p, arg, &sh, (int)cp) != 0) return -EFAULT;
      int rc = nv_sync_ioctl_handle_to_fd(p, c->syncobjs, sh.handle, sh.flags,
                                          sh.point, &sh.fd);
      if (rc != 0) return rc;
      return vm_kwrite(p, arg, &sh, (int)cp) == 0 ? 0 : -EFAULT;
    }
  case NV_DRM_NR_SYNCOBJ_FD_TO_HANDLE: {
      struct nv_drm_syncobj_handle sh = {0};
      uint32_t cp = ioc_sz < sizeof(sh) ? ioc_sz : (uint32_t)sizeof(sh);
      if (vm_user_read(p, arg, &sh, (int)cp) != 0) return -EFAULT;
      int rc = nv_sync_ioctl_fd_to_handle(p, c->syncobjs, sh.fd, sh.flags,
                                          sh.point, &sh.handle);
      if (rc != 0) return rc;
      return vm_kwrite(p, arg, &sh, (int)cp) == 0 ? 0 : -EFAULT;
    }
  case NV_DRM_NR_SYNCOBJ_WAIT: {
      struct nv_drm_syncobj_wait sw = {0};
      uint32_t cp = ioc_sz < sizeof(sw) ? ioc_sz : (uint32_t)sizeof(sw);
      if (vm_user_read(p, arg, &sw, (int)cp) != 0) return -EFAULT;
      if (sw.count_handles > NV_DRM_MAX_IOCTL_SYNCS) return -EINVAL;
      uint32_t hs[NV_DRM_MAX_IOCTL_SYNCS];
      if (sw.count_handles &&
          vm_user_read(p, sw.handles, hs, (int)(sw.count_handles * sizeof(hs[0]))) != 0)
        return -EFAULT;
      int rc = nv_sync_ioctl_wait(p, c->syncobjs, hs, 0, sw.count_handles,
                                  sw.timeout_nsec, sw.flags, 0, &sw.first_signaled);
      if (rc != 0) return rc;
      return vm_kwrite(p, arg, &sw, (int)cp) == 0 ? 0 : -EFAULT;
    }
  case NV_DRM_NR_SYNCOBJ_TIMELINE_WAIT: {
      struct nv_drm_syncobj_timeline_wait sw = {0};
      uint32_t cp = ioc_sz < sizeof(sw) ? ioc_sz : (uint32_t)sizeof(sw);
      if (vm_user_read(p, arg, &sw, (int)cp) != 0) return -EFAULT;
      if (sw.count_handles > NV_DRM_MAX_IOCTL_SYNCS) return -EINVAL;
      uint32_t hs[NV_DRM_MAX_IOCTL_SYNCS];
      uint64_t pts[NV_DRM_MAX_IOCTL_SYNCS];
      if (sw.count_handles) {
        if (vm_user_read(p, sw.handles, hs, (int)(sw.count_handles * sizeof(hs[0]))) != 0)
          return -EFAULT;
        if (sw.points &&
            vm_user_read(p, sw.points, pts, (int)(sw.count_handles * sizeof(pts[0]))) != 0)
          return -EFAULT;
        if (!sw.points) drm_zero(pts, sw.count_handles * sizeof(pts[0]));
      }
      int rc = nv_sync_ioctl_wait(p, c->syncobjs, hs, pts, sw.count_handles,
                                  sw.timeout_nsec, sw.flags, 1, &sw.first_signaled);
      if (rc != 0) return rc;
      return vm_kwrite(p, arg, &sw, (int)cp) == 0 ? 0 : -EFAULT;
    }
  case NV_DRM_NR_SYNCOBJ_RESET:
  case NV_DRM_NR_SYNCOBJ_SIGNAL: {
      struct nv_drm_syncobj_array sa = {0};
      uint32_t cp = ioc_sz < sizeof(sa) ? ioc_sz : (uint32_t)sizeof(sa);
      if (vm_user_read(p, arg, &sa, (int)cp) != 0) return -EFAULT;
      if (sa.count_handles > NV_DRM_MAX_IOCTL_SYNCS) return -EINVAL;
      uint32_t hs[NV_DRM_MAX_IOCTL_SYNCS];
      if (sa.count_handles &&
          vm_user_read(p, sa.handles, hs, (int)(sa.count_handles * sizeof(hs[0]))) != 0)
        return -EFAULT;
      return (nr == NV_DRM_NR_SYNCOBJ_RESET)
                 ? nv_sync_ioctl_reset(c->syncobjs, hs, sa.count_handles)
                 : nv_sync_ioctl_signal(c->syncobjs, hs, 0, sa.count_handles);
    }
  case NV_DRM_NR_SYNCOBJ_TIMELINE_SIGNAL:
  case NV_DRM_NR_SYNCOBJ_QUERY: {
      struct nv_drm_syncobj_timeline_array ta = {0};
      uint32_t cp = ioc_sz < sizeof(ta) ? ioc_sz : (uint32_t)sizeof(ta);
      if (vm_user_read(p, arg, &ta, (int)cp) != 0) return -EFAULT;
      if (ta.count_handles > NV_DRM_MAX_IOCTL_SYNCS) return -EINVAL;
      uint32_t hs[NV_DRM_MAX_IOCTL_SYNCS];
      uint64_t pts[NV_DRM_MAX_IOCTL_SYNCS];
      if (ta.count_handles) {
        if (vm_user_read(p, ta.handles, hs, (int)(ta.count_handles * sizeof(hs[0]))) != 0)
          return -EFAULT;
        if (ta.points &&
            vm_user_read(p, ta.points, pts, (int)(ta.count_handles * sizeof(pts[0]))) != 0)
          return -EFAULT;
        if (!ta.points) drm_zero(pts, ta.count_handles * sizeof(pts[0]));
      }
      if (nr == NV_DRM_NR_SYNCOBJ_TIMELINE_SIGNAL)
        return nv_sync_ioctl_signal(c->syncobjs, hs, pts, ta.count_handles);
      int rc = nv_sync_ioctl_query(c->syncobjs, hs, pts, ta.count_handles, ta.flags);
      if (rc != 0) return rc;
      if (ta.count_handles && ta.points &&
          vm_kwrite(p, ta.points, pts, (int)(ta.count_handles * sizeof(pts[0]))) != 0)
        return -EFAULT;
      return 0;
    }
  case NV_DRM_NR_SYNCOBJ_TRANSFER: {
      struct nv_drm_syncobj_transfer tr = {0};
      uint32_t cp = ioc_sz < sizeof(tr) ? ioc_sz : (uint32_t)sizeof(tr);
      if (vm_user_read(p, arg, &tr, (int)cp) != 0) return -EFAULT;
      return nv_sync_ioctl_transfer(c->syncobjs, tr.src_handle, tr.src_point,
                                    tr.dst_handle, tr.dst_point, tr.flags);
    }
  default:
    return -ENOTTY;
  }
}

static int handle_prime(struct process *p, struct nv_drm_client *c,
                        uint32_t nr, uint64_t arg) {
  struct nv_drm_prime_handle ph;
  if (vm_user_read(p, arg, &ph, sizeof(ph)) != 0)
    return -EFAULT;

  if (nr == NV_DRM_NR_PRIME_HANDLE_TO_FD) {
    if (ph.flags & ~(NV_DRM_CLOEXEC | NV_DRM_RDWR))
      return -EINVAL;
    uint32_t bo_idx = client_lookup_bo(c, ph.handle);
    if (!bo_idx) return -ENOENT;
    uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
    struct nv_prime_priv *pp = prime_alloc_locked(bo_idx);
    spinlock_release_irqrestore(&g_drm_lock, fl);
    if (!pp) {
      bo_put_unlocked(bo_idx);
      return -ENOSPC;
    }
    int cloexec = (ph.flags & NV_DRM_CLOEXEC) != 0;
    int fd = file_drm_install_flags(p, NV_DRM_FD_PRIME, pp, cloexec);
    if (fd < 0) {
      fl = spinlock_acquire_irqsave(&g_drm_lock);
      drm_zero(pp, sizeof(*pp));
      spinlock_release_irqrestore(&g_drm_lock, fl);
      bo_put_unlocked(bo_idx);
      return fd;
    }
    ph.fd = fd;
    if (vm_kwrite(p, arg, &ph, sizeof(ph)) != 0) {
      (void)file_close(p, fd);
      return -EFAULT;
    }
    return 0;
  }

  /* PRIME_FD_TO_HANDLE */
  int fkind = 0;
  struct nv_prime_priv *pp = (struct nv_prime_priv *)file_drm_priv(p, ph.fd, &fkind);
  if (!pp || fkind != NV_DRM_FD_PRIME)
    return -EINVAL;

  uint32_t bo_idx = 0;
  uint32_t existing = 0;
  uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
  if (pp->in_use && pp->bo_idx > 0 && pp->bo_idx < NV_DRM_BO_POOL_MAX &&
      g_bos[pp->bo_idx].in_use) {
    bo_idx = pp->bo_idx;
    bo_get_locked(bo_idx);
    /* Match Linux drm_gem_prime_fd_to_handle: return the existing client GEM
     * handle if this DRM client already holds a handle for the same BO. */
    uint32_t gem_lim = c->gem_max_used;
    if (gem_lim > NV_DRM_GEM_MAX) gem_lim = NV_DRM_GEM_MAX;
    for (uint32_t i = 0; i < gem_lim; ) {
      uint16_t *pg = client_gem_page_ptr_locked(c, i >> NV_DRM_GEM_PAGE_SHIFT);
      if (!pg) {
        i = (i + NV_DRM_GEM_PER_PAGE) & ~NV_DRM_GEM_PAGE_MASK;
        continue;
      }
      uint32_t end = (i & ~NV_DRM_GEM_PAGE_MASK) + NV_DRM_GEM_PER_PAGE;
      if (end > gem_lim) end = gem_lim;
      for (; i < end; i++) {
        if (pg[i & NV_DRM_GEM_PAGE_MASK] == (uint16_t)bo_idx) {
          existing = i + 1u;
          break;
        }
      }
      if (existing)
        break;
    }
  }
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (!bo_idx)
    return -EINVAL;

  int rc = 0;
  if (existing) {
    ph.handle = existing;
  } else {
    rc = client_install_bo(c, bo_idx, &ph.handle);
  }
  bo_put_unlocked(bo_idx);
  if (rc != 0) return rc;
  return vm_kwrite(p, arg, &ph, sizeof(ph)) == 0 ? 0 : -EFAULT;
}

static uint32_t prime_lookup_bo(struct nv_prime_priv *pp, int *is_vram_out) {
  uint32_t bo_idx = 0;
  int is_vram = 0;
  uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
  if (pp && pp->in_use && pp->bo_idx > 0 && pp->bo_idx < NV_DRM_BO_POOL_MAX &&
      g_bos[pp->bo_idx].in_use) {
    bo_idx = pp->bo_idx;
    is_vram = (g_bos[bo_idx].vram_phys != 0ULL) ? 1 : 0;
    bo_get_locked(bo_idx);
  }
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (is_vram_out)
    *is_vram_out = is_vram;
  return bo_idx;
}

static int handle_dmabuf_ioctl(struct process *p, struct nv_prime_priv *pp,
                               uint32_t type, uint32_t nr, uint64_t arg) {
  if (!pp || type != NV_DMA_BUF_BASE)
    return -ENOTTY;

  if (nr == NV_DMA_BUF_NR_SYNC) {
    struct nv_dma_buf_sync sync;
    if (vm_user_read(p, arg, &sync, sizeof(sync)) != 0)
      return -EFAULT;
    if ((sync.flags & ~NV_DMA_BUF_SYNC_VALID_FLAGS_MASK) != 0ULL ||
        (sync.flags & NV_DMA_BUF_SYNC_RW) == 0ULL)
      return -EINVAL;
    int is_vram = 0;
    uint32_t bo_idx = prime_lookup_bo(pp, &is_vram);
    if (!bo_idx)
      return -EINVAL;
    if ((sync.flags & NV_DMA_BUF_SYNC_END) == 0ULL) {
      int want_write = (sync.flags & NV_DMA_BUF_SYNC_WRITE) != 0ULL ? 1 : 0;
      int wrc = nv_sync_fence_slot_wait(p, &g_bos[bo_idx].write_fence_idx,
                                        &g_bos[bo_idx].read_fence_idx,
                                        want_write,
                                        NV_DRM_DMABUF_SYNC_TIMEOUT_US);
      if (wrc == NV_DRM_PARKED) {
        bo_put_unlocked(bo_idx);
        return NV_DRM_PARKED;
      }
      if (wrc == -ETIME) {
        static uint32_t dmabuf_to_cnt = 0;
        if (dmabuf_to_cnt++ < NV_DRM_LOG_LIMIT_BRIEF) {
          uart_puts("[NV DRM] DMA_BUF_SYNC wait timeout bo=");
          print_int((int)bo_idx);
          uart_puts("\n");
        }
      }
    }
    bo_put_unlocked(bo_idx);
    __asm__ volatile("mfence" ::: "memory");
    if (is_vram)
      nv_bar2_flush();
    return 0;
  }

  if (nr == NV_DMA_BUF_NR_EXPORT_SYNC_FILE) {
    struct nv_dma_buf_export_sync_file exp;
    if (vm_user_read(p, arg, &exp, sizeof(exp)) != 0)
      return -EFAULT;
    if ((exp.flags & ~(uint32_t)NV_DMA_BUF_SYNC_RW) != 0u ||
        (exp.flags & (uint32_t)NV_DMA_BUF_SYNC_RW) == 0u)
      return -EINVAL;
    uint32_t bo_idx = prime_lookup_bo(pp, 0);
    if (!bo_idx)
      return -EINVAL;
    int include_read = (exp.flags & (uint32_t)NV_DMA_BUF_SYNC_WRITE) != 0u ? 1 : 0;
    int sfd = -1;
    int rc = nv_sync_fence_slot_export(p, &g_bos[bo_idx].write_fence_idx,
                                       &g_bos[bo_idx].read_fence_idx,
                                       include_read, &sfd);
    bo_put_unlocked(bo_idx);
    if (rc != 0)
      return rc;
    exp.fd = sfd;
    if (vm_kwrite(p, arg, &exp, sizeof(exp)) != 0) {
      (void)file_close(p, sfd);
      return -EFAULT;
    }
    return 0;
  }

  if (nr == NV_DMA_BUF_NR_IMPORT_SYNC_FILE) {
    struct nv_dma_buf_import_sync_file imp;
    if (vm_user_read(p, arg, &imp, sizeof(imp)) != 0)
      return -EFAULT;
    if ((imp.flags & ~(uint32_t)NV_DMA_BUF_SYNC_RW) != 0u ||
        (imp.flags & (uint32_t)NV_DMA_BUF_SYNC_RW) == 0u)
      return -EINVAL;
    uint32_t bo_idx = prime_lookup_bo(pp, 0);
    if (!bo_idx)
      return -EINVAL;
    int16_t *target_slot = (imp.flags & (uint32_t)NV_DMA_BUF_SYNC_WRITE) != 0u
                               ? &g_bos[bo_idx].write_fence_idx
                               : &g_bos[bo_idx].read_fence_idx;
    int rc = nv_sync_fence_slot_import(p, imp.fd, target_slot);
    bo_put_unlocked(bo_idx);
    return rc;
  }

  return -ENOTTY;
}

static int nv_drm_ioctl_inner(struct process *p, int fd, unsigned long req,
                              uint64_t arg) {
  int fkind = 0;
  void *fpriv = file_drm_priv(p, fd, &fkind);
  if (!fpriv) return -EBADF;

  uint32_t type = NV_DRM_IOC_TYPE(req);
  uint32_t nr = NV_DRM_IOC_NR(req);
  uint32_t sz = NV_DRM_IOC_SIZE(req);

  if (fkind == NV_DRM_FD_SYNCOBJ || fkind == NV_DRM_FD_SYNCFILE)
    return -ENOTTY;
  if (fkind == NV_DRM_FD_PRIME)
    return handle_dmabuf_ioctl(p, (struct nv_prime_priv *)fpriv, type, nr, arg);
  if (type != NV_DRM_IOCTL_BASE)
    return -ENOTTY;

  struct nv_drm_client *c = (struct nv_drm_client *)fpriv;

  /* Driver-private command range [0x40..0x9f] */
  if (nr >= NV_DRM_COMMAND_BASE && nr < NV_DRM_COMMAND_END) {
    uint32_t cnr = nr - NV_DRM_COMMAND_BASE;
    switch (cnr) {
    case NV_DRM_NOUVEAU_NR_GETPARAM:      return handle_nouveau_getparam(p, arg);
    case NV_DRM_NOUVEAU_NR_SETPARAM:      return 0;
    case NV_DRM_NOUVEAU_NR_CHANNEL_ALLOC: return handle_channel_alloc(p, c, arg);
    case NV_DRM_NOUVEAU_NR_CHANNEL_FREE:  return handle_channel_free(p, c, arg);
    case NV_DRM_NOUVEAU_NR_GROBJ_ALLOC:   return handle_grobj_alloc(p, c, arg);
    case NV_DRM_NOUVEAU_NR_NVIF:          return handle_nvif(p, c, sz, arg);
    case NV_DRM_NOUVEAU_NR_VM_INIT:       return handle_vm_init(p, c, arg);
    case NV_DRM_NOUVEAU_NR_VM_BIND:       return handle_vm_bind(p, c, arg);
    case NV_DRM_NOUVEAU_NR_EXEC:          return handle_exec(p, c, arg);
    case NV_DRM_NOUVEAU_NR_GET_ZCULL_INFO: {
        struct nv_drm_nouveau_get_zcull_info zi = {
          .width_align_pixels = NV_DRM_ZCULL_WIDTH_ALIGN,
          .height_align_pixels = NV_DRM_ZCULL_HEIGHT_ALIGN,
          .pixel_squares_by_aliquots = NV_DRM_ZCULL_PIXELS_PER_ALIQUOT,
          .aliquot_total = NV_DRM_ZCULL_ALIQUOT_TOTAL,
          .zcull_region_byte_multiplier = NV_DRM_ZCULL_REGION_BYTE_MULT,
          .zcull_region_header_size = NV_DRM_ZCULL_REGION_HDR_SIZE,
          .zcull_subregion_header_size = NV_DRM_ZCULL_SUBREGION_HDR_SIZE,
          .subregion_count = NV_DRM_ZCULL_SUBREGION_COUNT,
          .subregion_width_align_pixels = NV_DRM_ZCULL_SUBREGION_W_ALIGN,
          .subregion_height_align_pixels = NV_DRM_ZCULL_SUBREGION_H_ALIGN,
          .ctxsw_size = NV_DRM_ZCULL_CTXSW_SIZE,
          .ctxsw_align = NV_DRM_ZCULL_CTXSW_ALIGN,
        };
        struct nv_zcull_info live;
        if (nv_chan_get_zcull_info(&live) == 0) {
          zi.width_align_pixels = live.width_align_pixels;
          zi.height_align_pixels = live.height_align_pixels;
          zi.pixel_squares_by_aliquots = live.pixel_squares_by_aliquots;
          zi.aliquot_total = live.aliquot_total;
          zi.zcull_region_byte_multiplier = live.zcull_region_byte_multiplier;
          zi.zcull_region_header_size = live.zcull_region_header_size;
          zi.zcull_subregion_header_size = live.zcull_subregion_header_size;
          zi.subregion_count = live.subregion_count;
          zi.subregion_width_align_pixels = live.subregion_width_align_pixels;
          zi.subregion_height_align_pixels = live.subregion_height_align_pixels;
          if (live.ctxsw_size) zi.ctxsw_size = live.ctxsw_size;
          if (live.ctxsw_align) zi.ctxsw_align = live.ctxsw_align;
        }
        return vm_kwrite(p, arg, &zi, sizeof(zi)) == 0 ? 0 : -EFAULT;
      }
    case NV_DRM_NOUVEAU_NR_GEM_NEW:       return handle_gem_new(p, c, arg);
    case NV_DRM_NOUVEAU_NR_GEM_PUSHBUF: {
        struct nv_drm_nouveau_gem_pushbuf pb;
        if (vm_user_read(p, arg, &pb, sizeof(pb)) != 0) return -EFAULT;
        if (pb.nr_push == 0) return 0; /* NVK nouveau_ws_context_killed probe */
        return -EINVAL;
      }
    case NV_DRM_NOUVEAU_NR_GEM_CPU_PREP:
    case NV_DRM_NOUVEAU_NR_GEM_CPU_FINI:  return 0;
    case NV_DRM_NOUVEAU_NR_GEM_INFO:      return handle_gem_info(p, c, arg);
    case NV_DRM_NOUVEAU_NR_HOBBYOS_PRESENT: return handle_hobbyos_present(p, c, fd, arg);
    default:                              return -ENOTTY;
    }
  }

  if (nr >= NV_DRM_NR_SYNCOBJ_CREATE && nr <= NV_DRM_NR_SYNCOBJ_EVENTFD)
    return handle_syncobj_dispatch(p, c, nr, sz, arg);

  switch (nr) {
  case NV_DRM_NR_VERSION:        return handle_drm_version(p, arg);
  case NV_DRM_NR_GET_MAGIC:
  case NV_DRM_NR_GET_UNIQUE:
  case NV_DRM_NR_SET_CLIENT_CAP:
  case NV_DRM_NR_SET_MASTER:
  case NV_DRM_NR_DROP_MASTER:    return 0;
  case NV_DRM_NR_GET_STATS: {
      struct nv_drm_stats st;
      drm_zero(&st, sizeof(st));
      return vm_kwrite(p, arg, &st, sizeof(st)) == 0 ? 0 : -EFAULT;
    }
  case NV_DRM_NR_GET_CAP:        return handle_drm_get_cap(p, arg);
  case NV_DRM_NR_GEM_CLOSE:      return handle_gem_close(p, c, arg);
  case NV_DRM_NR_GEM_FLINK: {
      struct nv_drm_gem_flink gf;
      if (vm_user_read(p, arg, &gf, sizeof(gf)) != 0) return -EFAULT;
      uint32_t bo_idx = client_lookup_bo(c, gf.handle);
      if (!bo_idx) return -ENOENT;
      uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
      if (!g_bos[bo_idx].flink_name) g_bos[bo_idx].flink_name = g_next_flink++;
      gf.name = g_bos[bo_idx].flink_name;
      spinlock_release_irqrestore(&g_drm_lock, fl);
      bo_put_unlocked(bo_idx);
      return vm_kwrite(p, arg, &gf, sizeof(gf)) == 0 ? 0 : -EFAULT;
    }
  case NV_DRM_NR_GEM_OPEN: {
      struct nv_drm_gem_open go;
      if (vm_user_read(p, arg, &go, sizeof(go)) != 0) return -EFAULT;
      uint32_t found = 0;
      uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
      for (uint32_t i = 1; i < NV_DRM_BO_POOL_MAX; i++) {
        if (g_bos[i].in_use && g_bos[i].flink_name == go.name) {
          found = i;
          bo_get_locked(i);
          break;
        }
      }
      spinlock_release_irqrestore(&g_drm_lock, fl);
      if (!found) return -ENOENT;
      int rc = client_install_bo(c, found, &go.handle);
      go.size = g_bos[found].size;
      bo_put_unlocked(found);
      if (rc != 0) return rc;
      return vm_kwrite(p, arg, &go, sizeof(go)) == 0 ? 0 : -EFAULT;
    }
  case NV_DRM_NR_PRIME_HANDLE_TO_FD:
  case NV_DRM_NR_PRIME_FD_TO_HANDLE:
    return handle_prime(p, c, nr, arg);
  /*
   * Headless KMS stubs required by Mesa / Vulkan WSI loaders and libdrm:
   * the AD102 node has no wired display connectors (scanout goes through
   * virtio_gpu_x64 / HOBBYOS_PRESENT), so report 0 CRTCs/connectors/encoders/
   * FBs/planes with valid virtual bounds so enumeration succeeds cleanly.
   */
  case NV_DRM_NR_MODE_GETRESOURCES: {
      struct nv_drm_mode_card_res res;
      drm_zero(&res, sizeof(res));
      uint32_t cp = sz < sizeof(res) ? sz : (uint32_t)sizeof(res);
      if (cp && vm_user_read(p, arg, &res, (int)cp) != 0)
        return -EFAULT;
      res.count_fbs = 0;
      res.count_crtcs = 0;
      res.count_connectors = 0;
      res.count_encoders = 0;
      res.min_width = 0;
      res.max_width = NV_DRM_KMS_MAX_DIM;
      res.min_height = 0;
      res.max_height = NV_DRM_KMS_MAX_DIM;
      return vm_kwrite(p, arg, &res, (int)cp) == 0 ? 0 : -EFAULT;
    }
  case NV_DRM_NR_MODE_GETPLANERESOURCES: {
      struct nv_drm_mode_get_plane_res pres;
      drm_zero(&pres, sizeof(pres));
      uint32_t cp = sz < sizeof(pres) ? sz : (uint32_t)sizeof(pres);
      if (cp && vm_user_read(p, arg, &pres, (int)cp) != 0)
        return -EFAULT;
      pres.count_planes = 0;
      return vm_kwrite(p, arg, &pres, (int)cp) == 0 ? 0 : -EFAULT;
    }
  default:
    return -ENOTTY;
  }
}

static uint32_t drm_ioctl_stat_cat(uint32_t nr) {
  if (nr >= NV_DRM_COMMAND_BASE && nr < NV_DRM_COMMAND_END) {
    switch (nr - NV_DRM_COMMAND_BASE) {
    case NV_DRM_NOUVEAU_NR_EXEC:            return NV_DRM_STAT_EXEC;
    case NV_DRM_NOUVEAU_NR_VM_BIND:         return NV_DRM_STAT_VMB;
    case NV_DRM_NOUVEAU_NR_HOBBYOS_PRESENT: return NV_DRM_STAT_PRES;
    case NV_DRM_NOUVEAU_NR_GEM_NEW:
    case NV_DRM_NOUVEAU_NR_GEM_INFO:
    case NV_DRM_NOUVEAU_NR_GEM_PUSHBUF:
    case NV_DRM_NOUVEAU_NR_GEM_CPU_PREP:
    case NV_DRM_NOUVEAU_NR_GEM_CPU_FINI:    return NV_DRM_STAT_GEM;
    default:                                return NV_DRM_STAT_OTH;
    }
  }
  if (nr == NV_DRM_NR_SYNCOBJ_WAIT || nr == NV_DRM_NR_SYNCOBJ_TIMELINE_WAIT)
    return NV_DRM_STAT_SWAIT;
  if (nr == NV_DRM_NR_SYNCOBJ_QUERY)
    return NV_DRM_STAT_SQRY;
  if (nr >= NV_DRM_NR_SYNCOBJ_CREATE && nr <= NV_DRM_NR_SYNCOBJ_EVENTFD)
    return NV_DRM_STAT_SOTH;
  if (nr == NV_DRM_NR_GEM_CLOSE)
    return NV_DRM_STAT_GEM;
  return NV_DRM_STAT_OTH;
}

int nv_drm_ioctl(struct process *p, int fd, unsigned long req, uint64_t arg) {
  uint32_t nr = NV_DRM_IOC_NR(req);
  uint32_t cat = drm_ioctl_stat_cat(nr);
  uint64_t t0 = timer_get_ns();
  int rc = nv_drm_ioctl_inner(p, fd, req, arg);
  uint64_t t1 = timer_get_ns();
  __atomic_add_fetch(&g_ioctl_cnt[cat], 1ULL, __ATOMIC_RELAXED);
  if (t1 > t0)
    __atomic_add_fetch(&g_ioctl_ns[cat], t1 - t0, __ATOMIC_RELAXED);
  if (rc < 0 && rc != NV_DRM_PARKED) {
    int skip = (nr == NV_DRM_NR_GET_CAP && rc == -EINVAL) ||
               (nr == (NV_DRM_COMMAND_BASE + NV_DRM_NOUVEAU_NR_HOBBYOS_PRESENT) &&
                rc == -EPERM) ||
               (nr == NV_DRM_NR_AUTH_MAGIC && rc == -ENOTTY) ||
               ((nr == NV_DRM_NR_SYNCOBJ_WAIT ||
                 nr == NV_DRM_NR_SYNCOBJ_TIMELINE_WAIT) &&
                rc == -ETIME);
    if (!skip) {
      static uint32_t g_ioctl_err_cnt = 0;
      if (g_ioctl_err_cnt++ < NV_DRM_LOG_LIMIT_IOCTL_ERR) {
        int pid = p ? process_group(p)->pid : 0;
        uart_puts("[NV DRM] ioctl ERR pid="); print_int(pid);
        uart_puts(" fd="); print_int(fd);
        uart_puts(" nr=0x"); uart_print_hex(nr);
        uart_puts(" sz="); print_int((int)NV_DRM_IOC_SIZE(req));
        uart_puts(" req=0x"); uart_print_hex((uint64_t)req);
        uart_puts(" rc="); print_int(rc);
        uart_puts("\n");
      }
    }
  }
  return rc;
}

/* ---- DRM MMAP (VRAM BAR1 WC PAT4 & Coherent GART Sysmem) ----------------- */

static int64_t nv_drm_mmap_inner(struct process *grp, int fd, uint64_t addr,
                                 uint64_t len, uint16_t prot, uint32_t flags,
                                 uint64_t offset) {
  (void)prot;
  if (!grp || !grp->as || grp->as->ver != AS_V2 || len == 0)
    return -EINVAL;
  int fkind = 0;
  void *fpriv = file_drm_priv(grp, fd, &fkind);
  if (!fpriv) return -EINVAL;

  /*
   * PRIME fds carry bo_idx in nv_prime_priv, so offset is a raw byte offset
   * within the BO. Render/card fds unpack (bo_idx, sub_off) from the shifted
   * map_handle returned by GEM_NEW / GEM_INFO: bo_idx = offset >> 32.
   */
  uint32_t bo_idx = 0;
  uint64_t sub_off = 0;
  if (fkind == NV_DRM_FD_PRIME) {
    struct nv_prime_priv *pp = (struct nv_prime_priv *)fpriv;
    bo_idx = pp->bo_idx;
    sub_off = offset;
    uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
    if (bo_idx && bo_idx < NV_DRM_BO_POOL_MAX && g_bos[bo_idx].in_use)
      bo_get_locked(bo_idx);
    else
      bo_idx = 0;
    spinlock_release_irqrestore(&g_drm_lock, fl);
  } else {
    bo_idx = (uint32_t)(offset >> NV_DRM_MAP_HANDLE_BO_SHIFT);
    sub_off = offset & NV_DRM_MAP_HANDLE_OFF_MASK;
    uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
    if (bo_idx && bo_idx < NV_DRM_BO_POOL_MAX && g_bos[bo_idx].in_use)
      bo_get_locked(bo_idx);
    else
      bo_idx = 0;
    spinlock_release_irqrestore(&g_drm_lock, fl);
  }
  if (!bo_idx) return -EINVAL;

  struct nv_gem_bo *bo = &g_bos[bo_idx];
  uint64_t rlen = (len + NV_DRM_PAGE_4K_MASK) & ~NV_DRM_PAGE_4K_MASK;
  if (rlen < len || (sub_off & NV_DRM_PAGE_4K_MASK) || sub_off > bo->size ||
      rlen > bo->size - sub_off) {
    bo_put_unlocked(bo_idx);
    return -EINVAL;
  }

  uint64_t out_va = 0;
  int rc = 0;
  if (fkind == NV_DRM_FD_PRIME) {
    static uint32_t prime_mmap_log = 0;
    if (prime_mmap_log < NV_DRM_LOG_LIMIT_ERR &&
        __atomic_fetch_add(&prime_mmap_log, 1u, __ATOMIC_RELAXED) < NV_DRM_LOG_LIMIT_ERR) {
      uart_puts("[NV DRM] PRIME mmap bo="); print_int((int)bo_idx);
      uart_puts(bo->vram_phys ? " VRAM" : " GART");
      uart_puts(" dom=0x"); uart_print_hex(bo->domain);
      uart_puts(" sz=0x"); uart_print_hex(bo->size);
      uart_puts(" tm=0x"); uart_print_hex(bo->tile_mode);
      uart_puts(" tf=0x"); uart_print_hex(bo->tile_flags);
      uart_puts("\n");
    }
  }
  if (bo->vram_phys) {
    if (fkind == NV_DRM_FD_PRIME)
      __atomic_add_fetch(&g_stat_prime_vram_mmap, 1ULL, __ATOMIC_RELAXED);
    for (;;) {
      uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
      if (bo->bar1_mapped) {
        spinlock_release_irqrestore(&g_drm_lock, fl);
        break;
      }
      if (!bo->bar1_mapping) {
        bo->bar1_mapping = 1;
        spinlock_release_irqrestore(&g_drm_lock, fl);
        uint64_t b_off = 0, b_cpu = 0;
        rc = nv_bar1_alloc_map(bo->vram_phys, bo->size, &b_off, &b_cpu);
        fl = spinlock_acquire_irqsave(&g_drm_lock);
        if (rc == 0) {
          bo->bar1_off = b_off;
          bo->bar1_cpu_phys = b_cpu;
          bo->bar1_mapped = 1;
        }
        bo->bar1_mapping = 0;
        spinlock_release_irqrestore(&g_drm_lock, fl);
        break;
      }
      spinlock_release_irqrestore(&g_drm_lock, fl);
      __asm__ volatile("pause");
    }
    if (rc == 0)
      rc = nv_bar1_user_map(grp, bo->bar1_cpu_phys + sub_off, rlen,
                            NV_DRM_BAR1_CACHE_WC, addr, flags, &out_va);
  } else {
    if (fkind == NV_DRM_FD_PRIME)
      __atomic_add_fetch(&g_stat_prime_gart_mmap, 1ULL, __ATOMIC_RELAXED);
    struct addr_space *as = grp->as;
    int ia32 = ((grp->abi_flags & PROC_FLAG_LINUX_IA32) != 0) ||
               (as->layout == VM_LAYOUT_COMPAT && as->va_hi &&
                as->va_hi <= 0x100000000ULL);
    uint64_t base = 0;
    if (flags & VM_MAP_FIXED) {
      if (!addr || (addr & NV_DRM_PAGE_4K_MASK) || addr + rlen < addr ||
          !vm_range_is_user(as, addr, rlen) ||
          (ia32 && addr + rlen > 0xFFFF0000ULL)) {
        bo_put_unlocked(bo_idx);
        return -EINVAL;
      }
      (void)vm_munmap_range(grp, addr, rlen);
      if (vm_region_insert(as, addr, rlen, VM_PROT_READ | VM_PROT_WRITE,
                           VMK_FB, VM_MAP_SHARED, 0, 0) != 0) {
        bo_put_unlocked(bo_idx);
        return -ENOMEM;
      }
      base = addr;
    } else {
      if (vm_region_alloc_user_hole(as, ia32, NV_DRM_COMPAT_MMAP_BASE,
                                    NV_DRM_COMPAT_MMAP_LIMIT, rlen,
                                    VM_PROT_READ | VM_PROT_WRITE, VMK_FB,
                                    VM_MAP_SHARED, 0, 0, &base) != 0) {
        bo_put_unlocked(bo_idx);
        return -ENOMEM;
      }
    }
    static constexpr uint64_t NV_DRM_MMAP_TLB_POLL_MASK = 63ULL;
    for (uint64_t off = 0; off < rlen; off += NV_PAGE_4K) {
      if (((off >> NV_DRM_PAGE_4K_SHIFT) & NV_DRM_MMAP_TLB_POLL_MASK) == 0ULL && off != 0ULL)
        vm_arch_tlb_poll();
      uint64_t pa = nv_gart_page_phys(&bo->gart, (sub_off + off) >> NV_DRM_PAGE_4K_SHIFT);
      if (!pa || vm_map_page(as, base + off, pa, VM_PROT_READ | VM_PROT_WRITE,
                             VMK_FB) != 0) {
        vm_munmap_range(grp, base, rlen);
        bo_put_unlocked(bo_idx);
        return -ENOMEM;
      }
    }
    out_va = base;
  }

  bo_put_unlocked(bo_idx);
  return rc == 0 ? (int64_t)out_va : (int64_t)rc;
}

int64_t nv_drm_mmap(struct process *grp, int fd, uint64_t addr, uint64_t len,
                    uint16_t prot, uint32_t flags, uint64_t offset) {
  int64_t r = nv_drm_mmap_inner(grp, fd, addr, len, prot, flags, offset);
  if (r < 0) {
    static uint32_t mmap_err_cnt = 0;
    if (mmap_err_cnt++ < NV_DRM_LOG_LIMIT_MMAP_ERR) {
      int pid = grp ? grp->pid : 0;
      uart_puts("[NV DRM] MMAP FAIL pid="); print_int(pid);
      uart_puts(" fd="); print_int(fd);
      uart_puts(" len=0x"); uart_print_hex(len);
      uart_puts(" off=0x"); uart_print_hex(offset);
      uart_puts(" rc="); print_int((int)r);
      uart_puts("\n");
    }
  }
  return r;
}

void nv_drm_on_munmap(struct process *grp, uint64_t addr, uint64_t len) {
  (void)grp;
  (void)addr;
  (void)len;
}

#ifdef KERNEL_MODE_UNIT_TEST
/*
 * Self-contained kernel unit test for PRIME/DMA-BUF export, same-client handle
 * deduplication, cross-client import, lseek size query, and refcounted teardown
 * on a coherent GART BO (runs cleanly on QEMU without physical GPU hardware).
 */
int nv_drm_test_prime_roundtrip(void) {
  extern int process_kill(int pid);
  int test_pid = process_create();
  if (test_pid < 0)
    return -13;
  struct process *tp = process_get_pcb(test_pid);
  tp->is_kernel_process = 1;

  if (nv_sync_init() != 0) {
    process_kill(test_pid);
    return -16;
  }
  uint32_t bo_fences_before = nv_sync_bo_fence_live_count();
  int f_before = frame_free_count();
  uint32_t bo_idx = 0;

  /* Allocate a 64 KiB GART BO directly in g_bos[]. */
  struct nv_gart_bo gart;
  drm_zero(&gart, sizeof(gart));
  if (nv_gart_alloc(NV_PAGE_64K, 0, &gart) != 0) {
    process_kill(test_pid);
    return -1;
  }

  uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
  for (uint32_t i = 1; i < NV_DRM_BO_POOL_MAX; i++) {
    if (!g_bos[i].in_use) {
      drm_zero(&g_bos[i], sizeof(g_bos[i]));
      g_bos[i].in_use = 1;
      g_bos[i].gen = g_bo_gen++;
      g_bos[i].refs = 1;
      g_bos[i].domain = NV_NOUVEAU_GEM_DOMAIN_GART;
      g_bos[i].size = NV_PAGE_64K;
      g_bos[i].map_handle = (uint64_t)i << NV_DRM_MAP_HANDLE_BO_SHIFT;
      g_bos[i].gart = gart;
      bo_idx = i;
      break;
    }
  }
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (!bo_idx) {
    nv_gart_free(&gart);
    process_kill(test_pid);
    return -2;
  }

  /* Create two synthetic DRM clients (client 1 exports, client 2 imports). */
  struct nv_drm_client *c1 = 0, *c2 = 0;
  fl = spinlock_acquire_irqsave(&g_drm_lock);
  for (uint32_t i = 0; i < NV_DRM_CLIENT_MAX && (!c1 || !c2); i++) {
    if (!g_clients[i].in_use) {
      drm_zero(&g_clients[i], sizeof(g_clients[i]));
      g_clients[i].in_use = 1;
      if (!c1) c1 = &g_clients[i];
      else c2 = &g_clients[i];
    }
  }
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (!c1 || !c2) {
    if (c1) nv_drm_release_priv(NV_DRM_FD_RENDER, c1);
    if (c2) nv_drm_release_priv(NV_DRM_FD_RENDER, c2);
    bo_put_unlocked(bo_idx);
    process_kill(test_pid);
    return -3;
  }

  uint32_t h1 = 0;
  if (client_install_bo(c1, bo_idx, &h1) != 0 || h1 == 0) {
    nv_drm_release_priv(NV_DRM_FD_RENDER, c1);
    nv_drm_release_priv(NV_DRM_FD_RENDER, c2);
    bo_put_unlocked(bo_idx);
    process_kill(test_pid);
    return -4;
  }
  /* Drop initial creator ref; client 1 now holds the sole ref (refs == 1). */
  bo_put_unlocked(bo_idx);

  /* Export PRIME slot from client 1's handle (refs -> 2). */
  uint32_t looked = client_lookup_bo(c1, h1);
  if (looked != bo_idx) {
    nv_drm_release_priv(NV_DRM_FD_RENDER, c1);
    nv_drm_release_priv(NV_DRM_FD_RENDER, c2);
    process_kill(test_pid);
    return -5;
  }
  struct nv_prime_priv *pp = 0;
  fl = spinlock_acquire_irqsave(&g_drm_lock);
  for (uint32_t i = 0; i < NV_DRM_PRIME_MAX; i++) {
    if (!g_primes[i].in_use) {
      g_primes[i].in_use = 1;
      g_primes[i].bo_idx = bo_idx;
      pp = &g_primes[i];
      break;
    }
  }
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (!pp) {
    bo_put_unlocked(bo_idx);
    nv_drm_release_priv(NV_DRM_FD_RENDER, c1);
    nv_drm_release_priv(NV_DRM_FD_RENDER, c2);
    process_kill(test_pid);
    return -6;
  }

  /* Install real PRIME fd on tp and exercise the exact DRI3/Mesa lseek sequence
   * (SEEK_CUR -> SEEK_END -> SEEK_SET -> SEEK_END -> file_drm_priv -> fstat).
   * Regression test for fs.c file_seek clobbering union f->drm.priv (#134). */
  int pfd = file_drm_install(tp, NV_DRM_FD_PRIME, pp);
  if (pfd < 0) {
    nv_drm_release_priv(NV_DRM_FD_RENDER, c1);
    nv_drm_release_priv(NV_DRM_FD_RENDER, c2);
    nv_drm_release_priv(NV_DRM_FD_PRIME, pp);
    process_kill(test_pid);
    return -14;
  }
  int lerr = 0;
  int64_t r_cur  = file_seek(tp, pfd, 0, 1 /* SEEK_CUR */, &lerr);
  int64_t r_end1 = file_seek(tp, pfd, 0, 2 /* SEEK_END */, &lerr);
  int64_t r_set  = file_seek(tp, pfd, 0, 0 /* SEEK_SET */, &lerr);
  int64_t r_end2 = file_seek(tp, pfd, 0, 2 /* SEEK_END */, &lerr);
  int fkind = 0;
  void *priv_after = file_drm_priv(tp, pfd, &fkind);
  struct k_stat kst;
  drm_zero(&kst, sizeof(kst));
  int fst_rc = file_stat_fd(tp, pfd, &kst, &lerr);
  if (r_cur != 0 || r_end1 != (int64_t)NV_PAGE_64K ||
      r_set != 0 || r_end2 != (int64_t)NV_PAGE_64K ||
      priv_after != pp || fkind != NV_DRM_FD_PRIME ||
      fst_rc != 0 || (uint64_t)kst.st_size != NV_PAGE_64K) {
    (void)file_close(tp, pfd);
    nv_drm_release_priv(NV_DRM_FD_RENDER, c1);
    nv_drm_release_priv(NV_DRM_FD_RENDER, c2);
    process_kill(test_pid);
    return -7;
  }

  /* Exercise real PRIME DMA-BUF sync_file import/export + poll readiness
   * against an unsignaled GPU HW semaphore (regression test for DRI3 tearing). */
  {
    struct file fake_pf;
    drm_zero(&fake_pf, sizeof(fake_pf));
    fake_pf.type = FILE_TYPE_DRM;
    fake_pf.drm.kind = NV_DRM_FD_PRIME;
    fake_pf.drm.priv = pp;

    int pr = 0, pw = 0, pe = 0;
    nv_drm_poll_probe(&fake_pf, &pr, &pw, &pe);
    if (pr != 1 || pw != 1 || nv_drm_poll_key(&fake_pf) != nv_sync_poll_key()) {
      (void)file_close(tp, pfd);
      nv_drm_release_priv(NV_DRM_FD_RENDER, c1);
      nv_drm_release_priv(NV_DRM_FD_RENDER, c2);
      process_kill(test_pid);
      return -17;
    }

    struct nv_syncobj_table *stbl = nv_syncobj_table_create();
    uint32_t sh = 0, sem_slot = 0;
    uint64_t sem_va = 0, sem_tgt = 0;
    int sfd_in = -1, sfd_exp = -1;
    int ok = 1;
    if (!stbl || nv_sync_ioctl_create(stbl, 0, &sh) != 0 ||
        nv_sync_alloc_sem_seq(&sem_va, &sem_slot, &sem_tgt) != 0 ||
        nv_sync_attach_fences_batch(stbl, &sh, 0, 1u, sem_slot, sem_tgt, 1) != 0 ||
        nv_sync_ioctl_handle_to_fd(tp, stbl, sh,
                                   NV_DRM_SYNCOBJ_HANDLE_TO_FD_EXPORT_SYNC_FILE,
                                   0ULL, &sfd_in) != 0) {
      ok = 0;
    }
    if (ok) {
      if (nv_sync_fence_slot_import(tp, sfd_in, &g_bos[bo_idx].write_fence_idx) != 0)
        ok = 0;
      (void)file_close(tp, sfd_in);
      sfd_in = -1;
    }
    if (ok) {
      nv_drm_poll_probe(&fake_pf, &pr, &pw, &pe);
      if (pr != 0 || pw != 0 ||
          nv_sync_bo_fence_live_count() != bo_fences_before + 1u)
        ok = 0;
    }
    if (ok) {
      if (nv_sync_fence_slot_export(tp, &g_bos[bo_idx].write_fence_idx,
                                    &g_bos[bo_idx].read_fence_idx, 0, &sfd_exp) != 0) {
        ok = 0;
      } else {
        int efk = 0;
        void *epriv = file_drm_priv(tp, sfd_exp, &efk);
        int er = -1, ew = 0, ee = 0;
        nv_sync_fd_poll(efk, epriv, &er, &ew, &ee);
        if (efk != NV_DRM_FD_SYNCFILE || er != 0)
          ok = 0;
      }
    }
    if (ok) {
      nv_sync_write_sem(sem_slot, sem_tgt);
      nv_drm_poll_probe(&fake_pf, &pr, &pw, &pe);
      int efk = 0;
      void *epriv = file_drm_priv(tp, sfd_exp, &efk);
      int er = 0, ew = 0, ee = 0;
      nv_sync_fd_poll(efk, epriv, &er, &ew, &ee);
      if (pr != 1 || pw != 1 || er != 1 ||
          nv_sync_bo_fence_live_count() != bo_fences_before)
        ok = 0;
    }
    if (sfd_in >= 0) (void)file_close(tp, sfd_in);
    if (sfd_exp >= 0) (void)file_close(tp, sfd_exp);
    if (stbl) nv_syncobj_table_destroy(stbl);
    if (!ok) {
      (void)file_close(tp, pfd);
      nv_drm_release_priv(NV_DRM_FD_RENDER, c1);
      nv_drm_release_priv(NV_DRM_FD_RENDER, c2);
      process_kill(test_pid);
      return -18;
    }
  }

  /* Same-client deduplication: client 1 already owns bo_idx at h1. */
  uint32_t dup_h = 0;
  fl = spinlock_acquire_irqsave(&g_drm_lock);
  for (uint32_t i = 0; i < NV_DRM_GEM_MAX; i++) {
    if (client_gem_get_locked(c1, i) == (uint16_t)bo_idx) {
      dup_h = i + 1u;
      break;
    }
  }
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (dup_h != h1) {
    (void)file_close(tp, pfd);
    nv_drm_release_priv(NV_DRM_FD_RENDER, c1);
    nv_drm_release_priv(NV_DRM_FD_RENDER, c2);
    process_kill(test_pid);
    return -8;
  }

  /* Cross-client import into client 2 -> fresh handle h2 (refs -> 3). */
  uint32_t h2 = 0;
  if (client_install_bo(c2, bo_idx, &h2) != 0 || h2 == 0) {
    (void)file_close(tp, pfd);
    nv_drm_release_priv(NV_DRM_FD_RENDER, c1);
    nv_drm_release_priv(NV_DRM_FD_RENDER, c2);
    process_kill(test_pid);
    return -9;
  }

  /* Release client 1 and close PRIME fd (must release pp via fs.c without leak);
   * BO must stay alive while client 2 holds h2! */
  nv_drm_release_priv(NV_DRM_FD_RENDER, c1);
  int close_rc = file_close(tp, pfd);
  if (close_rc != 0) {
    nv_drm_release_priv(NV_DRM_FD_RENDER, c2);
    process_kill(test_pid);
    return -15;
  }
  fl = spinlock_acquire_irqsave(&g_drm_lock);
  int alive_after_c1 = (g_bos[bo_idx].in_use && g_bos[bo_idx].refs == 1 && !pp->in_use);
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (!alive_after_c1) {
    nv_drm_release_priv(NV_DRM_FD_RENDER, c2);
    process_kill(test_pid);
    return -10;
  }

  /* Release client 2 -> BO drops to 0 refs and returns every frame. */
  nv_drm_release_priv(NV_DRM_FD_RENDER, c2);
  fl = spinlock_acquire_irqsave(&g_drm_lock);
  int freed = !g_bos[bo_idx].in_use;
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (!freed) {
    process_kill(test_pid);
    return -11;
  }
  int f_after = frame_free_count();
  process_kill(test_pid);
  if (f_after != f_before)
    return -12;
  return 0;
}

/*
 * Verify both nv_drm_mmap (GART BO) and nv_bar1_user_map (BAR1 window) keep
 * IA-32 compat mappings strictly below 0xFFFF0000 (avoiding the kernel hole),
 * reject IA-32 MAP_FIXED targets crossing 0xFFFF0000 or hitting KIMG_BASE, and
 * keep 64-bit compat mappings in the dedicated high DRM/BAR1 compat band.
 */
int nv_drm_test_ia32_mmap_bounds(void) {
  (void)process_reap_parked_now();
  int f_before = frame_free_count();
  int rc = 0;
  int pid32 = -1, pid64 = -1;
  struct process *p32 = 0, *p64 = 0;
  int pfd32 = -1, pfd64 = -1;
  uint32_t bo_idx = 0;
  uint64_t bar_fr = 0;
  struct nv_prime_priv *pp32 = 0, *pp64 = 0;

  pid32 = process_create_v2();
  pid64 = process_create_v2();
  if (pid32 <= 0 || pid64 <= 0) {
    rc = -1;
    goto out;
  }
  p32 = process_get_pcb(pid32);
  p64 = process_get_pcb(pid64);
  if (!p32 || !p32->as || !p64 || !p64->as) {
    rc = -2;
    goto out;
  }
  p32->state = PROC_STATE_READY;
  p32->abi_flags = PROC_FLAG_LINUX_ABI | PROC_FLAG_LINUX_IA32;
  if (vm_as_set_layout(p32->as, VM_LAYOUT_COMPAT) != 0) {
    rc = -3;
    goto out;
  }
  p32->as->va_lo = 0x10000ULL;
  p32->as->va_hi = 0xFFFF0000ULL;

  p64->state = PROC_STATE_READY;
  p64->abi_flags = PROC_FLAG_LINUX_ABI;
  if (vm_as_set_layout(p64->as, VM_LAYOUT_COMPAT) != 0) {
    rc = -4;
    goto out;
  }

  struct nv_gart_bo gart;
  drm_zero(&gart, sizeof(gart));
  if (nv_gart_alloc(NV_PAGE_64K, 0, &gart) != 0) {
    rc = -5;
    goto out;
  }
  uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
  for (uint32_t i = 1; i < NV_DRM_BO_POOL_MAX; i++) {
    if (!g_bos[i].in_use) {
      drm_zero(&g_bos[i], sizeof(g_bos[i]));
      g_bos[i].in_use = 1;
      g_bos[i].gen = g_bo_gen++;
      g_bos[i].refs = 1;
      g_bos[i].domain = NV_NOUVEAU_GEM_DOMAIN_GART;
      g_bos[i].size = NV_PAGE_64K;
      g_bos[i].map_handle = (uint64_t)i << NV_DRM_MAP_HANDLE_BO_SHIFT;
      g_bos[i].gart = gart;
      bo_idx = i;
      break;
    }
  }
  if (bo_idx) {
    for (uint32_t i = 0; i < NV_DRM_PRIME_MAX && (!pp32 || !pp64); i++) {
      if (!g_primes[i].in_use) {
        g_primes[i].in_use = 1;
        g_primes[i].bo_idx = bo_idx;
        bo_get_locked(bo_idx);
        if (!pp32)
          pp32 = &g_primes[i];
        else
          pp64 = &g_primes[i];
      }
    }
  }
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (!bo_idx) {
    nv_gart_free(&gart);
    rc = -6;
    goto out;
  }
  bo_put_unlocked(bo_idx);
  if (!pp32 || !pp64) {
    rc = -7;
    goto out;
  }

  pfd32 = file_drm_install(p32, NV_DRM_FD_PRIME, pp32);
  if (pfd32 >= 0)
    pp32 = 0; /* owned by fd */
  pfd64 = file_drm_install(p64, NV_DRM_FD_PRIME, pp64);
  if (pfd64 >= 0)
    pp64 = 0; /* owned by fd */
  if (pfd32 < 0 || pfd64 < 0) {
    rc = -8;
    goto out;
  }

  /* 1. IA-32 GART BO mmap must land strictly < 0xFFFF0000 and avoid hole. */
  int64_t gva32 = nv_drm_mmap(p32, pfd32, 0, NV_PAGE_64K,
                              VM_PROT_READ | VM_PROT_WRITE, VM_MAP_SHARED, 0);
  if (gva32 <= 0 || (uint64_t)gva32 < 0x10000ULL ||
      (uint64_t)gva32 + NV_PAGE_64K > 0xFFFF0000ULL ||
      (uint64_t)(uint32_t)(uint64_t)gva32 != (uint64_t)gva32 ||
      vm_range_hits_hole(p32->as, (uint64_t)gva32, NV_PAGE_64K)) {
    rc = -9;
    goto out;
  }
  (void)vm_munmap_range(p32, (uint64_t)gva32, NV_PAGE_64K);

  /* IA-32 MAP_FIXED crossing 0xFFFF0000 or hitting KIMG_BASE -> -EINVAL. */
  if (nv_drm_mmap(p32, pfd32, 0xFFFF0000ULL - NV_PAGE_4K, NV_PAGE_64K,
                  VM_PROT_READ | VM_PROT_WRITE, VM_MAP_SHARED | VM_MAP_FIXED,
                  0) != -EINVAL ||
      nv_drm_mmap(p32, pfd32, KIMG_BASE, NV_PAGE_64K,
                  VM_PROT_READ | VM_PROT_WRITE, VM_MAP_SHARED | VM_MAP_FIXED,
                  0) != -EINVAL) {
    rc = -10;
    goto out;
  }

  /* 2. 64-bit compat GART BO mmap stays in [NV_DRM_COMPAT_MMAP_BASE, LIMIT). */
  int64_t gva64 = nv_drm_mmap(p64, pfd64, 0, NV_PAGE_64K,
                              VM_PROT_READ | VM_PROT_WRITE, VM_MAP_SHARED, 0);
  if (gva64 <= 0 || (uint64_t)gva64 < NV_DRM_COMPAT_MMAP_BASE ||
      (uint64_t)gva64 + NV_PAGE_64K > NV_DRM_COMPAT_MMAP_LIMIT) {
    rc = -11;
    goto out;
  }
  (void)vm_munmap_range(p64, (uint64_t)gva64, NV_PAGE_64K);

  /* 3. BAR1 user map: IA-32 stays < 0xFFFF0000, rejects bad FIXED, 64-bit high. */
  bar_fr = frame_alloc();
  if (!bar_fr) {
    rc = -12;
    goto out;
  }
  uint64_t bva32 = 0, bva64 = 0;
  if (nv_bar1_user_map(p32, bar_fr, NV_PAGE_4K, 0, 0, VM_MAP_SHARED, &bva32) !=
          0 ||
      bva32 < 0x10000ULL || bva32 + NV_PAGE_4K > 0xFFFF0000ULL ||
      (uint64_t)(uint32_t)bva32 != bva32 ||
      vm_range_hits_hole(p32->as, bva32, NV_PAGE_4K)) {
    rc = -13;
    goto out;
  }
  (void)vm_munmap_range(p32, bva32, NV_PAGE_4K);
  if (nv_bar1_user_map(p32, bar_fr, NV_PAGE_4K, 0, 0xFFFF0000ULL,
                       VM_MAP_SHARED | VM_MAP_FIXED, &bva32) != -EINVAL ||
      nv_bar1_user_map(p32, bar_fr, NV_PAGE_4K, 0, KIMG_BASE,
                       VM_MAP_SHARED | VM_MAP_FIXED, &bva32) != -EINVAL) {
    rc = -14;
    goto out;
  }
  if (nv_bar1_user_map(p64, bar_fr, NV_PAGE_4K, 0, 0, VM_MAP_SHARED, &bva64) !=
          0 ||
      bva64 < NV_DRM_COMPAT_MMAP_BASE ||
      bva64 + NV_PAGE_4K > NV_DRM_COMPAT_MMAP_LIMIT) {
    rc = -15;
    goto out;
  }
  (void)vm_munmap_range(p64, bva64, NV_PAGE_4K);

out:
  if (pfd32 >= 0)
    (void)file_close(p32, pfd32);
  if (pfd64 >= 0)
    (void)file_close(p64, pfd64);
  if (pp32)
    nv_drm_release_priv(NV_DRM_FD_PRIME, pp32);
  if (pp64)
    nv_drm_release_priv(NV_DRM_FD_PRIME, pp64);
  if (bar_fr)
    frame_free(bar_fr);
  if (pid32 > 0)
    (void)process_signal(pid32, HO_SIGKILL);
  if (pid64 > 0)
    (void)process_signal(pid64, HO_SIGKILL);
  (void)process_reap_parked_now();
  if (rc == 0 && frame_free_count() != f_before)
    return -16;
  return rc;
}

/*
 * Verify 3.984 GiB (0xFF000000, Starfield's D3D12 buffer) and 4 GiB
 * (0x100000000) VRAM BO allocation, chunked 2M/64K VM_BIND mapping, PTE
 * lookup across start/mid/end, unmap, and leak-free teardown on 48 GiB VRAM.
 */
int nv_drm_test_large_bo_vm_bind(void) {
  static constexpr uint64_t VRAM_BASE   = 0x10000000ULL;
  static constexpr uint64_t VRAM_48G    = 48ULL << 30;
  static constexpr uint64_t SZ_SF       = 0xFF000000ULL;  /* 3.984 GiB */
  static constexpr uint64_t SZ_4G       = 0x100000000ULL; /* 4.000 GiB */
  static constexpr uint64_t VA_SF       = 0x400000000ULL; /* 16 GiB GPU VA */
  static constexpr uint64_t VA_4G       = 0x800000000ULL; /* 32 GiB GPU VA */
  static constexpr uint64_t VA_SUB64K   = 0xC00010000ULL; /* 64K-aligned, non-2M */
  static constexpr uint64_t SUB_OFF     = 0x7FF00000ULL;  /* crosses 2 GiB */

  (void)process_reap_parked_now();
  int f_before = frame_free_count();
  int rc = 0;
  struct nv_drm_client *c = 0;
  uint32_t bo_sf = 0, bo_4g = 0;
  int vram_inited = 0;

  if (nv_vram_init(VRAM_BASE, VRAM_48G) != 0)
    return -1;
  vram_inited = 1;

  uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
  for (uint32_t i = 0; i < NV_DRM_CLIENT_MAX; i++) {
    if (!g_clients[i].in_use) {
      drm_zero(&g_clients[i], sizeof(g_clients[i]));
      g_clients[i].in_use = 1;
      c = &g_clients[i];
      break;
    }
  }
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (!c) {
    rc = -2;
    goto out;
  }
  if (nv_mmu_create_vmm(&c->vmm, 0, 1, 0, 0) != 0) {
    rc = -3;
    goto out;
  }

  /* Allocate two large VRAM BOs (0xFF000000 and 0x100000000), 2 MiB aligned. */
  uint64_t pa_sf = 0, pa_4g = 0;
  if (nv_vram_alloc(SZ_SF, NV_PAGE_2M, &pa_sf) != 0 ||
      (pa_sf & NV_DRM_PAGE_2M_MASK) != 0 || nv_vram_used_bytes() != SZ_SF) {
    if (pa_sf) nv_vram_free(pa_sf, SZ_SF);
    rc = -4;
    goto out;
  }
  if (nv_vram_alloc(SZ_4G, NV_PAGE_2M, &pa_4g) != 0 ||
      (pa_4g & NV_DRM_PAGE_2M_MASK) != 0 ||
      nv_vram_used_bytes() != SZ_SF + SZ_4G) {
    if (pa_4g) nv_vram_free(pa_4g, SZ_4G);
    nv_vram_free(pa_sf, SZ_SF);
    rc = -5;
    goto out;
  }

  fl = spinlock_acquire_irqsave(&g_drm_lock);
  for (uint32_t i = 1; i < NV_DRM_BO_POOL_MAX && (!bo_sf || !bo_4g); i++) {
    if (!g_bos[i].in_use) {
      drm_zero(&g_bos[i], sizeof(g_bos[i]));
      g_bos[i].in_use = 1;
      g_bos[i].gen = g_bo_gen++;
      g_bos[i].refs = 1;
      g_bos[i].domain = NV_NOUVEAU_GEM_DOMAIN_VRAM;
      g_bos[i].map_handle = (uint64_t)i << NV_DRM_MAP_HANDLE_BO_SHIFT;
      if (!bo_sf) {
        g_bos[i].size = SZ_SF;
        g_bos[i].vram_phys = pa_sf;
        bo_sf = i;
      } else {
        g_bos[i].size = SZ_4G;
        g_bos[i].vram_phys = pa_4g;
        bo_4g = i;
      }
    }
  }
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (!bo_sf || !bo_4g) {
    if (!bo_sf) nv_vram_free(pa_sf, SZ_SF);
    if (!bo_4g) nv_vram_free(pa_4g, SZ_4G);
    rc = -6;
    goto out;
  }

  /* Bind both full BOs via vm_bind_map_bo_chunked (2 MiB GPU PTEs). */
  if (vm_bind_map_bo_chunked(c, VA_SF, 0ULL, SZ_SF, &g_bos[bo_sf], 0U) != 0 ||
      vm_bind_map_bo_chunked(c, VA_4G, 0ULL, SZ_4G, &g_bos[bo_4g], 0U) != 0) {
    rc = -7;
    goto out;
  }

  /* Probe start, mid, and end offsets of both BOs via nv_mmu_lookup_pte. */
  const uint64_t sf_offs[3] = { 0ULL, 0x80000000ULL, SZ_SF - NV_PAGE_2M };
  const uint64_t g4_offs[3] = { 0ULL, 0x80000000ULL, SZ_4G - NV_PAGE_2M };
  for (int k = 0; k < 3; k++) {
    uint64_t lpte = 0, lpa = 0;
    uint32_t lpg = 0;
    int lsys = -1;
    if (nv_mmu_lookup_pte(&c->vmm, VA_SF + sf_offs[k], &lpte, &lpa, &lpg,
                          &lsys) != 0 ||
        lpg != (uint32_t)NV_PAGE_2M || lpa != pa_sf + sf_offs[k] || lsys != 0) {
      rc = -8;
      goto out;
    }
    if (nv_mmu_lookup_pte(&c->vmm, VA_4G + g4_offs[k], &lpte, &lpa, &lpg,
                          &lsys) != 0 ||
        lpg != (uint32_t)NV_PAGE_2M || lpa != pa_4g + g4_offs[k] || lsys != 0) {
      rc = -9;
      goto out;
    }
  }

  /* Sub-bind 2 MiB slice crossing 2 GiB at a non-2M, 64K-aligned GPU VA. */
  if (vm_bind_map_bo_chunked(c, VA_SUB64K, SUB_OFF, NV_PAGE_2M, &g_bos[bo_4g],
                             0U) != 0) {
    rc = -10;
    goto out;
  }
  {
    uint64_t lpte = 0, lpa = 0;
    uint32_t lpg = 0;
    int lsys = -1;
    if (nv_mmu_lookup_pte(&c->vmm, VA_SUB64K + NV_PAGE_64K, &lpte, &lpa, &lpg,
                          &lsys) != 0 ||
        lpg != (uint32_t)NV_PAGE_64K ||
        lpa != pa_4g + SUB_OFF + NV_PAGE_64K || lsys != 0) {
      rc = -11;
      goto out;
    }
  }

  /* Unmap all ranges and verify lookups return -ENOENT. */
  if (nv_mmu_unmap_range(&c->vmm, VA_SF, SZ_SF) != 0 ||
      nv_mmu_unmap_range(&c->vmm, VA_4G, SZ_4G) != 0 ||
      nv_mmu_unmap_range(&c->vmm, VA_SUB64K, NV_PAGE_2M) != 0) {
    rc = -12;
    goto out;
  }
  {
    uint64_t lpte = 0, lpa = 0;
    uint32_t lpg = 0;
    int lsys = -1;
    if (nv_mmu_lookup_pte(&c->vmm, VA_SF + SZ_SF - NV_PAGE_2M, &lpte, &lpa,
                          &lpg, &lsys) != -ENOENT ||
        nv_mmu_lookup_pte(&c->vmm, VA_4G + SZ_4G - NV_PAGE_2M, &lpte, &lpa,
                          &lpg, &lsys) != -ENOENT) {
      rc = -13;
      goto out;
    }
  }

out:
  if (bo_sf) bo_put_unlocked(bo_sf);
  if (bo_4g) bo_put_unlocked(bo_4g);
  if (c) {
    nv_mmu_destroy_vmm(&c->vmm);
    fl = spinlock_acquire_irqsave(&g_drm_lock);
    drm_zero(c, sizeof(*c));
    spinlock_release_irqrestore(&g_drm_lock, fl);
  }
  if (vram_inited) {
    if (rc == 0 && nv_vram_used_bytes() != 0)
      rc = -14;
    nv_vram_reset();
  }
  if (rc == 0 && frame_free_count() != f_before)
    return -15;
  return rc;
}

/*
 * Verify 128-client DRM pool capacity (4x Steam/Proton headroom) with lazy
 * 4 KiB GEM handle page allocation, cross-page install/lookup (>2048 handles),
 * hole reuse in allocated pages before expanding, and zero-leak teardown.
 */
int nv_drm_test_client_pool(void) {
  (void)process_reap_parked_now();
  int f_before = frame_free_count();
  int rc = 0;
  struct nv_drm_client *opened[NV_DRM_CLIENT_MAX];
  uint32_t opened_cnt = 0;
  uint32_t bo_idx = 0;

  /* 1. Claim every client slot (128 > legacy 32 ceiling) with 0 GEM frames. */
  uint64_t fl = spinlock_acquire_irqsave(&g_drm_lock);
  for (uint32_t i = 0; i < NV_DRM_CLIENT_MAX; i++) {
    if (!g_clients[i].in_use) {
      drm_zero(&g_clients[i], sizeof(g_clients[i]));
      spinlock_init(&g_clients[i].vmm_init_lock);
      g_clients[i].in_use = 1;
      g_clients[i].kind = NV_DRM_FD_RENDER;
      opened[opened_cnt++] = &g_clients[i];
    }
  }
  int any_free = 0;
  for (uint32_t i = 0; i < NV_DRM_CLIENT_MAX; i++) {
    if (!g_clients[i].in_use) {
      any_free = 1;
      break;
    }
  }
  spinlock_release_irqrestore(&g_drm_lock, fl);

  if (opened_cnt < 64u || any_free != 0 || frame_free_count() != f_before) {
    rc = -1;
    goto out;
  }

  /* 2. Allocate one 4 KiB GART BO and install NV_DRM_GEM_PER_PAGE + 1 handles
   *    on client 0 to exercise lazy page 0 -> page 1 growth and lookup. */
  struct nv_gart_bo gart;
  drm_zero(&gart, sizeof(gart));
  if (nv_gart_alloc(NV_PAGE_4K, 0, &gart) != 0) {
    rc = -2;
    goto out;
  }
  fl = spinlock_acquire_irqsave(&g_drm_lock);
  for (uint32_t i = 1; i < NV_DRM_BO_POOL_MAX; i++) {
    if (!g_bos[i].in_use) {
      drm_zero(&g_bos[i], sizeof(g_bos[i]));
      g_bos[i].in_use = 1;
      g_bos[i].gen = g_bo_gen++;
      g_bos[i].refs = 1;
      g_bos[i].domain = NV_NOUVEAU_GEM_DOMAIN_GART;
      g_bos[i].size = NV_PAGE_4K;
      g_bos[i].map_handle = (uint64_t)i << NV_DRM_MAP_HANDLE_BO_SHIFT;
      g_bos[i].gart = gart;
      bo_idx = i;
      break;
    }
  }
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (!bo_idx) {
    nv_gart_free(&gart);
    rc = -3;
    goto out;
  }

  struct nv_drm_client *c0 = opened[0];
  uint32_t h_first = 0, h_cross = 0;
  for (uint32_t k = 0; k <= NV_DRM_GEM_PER_PAGE; k++) {
    uint32_t h = 0;
    if (client_install_bo(c0, bo_idx, &h) != 0 || h == 0) {
      rc = -4;
      goto out;
    }
    if (k == 0) h_first = h;
    if (k == NV_DRM_GEM_PER_PAGE) h_cross = h;
  }
  bo_put_unlocked(bo_idx); /* handles now own every ref */
  bo_idx = 0;

  if (h_first != 1u || h_cross != NV_DRM_GEM_PER_PAGE + 1u ||
      !c0->gem_pages[0] || !c0->gem_pages[1] || c0->gem_pages[2]) {
    rc = -5;
    goto out;
  }
  uint32_t lu0 = client_lookup_bo(c0, h_first);
  uint32_t lu1 = client_lookup_bo(c0, h_cross);
  if (!lu0 || lu0 != lu1) {
    if (lu0) bo_put_unlocked(lu0);
    if (lu1) bo_put_unlocked(lu1);
    rc = -6;
    goto out;
  }

  /* 3. Free one handle in page 0 and install again: must reuse an allocated
   *    page (no page 2 allocation) and preserve exact BO refcounting. */
  fl = spinlock_acquire_irqsave(&g_drm_lock);
  uint16_t *p0 = client_gem_page_ptr_locked(c0, 0u);
  uint32_t drop_bo = p0 ? p0[0] : 0u;
  if (p0) p0[0] = 0u;
  spinlock_release_irqrestore(&g_drm_lock, fl);
  if (drop_bo) bo_put_unlocked(drop_bo);

  uint32_t h_reuse = 0;
  int f_before_reuse = frame_free_count();
  if (client_install_bo(c0, lu0, &h_reuse) != 0 || h_reuse == 0 ||
      c0->gem_pages[2] != 0ULL || frame_free_count() != f_before_reuse) {
    bo_put_unlocked(lu0);
    bo_put_unlocked(lu1);
    rc = -7;
    goto out;
  }
  bo_put_unlocked(lu0);
  bo_put_unlocked(lu1);

out:
  if (bo_idx)
    bo_put_unlocked(bo_idx);
  for (uint32_t i = 0; i < opened_cnt; i++)
    nv_drm_release_priv(NV_DRM_FD_RENDER, opened[i]);
  if (rc == 0 && frame_free_count() != f_before)
    return -8;
  return rc;
}

/*
 * Verify lock-free VM_BIND fault-history ring buffer wraparound + overlap
 * matching, pointer-safe VMM-to-client ID lookup, and starvation-free
 * NV_DRM_PARKED restart latching in nv_sync_wait_sems_parked().
 */
int nv_drm_test_vmb_hist_and_drain(void) {
  extern int process_kill(int pid);
  (void)process_reap_parked_now();
  if (nv_sync_init() != 0)
    return -1;
  int f_before = frame_free_count();

  /* 1. Verify pointer-identity VMM lookup without dereferencing foreign VMMs. */
  struct nv_vmm foreign_vmm;
  drm_zero(&foreign_vmm, sizeof(foreign_vmm));
  if (drm_vmm_to_client_id(&g_clients[0].vmm) != 1U ||
      drm_vmm_to_client_id(&g_clients[NV_DRM_CLIENT_MAX - 1U].vmm) !=
          (uint16_t)NV_DRM_CLIENT_MAX ||
      drm_vmm_to_client_id(&foreign_vmm) != 0U)
    return -2;

  /* 2. Record NV_DRM_VMB_HIST_SIZE + 17 entries to exercise full ring wrap. */
  static constexpr uint32_t WRAP_OVER = 17U;
  static constexpr uint64_t VA_BASE   = 0x3E12400000ULL;
  uint64_t seq_before = __atomic_load_n(&g_vmb_hist_seq, __ATOMIC_ACQUIRE);
  struct nv_drm_nouveau_vm_bind vb;
  drm_zero(&vb, sizeof(vb));
  struct nv_drm_nouveau_vm_bind_op op;
  drm_zero(&op, sizeof(op));
  for (uint32_t i = 0; i < NV_DRM_VMB_HIST_SIZE + WRAP_OVER; i++) {
    op.op = (i & 1U) ? NV_DRM_NOUVEAU_VM_BIND_OP_UNMAP
                     : NV_DRM_NOUVEAU_VM_BIND_OP_MAP;
    op.addr = VA_BASE + (uint64_t)i * NV_PAGE_2M;
    op.range = NV_PAGE_2M;
    op.handle = i;
    vmb_hist_record(1U, &vb, &op, (i == NV_DRM_VMB_HIST_SIZE) ? -ENOENT : 0);
  }
  uint64_t seq_after = __atomic_load_n(&g_vmb_hist_seq, __ATOMIC_ACQUIRE);
  if (seq_after != seq_before + NV_DRM_VMB_HIST_SIZE + WRAP_OVER)
    return -3;

  /* Verify newest slot matches last record and overwritten slot has new seq. */
  const struct nv_vmb_hist_entry *newest =
      &g_vmb_hist[(seq_after - 1ULL) & NV_DRM_VMB_HIST_MASK];
  uint32_t last_i = NV_DRM_VMB_HIST_SIZE + WRAP_OVER - 1U;
  if (newest->seq != seq_after ||
      newest->addr != VA_BASE + (uint64_t)last_i * NV_PAGE_2M ||
      newest->range != NV_PAGE_2M || newest->handle != last_i ||
      newest->client_idx != 1U)
    return -4;
  uint64_t err_seq = seq_before + NV_DRM_VMB_HIST_SIZE + 1ULL;
  const struct nv_vmb_hist_entry *err_e =
      &g_vmb_hist[(err_seq - 1ULL) & NV_DRM_VMB_HIST_MASK];
  if (err_e->seq != err_seq || err_e->rc != -ENOENT)
    return -5;

  /* Verify +-2 MiB overlap matching predicate. */
  uint64_t probe = newest->addr;
  if (!vmb_hist_overlaps(newest, probe - NV_PAGE_2M, probe + NV_PAGE_2M) ||
      !vmb_hist_overlaps(newest, probe + NV_PAGE_4K, probe + NV_PAGE_2M) ||
      vmb_hist_overlaps(newest, probe - 2ULL * NV_PAGE_2M, probe) ||
      vmb_hist_overlaps(newest, probe + NV_PAGE_2M, probe + 2ULL * NV_PAGE_2M))
    return -6;

  /* 3. Verify starvation-free NV_DRM_PARKED restart latching in
   *    nv_sync_wait_sems_parked() using an inert non-runnable PCB. */
  int test_pid = process_create();
  if (test_pid < 0)
    return -7;
  struct process *tp = process_get_pcb(test_pid);
  uint64_t pfl = spinlock_acquire_irqsave(&proc_lock);
  int saved_state = tp->state;
  tp->state = PROC_STATE_EXITED; /* prevent scheduler/timer-wheel activation */
  spinlock_release_irqrestore(&proc_lock, pfl);

  int rc = 0;
  uint64_t sva = 0, t_init = 0;
  uint32_t sl = 0;
  if (nv_sync_alloc_sem_seq(&sva, &sl, &t_init) != 0) {
    rc = -8;
    goto out;
  }
  uint64_t t_snap = t_init + 3ULL;
  uint64_t t_newer = t_init + 9ULL;
  uint32_t waiters_before = nv_sync_waiter_live_count();
  /* Park without MSI and exit via timeout: must remove pid from g_waiters[]. */
  if (nv_sync_wait_sems_parked(tp, &sl, &t_snap, 1U, 500000ULL) != NV_DRM_PARKED ||
      nv_sync_waiter_live_count() != waiters_before + 1U) {
    rc = -9;
    goto out_sem;
  }
  if (nv_sync_wait_sems_parked(tp, &sl, &t_snap, 1U, 0ULL) != -ETIME ||
      nv_sync_waiter_live_count() != waiters_before) {
    rc = -13;
    goto out_sem;
  }
  /* First entry parks and latches t_snap. */
  if (nv_sync_wait_sems_parked(tp, &sl, &t_snap, 1U, 500000ULL) != NV_DRM_PARKED ||
      nv_sync_waiter_live_count() != waiters_before + 1U) {
    rc = -14;
    goto out_sem;
  }
  /* GPU finishes t_snap while concurrent submitter pushes channel to t_newer. */
  nv_sync_write_sem(sl, t_snap);
  /* Restart MUST honor latched t_snap (return 0) and clear drain + waiter state. */
  if (nv_sync_wait_sems_parked(tp, &sl, &t_newer, 1U, 500000ULL) != 0 ||
      nv_sync_waiter_live_count() != waiters_before) {
    rc = -10;
    goto out_sem;
  }
  /* A fresh non-blocking call with t_newer must now see -ETIME (state cleared). */
  if (nv_sync_wait_sems_parked(tp, &sl, &t_newer, 1U, 0ULL) != -ETIME ||
      nv_sync_waiter_live_count() != waiters_before) {
    rc = -11;
    goto out_sem;
  }

out_sem:
  nv_sync_free_sem_slot_seq(sl, t_newer);
out:
  pfl = spinlock_acquire_irqsave(&proc_lock);
  tp->state = saved_state;
  spinlock_release_irqrestore(&proc_lock, pfl);
  process_kill(test_pid);
  (void)process_reap_parked_now();
  if (rc == 0 && frame_free_count() != f_before)
    return -12;
  return rc;
}
#endif

#endif /* __x86_64__ */
