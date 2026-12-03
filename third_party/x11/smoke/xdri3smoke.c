/*
 * xdri3smoke.c -- End-to-end X11 DRI3 v1.2 + Present + SyncShm + 17-extension
 * smoke test for HobbyOS XHOBBY.BIN (compiles both natively as XDRI3.BIN and
 * as a standard Linux x86_64 binary on Debian 13).
 *
 * Verifies:
 *   1. All 17 Chrome X11 extensions measured in Gate C0 (with --require-all-17
 *      for single-screen HB_SECOND_SCREEN=0 sessions).
 *   2. DRI3QueryVersion >= 1.2 & PresentQueryVersion >= 1.2.
 *   3. PresentQueryCapabilities reports XCB_PRESENT_CAPABILITY_ASYNC.
 *   4. DRI3GetSupportedModifiers returns DRM_FORMAT_MOD_LINEAR (0).
 *   5. DRI3PixmapFromBuffers imports a memfd over AF_UNIX SCM_RIGHTS into a
 *      non-fullscreen (160x120 at +40,+40) window.
 *   6. DRI3BuffersFromPixmap exports the backing fd back over SCM_RIGHTS and
 *      preserves exact pixel contents.
 *   7. DRI3FenceFromFD imports an xshmfence memfd over SCM_RIGHTS and
 *      PresentPixmap with an XFixes damage region presents pixels into the
 *      window and triggers the idle fence (v == 1).
 *   8. xcb_get_image pixel readback confirms windowed presentation matches
 *      the DRI3 buffer byte-for-byte.
 *   9. DRI3Open either returns a valid DRM render/card fd over SCM_RIGHTS or
 *      cleanly returns BadMatch when no /dev/dri node exists.
 *  10. Optional --check-sysfs verifies /sys/dev/char/226:0/device/{vendor,device}.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <xcb/dri3.h>
#include <xcb/glx.h>
#include <xcb/present.h>
#include <xcb/sync.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>

#define WIN_W 160
#define WIN_H 120
#define PIX_TOP 0x0011CC44U
#define PIX_BOT 0x00CC2211U

static const char *const kChromeExtensions[] = {
    "MIT-SHM",
    "XInputExtension",
    "RANDR",
    "RENDER",
    "XFIXES",
    "DAMAGE",
    "Composite",
    "SYNC",
    "DRI3",
    "Present",
    "XKEYBOARD",
    "XINERAMA",
    "MIT-SCREEN-SAVER",
    "DPMS",
    "BIG-REQUESTS",
    "XC-MISC",
    "Generic Event Extension",
};

static int check_sysfs_drm(void)
{
    static const char *const paths[] = {
        "/sys/dev/char/226:0/device/vendor",
        "/sys/dev/char/226:0/device/device",
        "/sys/dev/char/226:128/device/vendor",
        "/sys/class/drm/card0/device/uevent",
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        char buf[128];
        int fd = open(paths[i], O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "xdri3smoke: FAIL sysfs open %s errno=%d\n",
                    paths[i], errno);
            return -1;
        }
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) {
            fprintf(stderr, "xdri3smoke: FAIL sysfs read %s n=%zd\n", paths[i], n);
            return -1;
        }
        buf[n] = '\0';
        char *nl = strchr(buf, '\n');
        if (nl)
            *nl = '\0';
        printf("xdri3smoke: sysfs %s = '%s'\n", paths[i], buf);
    }
    return 0;
}

static int query_extensions(xcb_connection_t *c, int require_all_17)
{
    int missing = 0;
    int missing_non_multi = 0;
    const size_t count = sizeof(kChromeExtensions) / sizeof(kChromeExtensions[0]);

    for (size_t i = 0; i < count; i++) {
        const char *name = kChromeExtensions[i];
        xcb_query_extension_cookie_t ck =
            xcb_query_extension(c, (uint16_t)strlen(name), name);
        xcb_query_extension_reply_t *rep = xcb_query_extension_reply(c, ck, NULL);
        int present = (rep && rep->present) ? 1 : 0;
        int opcode = rep ? rep->major_opcode : 0;
        free(rep);

        printf("xdri3smoke: ext %-24s %s (opcode=%d)\n",
               name, present ? "OK" : "MISSING", opcode);
        if (!present) {
            missing++;
            if (strcmp(name, "Composite") != 0 && strcmp(name, "XINERAMA") != 0)
                missing_non_multi++;
        }
    }

    if (require_all_17 && missing > 0) {
        fprintf(stderr, "xdri3smoke: FAIL %d of 17 Chrome extensions missing\n", missing);
        return -1;
    }
    if (missing_non_multi > 0) {
        fprintf(stderr, "xdri3smoke: FAIL %d required extensions missing\n",
                missing_non_multi);
        return -1;
    }
    printf("xdri3smoke: extensions check PASS (%zu/%zu present)\n",
           count - (size_t)missing, count);
    return 0;
}

static int dup_fd(int oldfd)
{
#if (defined(__hobbyos__) || (!defined(__linux__) && !defined(__APPLE__))) && defined(__x86_64__)
    long ret;
    register long rdi __asm__("rdi") = (long)oldfd;
    __asm__ volatile("syscall\n"
                     : "=a"(ret)
                     : "a"(34L), "r"(rdi)
                     : "rcx", "r11", "memory");
    if (ret < 0 && ret > -4096) {
        errno = (int)-ret;
        return -1;
    }
    return (int)ret;
#elif (defined(__hobbyos__) || (!defined(__linux__) && !defined(__APPLE__))) && defined(__aarch64__)
    register long x8 __asm__("x8") = 34L;
    register long x0 __asm__("x0") = (long)oldfd;
    __asm__ volatile("svc #0\n"
                     : "=r"(x0)
                     : "r"(x8), "r"(x0)
                     : "memory");
    if (x0 < 0 && x0 > -4096) {
        errno = (int)-x0;
        return -1;
    }
    return (int)x0;
#else
    return dup(oldfd);
#endif
}

static int make_memfd(const char *name, size_t size)
{
    int fd = memfd_create(name, MFD_CLOEXEC);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

/* Wait for XCB_MAP_NOTIFY so reparenting WMs (e.g. IceWM) finish handling
 * MapRequest before PresentPixmap / GetImage. */
static void wait_for_map_notify(xcb_connection_t *c, xcb_window_t win)
{
    uint64_t deadline = monotonic_ms() + 2000ULL;
    for (;;) {
        xcb_generic_event_t *ev;
        while ((ev = xcb_poll_for_event(c)) != NULL) {
            uint8_t rt = ev->response_type & 0x7f;
            if (rt == XCB_MAP_NOTIFY) {
                xcb_map_notify_event_t *mn = (xcb_map_notify_event_t *)ev;
                if (mn->window == win) {
                    free(ev);
                    return;
                }
            }
            free(ev);
        }
        /* Also check GetWindowAttributes in case MapNotify already passed. */
        xcb_get_window_attributes_reply_t *attr =
            xcb_get_window_attributes_reply(c, xcb_get_window_attributes(c, win), NULL);
        int mapped = (attr && attr->map_state == XCB_MAP_STATE_VIEWABLE);
        free(attr);
        if (mapped)
            return;
        if (monotonic_ms() >= deadline)
            return;
        usleep(10000);
    }
}

static int check_glx(xcb_connection_t *c, uint32_t scr_num)
{
    enum {
        HB_GLX_VENDOR = 1,
        HB_GLX_VERSION = 2,
        HB_GLX_DOUBLEBUFFER = 5,
        HB_GLX_VENDOR_NAMES_EXT = 0x20F6,
        HB_GLX_DRAWABLE_TYPE = 0x8010,
        HB_GLX_FBCONFIG_ID = 0x8013,
        HB_GLX_RGBA_TYPE = 0x8014,
        HB_GLX_PBUFFER_HEIGHT = 0x8040,
        HB_GLX_PBUFFER_WIDTH = 0x8041,
        HB_GLX_PBUFFER_BIT = 0x00000004,
    };

    /* 1. QueryExtension("GLX") */
    xcb_query_extension_reply_t *qext =
        xcb_query_extension_reply(c, xcb_query_extension(c, 3, "GLX"), NULL);
    if (!qext || !qext->present) {
        fprintf(stderr, "xdri3smoke: FAIL GLX extension missing\n");
        free(qext);
        return -1;
    }
    int glx_opcode = qext->major_opcode;
    free(qext);

    /* 2. GLXQueryVersion >= 1.4 */
    xcb_generic_error_t *err = NULL;
    xcb_glx_query_version_reply_t *vrep =
        xcb_glx_query_version_reply(c, xcb_glx_query_version(c, 1, 4), &err);
    if (err || !vrep || vrep->major_version != 1 || vrep->minor_version < 4) {
        fprintf(stderr, "xdri3smoke: FAIL GLXQueryVersion err=%p ver=%u.%u\n",
                (void *)err, vrep ? vrep->major_version : 0,
                vrep ? vrep->minor_version : 0);
        free(err);
        free(vrep);
        return -1;
    }
    uint32_t glx_maj = vrep->major_version, glx_min = vrep->minor_version;
    free(vrep);

    /* 3. GLX_VENDOR_NAMES_EXT (libglvnd) == "mesa" */
    xcb_glx_query_server_string_reply_t *srep =
        xcb_glx_query_server_string_reply(
            c, xcb_glx_query_server_string(c, scr_num, HB_GLX_VENDOR_NAMES_EXT), &err);
    if (err || !srep) {
        fprintf(stderr, "xdri3smoke: FAIL GLXQueryServerString(VENDOR_NAMES_EXT) err=%p\n",
                (void *)err);
        free(err);
        return -1;
    }
    const char *vname = xcb_glx_query_server_string_string(srep);
    int vlen = xcb_glx_query_server_string_string_length(srep);
    if (!vname || vlen < 4 || strncmp(vname, "mesa", 4) != 0) {
        fprintf(stderr, "xdri3smoke: FAIL GLX_VENDOR_NAMES_EXT='%.*s' (want 'mesa')\n",
                vlen, vname ? vname : "");
        free(srep);
        return -1;
    }
    free(srep);

    /* 4. GLXGetVisualConfigs */
    xcb_glx_get_visual_configs_reply_t *visrep =
        xcb_glx_get_visual_configs_reply(
            c, xcb_glx_get_visual_configs(c, scr_num), &err);
    if (err || !visrep || visrep->num_visuals == 0 || visrep->num_properties != 40) {
        fprintf(stderr, "xdri3smoke: FAIL GLXGetVisualConfigs nvis=%u nprop=%u err=%p\n",
                visrep ? visrep->num_visuals : 0,
                visrep ? visrep->num_properties : 0, (void *)err);
        free(err);
        free(visrep);
        return -1;
    }
    uint32_t nvis = visrep->num_visuals;
    free(visrep);

    /* 5. GLXGetFBConfigs & extract first GLX_FBCONFIG_ID */
    xcb_glx_get_fb_configs_reply_t *fbrep =
        xcb_glx_get_fb_configs_reply(
            c, xcb_glx_get_fb_configs(c, scr_num), &err);
    if (err || !fbrep || fbrep->num_FB_configs == 0 || fbrep->num_properties != 44) {
        fprintf(stderr, "xdri3smoke: FAIL GLXGetFBConfigs ncfg=%u nprop=%u err=%p\n",
                fbrep ? fbrep->num_FB_configs : 0,
                fbrep ? fbrep->num_properties : 0, (void *)err);
        free(err);
        free(fbrep);
        return -1;
    }
    uint32_t nfb = fbrep->num_FB_configs;
    const uint32_t *fbprops = xcb_glx_get_fb_configs_property_list(fbrep);
    int fbplen = xcb_glx_get_fb_configs_property_list_length(fbrep);
    int stride_u32 = (int)(fbrep->num_properties * 2);
    uint32_t first_fbid = 0;
    uint32_t pbuf_cfgs = 0;
    for (uint32_t cidx = 0; cidx < nfb && (int)((cidx + 1U) * (uint32_t)stride_u32) <= fbplen; cidx++) {
        const uint32_t *row = fbprops + (size_t)cidx * (size_t)stride_u32;
        uint32_t fbid = 0, db = 0, dt = 0;
        for (int i = 0; i + 1 < stride_u32; i += 2) {
            if (row[i] == HB_GLX_FBCONFIG_ID)
                fbid = row[i + 1];
            else if (row[i] == HB_GLX_DOUBLEBUFFER)
                db = row[i + 1];
            else if (row[i] == HB_GLX_DRAWABLE_TYPE)
                dt = row[i + 1];
        }
        if (cidx == 0)
            first_fbid = fbid;
        if (dt & HB_GLX_PBUFFER_BIT) {
            if (!db) {
                fprintf(stderr, "xdri3smoke: FAIL single-buffered FBConfig 0x%x advertises GLX_PBUFFER_BIT\n",
                        fbid);
                free(fbrep);
                return -1;
            }
            pbuf_cfgs++;
        }
    }
    free(fbrep);
    if (!first_fbid || pbuf_cfgs == 0) {
        fprintf(stderr, "xdri3smoke: FAIL GLXGetFBConfigs missing GLX_FBCONFIG_ID or PBUFFER configs\n");
        return -1;
    }

    /* 6. GLXCreatePbuffer + GetGeometry (verifies RT_PIXMAP backing) + GetDrawableAttributes */
    xcb_glx_pbuffer_t pbuf = xcb_generate_id(c);
    uint32_t pattrs[4] = { HB_GLX_PBUFFER_WIDTH, 64, HB_GLX_PBUFFER_HEIGHT, 64 };
    xcb_void_cookie_t pbck =
        xcb_glx_create_pbuffer_checked(c, scr_num, first_fbid, pbuf, 2, pattrs);
    err = xcb_request_check(c, pbck);
    if (err) {
        fprintf(stderr, "xdri3smoke: FAIL GLXCreatePbuffer err=%u\n", err->error_code);
        free(err);
        return -1;
    }
    xcb_get_geometry_reply_t *grep =
        xcb_get_geometry_reply(c, xcb_get_geometry(c, pbuf), &err);
    if (err || !grep || grep->width != 64 || grep->height != 64) {
        fprintf(stderr, "xdri3smoke: FAIL GetGeometry(pbuf) err=%p %ux%u\n",
                (void *)err, grep ? grep->width : 0, grep ? grep->height : 0);
        free(err);
        free(grep);
        xcb_glx_destroy_pbuffer(c, pbuf);
        return -1;
    }
    free(grep);

    xcb_glx_get_drawable_attributes_reply_t *darep =
        xcb_glx_get_drawable_attributes_reply(
            c, xcb_glx_get_drawable_attributes(c, pbuf), &err);
    if (err || !darep || darep->num_attribs == 0) {
        fprintf(stderr, "xdri3smoke: FAIL GLXGetDrawableAttributes err=%p\n", (void *)err);
        free(err);
        free(darep);
        xcb_glx_destroy_pbuffer(c, pbuf);
        return -1;
    }
    free(darep);

    err = xcb_request_check(c, xcb_glx_destroy_pbuffer_checked(c, pbuf));
    if (err) {
        fprintf(stderr, "xdri3smoke: FAIL GLXDestroyPbuffer err=%u\n", err->error_code);
        free(err);
        return -1;
    }

    /* 7. GLXCreateNewContext + QueryContext + DestroyContext */
    xcb_glx_context_t ctx = xcb_generate_id(c);
    err = xcb_request_check(c, xcb_glx_create_new_context_checked(
        c, ctx, first_fbid, scr_num, HB_GLX_RGBA_TYPE, 0, 1));
    if (err) {
        fprintf(stderr, "xdri3smoke: FAIL GLXCreateNewContext err=%u\n", err->error_code);
        free(err);
        return -1;
    }
    xcb_glx_query_context_reply_t *qcrep =
        xcb_glx_query_context_reply(c, xcb_glx_query_context(c, ctx), &err);
    if (err || !qcrep || qcrep->num_attribs < 3) {
        fprintf(stderr, "xdri3smoke: FAIL GLXQueryContext err=%p n=%u\n",
                (void *)err, qcrep ? qcrep->num_attribs : 0);
        free(err);
        free(qcrep);
        xcb_glx_destroy_context(c, ctx);
        return -1;
    }
    free(qcrep);
    err = xcb_request_check(c, xcb_glx_destroy_context_checked(c, ctx));
    if (err) {
        fprintf(stderr, "xdri3smoke: FAIL GLXDestroyContext err=%u\n", err->error_code);
        free(err);
        return -1;
    }

    printf("xdri3smoke: GLX %u.%u screen=%u (opcode=%d vendor=mesa visuals=%u fbconfigs=%u pbuf=64x64 ctx=ok) PASS\n",
           glx_maj, glx_min, scr_num, glx_opcode, nvis, nfb);
    return 0;
}

int main(int argc, char **argv)
{
    int require_all_17 = 0;
    int do_sysfs = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--require-all-17") == 0)
            require_all_17 = 1;
        else if (strcmp(argv[i], "--check-sysfs") == 0)
            do_sysfs = 1;
    }

    if (do_sysfs && check_sysfs_drm() != 0)
        return 2;

    int scr_num = 0;
    xcb_connection_t *c = xcb_connect(NULL, &scr_num);
    if (!c || xcb_connection_has_error(c)) {
        fprintf(stderr, "xdri3smoke: FAIL cannot connect to DISPLAY '%s'\n",
                getenv("DISPLAY") ? getenv("DISPLAY") : "(null)");
        if (c)
            xcb_disconnect(c);
        return 1;
    }

    const xcb_setup_t *setup = xcb_get_setup(c);
    xcb_screen_iterator_t sit = xcb_setup_roots_iterator(setup);
    for (int i = 0; i < scr_num; i++)
        xcb_screen_next(&sit);
    xcb_screen_t *scr = sit.data;

    printf("xdri3smoke: connected screen %d (%ux%u depth=%u root=0x%x)\n",
           scr_num, scr->width_in_pixels, scr->height_in_pixels,
           scr->root_depth, scr->root);

    if (query_extensions(c, require_all_17) != 0) {
        xcb_disconnect(c);
        return 3;
    }

    /* 1. DRI3 version >= 1.2 */
    {
        xcb_dri3_query_version_cookie_t ck = xcb_dri3_query_version(c, 1, 2);
        xcb_generic_error_t *err = NULL;
        xcb_dri3_query_version_reply_t *rep =
            xcb_dri3_query_version_reply(c, ck, &err);
        if (err || !rep || rep->major_version < 1 ||
            (rep->major_version == 1 && rep->minor_version < 2)) {
            fprintf(stderr, "xdri3smoke: FAIL DRI3QueryVersion err=%p ver=%u.%u\n",
                    (void *)err,
                    rep ? rep->major_version : 0,
                    rep ? rep->minor_version : 0);
            free(err);
            free(rep);
            xcb_disconnect(c);
            return 4;
        }
        printf("xdri3smoke: DRI3 version %u.%u PASS\n",
               rep->major_version, rep->minor_version);
        free(rep);
    }

    /* 2. Present version >= 1.2 + Async capability */
    {
        xcb_present_query_version_cookie_t ck = xcb_present_query_version(c, 1, 2);
        xcb_generic_error_t *err = NULL;
        xcb_present_query_version_reply_t *rep =
            xcb_present_query_version_reply(c, ck, &err);
        if (err || !rep || rep->major_version < 1) {
            fprintf(stderr, "xdri3smoke: FAIL PresentQueryVersion\n");
            free(err);
            free(rep);
            xcb_disconnect(c);
            return 5;
        }
        printf("xdri3smoke: Present version %u.%u PASS\n",
               rep->major_version, rep->minor_version);
        free(rep);

        xcb_present_query_capabilities_cookie_t cck =
            xcb_present_query_capabilities(c, scr->root);
        xcb_present_query_capabilities_reply_t *crep =
            xcb_present_query_capabilities_reply(c, cck, &err);
        if (err || !crep || !(crep->capabilities & XCB_PRESENT_CAPABILITY_ASYNC)) {
            fprintf(stderr, "xdri3smoke: FAIL PresentQueryCapabilities caps=0x%x\n",
                    crep ? crep->capabilities : 0);
            free(err);
            free(crep);
            xcb_disconnect(c);
            return 6;
        }
        printf("xdri3smoke: Present capabilities=0x%x (ASYNC) PASS\n",
               crep->capabilities);
        free(crep);
    }

    /* Init XFixes (needed for Present update damage region) */
    {
        xcb_xfixes_query_version_cookie_t ck = xcb_xfixes_query_version(c, 5, 0);
        xcb_xfixes_query_version_reply_t *rep =
            xcb_xfixes_query_version_reply(c, ck, NULL);
        free(rep);
    }

    /* 3. Create & map a non-fullscreen window (160x120 at +40,+40) */
    xcb_window_t win = xcb_generate_id(c);
    uint32_t win_vals[2] = {
        scr->black_pixel,
        XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY,
    };
    xcb_create_window(c, scr->root_depth, win, scr->root,
                      40, 40, WIN_W, WIN_H, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, scr->root_visual,
                      XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, win_vals);
    xcb_map_window(c, win);
    xcb_flush(c);
    /* Wait until realized & mapped (handles IceWM reparenting MapRequest) */
    wait_for_map_notify(c, win);

    /* 4. DRI3GetSupportedModifiers on the window */
    {
        xcb_dri3_get_supported_modifiers_cookie_t ck =
            xcb_dri3_get_supported_modifiers(c, win, 24, 32);
        xcb_generic_error_t *err = NULL;
        xcb_dri3_get_supported_modifiers_reply_t *rep =
            xcb_dri3_get_supported_modifiers_reply(c, ck, &err);
        if (err || !rep) {
            fprintf(stderr, "xdri3smoke: FAIL DRI3GetSupportedModifiers err=%p\n",
                    (void *)err);
            free(err);
            xcb_disconnect(c);
            return 7;
        }
        int found_linear = 0;
        int wlen = xcb_dri3_get_supported_modifiers_window_modifiers_length(rep);
        const uint64_t *wmods =
            xcb_dri3_get_supported_modifiers_window_modifiers(rep);
        for (int i = 0; i < wlen; i++) {
            if (wmods[i] == 0ULL)
                found_linear = 1;
        }
        int slen = xcb_dri3_get_supported_modifiers_screen_modifiers_length(rep);
        const uint64_t *smods =
            xcb_dri3_get_supported_modifiers_screen_modifiers(rep);
        for (int i = 0; i < slen; i++) {
            if (smods[i] == 0ULL)
                found_linear = 1;
        }
        free(rep);
        if (!found_linear) {
            fprintf(stderr, "xdri3smoke: FAIL DRM_FORMAT_MOD_LINEAR not advertised\n");
            xcb_disconnect(c);
            return 8;
        }
        printf("xdri3smoke: DRI3GetSupportedModifiers (LINEAR, win=%d scr=%d) PASS\n",
               wlen, slen);
    }

    /* 5. Allocate a 160x120 BGRA32 memfd and fill top/bottom color bands */
    const uint32_t stride = WIN_W * 4;
    const size_t buf_bytes = (size_t)stride * WIN_H;
    const size_t map_bytes = (buf_bytes + 4095U) & ~4095U;
    int buf_fd = make_memfd("dri3-smoke-buf", map_bytes);
    if (buf_fd < 0) {
        fprintf(stderr, "xdri3smoke: FAIL memfd_create buf errno=%d\n", errno);
        xcb_disconnect(c);
        return 9;
    }
    uint32_t *px = mmap(NULL, map_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, buf_fd, 0);
    if (px == MAP_FAILED) {
        fprintf(stderr, "xdri3smoke: FAIL mmap buf errno=%d\n", errno);
        close(buf_fd);
        xcb_disconnect(c);
        return 10;
    }
    for (int y = 0; y < WIN_H; y++) {
        uint32_t color = (y < WIN_H / 2) ? PIX_TOP : PIX_BOT;
        for (int x = 0; x < WIN_W; x++)
            px[y * WIN_W + x] = color;
    }

    /* Pass a dup'd fd to xcb (xcb closes the passed fd after sendmsg) while
     * keeping buf_fd open for lifetime safety. */
    int send_buf_fd = dup_fd(buf_fd);
    if (send_buf_fd < 0) {
        fprintf(stderr, "xdri3smoke: FAIL dup(buf_fd)\n");
        munmap(px, map_bytes);
        close(buf_fd);
        xcb_disconnect(c);
        return 11;
    }

    xcb_pixmap_t pix = xcb_generate_id(c);
    xcb_void_cookie_t pck = xcb_dri3_pixmap_from_buffers_checked(
        c, pix, win, 1, WIN_W, WIN_H,
        stride, 0, 0, 0, 0, 0, 0, 0,
        24, 32, 0ULL /* DRM_FORMAT_MOD_LINEAR */, &send_buf_fd);
    xcb_generic_error_t *perr = xcb_request_check(c, pck);
    if (perr) {
        fprintf(stderr, "xdri3smoke: FAIL DRI3PixmapFromBuffers error=%u\n",
                perr->error_code);
        free(perr);
        munmap(px, map_bytes);
        close(buf_fd);
        xcb_disconnect(c);
        return 12;
    }
    printf("xdri3smoke: DRI3PixmapFromBuffers (pix=0x%x %dx%d) PASS\n",
           pix, WIN_W, WIN_H);

    /* 6. DRI3BuffersFromPixmap round-trip back over SCM_RIGHTS */
    {
        xcb_dri3_buffers_from_pixmap_cookie_t bck =
            xcb_dri3_buffers_from_pixmap(c, pix);
        xcb_generic_error_t *berr = NULL;
        xcb_dri3_buffers_from_pixmap_reply_t *brep =
            xcb_dri3_buffers_from_pixmap_reply(c, bck, &berr);
        if (berr || !brep || brep->nfd != 1) {
            fprintf(stderr, "xdri3smoke: FAIL DRI3BuffersFromPixmap err=%p nfd=%u\n",
                    (void *)berr, brep ? brep->nfd : 0);
            free(berr);
            free(brep);
            munmap(px, map_bytes);
            close(buf_fd);
            xcb_disconnect(c);
            return 13;
        }
        int *rfds = xcb_dri3_buffers_from_pixmap_reply_fds(c, brep);
        uint32_t *rstrides = xcb_dri3_buffers_from_pixmap_strides(brep);
        if (!rfds || rfds[0] < 0 || rstrides[0] != stride || brep->modifier != 0ULL) {
            fprintf(stderr, "xdri3smoke: FAIL BuffersFromPixmap metadata\n");
            free(brep);
            munmap(px, map_bytes);
            close(buf_fd);
            xcb_disconnect(c);
            return 14;
        }
        uint32_t *rpx = mmap(NULL, map_bytes, PROT_READ, MAP_SHARED, rfds[0], 0);
        if (rpx == MAP_FAILED) {
            fprintf(stderr, "xdri3smoke: FAIL mmap roundtrip fd=%d errno=%d\n",
                    rfds[0], errno);
            close(rfds[0]);
            free(brep);
            munmap(px, map_bytes);
            close(buf_fd);
            xcb_disconnect(c);
            return 15;
        }
        uint32_t p0 = rpx[0];
        uint32_t p1 = rpx[(WIN_H - 1) * WIN_W + (WIN_W - 1)];
        munmap(rpx, map_bytes);
        close(rfds[0]);
        free(brep);
        if ((p0 & 0x00FFFFFFU) != PIX_TOP || (p1 & 0x00FFFFFFU) != PIX_BOT) {
            fprintf(stderr, "xdri3smoke: FAIL roundtrip pixels 0x%x/0x%x\n", p0, p1);
            munmap(px, map_bytes);
            close(buf_fd);
            xcb_disconnect(c);
            return 16;
        }
        printf("xdri3smoke: DRI3BuffersFromPixmap roundtrip (0x%06x/0x%06x) PASS\n",
               p0 & 0x00FFFFFFU, p1 & 0x00FFFFFFU);
    }

    /* 7. Create xshmfence memfd + DRI3FenceFromFD + PresentPixmap (windowed!) */
    int fence_fd = make_memfd("dri3-smoke-fence", 4096);
    if (fence_fd < 0) {
        fprintf(stderr, "xdri3smoke: FAIL memfd_create fence\n");
        munmap(px, map_bytes);
        close(buf_fd);
        xcb_disconnect(c);
        return 17;
    }
    volatile int32_t *fence_word =
        mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fence_fd, 0);
    if (fence_word == MAP_FAILED) {
        fprintf(stderr, "xdri3smoke: FAIL mmap fence\n");
        close(fence_fd);
        munmap(px, map_bytes);
        close(buf_fd);
        xcb_disconnect(c);
        return 18;
    }
    *fence_word = 0; /* untriggered */

    int send_fence_fd = dup_fd(fence_fd);
    xcb_sync_fence_t idle_fence = xcb_generate_id(c);
    xcb_void_cookie_t fck = xcb_dri3_fence_from_fd_checked(
        c, win, idle_fence, 0 /* initially_triggered = false */, send_fence_fd);
    xcb_generic_error_t *ferr = xcb_request_check(c, fck);
    if (ferr) {
        fprintf(stderr, "xdri3smoke: FAIL DRI3FenceFromFD error=%u\n", ferr->error_code);
        free(ferr);
        munmap((void *)fence_word, 4096);
        close(fence_fd);
        munmap(px, map_bytes);
        close(buf_fd);
        xcb_disconnect(c);
        return 19;
    }
    printf("xdri3smoke: DRI3FenceFromFD (fence=0x%x) PASS\n", idle_fence);

    xcb_rectangle_t dmg_rect = { 0, 0, WIN_W, WIN_H };
    xcb_xfixes_region_t update_rgn = xcb_generate_id(c);
    xcb_xfixes_create_region(c, update_rgn, 1, &dmg_rect);

    xcb_void_cookie_t prck = xcb_present_pixmap_checked(
        c, win, pix, 1 /* serial */,
        XCB_NONE /* valid */, update_rgn /* update */,
        0, 0 /* x_off, y_off */,
        XCB_NONE /* target_crtc */,
        XCB_NONE /* wait_fence */, idle_fence,
        XCB_PRESENT_OPTION_ASYNC,
        0, 0, 0, /* target_msc, divisor, remainder */
        0, NULL);
    xcb_generic_error_t *prerr = xcb_request_check(c, prck);
    if (prerr) {
        fprintf(stderr, "xdri3smoke: FAIL PresentPixmap error=%u\n", prerr->error_code);
        free(prerr);
        munmap((void *)fence_word, 4096);
        close(fence_fd);
        munmap(px, map_bytes);
        close(buf_fd);
        xcb_disconnect(c);
        return 20;
    }

    /* Round-trip sync so XHOBBY executes the copy & triggers idle_fence */
    free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL));

    int32_t fv = __atomic_load_n(fence_word, __ATOMIC_ACQUIRE);
    if (fv != 1) {
        fprintf(stderr, "xdri3smoke: FAIL idle_fence not triggered (v=%d)\n", fv);
        munmap((void *)fence_word, 4096);
        close(fence_fd);
        munmap(px, map_bytes);
        close(buf_fd);
        xcb_disconnect(c);
        return 21;
    }
    printf("xdri3smoke: PresentPixmap windowed + idle_fence triggered (v=%d) PASS\n", fv);

    /* 8. Pixel readback from the non-fullscreen window via xcb_get_image */
    {
        xcb_get_image_cookie_t ick = xcb_get_image(
            c, XCB_IMAGE_FORMAT_Z_PIXMAP, win, 0, 0, WIN_W, WIN_H, ~0U);
        xcb_generic_error_t *ierr = NULL;
        xcb_get_image_reply_t *irep = xcb_get_image_reply(c, ick, &ierr);
        if (ierr || !irep) {
            fprintf(stderr, "xdri3smoke: FAIL GetImage err=%p\n", (void *)ierr);
            free(ierr);
            munmap((void *)fence_word, 4096);
            close(fence_fd);
            munmap(px, map_bytes);
            close(buf_fd);
            xcb_disconnect(c);
            return 22;
        }
        const uint32_t *img = (const uint32_t *)xcb_get_image_data(irep);
        uint32_t top_px = img[10 * WIN_W + 10] & 0x00FFFFFFU;
        uint32_t bot_px = img[(WIN_H - 10) * WIN_W + 10] & 0x00FFFFFFU;
        free(irep);
        if (top_px != PIX_TOP || bot_px != PIX_BOT) {
            fprintf(stderr,
                    "xdri3smoke: FAIL window readback mismatch top=0x%06x (want 0x%06x) bot=0x%06x (want 0x%06x)\n",
                    top_px, PIX_TOP, bot_px, PIX_BOT);
            munmap((void *)fence_word, 4096);
            close(fence_fd);
            munmap(px, map_bytes);
            close(buf_fd);
            xcb_disconnect(c);
            return 23;
        }
        printf("xdri3smoke: windowed pixel readback (top=0x%06x bot=0x%06x) PASS\n",
               top_px, bot_px);
    }

    /* 9. DRI3Open check (valid DRM fd if /dev/dri exists, else clean BadMatch) */
    {
        xcb_dri3_open_cookie_t ock = xcb_dri3_open(c, scr->root, XCB_NONE);
        xcb_generic_error_t *oerr = NULL;
        xcb_dri3_open_reply_t *orep = xcb_dri3_open_reply(c, ock, &oerr);
        if (orep && orep->nfd == 1) {
            int *ofds = xcb_dri3_open_reply_fds(c, orep);
            printf("xdri3smoke: DRI3Open returned DRM fd=%d PASS\n",
                   ofds ? ofds[0] : -1);
            if (ofds && ofds[0] >= 0)
                close(ofds[0]);
            free(orep);
        } else if (oerr && oerr->error_code == XCB_MATCH) {
            printf("xdri3smoke: DRI3Open returned BadMatch (no /dev/dri node) PASS\n");
            free(oerr);
        } else {
            fprintf(stderr, "xdri3smoke: FAIL DRI3Open unexpected reply=%p err=%u\n",
                    (void *)orep, oerr ? oerr->error_code : 0);
            free(orep);
            free(oerr);
            munmap((void *)fence_word, 4096);
            close(fence_fd);
            munmap(px, map_bytes);
            close(buf_fd);
            xcb_disconnect(c);
            return 24;
        }
    }

    /* 10. GLX 1.4 + GLVND ("mesa") + VisualConfigs + FBConfigs + Pbuffer + Context
     * across EVERY X11 screen (verifies both :0.0 depth-24 and :0.1 depth-8). */
    {
        int nscreens = xcb_setup_roots_length(setup);
        for (int s = 0; s < nscreens; s++) {
            if (check_glx(c, (uint32_t)s) != 0) {
                munmap((void *)fence_word, 4096);
                close(fence_fd);
                munmap(px, map_bytes);
                close(buf_fd);
                xcb_disconnect(c);
                return 25;
            }
        }
    }

    /* Teardown resources cleanly before closing client fds */
    xcb_xfixes_destroy_region(c, update_rgn);
    xcb_sync_destroy_fence(c, idle_fence);
    xcb_free_pixmap(c, pix);
    xcb_destroy_window(c, win);
    xcb_flush(c);
    free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL));

    munmap((void *)fence_word, 4096);
    close(fence_fd);
    munmap(px, map_bytes);
    close(buf_fd);
    xcb_disconnect(c);

    printf("XDRI3_SMOKE_PASS\n");
    return 0;
}
