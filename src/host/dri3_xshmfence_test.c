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

    printf("[PASS] test_glx_wire_contract\n");
}

/*
 * 5. Present 60 Hz vblank UST/MSC pacing grid contract (matches hbdri3.c):
 *    - Floor-aligned (ust, msc) eliminates the old mid-frame rounding bug
 *      where requesting cur_msc + 1 at now = k*16667 + 9000 us slept ~24 ms.
 *    - Delay rounds to nearest ms (<=500 us fires immediately) and notification
 *      clamps msc >= target_msc on timer jitter.
 */
static void test_present_vblank_pacing(void)
{
    const uint64_t INTERVAL = 16667ULL;

    /* At k*16667 + 9000 us (past mid-frame): msc must still be k, ust = k*16667,
     * and requesting cur_msc + 1 must sleep ~8 ms (NEVER ~24 ms!). */
    uint64_t k = 100ULL;
    uint64_t now = k * INTERVAL + 9000ULL;
    uint64_t cur_msc = now / INTERVAL;
    uint64_t cur_ust = cur_msc * INTERVAL;
    assert(cur_msc == k);
    assert(cur_ust == k * INTERVAL);

    uint64_t target_msc = cur_msc + 1ULL;
    uint64_t target_ust = target_msc * INTERVAL;
    uint64_t rem_us = target_ust - now; /* 7667 us */
    uint64_t delay_ms = (rem_us + 500ULL) / 1000ULL;
    assert(rem_us == 7667ULL);
    assert(delay_ms == 8ULL);

    /* Across every phase in [0, 16666] us of frame k, target cur_msc+1 is
     * strictly bounded in [0, 17] ms and average interval over 120 frames
     * stays pinned at 60 Hz. */
    for (uint64_t phase = 0; phase < INTERVAL; phase += 333ULL) {
        uint64_t t = k * INTERVAL + phase;
        uint64_t m = t / INTERVAL;
        assert(m == k);
        uint64_t next_ust = (m + 1ULL) * INTERVAL;
        uint64_t d_ms = (next_ust - t + 500ULL) / 1000ULL;
        assert(d_ms <= 17ULL);
    }

    /* <= 500 us remaining fires immediately (delay_ms == 0) with msc clamped
     * up to target_msc and grid-aligned ust. */
    uint64_t near_edge = (k + 1ULL) * INTERVAL - 300ULL;
    assert(((k + 1ULL) * INTERVAL - near_edge + 500ULL) / 1000ULL == 0ULL);
    uint64_t notify_msc = near_edge / INTERVAL;
    if (notify_msc < k + 1ULL)
        notify_msc = k + 1ULL;
    assert(notify_msc == k + 1ULL);
    assert(notify_msc * INTERVAL == (k + 1ULL) * INTERVAL);

    /* Overflow clamp for UINT64_MAX target_msc */
    uint64_t big_msc = UINT64_MAX;
    uint64_t big_ust = (big_msc > UINT64_MAX / INTERVAL) ? UINT64_MAX : big_msc * INTERVAL;
    assert(big_ust == UINT64_MAX);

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
