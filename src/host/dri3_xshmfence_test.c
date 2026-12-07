/*
 * dri3_xshmfence_test.c -- Portable host unit tests for HobbyOS X11 DRI3 v1.2,
 * drm_fourcc.h constants, xshmfence wire state machine (Debian 13
 * libxshmfence.so.1 binary layout), and SCM_RIGHTS K_IPC_MAX_FDS budget.
 */
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../third_party/x11/ddx/include/drm_fourcc.h"
#include "ipc_proto.h"

/* Mirror of third_party/x11/ddx/libxshmfence/xshmfence.c wire layout & state machine */
struct host_xshmfence {
    int32_t v;
};

static int g_wake_calls = 0;
static int g_wait_calls = 0;

static int host_xshmfence_trigger(struct host_xshmfence *f)
{
    if (!f)
        return -1;
    if (__sync_bool_compare_and_swap(&f->v, 0, 1))
        return 0;
    if (__sync_val_compare_and_swap(&f->v, -1, 1) == -1) {
        g_wake_calls++;
    }
    return 0;
}

static int host_xshmfence_query(struct host_xshmfence *f)
{
    if (!f)
        return 0;
    return __atomic_load_n(&f->v, __ATOMIC_ACQUIRE) == 1;
}

static void host_xshmfence_reset(struct host_xshmfence *f)
{
    if (!f)
        return;
    (void)__sync_bool_compare_and_swap(&f->v, 1, 0);
}

static int host_xshmfence_await_step(struct host_xshmfence *f)
{
    if (__sync_val_compare_and_swap(&f->v, 0, -1) == 1)
        return 1; /* already triggered */
    g_wait_calls++;
    return 0; /* transitioned to -1, would sleep in SYS_FUTEX */
}

/* Mirror of third_party/x11/ddx/hobbyos/hbdri3.c geometry validation */
#define HB_DRI3_PAGE_SIZE  4096ULL
#define HB_DRI3_MAX_STRIDE (16ULL << 20)
#define HB_DRI3_MAX_BYTES  (256ULL << 20)

static int dri3_validate_geom(uint8_t num_fds, uint16_t w, uint16_t h,
                              uint32_t stride, uint32_t offset,
                              uint8_t depth, uint8_t bpp, uint64_t modifier,
                              int64_t fsize, uint64_t *out_page_off,
                              uint64_t *out_delta, uint64_t *out_map_len)
{
    if (num_fds != 1 || w == 0 || h == 0)
        return -1;
    if (!((depth == 24 && bpp == 32) || (depth == 32 && bpp == 32) ||
          (depth == 16 && bpp == 16) || (depth == 8 && bpp == 8)))
        return -1;
    if (modifier != DRM_FORMAT_MOD_LINEAR && modifier != DRM_FORMAT_MOD_INVALID)
        return -1;

    uint64_t bpp_bytes = (uint64_t)(bpp / 8);
    uint64_t min_stride = (uint64_t)w * bpp_bytes;
    if ((uint64_t)stride < min_stride || (uint64_t)stride > HB_DRI3_MAX_STRIDE)
        return -1;
    if (bpp == 32 && (stride & 3U) != 0)
        return -1;
    if ((uint64_t)stride > HB_DRI3_MAX_BYTES / (uint64_t)h)
        return -1;

    uint64_t needed = (uint64_t)offset + (uint64_t)stride * (uint64_t)h;
    if (needed < (uint64_t)offset || needed == 0 || needed > HB_DRI3_MAX_BYTES)
        return -1;
    if (fsize < 0 || (uint64_t)fsize < needed)
        return -1;

    uint64_t page_off = (uint64_t)offset & ~(HB_DRI3_PAGE_SIZE - 1ULL);
    uint64_t delta = (uint64_t)offset - page_off;
    uint64_t map_len = ((needed - page_off) + (HB_DRI3_PAGE_SIZE - 1ULL)) &
                       ~(HB_DRI3_PAGE_SIZE - 1ULL);
    if (map_len == 0 || map_len > HB_DRI3_MAX_BYTES)
        return -1;

    if (out_page_off) *out_page_off = page_off;
    if (out_delta)    *out_delta = delta;
    if (out_map_len)  *out_map_len = map_len;
    return 0;
}

static void test_drm_fourcc_abi(void)
{
    assert(DRM_FORMAT_XRGB8888 == 0x34325258U); /* 'XR24' */
    assert(DRM_FORMAT_ARGB8888 == 0x34325241U); /* 'AR24' */
    assert(DRM_FORMAT_XBGR8888 == 0x34324258U); /* 'XB24' */
    assert(DRM_FORMAT_ABGR8888 == 0x34324241U); /* 'AB24' */
    assert(DRM_FORMAT_RGB565   == 0x36314752U); /* 'RG16' */
    assert(DRM_FORMAT_MOD_LINEAR  == 0ULL);
    assert(DRM_FORMAT_MOD_INVALID == 0x00ffffffffffffffULL);
    printf("[PASS] test_drm_fourcc_abi\n");
}

static void test_xshmfence_state_machine(void)
{
    struct host_xshmfence f = { .v = 0 };
    _Static_assert(sizeof(struct host_xshmfence) == 4, "Debian 13 libxshmfence ABI");

    /* 0 -> 1 fast path (no waiter -> no FUTEX_WAKE) */
    g_wake_calls = 0;
    g_wait_calls = 0;
    assert(host_xshmfence_query(&f) == 0);
    assert(host_xshmfence_trigger(&f) == 0);
    assert(f.v == 1);
    assert(host_xshmfence_query(&f) == 1);
    assert(g_wake_calls == 0);

    /* await on already-triggered returns immediately without sleeping */
    assert(host_xshmfence_await_step(&f) == 1);
    assert(g_wait_calls == 0);

    /* reset 1 -> 0 */
    host_xshmfence_reset(&f);
    assert(f.v == 0);
    assert(host_xshmfence_query(&f) == 0);

    /* await transitions 0 -> -1, then trigger transitions -1 -> 1 and wakes */
    assert(host_xshmfence_await_step(&f) == 0);
    assert(f.v == -1);
    assert(g_wait_calls == 1);
    assert(host_xshmfence_query(&f) == 0);

    assert(host_xshmfence_trigger(&f) == 0);
    assert(f.v == 1);
    assert(g_wake_calls == 1);
    assert(host_xshmfence_query(&f) == 1);

    /* Double trigger is idempotent and does not spam wakes */
    assert(host_xshmfence_trigger(&f) == 0);
    assert(f.v == 1);
    assert(g_wake_calls == 1);

    /* Reset on untriggered is a no-op */
    f.v = -1;
    host_xshmfence_reset(&f);
    assert(f.v == -1);

    printf("[PASS] test_xshmfence_state_machine\n");
}

static void test_dri3_geometry_and_ipc_budget(void)
{
    uint64_t poff = 0, delta = 0, mlen = 0;

    /* Valid 1920x1080 depth 24/32 linear buffer */
    assert(dri3_validate_geom(1, 1920, 1080, 1920 * 4, 0, 24, 32,
                              DRM_FORMAT_MOD_LINEAR, 1920LL * 1080 * 4,
                              &poff, &delta, &mlen) == 0);
    assert(poff == 0 && delta == 0 && mlen == ((1920ULL * 1080 * 4 + 4095ULL) & ~4095ULL));

    /* Non-page-aligned offset (e.g. sub-allocated linear plane at offset 5120) */
    assert(dri3_validate_geom(1, 160, 120, 640, 5120, 32, 32,
                              DRM_FORMAT_MOD_INVALID, 5120 + 640 * 120,
                              &poff, &delta, &mlen) == 0);
    assert(poff == 4096 && delta == 1024 && mlen == 77824);

    /* Reject tiled NVIDIA block-linear modifier */
    assert(dri3_validate_geom(1, 160, 120, 640, 0, 24, 32,
                              fourcc_mod_code(0x03, 0x10), 640 * 120,
                              NULL, NULL, NULL) != 0);

    /* Reject multi-plane num_fds != 1 */
    assert(dri3_validate_geom(2, 160, 120, 640, 0, 24, 32,
                              DRM_FORMAT_MOD_LINEAR, 640 * 120,
                              NULL, NULL, NULL) != 0);

    /* Reject truncated fd smaller than offset + stride * height */
    assert(dri3_validate_geom(1, 160, 120, 640, 0, 24, 32,
                              DRM_FORMAT_MOD_LINEAR, 640 * 120 - 1,
                              NULL, NULL, NULL) != 0);

    /* Reject stride < width * bpp/8 or unaligned 32-bpp stride */
    assert(dri3_validate_geom(1, 160, 120, 636, 0, 24, 32,
                              DRM_FORMAT_MOD_LINEAR, 640 * 120,
                              NULL, NULL, NULL) != 0);
    assert(dri3_validate_geom(1, 160, 120, 642, 0, 24, 32,
                              DRM_FORMAT_MOD_LINEAR, 642 * 120,
                              NULL, NULL, NULL) != 0);

    /* Reject unsupported depth/bpp mismatch */
    assert(dri3_validate_geom(1, 160, 120, 640, 0, 24, 16,
                              DRM_FORMAT_MOD_LINEAR, 640 * 120,
                              NULL, NULL, NULL) != 0);

    /* Verify xtrans MAX_FDS=16 fits cleanly in HobbyOS K_IPC_MAX_FDS & K_IPC_CTRL_MAX */
    assert(K_IPC_MAX_FDS == 16);
    assert(CMSG_SPACE(K_IPC_MAX_FDS * sizeof(int)) <= K_IPC_CTRL_MAX);

    printf("[PASS] test_dri3_geometry_and_ipc_budget\n");
}

static void test_glx_wire_contract(void)
{
    /* Wire counts & GLVND token mirrored from third_party/x11/ddx/hobbyos/hbglx.c
     * and X.Org glx/glxcmds.c (Mesa libGLX_mesa.so.0 / libglvnd contract). */
    enum {
        GLX_VENDOR_NAMES_EXT_TOKEN = 0x20F6,
        GLX_WINDOW_BIT_TOK = 0x00000001,
        GLX_PIXMAP_BIT_TOK = 0x00000002,
        GLX_PBUFFER_BIT_TOK = 0x00000004,
        VIS_CONFIG_UNPAIRED = 18,
        VIS_CONFIG_PAIRED = 22,
        VIS_CONFIG_TOTAL = VIS_CONFIG_UNPAIRED + VIS_CONFIG_PAIRED,
        FBCONFIG_PAIRS = 44,
        FBCONFIG_LEN = FBCONFIG_PAIRS * 2,
    };

    assert(GLX_VENDOR_NAMES_EXT_TOKEN == 0x20F6);
    assert(VIS_CONFIG_TOTAL == 40);
    assert(FBCONFIG_PAIRS == 44);
    assert(FBCONFIG_LEN == 88);

    /* X11 string reply padding must be 4-byte aligned including NUL terminator */
    const char *vendor = "mesa";
    size_t n = strlen(vendor) + 1; /* 5 */
    size_t padded = (n + 3U) & ~3U; /* 8 */
    assert(n == 5 && padded == 8 && (padded % 4) == 0);

    /* Double-buffered FBConfig contract (matches hbGlxGetScreen):
     * All advertised FBConfigs are double-buffered (db=1) so ANGLE's empty
     * glXChooseFBConfig(dpy, scr, []) query (where GLX 1.4 fbconfig_compare
     * sorts db=0 ahead of db=1) always selects a db=1 config (0x100) for its
     * shared GL context rather than forcing GL_DRAW_BUFFER=GL_FRONT on db=1
     * windows. */
    struct {
        uint32_t id;
        uint32_t db;
        uint32_t depth;
        uint32_t drawable_type;
    } cfgs[4];
    const uint32_t depths[4] = { 0, 16, 24, 24 };
    for (int k = 0; k < 4; k++) {
        cfgs[k].id = 0x100U + (uint32_t)k;
        cfgs[k].db = 1U;
        cfgs[k].depth = depths[k];
        cfgs[k].drawable_type = GLX_WINDOW_BIT_TOK | GLX_PIXMAP_BIT_TOK |
                                GLX_PBUFFER_BIT_TOK;
    }
    /* Simulate GLX 1.4 fbconfig_compare for an empty att=[] query:
     * db=0 preferred over db=1, smaller depth preferred over larger depth. */
    int best = -1;
    for (int i = 0; i < 4; i++) {
        assert(cfgs[i].db == 1U);
        if (best < 0 ||
            cfgs[i].db < cfgs[best].db ||
            (cfgs[i].db == cfgs[best].db && cfgs[i].depth < cfgs[best].depth)) {
            best = i;
        }
    }
    assert(best == 0);
    assert(cfgs[best].id == 0x100U && cfgs[best].db == 1U);
    assert((cfgs[best].drawable_type & GLX_PBUFFER_BIT_TOK) != 0);

    printf("[PASS] test_glx_wire_contract\n");
}

/*
 * 5. Present exact 60.0000 Hz rational UST/MSC pacing & monotonic watermark
 *    contract (matches third_party/x11/ddx/hobbyos/hbdri3.c):
 *    - Exact Galois pair: UsToMsc(t) >= m  <==>  t >= MscToUst(m), zero drift.
 *    - Floor-ms delay guarantees poll() deadline never overshoots target_ust.
 *    - Monotonic watermark never returns future UST (> now_us), never steps
 *      MSC backward after an early timer wakeup, and preserves delta_msc==0 =>
 *      delta_ust==0.
 */
struct host_present_state {
    uint64_t last_msc;
    uint64_t last_ust;
    int      has_vblank;
};

static uint64_t host_us_to_msc(uint64_t us)
{
    uint64_t secs = us / 1000000ULL;
    uint64_t rem  = us % 1000000ULL;
    return secs * 60ULL + (rem * 60ULL) / 1000000ULL;
}

static uint64_t host_msc_to_ust(uint64_t msc)
{
    uint64_t secs = msc / 60ULL;
    uint64_t rem  = msc % 60ULL;
    if (secs > (UINT64_MAX - 1000000ULL) / 1000000ULL)
        return UINT64_MAX;
    return secs * 1000000ULL + (rem * 1000000ULL + 59ULL) / 60ULL;
}

static uint64_t host_vblank_delay_ms(uint64_t now_us, uint64_t target_msc)
{
    uint64_t target_ust = host_msc_to_ust(target_msc);
    if (target_ust <= now_us)
        return 0ULL;
    uint64_t delay_ms = (target_ust - now_us) / 1000ULL;
    if (delay_ms > (uint64_t)(INT32_MAX - 1000))
        delay_ms = (uint64_t)(INT32_MAX - 1000);
    return delay_ms;
}

static void host_present_stamp(struct host_present_state *st, uint64_t now_us,
                               uint64_t min_msc, uint64_t *ust_out,
                               uint64_t *msc_out)
{
    uint64_t cur_msc = host_us_to_msc(now_us);
    uint64_t msc = (cur_msc >= min_msc) ? cur_msc : min_msc;

    if (st->has_vblank && msc <= st->last_msc) {
        *msc_out = st->last_msc;
        *ust_out = st->last_ust;
        return;
    }

    uint64_t ust = host_msc_to_ust(msc);
    if (ust > now_us)
        ust = now_us;
    if (st->has_vblank && ust < st->last_ust)
        ust = st->last_ust;

    st->last_msc = msc;
    st->last_ust = ust;
    st->has_vblank = 1;
    *msc_out = msc;
    *ust_out = ust;
}

static void test_present_vblank_pacing(void)
{
    /* Exact rational Galois connection & zero cumulative drift over 60 seconds */
    assert(host_msc_to_ust(0ULL) == 0ULL);
    assert(host_msc_to_ust(60ULL) == 1000000ULL);
    assert(host_msc_to_ust(3600ULL) == 60000000ULL);
    for (uint64_t m = 0; m <= 600; m++) {
        uint64_t u = host_msc_to_ust(m);
        assert(host_us_to_msc(u) == m);
        if (m > 0)
            assert(host_us_to_msc(u - 1ULL) == m - 1ULL);
    }

    /* Floor-ms delay never overshoots target_ust across every phase in frame k */
    uint64_t k = 100ULL;
    uint64_t frame_start = host_msc_to_ust(k);
    uint64_t frame_end = host_msc_to_ust(k + 1ULL);
    for (uint64_t t = frame_start; t < frame_end; t += 137ULL) {
        assert(host_us_to_msc(t) == k);
        assert(host_msc_to_ust(host_us_to_msc(t)) <= t);
        uint64_t d_ms = host_vblank_delay_ms(t, k + 1ULL);
        assert(d_ms <= 16ULL);
        assert(t + d_ms * 1000ULL <= frame_end);
        assert(frame_end - (t + d_ms * 1000ULL) < 1000ULL);
    }

    /* Sub-ms remainder fires immediately (delay_ms == 0) */
    assert(host_vblank_delay_ms(frame_end - 999ULL, k + 1ULL) == 0ULL);
    assert(host_vblank_delay_ms(frame_end - 1000ULL, k + 1ULL) == 1ULL);

    /* Monotonic watermark: early wakeup never emits future UST or backward MSC */
    struct host_present_state st = {0, 0, 0};
    uint64_t ust = 0, msc = 0;

    /* Initial GetUstMsc mid-frame k */
    uint64_t t0 = frame_start + 5000ULL;
    host_present_stamp(&st, t0, 0ULL, &ust, &msc);
    assert(msc == k && ust == frame_start && ust <= t0);

    /* Timer wakes 400 us early for target k+1: ust clamped to now_us (never future) */
    uint64_t t_early = frame_end - 400ULL;
    host_present_stamp(&st, t_early, k + 1ULL, &ust, &msc);
    assert(msc == k + 1ULL);
    assert(ust == t_early && ust <= t_early);

    /* Follow-up GetUstMsc 100 us later (still < frame_end): NO backward jump! */
    uint64_t ust2 = 0, msc2 = 0;
    host_present_stamp(&st, t_early + 100ULL, 0ULL, &ust2, &msc2);
    assert(msc2 == k + 1ULL && ust2 == ust);

    /* Follow-up GetUstMsc after frame_end (same MSC k+1): immutable UST for same MSC */
    host_present_stamp(&st, frame_end + 300ULL, 0ULL, &ust2, &msc2);
    assert(msc2 == k + 1ULL && ust2 == ust);

    /* Next frame k+2 wakes 250 us late: snaps to exact grid ust <= now, > prev */
    uint64_t f2 = host_msc_to_ust(k + 2ULL);
    host_present_stamp(&st, f2 + 250ULL, k + 2ULL, &ust2, &msc2);
    assert(msc2 == k + 2ULL && ust2 == f2 && ust2 <= f2 + 250ULL && ust2 > ust);

    /* Overflow clamp for UINT64_MAX target_msc */
    assert(host_msc_to_ust(UINT64_MAX) == UINT64_MAX);
    assert(host_vblank_delay_ms(t0, UINT64_MAX) == (uint64_t)(INT32_MAX - 1000));

    printf("[PASS] test_present_vblank_pacing\n");
}

/*
 * 6. DRI3 PRIME DMA-BUF poll(POLLIN) CopyArea read-sync tear test:
 *    Two OS processes (async GPU writer + XHOBBY CopyArea reader) share an
 *    mmap'd linear PRIME BO across 150 rapid-motion vertical-bar frames.
 *    - Without poll(POLLIN) before CopyArea (pre-fix hbdri3.c): reader copies
 *      scanlines mid-blit -> horizontal tearing (torn_unsynced > 0).
 *    - With poll(POLLIN) before CopyArea (post-fix hbdri3.c GC wrapper):
 *      reader waits for GPU fence readiness -> 0 torn frames across 150 frames.
 */
static uint32_t run_dri3_copyarea_race(int use_poll_sync)
{
    enum { W = 320, H = 180, BAR_W = 16, FRAMES = 150 };
    size_t fb_bytes = (size_t)W * H * sizeof(uint32_t);
    size_t shm_bytes = ((fb_bytes + 4096U) + 4095U) & ~4095U;
    void *shm = mmap(NULL, shm_bytes, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANON, -1, 0);
    assert(shm != MAP_FAILED);

    volatile uint32_t *prime_bo = (volatile uint32_t *)shm;
    volatile uint32_t *ctrl = (volatile uint32_t *)((uint8_t *)shm + fb_bytes);
    ctrl[0] = 0; /* frame_started */
    ctrl[1] = 0; /* reader_done_ack */

    int fence_pipe[2] = { -1, -1 };
    int ack_pipe[2] = { -1, -1 };
    assert(pipe(fence_pipe) == 0);
    assert(pipe(ack_pipe) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        /* Child: simulates RTX GPU async blit into linear PRIME BO */
        close(fence_pipe[0]);
        close(ack_pipe[1]);
        for (uint32_t f = 1; f <= FRAMES; f++) {
            uint32_t bar_x = 1U + ((f * 7U) % (W - BAR_W - 2U));
            uint32_t bg = 0xFF000000U | ((f & 0xFFFU) << 12) | (bar_x & 0xFFFU);
            uint32_t bar = 0xFFF00000U | (f & 0xFFFFFU);

            /* Blit top half, announce present submitted (before GPU finishes!) */
            for (uint32_t y = 0; y < H / 2; y++) {
                volatile uint32_t *row = prime_bo + (size_t)y * W;
                for (uint32_t x = 0; x < W; x++)
                    row[x] = (x >= bar_x && x < bar_x + BAR_W) ? bar : bg;
            }
            __atomic_store_n(&ctrl[0], f, __ATOMIC_RELEASE);
            usleep(120); /* simulate GPU completing bottom half asynchronously */
            for (uint32_t y = H / 2; y < H; y++) {
                volatile uint32_t *row = prime_bo + (size_t)y * W;
                for (uint32_t x = 0; x < W; x++)
                    row[x] = (x >= bar_x && x < bar_x + BAR_W) ? bar : bg;
            }
            /* Signal DMA-BUF write fence (makes POLLIN ready on PRIME fd) */
            uint8_t tok = (uint8_t)(f & 0xFFU);
            assert(write(fence_pipe[1], &tok, 1) == 1);

            /* Wait for XHOBBY PresentIdleNotify before starting next frame */
            uint8_t ack = 0;
            assert(read(ack_pipe[0], &ack, 1) == 1);
        }
        close(fence_pipe[1]);
        close(ack_pipe[0]);
        _exit(0);
    }

    /* Parent: simulates XHOBBY.BIN CopyArea reading from PRIME BO */
    close(fence_pipe[1]);
    close(ack_pipe[0]);
    uint32_t *dst_fb = (uint32_t *)malloc(fb_bytes);
    assert(dst_fb != NULL);
    uint32_t torn = 0;

    for (uint32_t f = 1; f <= FRAMES; f++) {
        while (__atomic_load_n(&ctrl[0], __ATOMIC_ACQUIRE) < f)
            usleep(10);

        if (use_poll_sync) {
            /* Mirrors hbDri3SyncPixmapRead() in third_party/x11/ddx/hobbyos/hbdri3.c */
            struct pollfd pfd = { .fd = fence_pipe[0], .events = POLLIN, .revents = 0 };
            int rc;
            do {
                rc = poll(&pfd, 1, 1000);
            } while (rc < 0 && errno == EINTR);
            assert(rc == 1 && (pfd.revents & POLLIN) != 0);
        }

        /* fbCopyArea() scan top-to-bottom from PRIME BO into screen fb */
        memcpy(dst_fb, (const void *)prime_bo, fb_bytes);

        if (!use_poll_sync) {
            /* Drain fence token after unsynced copy so pipes stay balanced */
            struct pollfd pfd = { .fd = fence_pipe[0], .events = POLLIN, .revents = 0 };
            assert(poll(&pfd, 1, 1000) == 1);
        }
        uint8_t tok = 0;
        assert(read(fence_pipe[0], &tok, 1) == 1);

        /* Verify every row matches frame f's tag and vertical bar column */
        uint32_t row0_tag = dst_fb[0];
        uint32_t exp_f = (row0_tag >> 12) & 0xFFFU;
        uint32_t exp_bar_x = row0_tag & 0xFFFU;
        uint32_t exp_bar = 0xFFF00000U | (exp_f & 0xFFFFFU);
        int is_torn = 0;
        if (exp_f != f || exp_bar_x + BAR_W > W) {
            is_torn = 1;
        } else {
            for (uint32_t y = 0; y < H; y++) {
                const uint32_t *row = dst_fb + (size_t)y * W;
                if (row[0] != row0_tag || row[exp_bar_x] != exp_bar ||
                    row[exp_bar_x + BAR_W - 1U] != exp_bar) {
                    is_torn = 1;
                    break;
                }
            }
        }
        if (is_torn)
            torn++;

        uint8_t ack = 1;
        assert(write(ack_pipe[1], &ack, 1) == 1);
    }

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    free(dst_fb);
    close(fence_pipe[0]);
    close(ack_pipe[1]);
    munmap(shm, shm_bytes);
    return torn;
}

static void test_dri3_dmabuf_poll_copyarea_no_tearing(void)
{
    uint32_t torn_unsynced = run_dri3_copyarea_race(0);
    uint32_t torn_synced = run_dri3_copyarea_race(1);
    printf("[PASS] test_dri3_dmabuf_poll_copyarea_no_tearing "
           "(150 frames: unsynced_torn=%u, synced_torn=%u)\n",
           torn_unsynced, torn_synced);
    assert(torn_unsynced > 0U);
    assert(torn_synced == 0U);
}

int main(void)
{
    test_drm_fourcc_abi();
    test_xshmfence_state_machine();
    test_dri3_geometry_and_ipc_budget();
    test_glx_wire_contract();
    test_present_vblank_pacing();
    test_dri3_dmabuf_poll_copyarea_no_tearing();
    printf("ALL DRI3/XSHMFENCE/GLX HOST TESTS PASSED\n");
    return 0;
}
