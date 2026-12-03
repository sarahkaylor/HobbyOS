/*
 * dri3_xshmfence_test.c -- Portable host unit tests for HobbyOS X11 DRI3 v1.2,
 * drm_fourcc.h constants, xshmfence wire state machine (Debian 13
 * libxshmfence.so.1 binary layout), and SCM_RIGHTS K_IPC_MAX_FDS budget.
 */
#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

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

    /* GLX_PBUFFER_BIT contract (matches hbGlxAddFBConfig):
     * Single-buffered (db=0) FBConfigs must NOT advertise GLX_PBUFFER_BIT so
     * glXChooseFBConfig(GLX_DRAWABLE_TYPE=GLX_PBUFFER_BIT) with
     * GLX_DOUBLEBUFFER=DONT_CARE (GLX 1.4 fbconfig_compare sorts db=0 before
     * db=1) always selects a double-buffered config for ANGLE's shared context
     * rather than forcing GL_DRAW_BUFFER=GL_FRONT on db=1 windows. */
    struct {
        uint32_t id;
        uint32_t db;
        uint32_t depth;
        uint32_t drawable_type;
    } cfgs[4];
    const uint32_t depths[2] = { 0, 24 };
    int idx = 0;
    for (int db = 1; db >= 0; db--) {
        for (int k = 0; k < 2; k++) {
            cfgs[idx].id = 0x100U + (uint32_t)idx;
            cfgs[idx].db = (uint32_t)db;
            cfgs[idx].depth = depths[k];
            cfgs[idx].drawable_type = GLX_WINDOW_BIT_TOK | GLX_PIXMAP_BIT_TOK |
                                      (db ? GLX_PBUFFER_BIT_TOK : 0U);
            idx++;
        }
    }
    /* Simulate GLX 1.4 fbconfig_compare for GLX_DRAWABLE_TYPE=GLX_PBUFFER_BIT
     * (db=0 preferred over db=1, smaller depth preferred over larger depth). */
    int best = -1;
    for (int i = 0; i < 4; i++) {
        if ((cfgs[i].drawable_type & GLX_PBUFFER_BIT_TOK) == 0)
            continue;
        if (best < 0 ||
            cfgs[i].db < cfgs[best].db ||
            (cfgs[i].db == cfgs[best].db && cfgs[i].depth < cfgs[best].depth)) {
            best = i;
        }
    }
    assert(best == 0);
    assert(cfgs[best].id == 0x100U && cfgs[best].db == 1);
    /* Single-buffered window/pixmap configs remain available for explicit db=0 queries. */
    assert(cfgs[2].db == 0 &&
           cfgs[2].drawable_type == (GLX_WINDOW_BIT_TOK | GLX_PIXMAP_BIT_TOK));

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

int main(void)
{
    test_drm_fourcc_abi();
    test_xshmfence_state_machine();
    test_dri3_geometry_and_ipc_budget();
    test_glx_wire_contract();
    test_present_vblank_pacing();
    printf("ALL DRI3/XSHMFENCE/GLX HOST TESTS PASSED\n");
    return 0;
}
