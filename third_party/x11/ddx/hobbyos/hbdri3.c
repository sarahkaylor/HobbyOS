/*
 * hw/hobbyos/hbdri3.c -- DRI3 v1.2 + Present + SyncShm DDX backend for
 * HobbyOS's X.Org server (XHOBBY.BIN).
 *
 * Enables windowed hardware-accelerated presentation for Mesa NVK / Zink /
 * EGL / Vulkan WSI clients (including Google Chrome):
 *   - DRI3Open: hands clients an open render node (/dev/dri/renderD128,
 *     fallback /dev/dri/card0) over AF_UNIX SCM_RIGHTS.
 *   - DRI3PixmapFromBuffers / DRI3PixmapFromBuffer: accepts a PRIME DMA-BUF
 *     or memfd fd over SCM_RIGHTS, dups & mmaps it (MAP_SHARED), and wraps
 *     it as a real fb PixmapPtr whose lifecycle unmaps + closes on destroy.
 *   - DRI3BuffersFromPixmap / DRI3BufferFromPixmap: exports a dup'd fd for
 *     DRI3-backed pixmaps or a linear memfd snapshot for server pixmaps.
 *   - DRI3GetSupportedModifiers: advertises DRM_FORMAT_MOD_LINEAR so GPU
 *     clients blit tiled render targets into linear presentation buffers
 *     that XHOBBY.BIN can composite into ANY managed X11 window (including
 *     clipped, overlapping, IceWM-decorated windows — no fullscreen-only limit).
 *   - Present + miSyncShm: 60 Hz software vblank pacing + PresentCapabilityAsync
 *     + damage-tracked windowed CopyArea -> miext/shadow -> SYS_FLUSH_FB_RECTS.
 */
#ifdef HAVE_DIX_CONFIG_H
#include <dix-config.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <X11/X.h>
#include <X11/Xos.h>
#include <X11/Xproto.h>
#include <drm_fourcc.h>

#include "dix.h"
#include "fb.h"
#include "gcstruct.h"
#include "list.h"
#include "os.h"
#include "pixmapstr.h"
#include "randrstr.h"
#include "scrnintstr.h"
#include "windowstr.h"

#ifdef DRI3
#include "dri3.h"
#include "misyncshm.h"
#include "present.h"
#endif

#include "hobbyos.h"

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif

#define HB_DRI3_PAGE_SIZE       4096ULL
#define HB_DRI3_MAX_STRIDE      (16ULL << 20)
#define HB_DRI3_MAX_BYTES       (256ULL << 20)
#define HB_DRI3_SYNC_TIMEOUT_MS 1000

#ifdef DRI3

typedef struct {
    Bool     is_dri3;
    int      fd;
    void    *map_base;
    size_t   map_len;
    uint32_t offset;
    uint32_t stride;
    uint32_t size;
    uint64_t modifier;
} HbDri3PixmapRec, *HbDri3PixmapPtr;

typedef struct {
    const GCFuncs *origFuncs;
    const GCOps   *origOps;
    GCOps          wrappedOps;
} HbDri3GCPrivRec, *HbDri3GCPrivPtr;

typedef struct {
    DestroyPixmapProcPtr origDestroyPixmap;
    CreateGCProcPtr      origCreateGC;
    GetImageProcPtr      origGetImage;
    CloseScreenProcPtr   origCloseScreen;
    struct xorg_list     vblanks;
    uint64_t             last_msc;
    uint64_t             last_ust;
    Bool                 has_vblank;
} HbDri3ScreenPrivRec, *HbDri3ScreenPrivPtr;

typedef struct {
    struct xorg_list list;
    ScreenPtr        screen;
    uint64_t         event_id;
    uint64_t         target_msc;
    OsTimerPtr       timer;
} HbPresentVblankRec, *HbPresentVblankPtr;

#define HB_PRESENT_REFRESH_HZ 60ULL /* exact 60.0000 Hz rational grid */

static DevPrivateKeyRec hbDri3PixmapKey;
static DevPrivateKeyRec hbDri3ScreenKey;
static DevPrivateKeyRec hbDri3GCKey;

static inline HbDri3PixmapPtr
hbDri3PixmapPriv(PixmapPtr pPixmap)
{
    return (HbDri3PixmapPtr)dixGetPrivateAddr(&pPixmap->devPrivates,
                                              &hbDri3PixmapKey);
}

static inline HbDri3ScreenPrivPtr
hbDri3ScreenPriv(ScreenPtr pScreen)
{
    return (HbDri3ScreenPrivPtr)dixLookupPrivate(&pScreen->devPrivates,
                                                 &hbDri3ScreenKey);
}

static inline HbDri3GCPrivPtr
hbDri3GCPriv(GCPtr pGC)
{
    return (HbDri3GCPrivPtr)dixGetPrivateAddr(&pGC->devPrivates,
                                              &hbDri3GCKey);
}

/*
 * Wait for any pending GPU write fence imported onto a DRI3 PRIME DMA-BUF
 * (DMA_BUF_IOCTL_IMPORT_SYNC_FILE) before the X server CPU-copies scanlines
 * out of its mmap'd pixels. Standard Linux DMA-BUF poll(POLLIN) waits for
 * exclusive/write fences (backed on HobbyOS by nv_drm_poll_probe + MSI wakeup;
 * returns immediately for memfds and already-signaled BOs).
 */
static void
hbDri3SyncPixmapRead(PixmapPtr pPixmap)
{
    HbDri3PixmapPtr priv;
    struct pollfd pfd;
    int rc;

    if (!pPixmap)
        return;
    priv = hbDri3PixmapPriv(pPixmap);
    if (!priv || !priv->is_dri3 || priv->fd < 0)
        return;
    pfd.fd = priv->fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    do {
        rc = poll(&pfd, 1, HB_DRI3_SYNC_TIMEOUT_MS);
    } while (rc < 0 && errno == EINTR);
}

static inline void
hbDri3SyncDrawableRead(DrawablePtr pDrawable)
{
    if (pDrawable && pDrawable->type == DRAWABLE_PIXMAP)
        hbDri3SyncPixmapRead((PixmapPtr)pDrawable);
}

static Bool
hbDri3DepthBppValid(CARD8 depth, CARD8 bpp)
{
    if (depth == 24 && bpp == 32)
        return TRUE;
    if (depth == 32 && bpp == 32)
        return TRUE;
    if (depth == 16 && bpp == 16)
        return TRUE;
    if (depth == 8 && bpp == 8)
        return TRUE;
    return FALSE;
}

static int64_t
hbDri3QueryFdSize(int fd)
{
    off_t cur = lseek(fd, 0, SEEK_CUR);
    off_t end = lseek(fd, 0, SEEK_END);

    if (end >= 0) {
        if (cur >= 0)
            (void)lseek(fd, cur, SEEK_SET);
        return (int64_t)end;
    }

    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size > 0)
        return (int64_t)st.st_size;

    return -1;
}

static int
hbDri3OpenClient(ClientPtr client, ScreenPtr pScreen,
                 RRProviderPtr provider, int *out)
{
    int fd;

    (void)client;
    (void)pScreen;
    (void)provider;

    fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (fd < 0)
        fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        LogMessage(X_INFO, "hobbyos: dri3: open_client: no /dev/dri node (errno=%d)\n",
                   errno);
        return BadMatch;
    }

    *out = fd;
    return Success;
}

static PixmapPtr
hbDri3PixmapFromFds(ScreenPtr pScreen,
                    CARD8 num_fds, const int *fds,
                    CARD16 width, CARD16 height,
                    const CARD32 *strides, const CARD32 *offsets,
                    CARD8 depth, CARD8 bpp, CARD64 modifier)
{
    uint64_t bytes_per_px, min_stride, needed, page_off, delta, map_len64;
    int64_t fsize;
    int dup_fd;
    void *base;
    PixmapPtr pix;
    HbDri3PixmapPtr priv;

    if (!pScreen || num_fds != 1 || !fds || fds[0] < 0 || !strides || !offsets)
        return NULL;
    if (width == 0 || height == 0)
        return NULL;
    if (!hbDri3DepthBppValid(depth, bpp))
        return NULL;
    if (modifier != DRM_FORMAT_MOD_LINEAR && modifier != DRM_FORMAT_MOD_INVALID)
        return NULL;

    bytes_per_px = (uint64_t)(bpp / 8);
    min_stride = (uint64_t)width * bytes_per_px;
    if ((uint64_t)strides[0] < min_stride || (uint64_t)strides[0] > HB_DRI3_MAX_STRIDE)
        return NULL;
    if (bpp == 32 && (strides[0] & 3U) != 0)
        return NULL;

    if ((uint64_t)strides[0] > HB_DRI3_MAX_BYTES / (uint64_t)height)
        return NULL;
    needed = (uint64_t)offsets[0] + (uint64_t)strides[0] * (uint64_t)height;
    if (needed < (uint64_t)offsets[0] || needed == 0 || needed > HB_DRI3_MAX_BYTES)
        return NULL;

    fsize = hbDri3QueryFdSize(fds[0]);
    if (fsize < 0 || (uint64_t)fsize < needed) {
        ErrorF("hobbyos: dri3: rejecting fd=%d size=%lld < needed=%llu (%ux%u stride=%u off=%u)\n",
               fds[0], (long long)fsize, (unsigned long long)needed,
               width, height, strides[0], offsets[0]);
        return NULL;
    }

    page_off = (uint64_t)offsets[0] & ~(HB_DRI3_PAGE_SIZE - 1ULL);
    delta = (uint64_t)offsets[0] - page_off;
    map_len64 = ((needed - page_off) + (HB_DRI3_PAGE_SIZE - 1ULL)) &
                ~(HB_DRI3_PAGE_SIZE - 1ULL);
    if (map_len64 == 0 || map_len64 > HB_DRI3_MAX_BYTES)
        return NULL;

    /* dri3_request.c closes fds[0] immediately after we return; dup it so the
     * underlying PRIME DMA-BUF or memfd stays pinned for the pixmap lifetime. */
    dup_fd = dup(fds[0]);
    if (dup_fd < 0)
        return NULL;

    base = mmap(NULL, (size_t)map_len64, PROT_READ | PROT_WRITE, MAP_SHARED,
                dup_fd, (off_t)page_off);
    if (base == MAP_FAILED) {
        base = mmap(NULL, (size_t)map_len64, PROT_READ, MAP_SHARED,
                    dup_fd, (off_t)page_off);
    }
    if (base == MAP_FAILED) {
        ErrorF("hobbyos: dri3: mmap failed fd=%d len=%llu off=%llu errno=%d\n",
               dup_fd, (unsigned long long)map_len64,
               (unsigned long long)page_off, errno);
        close(dup_fd);
        return NULL;
    }

    pix = (*pScreen->CreatePixmap)(pScreen, 0, 0, depth, 0);
    if (!pix) {
        munmap(base, (size_t)map_len64);
        close(dup_fd);
        return NULL;
    }

    if (!(*pScreen->ModifyPixmapHeader)(pix, width, height, depth, bpp,
                                        (int)strides[0],
                                        (unsigned char *)base + delta)) {
        (*pScreen->DestroyPixmap)(pix);
        munmap(base, (size_t)map_len64);
        close(dup_fd);
        return NULL;
    }

    priv = hbDri3PixmapPriv(pix);
    priv->is_dri3 = TRUE;
    priv->fd = dup_fd;
    priv->map_base = base;
    priv->map_len = (size_t)map_len64;
    priv->offset = offsets[0];
    priv->stride = strides[0];
    priv->size = (uint32_t)needed;
    priv->modifier = (modifier == DRM_FORMAT_MOD_INVALID)
                         ? DRM_FORMAT_MOD_LINEAR
                         : modifier;

    return pix;
}

static PixmapPtr
hbDri3PixmapFromFd(ScreenPtr pScreen, int fd,
                   CARD16 width, CARD16 height, CARD16 stride,
                   CARD8 depth, CARD8 bpp)
{
    CARD32 s = (CARD32)stride;
    CARD32 off = 0;

    return hbDri3PixmapFromFds(pScreen, 1, &fd, width, height, &s, &off,
                               depth, bpp, DRM_FORMAT_MOD_LINEAR);
}

static int
hbDri3ExportMemfdCopy(PixmapPtr pPixmap, uint32_t *out_stride, uint32_t *out_size)
{
    uint32_t stride;
    uint64_t bytes, map_len;
    int mfd;
    void *dst;

    if (!pPixmap || !pPixmap->devPrivate.ptr || pPixmap->devKind <= 0 ||
        pPixmap->drawable.height == 0)
        return -1;

    stride = (uint32_t)pPixmap->devKind;
    bytes = (uint64_t)stride * (uint64_t)pPixmap->drawable.height;
    if (bytes == 0 || bytes > HB_DRI3_MAX_BYTES)
        return -1;

    map_len = (bytes + (HB_DRI3_PAGE_SIZE - 1ULL)) & ~(HB_DRI3_PAGE_SIZE - 1ULL);
    mfd = memfd_create("dri3-pixmap", MFD_CLOEXEC);
    if (mfd < 0)
        return -1;
    if (ftruncate(mfd, (off_t)map_len) < 0) {
        close(mfd);
        return -1;
    }

    dst = mmap(NULL, (size_t)map_len, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    if (dst == MAP_FAILED) {
        close(mfd);
        return -1;
    }
    memcpy(dst, pPixmap->devPrivate.ptr, (size_t)bytes);
    munmap(dst, (size_t)map_len);

    *out_stride = stride;
    *out_size = (uint32_t)bytes;
    return mfd;
}

static int
hbDri3FdsFromPixmap(ScreenPtr pScreen, PixmapPtr pPixmap,
                    int *fds, uint32_t *strides, uint32_t *offsets,
                    uint64_t *modifier)
{
    HbDri3PixmapPtr priv;
    uint32_t stride, size;
    int fd;

    (void)pScreen;
    if (!pPixmap || !fds || !strides || !offsets || !modifier)
        return 0;

    priv = hbDri3PixmapPriv(pPixmap);
    if (priv && priv->is_dri3 && priv->fd >= 0) {
        fd = dup(priv->fd);
        if (fd < 0)
            return 0;
        fds[0] = fd;
        strides[0] = priv->stride;
        offsets[0] = priv->offset;
        *modifier = priv->modifier;
        return 1;
    }

    fd = hbDri3ExportMemfdCopy(pPixmap, &stride, &size);
    if (fd < 0)
        return 0;
    fds[0] = fd;
    strides[0] = stride;
    offsets[0] = 0;
    *modifier = DRM_FORMAT_MOD_LINEAR;
    return 1;
}

static int
hbDri3FdFromPixmap(ScreenPtr pScreen, PixmapPtr pPixmap,
                   CARD16 *stride, CARD32 *size)
{
    HbDri3PixmapPtr priv;
    uint32_t s32, sz32;
    int fd;

    (void)pScreen;
    if (!pPixmap || !stride || !size)
        return -1;

    priv = hbDri3PixmapPriv(pPixmap);
    if (priv && priv->is_dri3 && priv->fd >= 0) {
        if (priv->offset != 0 || priv->stride > 0xFFFFU)
            return -1;
        fd = dup(priv->fd);
        if (fd < 0)
            return -1;
        *stride = (CARD16)priv->stride;
        *size = priv->size;
        return fd;
    }

    fd = hbDri3ExportMemfdCopy(pPixmap, &s32, &sz32);
    if (fd < 0)
        return -1;
    if (s32 > 0xFFFFU) {
        close(fd);
        return -1;
    }
    *stride = (CARD16)s32;
    *size = sz32;
    return fd;
}

static int
hbDri3GetFormats(ScreenPtr pScreen, CARD32 *num_formats, CARD32 **formats)
{
    static const CARD32 supported[] = {
        DRM_FORMAT_XRGB8888,
        DRM_FORMAT_ARGB8888,
        DRM_FORMAT_XBGR8888,
        DRM_FORMAT_ABGR8888,
        DRM_FORMAT_RGB565,
    };
    CARD32 *out;

    (void)pScreen;
    out = malloc(sizeof(supported));
    if (!out)
        return FALSE;
    memcpy(out, supported, sizeof(supported));
    *num_formats = (CARD32)(sizeof(supported) / sizeof(supported[0]));
    *formats = out;
    return TRUE;
}

static int
hbDri3GetModifiers(ScreenPtr pScreen, uint32_t format,
                   uint32_t *num_modifiers, uint64_t **modifiers)
{
    uint64_t *out;

    (void)pScreen;
    (void)format;
    out = malloc(sizeof(uint64_t));
    if (!out)
        return FALSE;
    out[0] = DRM_FORMAT_MOD_LINEAR;
    *num_modifiers = 1;
    *modifiers = out;
    return TRUE;
}

static int
hbDri3GetDrawableModifiers(DrawablePtr draw, uint32_t format,
                           uint32_t *num_modifiers, uint64_t **modifiers)
{
    (void)draw;
    return hbDri3GetModifiers(draw ? draw->pScreen : NULL, format,
                              num_modifiers, modifiers);
}

static const dri3_screen_info_rec hbDri3Info = {
    .version                = DRI3_SCREEN_INFO_VERSION,
    .open                   = NULL,
    .pixmap_from_fd         = hbDri3PixmapFromFd,
    .fd_from_pixmap         = hbDri3FdFromPixmap,
    .open_client            = hbDri3OpenClient,
    .pixmap_from_fds        = hbDri3PixmapFromFds,
    .fds_from_pixmap        = hbDri3FdsFromPixmap,
    .get_formats            = hbDri3GetFormats,
    .get_modifiers          = hbDri3GetModifiers,
    .get_drawable_modifiers = hbDri3GetDrawableModifiers,
};

static RRCrtcPtr
hbPresentGetCrtc(WindowPtr window)
{
    ScreenPtr pScreen;
    rrScrPrivPtr rr;

    if (!window)
        return NULL;
    pScreen = window->drawable.pScreen;
    if (!pScreen)
        return NULL;
    rr = rrGetScrPriv(pScreen);
    if (!rr || rr->numCrtcs <= 0)
        return NULL;
    return rr->crtcs[0];
}

/* Exact rational 60.0000 Hz Galois pair:
 *   hbPresentUsToMsc(t) >= msc  <==>  t >= hbPresentMscToUst(msc)
 * guaranteeing MscToUst(UsToMsc(now)) <= now (never future) and
 * UsToMsc(MscToUst(msc)) == msc (zero cumulative drift over any uptime). */
static inline uint64_t
hbPresentUsToMsc(uint64_t us)
{
    uint64_t secs = us / 1000000ULL;
    uint64_t rem  = us % 1000000ULL;

    return secs * HB_PRESENT_REFRESH_HZ +
           (rem * HB_PRESENT_REFRESH_HZ) / 1000000ULL;
}

static inline uint64_t
hbPresentMscToUst(uint64_t msc)
{
    uint64_t secs = msc / HB_PRESENT_REFRESH_HZ;
    uint64_t rem  = msc % HB_PRESENT_REFRESH_HZ;

    if (secs > (UINT64_MAX - 1000000ULL) / 1000000ULL)
        return UINT64_MAX;
    return secs * 1000000ULL +
           (rem * 1000000ULL + HB_PRESENT_REFRESH_HZ - 1ULL) / HB_PRESENT_REFRESH_HZ;
}

static inline uint64_t
hbPresentVblankDelayMs(uint64_t now_us, uint64_t target_msc)
{
    uint64_t target_ust = hbPresentMscToUst(target_msc);
    uint64_t rem_us, delay_ms;

    if (target_ust <= now_us)
        return 0ULL;
    rem_us = target_ust - now_us;
    /* Floor to whole ms so kernel poll() deadline (now_us + delay_ms * 1000)
     * never overshoots target_ust; sub-ms remainders (<1000 us) fire now. */
    delay_ms = rem_us / 1000ULL;
    /* Keep well below INT32_MAX so WaitFor.c signed int timeouts never wrap. */
    if (delay_ms > (uint64_t)(INT32_MAX - 1000))
        delay_ms = (uint64_t)(INT32_MAX - 1000);
    return delay_ms;
}

/* Compute strictly monotonic (ust, msc) with ust <= now_us always (never
 * emitting future timestamps or backward MSC jumps when a timer wakes slightly
 * before target_ust) and one immutable UST per MSC (delta_msc == 0 => delta_ust == 0). */
static void
hbPresentStamp(HbDri3ScreenPrivPtr sp, uint64_t now_us, uint64_t min_msc,
               CARD64 *ust_out, CARD64 *msc_out)
{
    uint64_t cur_msc = hbPresentUsToMsc(now_us);
    uint64_t msc = (cur_msc >= min_msc) ? cur_msc : min_msc;
    uint64_t ust;

    if (sp && sp->has_vblank && msc <= sp->last_msc) {
        *msc_out = sp->last_msc;
        *ust_out = sp->last_ust;
        return;
    }

    ust = hbPresentMscToUst(msc);
    if (ust > now_us)
        ust = now_us;
    if (sp && sp->has_vblank && ust < sp->last_ust)
        ust = sp->last_ust;

    if (sp) {
        sp->last_msc = msc;
        sp->last_ust = ust;
        sp->has_vblank = TRUE;
    }
    *msc_out = msc;
    *ust_out = ust;
}

/* Opt-in Present vblank profiler (HB_PRESPROF=1); zero cost when unset. */
static void
hbPresentProfSample(Bool queued, uint64_t target_msc, uint64_t now_us,
                    uint64_t exec_us)
{
    static int presprof = -1;
    static uint64_t n, n_q, n_immed, n_early, n_late;
    static int64_t err_sum_us, err_min_us, err_max_us;
    static uint64_t exec_sum_us, exec_max_us, gap_sum_us, last_us;

    if (presprof < 0) {
        const char *e = getenv("HB_PRESPROF");
        presprof = (e && e[0] == '1') ? 1 : 0;
    }
    if (!presprof)
        return;

    uint64_t target_ust = hbPresentMscToUst(target_msc);
    int64_t err_us = (now_us >= target_ust)
                         ? (int64_t)(now_us - target_ust)
                         : -(int64_t)(target_ust - now_us);
    if (n == 0) {
        err_min_us = err_max_us = err_us;
    } else {
        if (err_us < err_min_us) err_min_us = err_us;
        if (err_us > err_max_us) err_max_us = err_us;
    }
    n++;
    if (queued) n_q++; else n_immed++;
    if (err_us < 0) n_early++; else n_late++;
    err_sum_us += err_us;
    exec_sum_us += exec_us;
    if (exec_us > exec_max_us) exec_max_us = exec_us;
    if (last_us && now_us >= last_us)
        gap_sum_us += now_us - last_us;
    last_us = now_us;

    if (n >= 64) {
        fprintf(stderr,
                "[HBP] n=%llu q=%llu im=%llu early=%llu late=%llu "
                "err_us=%lld(%lld..%lld) exec_us=%llu(max=%llu) gap_us=%llu\n",
                (unsigned long long)n, (unsigned long long)n_q,
                (unsigned long long)n_immed, (unsigned long long)n_early,
                (unsigned long long)n_late,
                (long long)(err_sum_us / (int64_t)n),
                (long long)err_min_us, (long long)err_max_us,
                (unsigned long long)(exec_sum_us / n),
                (unsigned long long)exec_max_us,
                (unsigned long long)(gap_sum_us / n));
        n = n_q = n_immed = n_early = n_late = 0;
        err_sum_us = err_min_us = err_max_us = 0;
        exec_sum_us = exec_max_us = gap_sum_us = 0;
    }
}

static int
hbPresentGetUstMsc(RRCrtcPtr crtc, CARD64 *ust, CARD64 *msc)
{
    HbDri3ScreenPrivPtr sp = (crtc && crtc->pScreen)
                                 ? hbDri3ScreenPriv(crtc->pScreen)
                                 : NULL;
    hbPresentStamp(sp, GetTimeInMicros(), 0ULL, ust, msc);
    return Success;
}

static CARD32
hbPresentVblankTimer(OsTimerPtr timer, CARD32 time, void *arg)
{
    HbPresentVblankPtr vb = (HbPresentVblankPtr)arg;
    ScreenPtr pScreen = vb->screen;
    HbDri3ScreenPrivPtr sp = pScreen ? hbDri3ScreenPriv(pScreen) : NULL;
    uint64_t event_id = vb->event_id;
    uint64_t target_msc = vb->target_msc;
    uint64_t now, done_us;
    CARD64 ust = 0, msc = 0;

    (void)timer;
    (void)time;
    /* Unlink and free before notifying so a re-entrant abort/CloseScreen
     * inside present_event_notify() cannot double-free vb or vb->timer. */
    xorg_list_del(&vb->list);
    TimerFree(vb->timer);
    free(vb);

    now = GetTimeInMicros();
    hbPresentStamp(sp, now, target_msc, &ust, &msc);
    present_event_notify(event_id, ust, msc);
    done_us = GetTimeInMicros();
    hbPresentProfSample(TRUE, target_msc, now,
                        done_us >= now ? done_us - now : 0ULL);
    return 0;
}

static Bool
hbPresentQueueVblank(RRCrtcPtr crtc, uint64_t event_id, uint64_t msc)
{
    ScreenPtr pScreen;
    HbDri3ScreenPrivPtr sp;
    uint64_t now, delay_ms;
    HbPresentVblankPtr vb;

    if (!crtc || !crtc->pScreen)
        return BadMatch;
    pScreen = crtc->pScreen;
    sp = hbDri3ScreenPriv(pScreen);
    if (!sp)
        return BadMatch;

    now = GetTimeInMicros();
    delay_ms = hbPresentVblankDelayMs(now, msc);
    if (delay_ms == 0) {
        CARD64 cur_ust = 0, cur_msc = 0;
        uint64_t done_us;
        hbPresentStamp(sp, now, msc, &cur_ust, &cur_msc);
        present_event_notify(event_id, cur_ust, cur_msc);
        done_us = GetTimeInMicros();
        hbPresentProfSample(FALSE, msc, now,
                            done_us >= now ? done_us - now : 0ULL);
        return Success;
    }

    vb = calloc(1, sizeof(*vb));
    if (!vb)
        return BadAlloc;
    vb->screen = pScreen;
    vb->event_id = event_id;
    vb->target_msc = msc;
    vb->timer = TimerSet(NULL, 0, (CARD32)delay_ms, hbPresentVblankTimer, vb);
    if (!vb->timer) {
        free(vb);
        return BadAlloc;
    }
    xorg_list_add(&vb->list, &sp->vblanks);
    return Success;
}

static void
hbPresentAbortVblank(RRCrtcPtr crtc, uint64_t event_id, uint64_t msc)
{
    HbDri3ScreenPrivPtr sp;
    HbPresentVblankPtr vb, tmp;

    (void)msc;
    if (!crtc || !crtc->pScreen)
        return;
    sp = hbDri3ScreenPriv(crtc->pScreen);
    if (!sp)
        return;

    xorg_list_for_each_entry_safe(vb, tmp, &sp->vblanks, list) {
        if (vb->event_id == event_id) {
            TimerFree(vb->timer);
            xorg_list_del(&vb->list);
            free(vb);
            break;
        }
    }
}

static void
hbPresentFlush(WindowPtr window)
{
    /* present_execute_copy() draws the damaged region directly into screen 0's
     * mapped framebuffer (or shadow for :0.1); hbOwnershipPoll() flushes
     * PresentCompleteNotify / PresentIdleNotify to clients before
     * shadowBlockHandler() issues SYS_FLUSH_FB_RECTS. */
    (void)window;
}

/* Wire Present directly to the HOBBYFB RandR CRTC with 60 Hz software vblank
 * pacing and PresentCapabilityAsync enabled, using windowed damage-tracked
 * copies (no fullscreen-only flip restriction). */
static present_screen_info_rec hbPresentInfo = {
    .version      = PRESENT_SCREEN_INFO_VERSION,
    .get_crtc     = hbPresentGetCrtc,
    .get_ust_msc  = hbPresentGetUstMsc,
    .queue_vblank = hbPresentQueueVblank,
    .abort_vblank = hbPresentAbortVblank,
    .flush        = hbPresentFlush,
    .capabilities = PresentCapabilityAsync,
};

static const GCFuncs hbDri3GCFuncs;

static RegionPtr
hbDri3CopyArea(DrawablePtr pSrc, DrawablePtr pDst, GCPtr pGC,
               int srcx, int srcy, int w, int h, int dstx, int dsty)
{
    HbDri3GCPrivPtr gp = hbDri3GCPriv(pGC);
    RegionPtr ret;

    hbDri3SyncDrawableRead(pSrc);
    pGC->funcs = gp->origFuncs;
    pGC->ops = gp->origOps;
    ret = (*pGC->ops->CopyArea)(pSrc, pDst, pGC, srcx, srcy, w, h, dstx, dsty);
    pGC->funcs = &hbDri3GCFuncs;
    if (gp->origOps)
        pGC->ops = &gp->wrappedOps;
    return ret;
}

static RegionPtr
hbDri3CopyPlane(DrawablePtr pSrc, DrawablePtr pDst, GCPtr pGC,
                int srcx, int srcy, int w, int h,
                int dstx, int dsty, unsigned long bitPlane)
{
    HbDri3GCPrivPtr gp = hbDri3GCPriv(pGC);
    RegionPtr ret;

    hbDri3SyncDrawableRead(pSrc);
    pGC->funcs = gp->origFuncs;
    pGC->ops = gp->origOps;
    ret = (*pGC->ops->CopyPlane)(pSrc, pDst, pGC, srcx, srcy, w, h,
                                 dstx, dsty, bitPlane);
    pGC->funcs = &hbDri3GCFuncs;
    if (gp->origOps)
        pGC->ops = &gp->wrappedOps;
    return ret;
}

static void
hbDri3GCWrap(GCPtr pGC, HbDri3GCPrivPtr gp)
{
    gp->origFuncs = pGC->funcs;
    gp->origOps = pGC->ops;
    pGC->funcs = &hbDri3GCFuncs;
    if (gp->origOps) {
        gp->wrappedOps = *gp->origOps;
        gp->wrappedOps.CopyArea = hbDri3CopyArea;
        gp->wrappedOps.CopyPlane = hbDri3CopyPlane;
        pGC->ops = &gp->wrappedOps;
    }
}

static void
hbDri3ValidateGC(GCPtr pGC, unsigned long changes, DrawablePtr pDrawable)
{
    HbDri3GCPrivPtr gp = hbDri3GCPriv(pGC);

    pGC->funcs = gp->origFuncs;
    pGC->ops = gp->origOps;
    (*pGC->funcs->ValidateGC)(pGC, changes, pDrawable);
    hbDri3GCWrap(pGC, gp);
}

static void
hbDri3ChangeGC(GCPtr pGC, unsigned long mask)
{
    HbDri3GCPrivPtr gp = hbDri3GCPriv(pGC);

    pGC->funcs = gp->origFuncs;
    pGC->ops = gp->origOps;
    (*pGC->funcs->ChangeGC)(pGC, mask);
    hbDri3GCWrap(pGC, gp);
}

static void
hbDri3CopyGC(GCPtr pGCSrc, unsigned long mask, GCPtr pGCDst)
{
    HbDri3GCPrivPtr gp = hbDri3GCPriv(pGCDst);

    pGCDst->funcs = gp->origFuncs;
    pGCDst->ops = gp->origOps;
    (*pGCDst->funcs->CopyGC)(pGCSrc, mask, pGCDst);
    hbDri3GCWrap(pGCDst, gp);
}

static void
hbDri3DestroyGC(GCPtr pGC)
{
    HbDri3GCPrivPtr gp = hbDri3GCPriv(pGC);

    pGC->funcs = gp->origFuncs;
    pGC->ops = gp->origOps;
    (*pGC->funcs->DestroyGC)(pGC);
}

static void
hbDri3ChangeClip(GCPtr pGC, int type, void *pvalue, int nrects)
{
    HbDri3GCPrivPtr gp = hbDri3GCPriv(pGC);

    pGC->funcs = gp->origFuncs;
    pGC->ops = gp->origOps;
    (*pGC->funcs->ChangeClip)(pGC, type, pvalue, nrects);
    hbDri3GCWrap(pGC, gp);
}

static void
hbDri3DestroyClip(GCPtr pGC)
{
    HbDri3GCPrivPtr gp = hbDri3GCPriv(pGC);

    pGC->funcs = gp->origFuncs;
    pGC->ops = gp->origOps;
    (*pGC->funcs->DestroyClip)(pGC);
    hbDri3GCWrap(pGC, gp);
}

static void
hbDri3CopyClip(GCPtr pgcDst, GCPtr pgcSrc)
{
    HbDri3GCPrivPtr gp = hbDri3GCPriv(pgcDst);

    pgcDst->funcs = gp->origFuncs;
    pgcDst->ops = gp->origOps;
    (*pgcDst->funcs->CopyClip)(pgcDst, pgcSrc);
    hbDri3GCWrap(pgcDst, gp);
}

static const GCFuncs hbDri3GCFuncs = {
    hbDri3ValidateGC,
    hbDri3ChangeGC,
    hbDri3CopyGC,
    hbDri3DestroyGC,
    hbDri3ChangeClip,
    hbDri3DestroyClip,
    hbDri3CopyClip,
};

static Bool
hbDri3CreateGC(GCPtr pGC)
{
    ScreenPtr pScreen = pGC->pScreen;
    HbDri3ScreenPrivPtr sp = hbDri3ScreenPriv(pScreen);
    Bool ret;

    pScreen->CreateGC = sp->origCreateGC;
    ret = (*pScreen->CreateGC)(pGC);
    pScreen->CreateGC = hbDri3CreateGC;
    if (ret)
        hbDri3GCWrap(pGC, hbDri3GCPriv(pGC));
    return ret;
}

static void
hbDri3GetImage(DrawablePtr pDrawable, int sx, int sy, int w, int h,
               unsigned int format, unsigned long planeMask, char *pdstLine)
{
    ScreenPtr pScreen = pDrawable->pScreen;
    HbDri3ScreenPrivPtr sp = hbDri3ScreenPriv(pScreen);

    hbDri3SyncDrawableRead(pDrawable);
    pScreen->GetImage = sp->origGetImage;
    (*pScreen->GetImage)(pDrawable, sx, sy, w, h, format, planeMask, pdstLine);
    pScreen->GetImage = hbDri3GetImage;
}

static Bool
hbDri3DestroyPixmap(PixmapPtr pPixmap)
{
    ScreenPtr pScreen = pPixmap->drawable.pScreen;
    HbDri3ScreenPrivPtr sp = hbDri3ScreenPriv(pScreen);
    Bool ret;

    if (pPixmap->refcnt == 1) {
        HbDri3PixmapPtr priv = hbDri3PixmapPriv(pPixmap);
        if (priv && priv->is_dri3) {
            pPixmap->devPrivate.ptr = NULL;
            if (priv->map_base && priv->map_len)
                munmap(priv->map_base, priv->map_len);
            if (priv->fd >= 0)
                close(priv->fd);
            priv->is_dri3 = FALSE;
            priv->fd = -1;
            priv->map_base = NULL;
            priv->map_len = 0;
        }
    }

    pScreen->DestroyPixmap = sp->origDestroyPixmap;
    ret = (*pScreen->DestroyPixmap)(pPixmap);
    pScreen->DestroyPixmap = hbDri3DestroyPixmap;
    return ret;
}

static Bool
hbDri3CloseScreen(ScreenPtr pScreen)
{
    HbDri3ScreenPrivPtr sp = hbDri3ScreenPriv(pScreen);
    HbPresentVblankPtr vb, tmp;
    CloseScreenProcPtr origClose;

    if (!sp)
        return TRUE;

    xorg_list_for_each_entry_safe(vb, tmp, &sp->vblanks, list) {
        TimerFree(vb->timer);
        xorg_list_del(&vb->list);
        free(vb);
    }

    origClose = sp->origCloseScreen;
    pScreen->DestroyPixmap = sp->origDestroyPixmap;
    pScreen->CreateGC = sp->origCreateGC;
    pScreen->GetImage = sp->origGetImage;
    pScreen->CloseScreen = origClose;
    dixSetPrivate(&pScreen->devPrivates, &hbDri3ScreenKey, NULL);
    free(sp);

    return origClose ? (*origClose)(pScreen) : TRUE;
}

Bool
hbDri3ScreenInit(ScreenPtr pScreen)
{
    HbDri3ScreenPrivPtr sp;

    if (!dixPrivateKeyRegistered(&hbDri3PixmapKey)) {
        if (!dixRegisterPrivateKey(&hbDri3PixmapKey, PRIVATE_PIXMAP,
                                   sizeof(HbDri3PixmapRec)))
            return FALSE;
    }
    if (!dixPrivateKeyRegistered(&hbDri3ScreenKey)) {
        if (!dixRegisterPrivateKey(&hbDri3ScreenKey, PRIVATE_SCREEN, 0))
            return FALSE;
    }
    if (!dixPrivateKeyRegistered(&hbDri3GCKey)) {
        if (!dixRegisterPrivateKey(&hbDri3GCKey, PRIVATE_GC,
                                   sizeof(HbDri3GCPrivRec)))
            return FALSE;
    }

    sp = calloc(1, sizeof(*sp));
    if (!sp)
        return FALSE;
    xorg_list_init(&sp->vblanks);

    if (!miSyncShmScreenInit(pScreen)) {
        ErrorF("hobbyos: dri3: miSyncShmScreenInit failed on screen %d\n",
               pScreen->myNum);
        free(sp);
        return FALSE;
    }

    if (!dri3_screen_init(pScreen, &hbDri3Info)) {
        ErrorF("hobbyos: dri3: dri3_screen_init failed on screen %d\n",
               pScreen->myNum);
        free(sp);
        return FALSE;
    }

    if (!present_screen_init(pScreen, &hbPresentInfo)) {
        ErrorF("hobbyos: dri3: present_screen_init failed on screen %d\n",
               pScreen->myNum);
        free(sp);
        return FALSE;
    }

    sp->origDestroyPixmap = pScreen->DestroyPixmap;
    pScreen->DestroyPixmap = hbDri3DestroyPixmap;
    sp->origCreateGC = pScreen->CreateGC;
    pScreen->CreateGC = hbDri3CreateGC;
    sp->origGetImage = pScreen->GetImage;
    pScreen->GetImage = hbDri3GetImage;
    sp->origCloseScreen = pScreen->CloseScreen;
    pScreen->CloseScreen = hbDri3CloseScreen;
    dixSetPrivate(&pScreen->devPrivates, &hbDri3ScreenKey, sp);

    LogMessage(X_INFO, "hobbyos: screen %d: DRI3 v1.2 + Present (Async, windowed) + SyncShm enabled\n",
               pScreen->myNum);
    return TRUE;
}

#else /* !DRI3 */

Bool
hbDri3ScreenInit(ScreenPtr pScreen)
{
    (void)pScreen;
    return TRUE;
}

#endif /* DRI3 */
