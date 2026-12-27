#ifndef NV_CORE_H
#define NV_CORE_H

/*
 * nv_core.h - Internal interfaces for the core NVIDIA GPU memory, execution,
 * synchronization, and DRM subsystems (Ada AD102 & Blackwell GB202):
 *   - nv_vram.c : Multi-region VRAM buddy allocator (24/32/48 GiB) + GART BOs
 *   - nv_mmu.c  : GPU MMU (VER2 5-level 49b Ada + VER3 6-level 57b Blackwell)
 *   - nv_bar.c  : BAR2 kernel mapping & BAR1 WC user mapping
 *   - nv_chan.c : GSP-backed FIFO channels (0xC56F/0xCA6F) & CE/GR/Compute
 *   - nv_sync.c : 64-bit HW semaphore fences, MSI wakeup, DRM syncobjs
 *   - nv_drm.c  : /dev/dri/renderD128 (+ card0) & HOBBYOS_PRESENT scanout
 */

#include <stdint.h>
#include "nv_priv.h"
#ifndef NV_HOST_TEST
#include "lock.h"
#endif

struct process;

/* ---- Memory targets & GPU MMU page sizes --------------------------------- */
static constexpr int NV_MEM_TARGET_VRAM          = 1;
static constexpr int NV_MEM_TARGET_SYSMEM        = 2;
static constexpr int NV_MEM_TARGET_SYSMEM_CACHED = 3;

static constexpr uint64_t NV_PAGE_4K  = 0x1000ULL;
static constexpr uint64_t NV_PAGE_64K = 0x10000ULL;
static constexpr uint64_t NV_PAGE_2M  = 0x200000ULL;

/* Small GART BOs (<= 64 KiB) store page physical addresses inline to avoid a dir page. */
static constexpr uint32_t NV_GART_INLINE_PAGES = 16U;

/* ---- VRAM Buddy Allocator & GART Sysmem (nv_vram.c) ---------------------- */
struct nv_gart_bo {
  uint64_t size;
  uint64_t npages;
  int      contig;
  uint64_t contig_phys;    /* valid when contig != 0 */
  uint64_t dir_phys;       /* 2-level (<= 1 GiB) or 3-level (> 1 GiB) dir if !contig */
  uint64_t inline_pages[NV_GART_INLINE_PAGES];
};

int      nv_vram_init(uint64_t usable_base, uint64_t usable_size);
int      nv_vram_init_regions(const struct nv_fb_region *regs, uint32_t count);
void     nv_vram_reset(void);
int      nv_vram_alloc(uint64_t size, uint64_t align, uint64_t *phys_out);
void     nv_vram_free(uint64_t phys, uint64_t size);
uint64_t nv_vram_total_bytes(void);
uint64_t nv_vram_free_bytes(void);
uint64_t nv_vram_used_bytes(void);

int      nv_gart_alloc(uint64_t size, int contig, struct nv_gart_bo *bo);
void     nv_gart_free(struct nv_gart_bo *bo);
uint64_t nv_gart_page_phys(const struct nv_gart_bo *bo, uint64_t page_idx);
uint64_t nv_gart_total_bytes(void);
uint64_t nv_gart_used_bytes(void);

/* ---- GPU MMU: VER2 (5-level 49b Ada) & VER3 (6-level 57b Blackwell) ------ */
static constexpr int NV_MMU_VER2 = (int)NV_MMU_VER_2; /* Turing/Ampere/Ada: 5-level 49-bit VA */
static constexpr int NV_MMU_VER3 = (int)NV_MMU_VER_3; /* Hopper/Blackwell:  6-level 57-bit VA */

/*
 * MMU VER2 (Turing/Ampere/Ada) 64-bit PTE/PDE flag bits (matches Linux
 * vmmgp100/vmmtu102). Physical addresses are stored shifted right by 4 bits.
 * VRAM PTEs leave VOL=0 so textures/RTs cache in L2; coherent sysmem PTEs set
 * SYS_COH | VOL so PCIe reads/writes stay coherent with host RAM.
 */
static constexpr uint64_t NV_MMU_PTE_VALID   = (1ULL << 0);
static constexpr uint64_t NV_MMU_PTE_VRAM    = (0ULL << 1);
static constexpr uint64_t NV_MMU_PTE_SYS_COH = (2ULL << 1);
static constexpr uint64_t NV_MMU_PTE_VOL     = (1ULL << 3);
static constexpr uint64_t NV_MMU_PTE_PRIV    = (1ULL << 5);
static constexpr uint64_t NV_MMU_PTE_RO      = (1ULL << 6);
static constexpr uint64_t NV_MMU_PTE_NO_ATOM = (1ULL << 7);

static constexpr uint64_t NV_MMU_PDE_VRAM    = (1ULL << 1);
static constexpr uint64_t NV_MMU_PDE_SYS_COH = ((2ULL << 1) | (1ULL << 3));

/*
 * MMU VER3 (Hopper/Blackwell) 64-bit PDE/PTE flag bits (matches Linux
 * drivers/gpu/drm/nouveau/include/nvhw/ref/gh100/dev_mmu.h & vmmgh100.c).
 * Unlike VER2, physical addresses are stored UNSHIFTED in bits [51:12]
 * (or [51:8] for 256-byte aligned LPT tables in PD0 word 0), PCF encodes
 * caching/RO/PRIV/atomic/sparse attributes, and 4-bit KIND moves to [11:8].
 */
static constexpr uint32_t NV_MMU_VER3_PDE_PCF_SHIFT    = 3U;
static constexpr uint64_t NV_MMU_VER3_PDE_PCF_VRAM     = (2ULL << NV_MMU_VER3_PDE_PCF_SHIFT); /* VALID_CACHED_ATS_NOT_ALLOWED */
static constexpr uint64_t NV_MMU_VER3_PDE_PCF_SYS_COH  = (1ULL << NV_MMU_VER3_PDE_PCF_SHIFT); /* VALID_UNCACHED_ATS_ALLOWED */
static constexpr uint64_t NV_MMU_VER3_PDE_PCF_SPARSE   = (1ULL << NV_MMU_VER3_PDE_PCF_SHIFT); /* SPARSE_ATS_ALLOWED (VALID=0, APER=0) */
static constexpr uint64_t NV_MMU_VER3_PDE_VRAM         = NV_MMU_PDE_VRAM | NV_MMU_VER3_PDE_PCF_VRAM;
static constexpr uint64_t NV_MMU_VER3_PDE_SYS_COH      = (2ULL << 1) | NV_MMU_VER3_PDE_PCF_SYS_COH;

static constexpr uint32_t NV_MMU_VER3_PTE_PCF_SHIFT    = 3U;
static constexpr uint64_t NV_MMU_VER3_PTE_PCF_SPARSE   = (1ULL << NV_MMU_VER3_PTE_PCF_SHIFT); /* VALID=0 sparse PTE */
static constexpr uint64_t NV_MMU_VER3_PTE_PCF_ACD      = 0x10ULL; /* Access Counter Disabled (0x10..0x17) */
static constexpr uint64_t NV_MMU_VER3_PTE_PCF_RO       = 0x04ULL;
static constexpr uint64_t NV_MMU_VER3_PTE_PCF_PRIV     = 0x02ULL;
static constexpr uint64_t NV_MMU_VER3_PTE_PCF_UNCACHED = 0x01ULL;
static constexpr uint32_t NV_MMU_VER3_PTE_KIND_SHIFT   = 8U;
static constexpr uint64_t NV_MMU_VER3_PTE_KIND_MASK    = 0xFULL;
static constexpr uint64_t NV_MMU_VER3_ADDR_MASK        = 0x000FFFFFFFFFF000ULL; /* [51:12] unshifted */
static constexpr uint64_t NV_MMU_VER3_ADDR_BIG_MASK    = 0x000FFFFFFFFFFF00ULL; /* [51:8] unshifted (LPT) */

struct nv_vmm_pt_ops {
  /* Read/write 4K table pages (VRAM via BAR2/PRAMIN or sysmem via DMAP). */
  uint64_t (*alloc_pt)(void *ctx, int *is_sysmem);
  void     (*free_pt)(void *ctx, uint64_t phys, int is_sysmem);
  void     (*write64)(void *ctx, uint64_t pt_phys, int is_sysmem, uint32_t off, uint64_t val);
  /* Optional batched contiguous 64-bit writes within a single 4K table page. */
  void     (*write64_batch)(void *ctx, uint64_t pt_phys, int is_sysmem, uint32_t off,
                            const uint64_t *vals, uint32_t count);
  uint64_t (*read64)(void *ctx, uint64_t pt_phys, int is_sysmem, uint32_t off);
  void     (*zero_pt)(void *ctx, uint64_t pt_phys, int is_sysmem);
  void     (*flush_tlb)(void *ctx, uint64_t pdb_phys, int is_sysmem, int is_bar);
};

static constexpr uint32_t NV_VMM_PD4_SLOTS = 2U; /* VER3 root PD4 has 2 entries (VA[56]) */

struct nv_vmm {
  int      used;
  int      is_bar;
  int      sysmem_pts;     /* 1 = child page tables live in coherent sysmem */
  int      mmu_ver;        /* NV_MMU_VER2 (5-level 49b) or NV_MMU_VER3 (6-level 57b) */
  uint64_t pdb_phys;       /* PD3 (VER2) or PD4 (VER3) root physical address */
  int      pdb_sysmem;
  uint64_t pd4_cache[NV_VMM_PD4_SLOTS]; /* Cached VER3 VRAM PD4 entries to avoid PRAMIN walks */
  uint8_t  pd4_cache_en;
  uint32_t has_l2_sysmem;  /* Non-zero once any NV_MEM_TARGET_SYSMEM_CACHED page is mapped */
  uint32_t rm_vaspace_handle;
  uint32_t rm_client;
  uint32_t rm_device;
  uint32_t rm_subdevice;
  uint64_t kernel_managed_addr;
  uint64_t kernel_managed_size;
  uint64_t gr_va_next;
  struct nv_vmm_pt_ops ops;
  void    *ops_ctx;
  /* Opaque root node index in nv_mmu's internal table pool */
  int32_t  root_node;
  /* Lazy CPU-RAM sparse VA region set (256 sorted disjoint ranges per 4K leaf). */
  uint64_t sparse_dir_phys;
  uint32_t sparse_cnt;
  uint32_t sparse_pages;
#ifndef NV_HOST_TEST
  spinlock_t lock;
#endif
};

int  nv_mmu_create_vmm(struct nv_vmm *vmm, int is_bar, int sysmem_pts,
                       const struct nv_vmm_pt_ops *ops, void *ops_ctx);
int  nv_mmu_create_vmm_with_pdb(struct nv_vmm *vmm, uint64_t external_pdb_phys,
                                int pdb_sysmem, int is_bar, int sysmem_pts,
                                const struct nv_vmm_pt_ops *ops, void *ops_ctx);
int  nv_mmu_create_vmm_ver(struct nv_vmm *vmm, uint64_t external_pdb_phys,
                           int pdb_sysmem, int is_bar, int sysmem_pts,
                           int mmu_ver, const struct nv_vmm_pt_ops *ops,
                           void *ops_ctx);
void nv_mmu_destroy_vmm(struct nv_vmm *vmm);
int  nv_mmu_map_range(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t size,
                      uint32_t page_size, int target, uint64_t phys_contig,
                      const struct nv_gart_bo *gart_bo, uint64_t bo_offset,
                      uint8_t kind, int ro, int priv);
int  nv_mmu_map_sparse(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t size);
int  nv_mmu_unmap_range(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t size);
int  nv_mmu_sparse_region_map(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t size);
int  nv_mmu_sparse_region_unmap(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t size);
int  nv_mmu_unmap_preserve_sparse(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t size);
void nv_mmu_flush_tlb(struct nv_vmm *vmm);
int  nv_mmu_lookup_pte(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t *pte_out,
                       uint64_t *phys_out, uint32_t *page_size_out, int *is_sysmem_out);
int  nv_mmu_inspect_va(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t *pte_out,
                       uint64_t *phys_out, uint32_t *page_size_out,
                       int *is_sysmem_out, int *is_sparse_out);
uint32_t nv_mmu_query_sparse_near(struct nv_vmm *vmm, uint64_t fault_va,
                                  uint64_t *starts_out, uint64_t *ends_out,
                                  uint32_t max_out, uint32_t *total_out);
uint64_t nv_mmu_encode_pde(uint64_t pt_phys, int is_sysmem);
uint64_t nv_mmu_encode_pte(uint64_t phys, int target, uint8_t kind, int ro, int priv);
uint64_t nv_mmu_encode_pde_ver(int mmu_ver, uint64_t pt_phys, int is_sysmem);
uint64_t nv_mmu_encode_pte_ver(int mmu_ver, uint64_t phys, int target,
                               uint8_t kind, int ro, int priv);
void nv_mmu_hw_flush_pdb(uint64_t pdb_phys, int is_sysmem, int is_bar);

/*
 * Sanitize Turing/Ampere/Ada/Blackwell PTE kind (matches Linux tu102_mmu_kind).
 * VRAM permits compressed kinds 0x08..0x0E (GSP-RM zero-comptagline compression
 * on AD102); sysmem GART BOs cannot use compressed kinds and must map through
 * tu102_mmu_kind to their uncompressed equivalents. Invalid kind 0x07 or >= 16
 * falls back to 0 (pitch/linear).
 */
static inline uint8_t nv_mmu_sanitize_kind(uint8_t kind, int is_vram) {
  static constexpr uint8_t k_tu102_kind_count = 16U;
  static constexpr uint8_t k_tu102_uncompressed[k_tu102_kind_count] = {
    0x00U, 0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0x06U, 0x07U,
    0x06U, 0x06U, 0x02U, 0x01U, 0x03U, 0x04U, 0x05U, 0x07U,
  };
  static constexpr uint8_t k_tu102_invalid = 0x07U;
  if (kind >= k_tu102_kind_count)
    return 0U;
  uint8_t uncomp = k_tu102_uncompressed[kind];
  if (uncomp == k_tu102_invalid)
    return 0U;
  return is_vram ? kind : uncomp;
}

/* ---- BAR1/BAR2 Mapping Manager (nv_bar.c) -------------------------------- */
int            nv_bar_init(void);
volatile void *nv_bar2_map(uint64_t vram_phys, uint64_t size, uint64_t *bar2_off_out);
void           nv_bar2_unmap(uint64_t bar2_off, uint64_t size);
void           nv_bar2_flush(void);
void           nv_bar2_dump_debug(uint64_t gpu_va);

int  nv_bar1_alloc_map(uint64_t vram_phys, uint64_t size, uint64_t *bar1_off_out,
                       uint64_t *cpu_phys_out);
void nv_bar1_free_unmap(uint64_t bar1_off, uint64_t size);
uint64_t nv_bar1_managed_bytes(void);
int  nv_bar1_user_map(struct process *grp, uint64_t cpu_phys, uint64_t size,
                      int cache_mode, uint64_t hint_va, uint32_t map_flags,
                      uint64_t *va_out);

/* ---- FIFO Channels & Engines (nv_chan.c) --------------------------------- */
/* Fixed NVIDIA hardware subchannel assignments shared with Mesa NVK. */
static constexpr uint32_t NV_SUBCH_HOST = 0U;
static constexpr uint32_t NV_SUBCH_3D   = 0U;
static constexpr uint32_t NV_SUBCH_COMP = 1U;
static constexpr uint32_t NV_SUBCH_2D   = 3U;
static constexpr uint32_t NV_SUBCH_CE   = 4U;

static constexpr uint32_t NV_CHAN_MAX          = 64U;
static constexpr uint32_t NV_CHAN_GPFIFO_NUM   = 1024U; /* 1024 x 8B = 8 KiB ring */
static constexpr uint32_t NV_CHAN_MAX_HW_WAITS = 16U;   /* Max batched HW SEM_ACQ waits per submit */
static constexpr uint64_t NV_CHAN_RESERVE_VA   = 0x0000000020000000ULL;
static constexpr uint64_t NV_CHAN_VA_STRIDE    = 0x10000ULL; /* 64 KiB per channel */
static constexpr uint64_t NV_CHAN_RESERVE_BYTES =
    (uint64_t)NV_CHAN_MAX * NV_CHAN_VA_STRIDE; /* 4 MiB total */

struct nv_channel {
  int      used;
  uint32_t chid;
  uint32_t hw_chid;
  uint32_t rm_client;
  uint32_t rm_device;
  uint32_t rm_subdevice;
  uint32_t rm_vaspace;
  uint32_t rm_tsg;
  uint32_t rm_chan;
  uint32_t rm_obj_ce;
  uint32_t rm_obj_gr;
  uint32_t rm_obj_comp;
  uint32_t doorbell_token;
  uint32_t engine_type;

  struct nv_vmm *vmm;

  /* Instance memory + RAMFC (VRAM or sysmem) */
  uint64_t inst_phys;
  uint64_t inst_size;
  int      inst_sysmem;

  /* Coherent sysmem USERD, GPFIFO, and kernel helper pushbuf */
  uint64_t userd_phys;
  uint64_t gpfifo_phys;
  uint64_t gpfifo_gpu_va;
  uint64_t kpush_phys;
  uint64_t kpush_gpu_va;
  uint64_t mthdbuf_phys;

  uint32_t gpfifo_put;
  uint32_t kpush_cur;
  uint64_t next_seqno;
  uint64_t done_seqno;
  uint64_t last_pb_va;
  uint32_t last_pb_bytes;
};

/* Hardware ZCULL geometry returned by GSP-RM (NV2080_CTRL_CMD_GR_GET_ZCULL_INFO + KGR). */
struct nv_zcull_info {
  uint32_t width_align_pixels;
  uint32_t height_align_pixels;
  uint32_t pixel_squares_by_aliquots;
  uint32_t aliquot_total;
  uint32_t zcull_region_byte_multiplier;
  uint32_t zcull_region_header_size;
  uint32_t zcull_subregion_header_size;
  uint32_t subregion_count;
  uint32_t subregion_width_align_pixels;
  uint32_t subregion_height_align_pixels;
  uint32_t ctxsw_size;
  uint32_t ctxsw_align;
};

/* Lightweight channel submission telemetry (exposed to [NV STAT] / [NV IOCTL]). */
struct nv_chan_stats {
  uint64_t submit_cnt;
  uint64_t gpfifo_waits;
  uint64_t gpfifo_wait_ns;
  uint64_t kick_ns;
};

int  nv_chan_init_subsystem(void);
int  nv_chan_get_zcull_info(struct nv_zcull_info *out);
void nv_chan_get_stats(struct nv_chan_stats *out);
int  nv_chan_get_done_sem(struct nv_channel *ch, uint32_t *slot_out,
                          uint64_t *seq_out);
int  nv_chan_create(struct nv_vmm *vmm, uint32_t engine_hint, struct nv_channel **out);
void nv_chan_destroy(struct nv_channel *ch);
void nv_chan_unbind_vmm(struct nv_vmm *vmm);
int  nv_chan_alloc_engine_obj(struct nv_channel *ch, uint32_t handle, uint32_t oclass);
int  nv_chan_free_engine_obj(struct nv_channel *ch, uint32_t handle);
int  nv_chan_submit(struct nv_channel *ch, const uint64_t *push_vas,
                    const uint32_t *push_lens, uint32_t push_count,
                    uint64_t wait_sem_va, uint64_t wait_sem_val,
                    uint64_t sig_sem_va, uint64_t sig_sem_val,
                    int trigger_msi, uint64_t *seqno_out);
int  nv_chan_submit_multi(struct nv_channel *ch, const uint64_t *push_vas,
                          const uint32_t *push_lens, uint32_t push_count,
                          const uint64_t *wait_sem_vas,
                          const uint64_t *wait_sem_vals, uint32_t wait_count,
                          uint64_t sig_sem_va, uint64_t sig_sem_val,
                          int trigger_msi, uint64_t *seqno_out);
int  nv_chan_selftest_ce(void);
uint32_t nv_chan_nvenc_count(void);
void nv_drm_register_hbrdp(void);
void nv_chan_dump_active_debug(void);
void nv_chan_diag_lookup_fault(uint64_t inst_pa, uint64_t fault_va);
void nv_chan_query_mmu_fault_info(uint32_t target_chid);
void nv_drm_dump_vmb_history(const struct nv_vmm *vmm, uint64_t fault_va);
int  nv_gart_l2_cached_enabled(void);
void nv_gart_l2_cached_set(int enable);

static constexpr uint32_t NV_CHAN_PUSH_NO_PREFETCH = (1U << 31);

/* ---- Hardware Semaphores & Syncobj (nv_sync.c) --------------------------- */
static constexpr uint32_t NV_SYNC_SEM_SLOTS  = 4096U;
static constexpr uint32_t NV_SYNC_DRAIN_MAX  = 16U;
/*
 * Kernel-reserved GPU virtual address for the 64-bit hardware semaphore page
 * table mapping. Placed below 4 GiB so 40-bit channel GP_ENTRY / semaphore
 * addresses never wrap and never collide with NVK's high userspace VA heap.
 */
static constexpr uint64_t NV_SYNC_SEM_GPU_VA = 0x0000000030000000ULL;

int      nv_sync_init(void);
int      nv_sync_map_into_vmm(struct nv_vmm *vmm);
int      nv_sync_alloc_sem_slot(uint64_t *gpu_va_out, uint32_t *slot_out);
int      nv_sync_alloc_sem_seq(uint64_t *gpu_va_out, uint32_t *slot_out,
                               uint64_t *target_out);
void     nv_sync_free_sem_slot(uint32_t slot);
void     nv_sync_free_sem_slot_seq(uint32_t slot, uint64_t last_seq);
uint64_t nv_sync_read_sem(uint32_t slot);
void     nv_sync_write_sem(uint32_t slot, uint64_t val);
void     nv_sync_on_msi_irq(void);
uint64_t nv_sync_irq_count(void);
int      nv_sync_wait_sem_slot(uint32_t slot, uint64_t target, uint64_t timeout_us);
int      nv_sync_wait_sems_parked(struct process *p, const uint32_t *slots,
                                  const uint64_t *targets, uint32_t count,
                                  uint64_t timeout_us);

/* Syncobj / sync_file table per DRM client & global */
struct nv_syncobj_table;
struct nv_syncobj_table *nv_syncobj_table_create(void);
void nv_syncobj_table_destroy(struct nv_syncobj_table *t);
int  nv_sync_attach_fence(struct nv_syncobj_table *t, uint32_t handle,
                          uint64_t point, uint32_t sem_slot, uint64_t sem_target);
int  nv_sync_attach_fences_batch(struct nv_syncobj_table *t,
                                 const uint32_t *handles,
                                 const uint64_t *points, uint32_t count,
                                 uint32_t sem_slot, uint64_t sem_target,
                                 int transfer_ref);
int  nv_sync_get_wait_sem(struct nv_syncobj_table *t, uint32_t handle,
                          uint64_t point, uint64_t *sem_va_out,
                          uint64_t *sem_val_out, int *already_signaled);
int  nv_sync_get_wait_sems_batch(struct nv_syncobj_table *t,
                                 const uint32_t *handles,
                                 const uint64_t *points, uint32_t count,
                                 uint64_t *out_vas, uint64_t *out_vals,
                                 uint32_t max_out, uint32_t *out_cnt,
                                 int *all_hw_out);
int  nv_sync_ioctl_create(struct nv_syncobj_table *t, uint32_t flags, uint32_t *handle);
int  nv_sync_ioctl_destroy(struct nv_syncobj_table *t, uint32_t handle);
int  nv_sync_ioctl_reset(struct nv_syncobj_table *t, const uint32_t *handles, uint32_t count);
int  nv_sync_ioctl_signal(struct nv_syncobj_table *t, const uint32_t *handles,
                          const uint64_t *points, uint32_t count);
int  nv_sync_ioctl_query(struct nv_syncobj_table *t, const uint32_t *handles,
                         uint64_t *points, uint32_t count, uint32_t flags);
int  nv_sync_ioctl_transfer(struct nv_syncobj_table *t, uint32_t src_h, uint64_t src_p,
                            uint32_t dst_h, uint64_t dst_p, uint32_t flags);
int  nv_sync_ioctl_wait(struct process *p, struct nv_syncobj_table *t,
                        const uint32_t *handles, const uint64_t *points,
                        uint32_t count, int64_t timeout_nsec, uint32_t flags,
                        int is_timeline, uint32_t *first_sig_out);
int  nv_sync_ioctl_handle_to_fd(struct process *p, struct nv_syncobj_table *t,
                                uint32_t handle, uint32_t flags, uint64_t point,
                                int *fd_out);
int  nv_sync_ioctl_fd_to_handle(struct process *p, struct nv_syncobj_table *t,
                                int fd, uint32_t flags, uint64_t point,
                                uint32_t *handle_out);
int  nv_sync_create_signaled_syncfile_fd(struct process *p, int *fd_out);
int  nv_sync_is_valid_syncfile_fd(struct process *p, int fd);
void nv_sync_fd_release(int kind, void *priv);
void nv_sync_fd_poll(int kind, void *priv, int *r, int *w, int *e);
const void *nv_sync_poll_key(void);

/* Per-BO DMA-BUF fence-slot sync (protected internally by nv_sync g_obj_lock;
 * callers must hold a BO ref and MUST NOT hold g_drm_lock). */
int      nv_sync_fence_slot_import(struct process *p, int syncfile_fd,
                                   int16_t *fence_slot);
int      nv_sync_fence_slot_export(struct process *p, int16_t *write_slot,
                                   int16_t *read_slot, int include_read,
                                   int *fd_out);
int      nv_sync_fence_slot_is_signaled(int16_t *write_slot, int16_t *read_slot,
                                        int check_read);
int      nv_sync_fence_slot_wait(struct process *p, int16_t *write_slot,
                                 int16_t *read_slot, int wait_read,
                                 uint64_t timeout_us);
void     nv_sync_fence_slot_clear(int16_t *fence_slot);
uint32_t nv_sync_bo_fence_live_count(void);
uint32_t nv_sync_waiter_live_count(void);
#ifdef NV_HOST_TEST
void     nv_sync_host_close_fd(int fd);
void     nv_sync_host_poll_fd(int fd, int *r, int *w, int *e);
#endif

/* ---- HBRDP Fullscreen Present Capture Mode Selection --------------------- */
static constexpr int NV_PRESENT_CAP_NONE     = 0;
static constexpr int NV_PRESENT_CAP_ZC_BO    = 1;
static constexpr int NV_PRESENT_CAP_CE_SLOT  = 2;
static constexpr int NV_PRESENT_CAP_CPU_SLOT = 3;

/*
 * Choose how DRM_IOCTL_HOBBYOS_PRESENT snapshots a Vulkan swapchain BO into
 * HBRDP. Never selects NV_PRESENT_CAP_ZC_BO: Mesa immediately recycles the
 * swapchain image onto acquire_queue upon ioctl return, so exposing the live
 * BO directly races with the game's next GPU blit and causes severe tearing.
 * Always snapshot synchronously into an unpinned triple-buffered ring slot via
 * RTX Copy Engine DMA (Tier 2) with CPU copy fallback (Tier 3).
 */
static inline int nv_present_select_capture_mode(int bo_has_gart,
                                                 int zc_active,
                                                 int prefer_ce,
                                                 int pinned,
                                                 int ce_avail) {
  (void)zc_active;
  (void)prefer_ce;
  (void)pinned;
  if (ce_avail)
    return NV_PRESENT_CAP_CE_SLOT;
  if (bo_has_gart)
    return NV_PRESENT_CAP_CPU_SLOT;
  return NV_PRESENT_CAP_NONE;
}

#endif /* NV_CORE_H */
