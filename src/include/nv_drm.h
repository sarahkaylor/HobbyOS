#ifndef HOBBYOS_NV_DRM_H
#define HOBBYOS_NV_DRM_H

/*
 * nv_drm.h - Linux x86_64 DRM + Nouveau VM_BIND UAPI and HobbyOS fullscreen
 * present ioctl definitions for /dev/dri/renderD128 and /dev/dri/card0.
 *
 * All structs and ioctl encodings match Linux include/uapi/drm/drm.h,
 * include/uapi/drm/nouveau_drm.h, and drivers/gpu/drm/nouveau/include/nvif/
 * binary layouts on x86_64 so unmodified Mesa NVK and Zink binaries speak
 * directly to the HobbyOS kernel driver.
 *
 * Kernel hooks are guarded so ARM64 builds compile cleanly with -ENODEV.
 */

#include <stdint.h>

/* ---- Linux _IOC bitfield layout (DRM ioctl magic type 'd' = 0x64) -------- */
static constexpr uint32_t NV_DRM_IOC_NRSHIFT   = 0u;
static constexpr uint32_t NV_DRM_IOC_TYPESHIFT = 8u;
static constexpr uint32_t NV_DRM_IOC_SIZESHIFT = 16u;
static constexpr uint32_t NV_DRM_IOC_DIRSHIFT  = 30u;

static constexpr uint32_t NV_DRM_IOC_DIR_MASK  = 0x3u;
static constexpr uint32_t NV_DRM_IOC_TYPE_MASK = 0xFFu;
static constexpr uint32_t NV_DRM_IOC_NR_MASK   = 0xFFu;
static constexpr uint32_t NV_DRM_IOC_SIZE_MASK = 0x3FFFu;

static constexpr uint32_t NV_DRM_IOC_NONE  = 0u;
static constexpr uint32_t NV_DRM_IOC_WRITE = 1u;
static constexpr uint32_t NV_DRM_IOC_READ  = 2u;

static constexpr uint32_t NV_DRM_IOCTL_BASE   = (uint32_t)'d';
static constexpr uint32_t NV_DRM_COMMAND_BASE = 0x40u;
static constexpr uint32_t NV_DRM_COMMAND_END  = 0xA0u;

#define NV_DRM_IOC(dir, type, nr, size)                              \
  (((uint32_t)(dir)  << NV_DRM_IOC_DIRSHIFT)  |                      \
   ((uint32_t)(size) << NV_DRM_IOC_SIZESHIFT) |                      \
   ((uint32_t)(type) << NV_DRM_IOC_TYPESHIFT) |                      \
   ((uint32_t)(nr)   << NV_DRM_IOC_NRSHIFT))

#define NV_DRM_IO(nr)      NV_DRM_IOC(NV_DRM_IOC_NONE, NV_DRM_IOCTL_BASE, (nr), 0u)
#define NV_DRM_IOR(nr, t)  NV_DRM_IOC(NV_DRM_IOC_READ, NV_DRM_IOCTL_BASE, (nr), sizeof(t))
#define NV_DRM_IOW(nr, t)  NV_DRM_IOC(NV_DRM_IOC_WRITE, NV_DRM_IOCTL_BASE, (nr), sizeof(t))
#define NV_DRM_IOWR(nr, t) NV_DRM_IOC(NV_DRM_IOC_WRITE | NV_DRM_IOC_READ, NV_DRM_IOCTL_BASE, (nr), sizeof(t))

#define NV_DRM_IOC_DIR(req)  (((uint32_t)(req) >> NV_DRM_IOC_DIRSHIFT) & NV_DRM_IOC_DIR_MASK)
#define NV_DRM_IOC_TYPE(req) (((uint32_t)(req) >> NV_DRM_IOC_TYPESHIFT) & NV_DRM_IOC_TYPE_MASK)
#define NV_DRM_IOC_NR(req)   (((uint32_t)(req) >> NV_DRM_IOC_NRSHIFT) & NV_DRM_IOC_NR_MASK)
#define NV_DRM_IOC_SIZE(req) (((uint32_t)(req) >> NV_DRM_IOC_SIZESHIFT) & NV_DRM_IOC_SIZE_MASK)

/* Core DRM ioctl command numbers (extracted via NV_DRM_IOC_NR(req)) */
static constexpr uint32_t NV_DRM_NR_VERSION                 = 0x00u;
static constexpr uint32_t NV_DRM_NR_GET_UNIQUE              = 0x01u;
static constexpr uint32_t NV_DRM_NR_GET_MAGIC               = 0x02u;
static constexpr uint32_t NV_DRM_NR_GET_STATS               = 0x06u;
static constexpr uint32_t NV_DRM_NR_SET_VERSION             = 0x07u;
static constexpr uint32_t NV_DRM_NR_GEM_CLOSE               = 0x09u;
static constexpr uint32_t NV_DRM_NR_GEM_FLINK               = 0x0au;
static constexpr uint32_t NV_DRM_NR_GEM_OPEN                = 0x0bu;
static constexpr uint32_t NV_DRM_NR_GET_CAP                 = 0x0cu;
static constexpr uint32_t NV_DRM_NR_SET_CLIENT_CAP          = 0x0du;
static constexpr uint32_t NV_DRM_NR_SET_UNIQUE              = 0x10u;
static constexpr uint32_t NV_DRM_NR_AUTH_MAGIC              = 0x11u;
static constexpr uint32_t NV_DRM_NR_SET_MASTER              = 0x1eu;
static constexpr uint32_t NV_DRM_NR_DROP_MASTER             = 0x1fu;
static constexpr uint32_t NV_DRM_NR_PRIME_HANDLE_TO_FD      = 0x2du;
static constexpr uint32_t NV_DRM_NR_PRIME_FD_TO_HANDLE      = 0x2eu;
static constexpr uint32_t NV_DRM_NR_MODE_GETRESOURCES       = 0xa0u;
static constexpr uint32_t NV_DRM_NR_MODE_GETPLANERESOURCES  = 0xb5u;
static constexpr uint32_t NV_DRM_NR_SYNCOBJ_CREATE          = 0xbfu;
static constexpr uint32_t NV_DRM_NR_SYNCOBJ_DESTROY         = 0xc0u;
static constexpr uint32_t NV_DRM_NR_SYNCOBJ_HANDLE_TO_FD    = 0xc1u;
static constexpr uint32_t NV_DRM_NR_SYNCOBJ_FD_TO_HANDLE    = 0xc2u;
static constexpr uint32_t NV_DRM_NR_SYNCOBJ_WAIT            = 0xc3u;
static constexpr uint32_t NV_DRM_NR_SYNCOBJ_RESET           = 0xc4u;
static constexpr uint32_t NV_DRM_NR_SYNCOBJ_SIGNAL          = 0xc5u;
static constexpr uint32_t NV_DRM_NR_SYNCOBJ_TIMELINE_WAIT   = 0xcau;
static constexpr uint32_t NV_DRM_NR_SYNCOBJ_QUERY           = 0xcbu;
static constexpr uint32_t NV_DRM_NR_SYNCOBJ_TRANSFER        = 0xccu;
static constexpr uint32_t NV_DRM_NR_SYNCOBJ_TIMELINE_SIGNAL = 0xcdu;
static constexpr uint32_t NV_DRM_NR_SYNCOBJ_EVENTFD         = 0xcfu;

/* ---- Core DRM capabilities & ABI structs --------------------------------- */
static constexpr uint64_t NV_DRM_CAP_DUMB_BUFFER          = 0x01ULL;
static constexpr uint64_t NV_DRM_CAP_VBLANK_HIGH_CRTC     = 0x02ULL;
static constexpr uint64_t NV_DRM_CAP_PRIME                = 0x05ULL;
static constexpr uint64_t NV_DRM_CAP_TIMESTAMP_MONOTONIC  = 0x06ULL;
static constexpr uint64_t NV_DRM_CAP_ASYNC_PAGE_FLIP      = 0x07ULL;
static constexpr uint64_t NV_DRM_CAP_ADDFB2_MODIFIERS     = 0x10ULL;
static constexpr uint64_t NV_DRM_CAP_CRTC_IN_VBLANK_EVENT = 0x12ULL;
static constexpr uint64_t NV_DRM_CAP_SYNCOBJ              = 0x13ULL;
static constexpr uint64_t NV_DRM_CAP_SYNCOBJ_TIMELINE     = 0x14ULL;

static constexpr uint64_t NV_DRM_PRIME_CAP_IMPORT = 0x01ULL;
static constexpr uint64_t NV_DRM_PRIME_CAP_EXPORT = 0x02ULL;

static constexpr uint32_t NV_DRM_STATS_MAX_ENTRIES   = 15u;
static constexpr uint32_t NV_DRM_CHANNEL_SUBCHAN_MAX = 8u;
static constexpr uint32_t NV_NVIF_CHIP_NAME_LEN      = 16u;
static constexpr uint32_t NV_NVIF_DEVICE_NAME_LEN    = 64u;

struct nv_drm_version {
  int32_t version_major;
  int32_t version_minor;
  int32_t version_patchlevel;
  int32_t _pad0;
  uint64_t name_len;
  uint64_t name;
  uint64_t date_len;
  uint64_t date;
  uint64_t desc_len;
  uint64_t desc;
};

struct nv_drm_unique {
  uint64_t unique_len;
  uint64_t unique;
};

struct nv_drm_auth {
  uint32_t magic;
};

struct nv_drm_stats_entry {
  uint64_t value;
  int32_t type;
  int32_t _pad;
};

struct nv_drm_stats {
  uint64_t count;
  struct nv_drm_stats_entry data[NV_DRM_STATS_MAX_ENTRIES];
};

struct nv_drm_set_version {
  int32_t drm_di_major;
  int32_t drm_di_minor;
  int32_t drm_dd_major;
  int32_t drm_dd_minor;
};

struct nv_drm_mode_card_res {
  uint64_t fb_id_ptr;
  uint64_t crtc_id_ptr;
  uint64_t connector_id_ptr;
  uint64_t encoder_id_ptr;
  uint32_t count_fbs;
  uint32_t count_crtcs;
  uint32_t count_connectors;
  uint32_t count_encoders;
  uint32_t min_width;
  uint32_t max_width;
  uint32_t min_height;
  uint32_t max_height;
};

struct nv_drm_mode_get_plane_res {
  uint64_t plane_id_ptr;
  uint32_t count_planes;
  uint32_t _pad0;
};

struct nv_drm_gem_close {
  uint32_t handle;
  uint32_t pad;
};

struct nv_drm_gem_flink {
  uint32_t handle;
  uint32_t name;
};

struct nv_drm_gem_open {
  uint32_t name;
  uint32_t handle;
  uint64_t size;
};

struct nv_drm_get_cap {
  uint64_t capability;
  uint64_t value;
};

struct nv_drm_set_client_cap {
  uint64_t capability;
  uint64_t value;
};

struct nv_drm_prime_handle {
  uint32_t handle;
  uint32_t flags;
  int32_t fd;
};

/* Linux DRM_CLOEXEC (O_CLOEXEC) & DRM_RDWR (O_RDWR) flags for PRIME_HANDLE_TO_FD */
static constexpr uint32_t NV_DRM_CLOEXEC = 02000000u; /* 0x80000 */
static constexpr uint32_t NV_DRM_RDWR    = 02u;       /* 0x00002 */

/* ---- Linux DMA-BUF UAPI (include/uapi/linux/dma-buf.h, magic 'b' = 0x62) - */
static constexpr uint32_t NV_DMA_BUF_BASE                 = (uint32_t)'b';
static constexpr uint32_t NV_DMA_BUF_NR_SYNC              = 0u;
static constexpr uint32_t NV_DMA_BUF_NR_EXPORT_SYNC_FILE  = 2u;
static constexpr uint32_t NV_DMA_BUF_NR_IMPORT_SYNC_FILE  = 3u;

static constexpr uint64_t NV_DMA_BUF_SYNC_READ             = (1ULL << 0);
static constexpr uint64_t NV_DMA_BUF_SYNC_WRITE            = (2ULL << 0);
static constexpr uint64_t NV_DMA_BUF_SYNC_RW               = NV_DMA_BUF_SYNC_READ | NV_DMA_BUF_SYNC_WRITE;
static constexpr uint64_t NV_DMA_BUF_SYNC_START            = (0ULL << 2);
static constexpr uint64_t NV_DMA_BUF_SYNC_END              = (1ULL << 2);
static constexpr uint64_t NV_DMA_BUF_SYNC_VALID_FLAGS_MASK = NV_DMA_BUF_SYNC_RW | NV_DMA_BUF_SYNC_END;

struct nv_dma_buf_sync {
  uint64_t flags;
};

struct nv_dma_buf_export_sync_file {
  uint32_t flags;
  int32_t fd;
};

struct nv_dma_buf_import_sync_file {
  uint32_t flags;
  int32_t fd;
};

static constexpr uint32_t NV_DMA_BUF_IOCTL_SYNC =
    NV_DRM_IOC(NV_DRM_IOC_WRITE, NV_DMA_BUF_BASE, NV_DMA_BUF_NR_SYNC, sizeof(struct nv_dma_buf_sync));
static constexpr uint32_t NV_DMA_BUF_IOCTL_EXPORT_SYNC_FILE =
    NV_DRM_IOC(NV_DRM_IOC_WRITE | NV_DRM_IOC_READ, NV_DMA_BUF_BASE, NV_DMA_BUF_NR_EXPORT_SYNC_FILE, sizeof(struct nv_dma_buf_export_sync_file));
static constexpr uint32_t NV_DMA_BUF_IOCTL_IMPORT_SYNC_FILE =
    NV_DRM_IOC(NV_DRM_IOC_WRITE, NV_DMA_BUF_BASE, NV_DMA_BUF_NR_IMPORT_SYNC_FILE, sizeof(struct nv_dma_buf_import_sync_file));

_Static_assert(NV_DMA_BUF_IOCTL_SYNC == 0x40086200u, "DMA_BUF_IOCTL_SYNC encoding");
_Static_assert(NV_DMA_BUF_IOCTL_EXPORT_SYNC_FILE == 0xC0086202u, "DMA_BUF_IOCTL_EXPORT_SYNC_FILE encoding");
_Static_assert(NV_DMA_BUF_IOCTL_IMPORT_SYNC_FILE == 0x40086203u, "DMA_BUF_IOCTL_IMPORT_SYNC_FILE encoding");

/* ---- DRM Syncobj UAPI ---------------------------------------------------- */
static constexpr uint32_t NV_DRM_SYNCOBJ_CREATE_SIGNALED               = (1u << 0);
static constexpr uint32_t NV_DRM_SYNCOBJ_FD_TO_HANDLE_IMPORT_SYNC_FILE = (1u << 0);
static constexpr uint32_t NV_DRM_SYNCOBJ_FD_TO_HANDLE_TIMELINE         = (1u << 1);
static constexpr uint32_t NV_DRM_SYNCOBJ_HANDLE_TO_FD_EXPORT_SYNC_FILE = (1u << 0);
static constexpr uint32_t NV_DRM_SYNCOBJ_HANDLE_TO_FD_TIMELINE         = (1u << 1);

static constexpr uint32_t NV_DRM_SYNCOBJ_WAIT_ALL             = (1u << 0);
static constexpr uint32_t NV_DRM_SYNCOBJ_WAIT_FOR_SUBMIT      = (1u << 1);
static constexpr uint32_t NV_DRM_SYNCOBJ_WAIT_AVAILABLE       = (1u << 2);
static constexpr uint32_t NV_DRM_SYNCOBJ_WAIT_DEADLINE        = (1u << 3);
static constexpr uint32_t NV_DRM_SYNCOBJ_QUERY_LAST_SUBMITTED = (1u << 0);

struct nv_drm_syncobj_create {
  uint32_t handle;
  uint32_t flags;
};

struct nv_drm_syncobj_destroy {
  uint32_t handle;
  uint32_t pad;
};

struct nv_drm_syncobj_handle {
  uint32_t handle;
  uint32_t flags;
  int32_t fd;
  uint32_t pad;
  uint64_t point;
};

struct nv_drm_syncobj_transfer {
  uint32_t src_handle;
  uint32_t dst_handle;
  uint64_t src_point;
  uint64_t dst_point;
  uint32_t flags;
  uint32_t pad;
};

struct nv_drm_syncobj_wait {
  uint64_t handles;
  int64_t timeout_nsec;
  uint32_t count_handles;
  uint32_t flags;
  uint32_t first_signaled;
  uint32_t pad;
  uint64_t deadline_nsec;
};

struct nv_drm_syncobj_timeline_wait {
  uint64_t handles;
  uint64_t points;
  int64_t timeout_nsec;
  uint32_t count_handles;
  uint32_t flags;
  uint32_t first_signaled;
  uint32_t pad;
  uint64_t deadline_nsec;
};

struct nv_drm_syncobj_eventfd {
  uint32_t handle;
  uint32_t flags;
  uint64_t point;
  int32_t fd;
  uint32_t pad;
};

struct nv_drm_syncobj_array {
  uint64_t handles;
  uint32_t count_handles;
  uint32_t pad;
};

struct nv_drm_syncobj_timeline_array {
  uint64_t handles;
  uint64_t points;
  uint32_t count_handles;
  uint32_t flags;
};

/* Core DRM ioctl request codes (full direction/size/type/nr encoding) */
static constexpr uint32_t NV_DRM_IOCTL_VERSION =
    NV_DRM_IOWR(NV_DRM_NR_VERSION, struct nv_drm_version);
static constexpr uint32_t NV_DRM_IOCTL_GET_UNIQUE =
    NV_DRM_IOWR(NV_DRM_NR_GET_UNIQUE, struct nv_drm_unique);
static constexpr uint32_t NV_DRM_IOCTL_GET_MAGIC =
    NV_DRM_IOR(NV_DRM_NR_GET_MAGIC, struct nv_drm_auth);
static constexpr uint32_t NV_DRM_IOCTL_GET_STATS =
    NV_DRM_IOR(NV_DRM_NR_GET_STATS, struct nv_drm_stats);
static constexpr uint32_t NV_DRM_IOCTL_SET_VERSION =
    NV_DRM_IOWR(NV_DRM_NR_SET_VERSION, struct nv_drm_set_version);
static constexpr uint32_t NV_DRM_IOCTL_GEM_CLOSE =
    NV_DRM_IOW(NV_DRM_NR_GEM_CLOSE, struct nv_drm_gem_close);
static constexpr uint32_t NV_DRM_IOCTL_GEM_FLINK =
    NV_DRM_IOWR(NV_DRM_NR_GEM_FLINK, struct nv_drm_gem_flink);
static constexpr uint32_t NV_DRM_IOCTL_GEM_OPEN =
    NV_DRM_IOWR(NV_DRM_NR_GEM_OPEN, struct nv_drm_gem_open);
static constexpr uint32_t NV_DRM_IOCTL_GET_CAP =
    NV_DRM_IOWR(NV_DRM_NR_GET_CAP, struct nv_drm_get_cap);
static constexpr uint32_t NV_DRM_IOCTL_SET_CLIENT_CAP =
    NV_DRM_IOW(NV_DRM_NR_SET_CLIENT_CAP, struct nv_drm_set_client_cap);
static constexpr uint32_t NV_DRM_IOCTL_SET_UNIQUE =
    NV_DRM_IOW(NV_DRM_NR_SET_UNIQUE, struct nv_drm_unique);
static constexpr uint32_t NV_DRM_IOCTL_AUTH_MAGIC =
    NV_DRM_IOW(NV_DRM_NR_AUTH_MAGIC, struct nv_drm_auth);
static constexpr uint32_t NV_DRM_IOCTL_SET_MASTER =
    NV_DRM_IO(NV_DRM_NR_SET_MASTER);
static constexpr uint32_t NV_DRM_IOCTL_DROP_MASTER =
    NV_DRM_IO(NV_DRM_NR_DROP_MASTER);
static constexpr uint32_t NV_DRM_IOCTL_PRIME_HANDLE_TO_FD =
    NV_DRM_IOWR(NV_DRM_NR_PRIME_HANDLE_TO_FD, struct nv_drm_prime_handle);
static constexpr uint32_t NV_DRM_IOCTL_PRIME_FD_TO_HANDLE =
    NV_DRM_IOWR(NV_DRM_NR_PRIME_FD_TO_HANDLE, struct nv_drm_prime_handle);
static constexpr uint32_t NV_DRM_IOCTL_SYNCOBJ_CREATE =
    NV_DRM_IOWR(NV_DRM_NR_SYNCOBJ_CREATE, struct nv_drm_syncobj_create);
static constexpr uint32_t NV_DRM_IOCTL_SYNCOBJ_DESTROY =
    NV_DRM_IOWR(NV_DRM_NR_SYNCOBJ_DESTROY, struct nv_drm_syncobj_destroy);
static constexpr uint32_t NV_DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD =
    NV_DRM_IOWR(NV_DRM_NR_SYNCOBJ_HANDLE_TO_FD, struct nv_drm_syncobj_handle);
static constexpr uint32_t NV_DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE =
    NV_DRM_IOWR(NV_DRM_NR_SYNCOBJ_FD_TO_HANDLE, struct nv_drm_syncobj_handle);
static constexpr uint32_t NV_DRM_IOCTL_SYNCOBJ_WAIT =
    NV_DRM_IOWR(NV_DRM_NR_SYNCOBJ_WAIT, struct nv_drm_syncobj_wait);
static constexpr uint32_t NV_DRM_IOCTL_SYNCOBJ_RESET =
    NV_DRM_IOWR(NV_DRM_NR_SYNCOBJ_RESET, struct nv_drm_syncobj_array);
static constexpr uint32_t NV_DRM_IOCTL_SYNCOBJ_SIGNAL =
    NV_DRM_IOWR(NV_DRM_NR_SYNCOBJ_SIGNAL, struct nv_drm_syncobj_array);
static constexpr uint32_t NV_DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT =
    NV_DRM_IOWR(NV_DRM_NR_SYNCOBJ_TIMELINE_WAIT, struct nv_drm_syncobj_timeline_wait);
static constexpr uint32_t NV_DRM_IOCTL_SYNCOBJ_QUERY =
    NV_DRM_IOWR(NV_DRM_NR_SYNCOBJ_QUERY, struct nv_drm_syncobj_timeline_array);
static constexpr uint32_t NV_DRM_IOCTL_SYNCOBJ_TRANSFER =
    NV_DRM_IOWR(NV_DRM_NR_SYNCOBJ_TRANSFER, struct nv_drm_syncobj_transfer);
static constexpr uint32_t NV_DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL =
    NV_DRM_IOWR(NV_DRM_NR_SYNCOBJ_TIMELINE_SIGNAL, struct nv_drm_syncobj_timeline_array);
static constexpr uint32_t NV_DRM_IOCTL_SYNCOBJ_EVENTFD =
    NV_DRM_IOWR(NV_DRM_NR_SYNCOBJ_EVENTFD, struct nv_drm_syncobj_eventfd);

/* ---- Nouveau UAPI (driver-private command range NV_DRM_COMMAND_BASE+nr) -- */
static constexpr uint64_t NV_NOUVEAU_GETPARAM_PCI_VENDOR       = 3ULL;
static constexpr uint64_t NV_NOUVEAU_GETPARAM_PCI_DEVICE       = 4ULL;
static constexpr uint64_t NV_NOUVEAU_GETPARAM_BUS_TYPE         = 5ULL;
static constexpr uint64_t NV_NOUVEAU_GETPARAM_FB_SIZE          = 8ULL;
static constexpr uint64_t NV_NOUVEAU_GETPARAM_AGP_SIZE         = 9ULL;
static constexpr uint64_t NV_NOUVEAU_GETPARAM_CHIPSET_ID       = 11ULL;
static constexpr uint64_t NV_NOUVEAU_GETPARAM_VM_VRAM_BASE     = 12ULL;
static constexpr uint64_t NV_NOUVEAU_GETPARAM_GRAPH_UNITS      = 13ULL;
static constexpr uint64_t NV_NOUVEAU_GETPARAM_PTIMER_TIME      = 14ULL;
static constexpr uint64_t NV_NOUVEAU_GETPARAM_HAS_BO_USAGE     = 15ULL;
static constexpr uint64_t NV_NOUVEAU_GETPARAM_HAS_PAGEFLIP     = 16ULL;
static constexpr uint64_t NV_NOUVEAU_GETPARAM_EXEC_PUSH_MAX    = 17ULL;
static constexpr uint64_t NV_NOUVEAU_GETPARAM_VRAM_BAR_SIZE    = 18ULL;
static constexpr uint64_t NV_NOUVEAU_GETPARAM_VRAM_USED        = 19ULL;
static constexpr uint64_t NV_NOUVEAU_GETPARAM_HAS_VMA_TILEMODE = 20ULL;

struct nv_drm_nouveau_getparam {
  uint64_t param;
  uint64_t value;
};

/* Nouveau FIFO engine selector bitmasks passed in tt_ctxdma_handle */
static constexpr uint32_t NV_NOUVEAU_FIFO_ENGINE_GR    = 0x01u;
static constexpr uint32_t NV_NOUVEAU_FIFO_ENGINE_VP    = 0x02u;
static constexpr uint32_t NV_NOUVEAU_FIFO_ENGINE_PPP   = 0x04u;
static constexpr uint32_t NV_NOUVEAU_FIFO_ENGINE_BSP   = 0x08u;
static constexpr uint32_t NV_NOUVEAU_FIFO_ENGINE_CE    = 0x30u;
static constexpr uint32_t NV_NOUVEAU_FIFO_ENGINE_NVDEC = 0x300u;

struct nv_drm_nouveau_channel_alloc {
  uint32_t fb_ctxdma_handle;
  uint32_t tt_ctxdma_handle;
  int32_t  channel;
  uint32_t pushbuf_domains;
  uint32_t notifier_handle;
  struct {
    uint32_t handle;
    uint32_t grclass;
  } subchan[NV_DRM_CHANNEL_SUBCHAN_MAX];
  uint32_t nr_subchan;
};

struct nv_drm_nouveau_channel_free {
  int32_t channel;
};

struct nv_drm_nouveau_grobj_alloc {
  int32_t  channel;
  uint32_t handle;
  uint32_t grclass;
};

/* Nouveau GEM placement domains and flags */
static constexpr uint32_t NV_NOUVEAU_GEM_DOMAIN_CPU      = (1u << 0);
static constexpr uint32_t NV_NOUVEAU_GEM_DOMAIN_VRAM     = (1u << 1);
static constexpr uint32_t NV_NOUVEAU_GEM_DOMAIN_GART     = (1u << 2);
static constexpr uint32_t NV_NOUVEAU_GEM_DOMAIN_MAPPABLE = (1u << 3);
static constexpr uint32_t NV_NOUVEAU_GEM_DOMAIN_COHERENT = (1u << 4);
static constexpr uint32_t NV_NOUVEAU_GEM_DOMAIN_NO_SHARE = (1u << 5);

static constexpr uint32_t NV_NOUVEAU_GEM_TILE_NONCONTIG  = 0x00000008u;

/*
 * Maximum size for steering shareable linear VRAM BOs (e.g. X11 DRI3 / Vulkan
 * WSI swapchain images, which omit NO_SHARE so PRIME_HANDLE_TO_FD can export
 * them) into coherent WB GART sysmem. Without this, XHOBBY.BIN's CPU mmap()
 * reads PCIe BAR1 WC VRAM at ~5 MiB/s (~1.3 s per 1080p frame).
 */
static constexpr uint64_t NV_DRM_SHARE_GART_MAX_SIZE     = 64ULL << 20;

static inline int nv_drm_should_steer_share_to_gart(uint32_t domain,
                                                    uint32_t tile_mode,
                                                    uint32_t tile_flags,
                                                    uint64_t size,
                                                    uint64_t align) {
  if (size == 0ULL || size > NV_DRM_SHARE_GART_MAX_SIZE ||
      align > NV_DRM_SHARE_GART_MAX_SIZE)
    return 0;
  if ((domain & NV_NOUVEAU_GEM_DOMAIN_VRAM) == 0u)
    return 0;
  if ((domain & NV_NOUVEAU_GEM_DOMAIN_NO_SHARE) != 0u)
    return 0;
  if (tile_mode != 0u)
    return 0;
  if ((tile_flags & ~NV_NOUVEAU_GEM_TILE_NONCONTIG) != 0u)
    return 0;
  return 1;
}

struct nv_drm_nouveau_gem_info {
  uint32_t handle;
  uint32_t domain;
  uint64_t size;
  uint64_t offset;
  uint64_t map_handle;
  uint32_t tile_mode;
  uint32_t tile_flags;
};

struct nv_drm_nouveau_gem_new {
  struct nv_drm_nouveau_gem_info info;
  uint32_t channel_hint;
  uint32_t align;
};

struct nv_drm_nouveau_gem_pushbuf {
  uint32_t channel;
  uint32_t nr_buffers;
  uint64_t buffers;
  uint32_t nr_relocs;
  uint32_t nr_push;
  uint64_t relocs;
  uint64_t push;
  uint32_t suffix0;
  uint32_t suffix1;
  uint64_t vram_available;
  uint64_t gart_available;
};

static constexpr uint32_t NV_NOUVEAU_GEM_CPU_PREP_NOWAIT = 0x00000001u;
static constexpr uint32_t NV_NOUVEAU_GEM_CPU_PREP_WRITE  = 0x00000004u;

struct nv_drm_nouveau_gem_cpu_prep {
  uint32_t handle;
  uint32_t flags;
};

struct nv_drm_nouveau_gem_cpu_fini {
  uint32_t handle;
};

static constexpr uint32_t NV_DRM_NOUVEAU_SYNC_SYNCOBJ          = 0x0u;
static constexpr uint32_t NV_DRM_NOUVEAU_SYNC_TIMELINE_SYNCOBJ = 0x1u;
static constexpr uint32_t NV_DRM_NOUVEAU_SYNC_TYPE_MASK        = 0xfu;

struct nv_drm_nouveau_sync {
  uint32_t flags;
  uint32_t handle;
  uint64_t timeline_value;
};

struct nv_drm_nouveau_vm_init {
  uint64_t kernel_managed_addr;
  uint64_t kernel_managed_size;
};

/* VM_BIND opcodes and flags (low 8 bits of op->flags carry GPU PTE kind) */
static constexpr uint32_t NV_DRM_NOUVEAU_VM_BIND_OP_MAP    = 0x0u;
static constexpr uint32_t NV_DRM_NOUVEAU_VM_BIND_OP_UNMAP  = 0x1u;
static constexpr uint32_t NV_DRM_NOUVEAU_VM_BIND_SPARSE    = (1u << 8);
static constexpr uint32_t NV_DRM_NOUVEAU_VM_BIND_RUN_ASYNC = 0x1u;

struct nv_drm_nouveau_vm_bind_op {
  uint32_t op;
  uint32_t flags;
  uint32_t handle;
  uint32_t pad;
  uint64_t addr;
  uint64_t bo_offset;
  uint64_t range;
};

struct nv_drm_nouveau_vm_bind {
  uint32_t op_count;
  uint32_t flags;
  uint32_t wait_count;
  uint32_t sig_count;
  uint64_t wait_ptr;
  uint64_t sig_ptr;
  uint64_t op_ptr;
};

static constexpr uint32_t NV_DRM_NOUVEAU_EXEC_PUSH_NO_PREFETCH = 0x1u;

struct nv_drm_nouveau_exec_push {
  uint64_t va;
  uint32_t va_len;
  uint32_t flags;
};

struct nv_drm_nouveau_exec {
  uint32_t channel;
  uint32_t push_count;
  uint32_t wait_count;
  uint32_t sig_count;
  uint64_t wait_ptr;
  uint64_t sig_ptr;
  uint64_t push_ptr;
};

struct nv_drm_nouveau_get_zcull_info {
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

/* ---- NVIF UAPI structures ------------------------------------------------ */
static constexpr uint8_t NVIF_IOCTL_V0_SCLASS = 0x01u;
static constexpr uint8_t NVIF_IOCTL_V0_NEW    = 0x02u;
static constexpr uint8_t NVIF_IOCTL_V0_DEL    = 0x03u;
static constexpr uint8_t NVIF_IOCTL_V0_MTHD   = 0x04u;

/*
 * NVIF route values: ROUTE_NVIF addresses the virtual device root;
 * ROUTE_HIDDEN (0xff) addresses an existing DRM channel handle in hdr->token
 * so userspace can bind engine classes (3D/Compute/CE) to a channel.
 */
static constexpr uint8_t NVIF_IOCTL_V0_ROUTE_NVIF   = 0x00u;
static constexpr uint8_t NVIF_IOCTL_V0_ROUTE_HIDDEN = 0xffu;

struct nv_nvif_ioctl_v0 {
  uint8_t  version;
  uint8_t  type;
  uint8_t  pad02[4];
  uint8_t  owner;
  uint8_t  route;
  uint64_t token;
  uint64_t object;
};

struct nv_nvif_ioctl_sclass_oclass_v0 {
  int32_t oclass;
  int16_t minver;
  int16_t maxver;
};

struct nv_nvif_ioctl_sclass_v0 {
  uint8_t version;
  uint8_t count;
  uint8_t pad02[6];
};

struct nv_nvif_ioctl_new_v0 {
  uint8_t  version;
  uint8_t  pad01[6];
  uint8_t  route;
  uint64_t token;
  uint64_t object;
  uint32_t handle;
  int32_t  oclass;
};

struct nv_nvif_ioctl_mthd_v0 {
  uint8_t version;
  uint8_t method;
  uint8_t pad02[6];
};

static constexpr uint32_t NV_NVIF_DEVICE_CLASS          = 0x0080u;
static constexpr uint8_t  NV_NVIF_DEVICE_V0_INFO        = 0x00u;
static constexpr uint8_t  NV_NVIF_DEVICE_V0_TIME        = 0x01u;
static constexpr uint8_t  NV_NVIF_DEVICE_INFO_PCIE      = 0x03u;
static constexpr uint8_t  NV_NVIF_DEVICE_INFO_ADA       = 0x0eu;
static constexpr uint8_t  NV_NVIF_DEVICE_INFO_HOPPER    = 0x0fu;
static constexpr uint8_t  NV_NVIF_DEVICE_INFO_BLACKWELL = 0x10u;

struct nv_nvif_device_info_v0 {
  uint8_t  version;
  uint8_t  platform;
  uint16_t chipset;
  uint8_t  revision;
  uint8_t  family;
  uint8_t  pad06[2];
  uint64_t ram_size;
  uint64_t ram_user;
  char     chip[NV_NVIF_CHIP_NAME_LEN];
  char     name[NV_NVIF_DEVICE_NAME_LEN];
};

struct nv_nvif_device_time_v0 {
  uint8_t  version;
  uint8_t  pad01[7];
  uint64_t time;
};

/* ---- HobbyOS Fast Zero-X-Copy Fullscreen Present ------------------------- */
/* Pixel format tags matching Mesa WSI's linear scanout format table. */
static constexpr uint32_t NV_DRM_HOBBYOS_PRESENT_FMT_B8G8R8A8 = 1u;
static constexpr uint32_t NV_DRM_HOBBYOS_PRESENT_FMT_B8G8R8X8 = 2u;
static constexpr uint32_t NV_DRM_HOBBYOS_PRESENT_FMT_R8G8B8A8 = 67u;
static constexpr uint32_t NV_DRM_HOBBYOS_PRESENT_FMT_R8G8B8X8 = 134u;

struct drm_hobbyos_present {
  uint32_t handle;      /* GEM handle of linear BO (0 = release scanout) */
  uint32_t flags;       /* Reserved, must be 0 */
  uint32_t width;
  uint32_t height;
  uint32_t format;      /* 1=BGRA, 2=BGRX, 67=RGBA, 134=RGBX */
  uint32_t stride;      /* bytes per row (>= width*4, multiple of 4) */
  uint32_t window;      /* X11 window ID holding the scanout grant */
  uint32_t padding;
  uint64_t offset;      /* byte offset in BO (0) */
  uint64_t seqno;       /* out: monotonic flip seqno */
  uint32_t set_us;      /* out: setup/DMA time in microseconds */
  uint32_t flush_us;    /* out: linear framebuffer blit time in microseconds */
  uint64_t reserved[2];
};

/* Driver-private command offsets relative to NV_DRM_COMMAND_BASE (0x40) */
static constexpr uint32_t NV_DRM_NOUVEAU_NR_GETPARAM        = 0x00u;
static constexpr uint32_t NV_DRM_NOUVEAU_NR_SETPARAM        = 0x01u;
static constexpr uint32_t NV_DRM_NOUVEAU_NR_CHANNEL_ALLOC   = 0x02u;
static constexpr uint32_t NV_DRM_NOUVEAU_NR_CHANNEL_FREE    = 0x03u;
static constexpr uint32_t NV_DRM_NOUVEAU_NR_GROBJ_ALLOC     = 0x04u;
static constexpr uint32_t NV_DRM_NOUVEAU_NR_NVIF            = 0x07u;
static constexpr uint32_t NV_DRM_NOUVEAU_NR_VM_INIT         = 0x10u;
static constexpr uint32_t NV_DRM_NOUVEAU_NR_VM_BIND         = 0x11u;
static constexpr uint32_t NV_DRM_NOUVEAU_NR_EXEC            = 0x12u;
static constexpr uint32_t NV_DRM_NOUVEAU_NR_GET_ZCULL_INFO  = 0x13u;
static constexpr uint32_t NV_DRM_NOUVEAU_NR_GEM_NEW         = 0x40u;
static constexpr uint32_t NV_DRM_NOUVEAU_NR_GEM_PUSHBUF     = 0x41u;
static constexpr uint32_t NV_DRM_NOUVEAU_NR_GEM_CPU_PREP    = 0x42u;
static constexpr uint32_t NV_DRM_NOUVEAU_NR_GEM_CPU_FINI    = 0x43u;
static constexpr uint32_t NV_DRM_NOUVEAU_NR_GEM_INFO        = 0x44u;
static constexpr uint32_t NV_DRM_NOUVEAU_NR_HOBBYOS_PRESENT = 0x50u;

static constexpr uint32_t DRM_IOCTL_HOBBYOS_PRESENT =
    NV_DRM_IOWR(NV_DRM_COMMAND_BASE + NV_DRM_NOUVEAU_NR_HOBBYOS_PRESENT,
                struct drm_hobbyos_present);

static constexpr uint32_t NV_DRM_IOCTL_NOUVEAU_GETPARAM =
    NV_DRM_IOWR(NV_DRM_COMMAND_BASE + NV_DRM_NOUVEAU_NR_GETPARAM,
                struct nv_drm_nouveau_getparam);
static constexpr uint32_t NV_DRM_IOCTL_NOUVEAU_CHANNEL_ALLOC =
    NV_DRM_IOWR(NV_DRM_COMMAND_BASE + NV_DRM_NOUVEAU_NR_CHANNEL_ALLOC,
                struct nv_drm_nouveau_channel_alloc);
static constexpr uint32_t NV_DRM_IOCTL_NOUVEAU_CHANNEL_FREE =
    NV_DRM_IOW(NV_DRM_COMMAND_BASE + NV_DRM_NOUVEAU_NR_CHANNEL_FREE,
               struct nv_drm_nouveau_channel_free);
static constexpr uint32_t NV_DRM_IOCTL_NOUVEAU_GROBJ_ALLOC =
    NV_DRM_IOW(NV_DRM_COMMAND_BASE + NV_DRM_NOUVEAU_NR_GROBJ_ALLOC,
               struct nv_drm_nouveau_grobj_alloc);
static constexpr uint32_t NV_DRM_IOCTL_NOUVEAU_VM_INIT =
    NV_DRM_IOWR(NV_DRM_COMMAND_BASE + NV_DRM_NOUVEAU_NR_VM_INIT,
                struct nv_drm_nouveau_vm_init);
static constexpr uint32_t NV_DRM_IOCTL_NOUVEAU_VM_BIND =
    NV_DRM_IOWR(NV_DRM_COMMAND_BASE + NV_DRM_NOUVEAU_NR_VM_BIND,
                struct nv_drm_nouveau_vm_bind);
static constexpr uint32_t NV_DRM_IOCTL_NOUVEAU_EXEC =
    NV_DRM_IOWR(NV_DRM_COMMAND_BASE + NV_DRM_NOUVEAU_NR_EXEC,
                struct nv_drm_nouveau_exec);
static constexpr uint32_t NV_DRM_IOCTL_NOUVEAU_GEM_NEW =
    NV_DRM_IOWR(NV_DRM_COMMAND_BASE + NV_DRM_NOUVEAU_NR_GEM_NEW,
                struct nv_drm_nouveau_gem_new);
static constexpr uint32_t NV_DRM_IOCTL_NOUVEAU_GEM_PUSHBUF =
    NV_DRM_IOWR(NV_DRM_COMMAND_BASE + NV_DRM_NOUVEAU_NR_GEM_PUSHBUF,
                struct nv_drm_nouveau_gem_pushbuf);
static constexpr uint32_t NV_DRM_IOCTL_NOUVEAU_GEM_CPU_PREP =
    NV_DRM_IOW(NV_DRM_COMMAND_BASE + NV_DRM_NOUVEAU_NR_GEM_CPU_PREP,
               struct nv_drm_nouveau_gem_cpu_prep);
static constexpr uint32_t NV_DRM_IOCTL_NOUVEAU_GEM_CPU_FINI =
    NV_DRM_IOW(NV_DRM_COMMAND_BASE + NV_DRM_NOUVEAU_NR_GEM_CPU_FINI,
               struct nv_drm_nouveau_gem_cpu_fini);
static constexpr uint32_t NV_DRM_IOCTL_NOUVEAU_GEM_INFO =
    NV_DRM_IOWR(NV_DRM_COMMAND_BASE + NV_DRM_NOUVEAU_NR_GEM_INFO,
                struct nv_drm_nouveau_gem_info);

/* Expected binary sizes & ioctl wire code matching Linux x86_64 UAPI */
static constexpr uint32_t NV_DRM_ABI_VERSION_SIZE          = 64u;
static constexpr uint32_t NV_DRM_ABI_STATS_SIZE            = 248u;
static constexpr uint32_t NV_DRM_ABI_MODE_CARD_RES_SIZE    = 64u;
static constexpr uint32_t NV_DRM_ABI_MODE_PLANE_RES_SIZE   = 16u;
static constexpr uint32_t NV_DRM_ABI_SYNCOBJ_HANDLE_SIZE   = 24u;
static constexpr uint32_t NV_DRM_ABI_SYNCOBJ_WAIT_SIZE     = 40u;
static constexpr uint32_t NV_DRM_ABI_SYNCOBJ_TL_WAIT_SIZE  = 48u;
static constexpr uint32_t NV_DRM_ABI_CHAN_ALLOC_SIZE       = 88u;
static constexpr uint32_t NV_DRM_ABI_GEM_INFO_SIZE         = 40u;
static constexpr uint32_t NV_DRM_ABI_GEM_NEW_SIZE          = 48u;
static constexpr uint32_t NV_DRM_ABI_GEM_PUSHBUF_SIZE      = 64u;
static constexpr uint32_t NV_DRM_ABI_VM_BIND_OP_SIZE       = 40u;
static constexpr uint32_t NV_DRM_ABI_VM_BIND_SIZE          = 40u;
static constexpr uint32_t NV_DRM_ABI_EXEC_SIZE             = 40u;
static constexpr uint32_t NV_DRM_ABI_HOBBYOS_PRESENT_SIZE  = 72u;
static constexpr uint32_t NV_DRM_ABI_HOBBYOS_PRESENT_IOCTL = 0xc0486490u;

_Static_assert(sizeof(struct nv_drm_version) == NV_DRM_ABI_VERSION_SIZE, "drm_version size");
_Static_assert(sizeof(struct nv_drm_stats) == NV_DRM_ABI_STATS_SIZE, "drm_stats size");
_Static_assert(sizeof(struct nv_drm_mode_card_res) == NV_DRM_ABI_MODE_CARD_RES_SIZE, "drm_mode_card_res size");
_Static_assert(sizeof(struct nv_drm_mode_get_plane_res) == NV_DRM_ABI_MODE_PLANE_RES_SIZE, "drm_mode_get_plane_res size");
_Static_assert(sizeof(struct nv_drm_syncobj_handle) == NV_DRM_ABI_SYNCOBJ_HANDLE_SIZE, "drm_syncobj_handle size");
_Static_assert(sizeof(struct nv_drm_syncobj_wait) == NV_DRM_ABI_SYNCOBJ_WAIT_SIZE, "drm_syncobj_wait size");
_Static_assert(sizeof(struct nv_drm_syncobj_timeline_wait) == NV_DRM_ABI_SYNCOBJ_TL_WAIT_SIZE, "drm_syncobj_timeline_wait size");
_Static_assert(sizeof(struct nv_drm_nouveau_channel_alloc) == NV_DRM_ABI_CHAN_ALLOC_SIZE, "channel_alloc size");
_Static_assert(sizeof(struct nv_drm_nouveau_gem_info) == NV_DRM_ABI_GEM_INFO_SIZE, "gem_info size");
_Static_assert(sizeof(struct nv_drm_nouveau_gem_new) == NV_DRM_ABI_GEM_NEW_SIZE, "gem_new size");
_Static_assert(sizeof(struct nv_drm_nouveau_gem_pushbuf) == NV_DRM_ABI_GEM_PUSHBUF_SIZE, "gem_pushbuf size");
_Static_assert(sizeof(struct nv_drm_nouveau_vm_bind_op) == NV_DRM_ABI_VM_BIND_OP_SIZE, "vm_bind_op size");
_Static_assert(sizeof(struct nv_drm_nouveau_vm_bind) == NV_DRM_ABI_VM_BIND_SIZE, "vm_bind size");
_Static_assert(sizeof(struct nv_drm_nouveau_exec) == NV_DRM_ABI_EXEC_SIZE, "exec size");
_Static_assert(sizeof(struct drm_hobbyos_present) == NV_DRM_ABI_HOBBYOS_PRESENT_SIZE, "hobbyos_present size");
_Static_assert(DRM_IOCTL_HOBBYOS_PRESENT == NV_DRM_ABI_HOBBYOS_PRESENT_IOCTL, "HOBBYOS_PRESENT ioctl");

/* ---- Kernel entry points (fs.c / linux_compat_fd.c / vm.c) --------------- */
/*
 * Out-of-band return code (outside standard -errno range [-4095..-1]) telling
 * the syscall dispatcher that the calling thread has been parked on a wait
 * queue and its ioctl should be restarted cleanly on wakeup.
 */
static constexpr int NV_DRM_PARKED = -100001;

/* DRM fd sub-kinds stored in struct file.drm.kind */
static constexpr int NV_DRM_FD_NONE     = 0;
static constexpr int NV_DRM_FD_RENDER   = 1;
static constexpr int NV_DRM_FD_CARD     = 2;
static constexpr int NV_DRM_FD_SYNCOBJ  = 3;
static constexpr int NV_DRM_FD_SYNCFILE = 4;
static constexpr int NV_DRM_FD_PRIME    = 5;

struct process;
struct file;
struct trap_frame;

int file_is_drm(struct process *p, int fd);
int file_drm_install(struct process *cur, int kind, void *priv);
int file_drm_install_flags(struct process *cur, int kind, void *priv, int cloexec);
void *file_drm_priv(struct process *p, int fd, int *kind_out);

#ifdef __x86_64__
int nv_drm_present(void);
int nv_drm_open_node(struct file *f, int kind, uint32_t open_flags);
void nv_drm_file_release(struct file *f);
void nv_drm_release_priv(int kind, void *priv);
int nv_drm_ioctl(struct process *p, int fd, unsigned long req, uint64_t arg);
int64_t nv_drm_mmap(struct process *grp, int fd, uint64_t addr, uint64_t len,
                    uint16_t prot, uint32_t flags, uint64_t offset);
void nv_drm_on_munmap(struct process *grp, uint64_t addr, uint64_t len);
void nv_drm_poll_probe(struct file *f, int *r, int *w, int *e);
const void *nv_drm_poll_key(struct file *f);
int64_t nv_drm_file_size(struct file *f);
#else
static constexpr int NV_DRM_STUB_ENODEV = -19;

static inline int nv_drm_present(void) { return 0; }
static inline int nv_drm_open_node(struct file *f, int kind, uint32_t open_flags) {
  (void)f; (void)kind; (void)open_flags; return NV_DRM_STUB_ENODEV;
}
static inline void nv_drm_file_release(struct file *f) { (void)f; }
static inline void nv_drm_release_priv(int kind, void *priv) { (void)kind; (void)priv; }
static inline int nv_drm_ioctl(struct process *p, int fd, unsigned long req, uint64_t arg) {
  (void)p; (void)fd; (void)req; (void)arg; return NV_DRM_STUB_ENODEV;
}
static inline int64_t nv_drm_mmap(struct process *grp, int fd, uint64_t addr, uint64_t len,
                                  uint16_t prot, uint32_t flags, uint64_t offset) {
  (void)grp; (void)fd; (void)addr; (void)len; (void)prot; (void)flags; (void)offset;
  return NV_DRM_STUB_ENODEV;
}
static inline void nv_drm_on_munmap(struct process *grp, uint64_t addr, uint64_t len) {
  (void)grp; (void)addr; (void)len;
}
static inline void nv_drm_poll_probe(struct file *f, int *r, int *w, int *e) {
  (void)f; if (r) *r = 0; if (w) *w = 0; if (e) *e = 0;
}
static inline const void *nv_drm_poll_key(struct file *f) { (void)f; return 0; }
static inline int64_t nv_drm_file_size(struct file *f) { (void)f; return 0; }
#endif

#endif /* HOBBYOS_NV_DRM_H */
