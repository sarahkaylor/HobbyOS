#!/usr/bin/env python3
"""Patch unpacked Mesa 26.2.6 source for HobbyOS NVK + Zink + glibc 2.31 compat.

Every patch is safe to run on Linux AND HobbyOS (RTX 4090 AD102, RTX 5090 GB202,
and RTX 6000 Ada AD102GL): runtime checks detect HobbyOS when /sys/class/drm is
absent (or HB_SW_WSI=1), keeping native DRI3 + sysfs behavior intact on Linux
while enabling zero-copy DRM_IOCTL_HOBBYOS_PRESENT, Zink auto-enable without
DRI3, X11 without libXxf86vm/Present, sysinfo() RAM fallback, PT_TLS <= 1664,
and dynamic /dev/dri/renderD128 PCI-ID discovery on HobbyOS.
"""
import argparse
import os
import re
import sys


def replace_once(path, old, new, desc):
    with open(path, "r", encoding="utf-8") as f:
        text = f.read()
    if new in text:
        print(f"patch_mesa: already applied [{desc}] in {os.path.relpath(path)}")
        return
    cnt = text.count(old)
    assert cnt == 1, f"[{desc}] expected 1 occurrence in {path}, got {cnt}"
    with open(path, "w", encoding="utf-8") as f:
        f.write(text.replace(old, new, 1))
    print(f"patch_mesa: applied [{desc}] in {os.path.relpath(path)}")


def patch_u_debug(src):
    p = os.path.join(src, "src/util/u_debug.c")
    with open(p, "r", encoding="utf-8") as f:
        t = f.read()
    if "HB_PT_TLS_FIX" in t:
        print("patch_mesa: u_debug.c already patched")
        return
    old_tls = "   static thread_local char output[4096];\n   static thread_local char rest[256];"
    old_plain = "   static char output[4096];\n   static char rest[256];"
    if old_tls in t:
        # Remove thread_local to keep PT_TLS <= 1664 B on HobbyOS.
        t = t.replace(
            old_tls,
            "   /* HB_PT_TLS_FIX: avoid 4.25 KiB PT_TLS bloat */\n"
            "   static char output[4096];\n"
            "   static char rest[256];",
            1,
        )
        with open(p, "w", encoding="utf-8") as f:
            f.write(t)
        print("patch_mesa: applied [u_debug PT_TLS <= 1664]")
    elif old_plain in t:
        print("patch_mesa: u_debug.c already non-TLS")
    else:
        raise AssertionError("u_debug.c thread_local buffers not found")


def patch_os_misc(src):
    p = os.path.join(src, "src/util/os_misc.c")
    with open(p, "r", encoding="utf-8") as f:
        t = f.read()
    if "HB_SYSINFO_CACHE_250MS" in t:
        print("patch_mesa: os_misc.c already patched")
        return
    old_inc = '#include "macros.h"\n'
    if "#include <sys/sysinfo.h>" not in t:
        assert old_inc in t, "os_misc.c macros.h include not found"
        t = t.replace(old_inc, old_inc + "#if defined(__linux__)\n#include <sys/sysinfo.h> /* HB_SYSINFO_FALLBACK */\n#include <time.h>\n#endif\n", 1)
    elif "#include <time.h>" not in t:
        t = t.replace("#include <sys/sysinfo.h> /* HB_SYSINFO_FALLBACK */\n",
                      "#include <sys/sysinfo.h> /* HB_SYSINFO_FALLBACK */\n#include <time.h>\n", 1)

    helper = """#if DETECT_OS_LINUX
static inline bool
hb_cached_sysinfo_avail(uint64_t *size)
{
   /* HB_SYSINFO_CACHE_250MS: rate-limit HobbyOS sysinfo() in NVK memory_budget queries */
   static uint64_t cached_avail = 0;
   static uint64_t cached_ns = 0;
   struct timespec ts;
   uint64_t now_ns = 0;
   if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
      now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
   uint64_t prev_ns = __atomic_load_n(&cached_ns, __ATOMIC_RELAXED);
   uint64_t prev_val = __atomic_load_n(&cached_avail, __ATOMIC_RELAXED);
   if (prev_val > 0 && now_ns >= prev_ns && (now_ns - prev_ns) < 250000000ULL) {
      *size = prev_val;
      return true;
   }
   struct sysinfo si;
   if (sysinfo(&si) == 0 && si.mem_unit > 0) {
      uint64_t avail = (uint64_t)si.freeram * (uint64_t)si.mem_unit;
      if (!avail)
         avail = ((uint64_t)si.totalram * (uint64_t)si.mem_unit) / 2;
      if (avail > 0) {
         __atomic_store_n(&cached_avail, avail, __ATOMIC_RELAXED);
         __atomic_store_n(&cached_ns, now_ns, __ATOMIC_RELAXED);
      }
      *size = avail;
      return avail > 0;
   }
   return false;
}
#endif

"""
    fn_sig = "bool\nos_get_available_system_memory(uint64_t *size)\n{\n"
    assert t.count(fn_sig) == 1, "os_misc.c os_get_available_system_memory signature not found"
    t = t.replace(fn_sig, helper + fn_sig, 1)

    old_patched = """#if DETECT_OS_LINUX
   char *meminfo = os_read_file("/proc/meminfo", NULL);
   if (!meminfo) {
      /* HB_SYSINFO_FALLBACK: HobbyOS provides sysinfo() without /proc/meminfo */
      struct sysinfo si;
      if (sysinfo(&si) == 0 && si.mem_unit > 0) {
         uint64_t avail = (uint64_t)si.freeram * (uint64_t)si.mem_unit;
         if (!avail)
            avail = ((uint64_t)si.totalram * (uint64_t)si.mem_unit) / 2;
         *size = avail;
         return avail > 0;
      }
      return false;
   }"""
    old_clean = """#if DETECT_OS_LINUX
   char *meminfo = os_read_file("/proc/meminfo", NULL);
   if (!meminfo)
      return false;"""
    new_fn = """#if DETECT_OS_LINUX
   static int hb_no_meminfo = 0;
   if (__atomic_load_n(&hb_no_meminfo, __ATOMIC_RELAXED))
      return hb_cached_sysinfo_avail(size);
   char *meminfo = os_read_file("/proc/meminfo", NULL);
   if (!meminfo) {
      __atomic_store_n(&hb_no_meminfo, 1, __ATOMIC_RELAXED);
      return hb_cached_sysinfo_avail(size);
   }"""
    if old_patched in t:
        t = t.replace(old_patched, new_fn, 1)
    elif old_clean in t:
        t = t.replace(old_clean, new_fn, 1)
    else:
        raise AssertionError("os_misc.c meminfo pattern not found")
    with open(p, "w", encoding="utf-8") as f:
        f.write(t)
    print("patch_mesa: applied [os_misc sysinfo 250ms cache]")


def patch_disk_cache_os(src):
    p = os.path.join(src, "src/util/disk_cache_os.c")
    with open(p, "r", encoding="utf-8") as f:
        t = f.read()
    if "HB_DISK_CACHE_FALLOCATE" in t:
        print("patch_mesa: disk_cache_os.c already patched")
        return

    old_falloc = """      int ret = posix_fallocate(fd, 0, size);
      if (ret != 0) {
         if (ret == EOPNOTSUPP) {
            if (ftruncate(fd, size) == -1)
               goto path_fail;
         } else {
            goto path_fail;
         }
      }"""
    new_falloc = """      /* HB_DISK_CACHE_FALLOCATE: glibc 2.31 posix_fallocate() returns ENOSYS
       * directly without falling back when the kernel lacks SYS_fallocate
       * (285). Fall back to ftruncate() on EOPNOTSUPP / ENOSYS / EINVAL so
       * HobbyOS populates and persists mesa_shader_cache/index + XX/* blobs. */
      int ret = posix_fallocate(fd, 0, size);
      if (ret != 0) {
         if (ret == EOPNOTSUPP || ret == ENOSYS || ret == EINVAL) {
            if (ftruncate(fd, size) == -1)
               goto path_fail;
         } else {
            goto path_fail;
         }
      }"""
    assert t.count(old_falloc) == 1, "disk_cache_os.c posix_fallocate block not found"
    t = t.replace(old_falloc, new_falloc, 1)

    old_mmap = """   cache->index_mmap = mmap(reserve + page_size, size, PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_FIXED, fd, 0);
   if (cache->index_mmap == MAP_FAILED) {
      munmap(reserve, reserve_size);
      goto path_fail;
   }"""
    new_mmap = """   cache->index_mmap = mmap(reserve + page_size, size, PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_FIXED, fd, 0);
   if (cache->index_mmap == MAP_FAILED && access("/sys/class/drm", F_OK) != 0) {
      /* HobbyOS fallback when cache lives on a non-MAP_SHARED fs (e.g. /tmp) */
      cache->index_mmap = mmap(reserve + page_size, size, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
   }
   if (cache->index_mmap == MAP_FAILED) {
      if (access("/sys/class/drm", F_OK) != 0)
         fprintf(stderr, "[HBNVK] disk_cache index mmap failed path=%s errno=%d\\n",
                 path, errno);
      munmap(reserve, reserve_size);
      goto path_fail;
   }"""
    assert t.count(old_mmap) == 1, "disk_cache_os.c index_mmap block not found"
    t = t.replace(old_mmap, new_mmap, 1)

    with open(p, "w", encoding="utf-8") as f:
        f.write(t)
    print("patch_mesa: applied [disk_cache_os posix_fallocate ENOSYS -> ftruncate fallback]")


def patch_glx_xxf86vm_and_dri3(src):
    # 1. Top-level meson.build: make xxf86vm optional
    replace_once(
        os.path.join(src, "meson.build"),
        "      if with_glx_direct\n        dep_xxf86vm = dependency('xxf86vm')\n      endif",
        "      if with_glx_direct\n"
        "        dep_xxf86vm = dependency('xxf86vm', required : false)\n"
        "        if dep_xxf86vm.found()\n"
        "          pre_args += '-DHAVE_XF86VIDMODE'\n"
        "        endif\n"
        "      endif",
        "optional dep_xxf86vm in meson.build",
    )

    # 2. src/glx/glxcmds.c: guard xf86vmode header + usage
    p = os.path.join(src, "src/glx/glxcmds.c")
    with open(p, "r", encoding="utf-8") as f:
        t = f.read()
    if "HAVE_XF86VIDMODE" not in t:
        old_inc = "#include <X11/extensions/xf86vmode.h>\n"
        assert t.count(old_inc) == 1
        t = t.replace(old_inc, "#ifdef HAVE_XF86VIDMODE\n" + old_inc + "#endif\n", 1)
        old_msc = """   XF86VidModeModeLine mode_line;
   int dot_clock;
   int i;

   if (XF86VidModeQueryVersion(psc->dpy, &i, &i) &&
       XF86VidModeGetModeLine(psc->dpy, psc->scr, &dot_clock, &mode_line)) {"""
        assert t.count(old_msc) == 1
        i0 = t.index(old_msc)
        i1 = t.index("   return False;", i0)
        block = t[i0:i1]
        t = t[:i0] + "#ifdef HAVE_XF86VIDMODE\n" + block + "#endif\n" + t[i1:]
        with open(p, "w", encoding="utf-8") as f:
            f.write(t)
        print("patch_mesa: applied [glxcmds HAVE_XF86VIDMODE guard]")

    # 3. src/glx/glxext.c: auto-enable Kopper/Zink without DRI3 when /sys/class/drm absent
    p_ext = os.path.join(src, "src/glx/glxext.c")
    with open(p_ext, "r", encoding="utf-8") as f:
        te = f.read()
    if "#include <unistd.h>" not in te:
        te = "#include <unistd.h>\n" + te
    old_zink = '   if (!dpyPriv->has_multibuffer && glx_accel && !debug_get_bool_option("LIBGL_KOPPER_DRI2", false)) {'
    new_zink = (
        '   const bool hb_no_dri3_ok = access("/sys/class/drm", F_OK) != 0 ||\n'
        '      debug_get_bool_option("LIBGL_KOPPER_DRI2", false);\n'
        '   if (!dpyPriv->has_multibuffer && glx_accel && !hb_no_dri3_ok) {'
    )
    if "hb_no_dri3_ok" not in te:
        assert te.count(old_zink) == 1, "glxext.c DRI3/Zink check not found"
        te = te.replace(old_zink, new_zink, 1)
        with open(p_ext, "w", encoding="utf-8") as f:
            f.write(te)
        print("patch_mesa: applied [glxext.c HobbyOS Zink auto-fallback without DRI3]")


def patch_kopper(src):
    p = os.path.join(src, "src/gallium/frontends/dri/kopper.c")
    with open(p, "r", encoding="utf-8") as f:
        t = f.read()
    if "HB_KOPPER_PRESENT_GUARD" in t:
        print("patch_mesa: kopper.c already patched")
        return
    old_create = """      drawable->present_eid = xcb_generate_id(conn);
      drawable->special_event =
         xcb_register_for_special_xge(conn, &xcb_present_id,
                                      drawable->present_eid, NULL);"""
    new_create = """      /* HB_KOPPER_PRESENT_GUARD: XHOBBY lacks X11 Present extension */
      const xcb_query_extension_reply_t *pext =
         xcb_get_extension_data(conn, &xcb_present_id);
      if (pext && pext->present) {
         drawable->present_eid = xcb_generate_id(conn);
         drawable->special_event =
            xcb_register_for_special_xge(conn, &xcb_present_id,
                                         drawable->present_eid, NULL);
      } else {
         drawable->present_eid = 0;
         drawable->special_event = NULL;
      }"""
    assert t.count(old_create) == 1, "kopper.c create pattern not found"
    t = t.replace(old_create, new_create, 1)

    old_sync = """   if (!drawable->is_window)
      return 0;"""
    new_sync = """   if (!drawable->is_window || !drawable->special_event)
      return 0;"""
    assert t.count(old_sync) == 1, "kopper.c sync pattern not found"
    t = t.replace(old_sync, new_sync, 1)

    old_dest = """      xcb_unregister_for_special_event(conn, drawable->special_event);"""
    new_dest = """      if (drawable->special_event)
         xcb_unregister_for_special_event(conn, drawable->special_event);"""
    assert t.count(old_dest) == 1, "kopper.c destroy pattern not found"
    t = t.replace(old_dest, new_dest, 1)

    with open(p, "w", encoding="utf-8") as f:
        f.write(t)
    print("patch_mesa: applied [kopper.c Present extension guard]")


def patch_wsi(src):
    ws = os.path.join(src, "src/vulkan/wsi")
    replace_once(
        os.path.join(ws, "wsi_common.h"),
        """   bool (*can_present_on_device)(VkPhysicalDevice pdevice, int fd);""",
        """   bool (*can_present_on_device)(VkPhysicalDevice pdevice, int fd);

   /* HobbyOS zero-copy scanout: present image VkDeviceMemory directly on
    * the framebuffer for X window `window` via DRM_IOCTL_HOBBYOS_PRESENT. */
   int (*hobbyos_scanout)(VkDevice device, VkDeviceMemory memory, uint32_t width,
                          uint32_t height, uint32_t stride, uint32_t format,
                          uint32_t window, uint32_t *set_us, uint32_t *flush_us);""",
        "wsi_common.h hobbyos_scanout",
    )

    replace_once(
        os.path.join(ws, "wsi_common.c"),
        '#include "wsi_common_private.h"\n',
        '#include "wsi_common_private.h"\n#define HB_PSTATS_DEFINE\n#include "hb_present_stats.h"\n',
        "wsi_common.c hb_present_stats include",
    )
    replace_once(
        os.path.join(ws, "wsi_common.c"),
        """VkResult
wsi_common_queue_present(const struct wsi_device *wsi,
                         struct vk_queue *queue,
                         const VkPresentInfoKHR *pPresentInfo)
{""",
        """static VkResult
hb_wsi_common_queue_present(const struct wsi_device *wsi,
                            struct vk_queue *queue,
                            const VkPresentInfoKHR *pPresentInfo);
static __thread uint64_t hb_wait_cyc;

VkResult
wsi_common_queue_present(const struct wsi_device *wsi,
                         struct vk_queue *queue,
                         const VkPresentInfoKHR *pPresentInfo)
{
   hb_wait_cyc = 0;
   const uint64_t t0 = hb_tsc();
   VkResult r = hb_wsi_common_queue_present(wsi, queue, pPresentInfo);
   const uint64_t dt = hb_tsc() - t0;
   hb_pstats_add(HB_PS_SUB, dt > hb_wait_cyc ? dt - hb_wait_cyc : 0);
   hb_pstats_add(HB_PS_WAIT, hb_wait_cyc);
   return r;
}

static VkResult
hb_wsi_common_queue_present(const struct wsi_device *wsi,
                            struct vk_queue *queue,
                            const VkPresentInfoKHR *pPresentInfo)
{""",
        "wsi_common.c queue_present timing",
    )
    with open(os.path.join(ws, "wsi_common.c"), "r", encoding="utf-8") as f:
        wsic_text = f.read()
    if "hb_wait_cyc += hb_tsc() - hb_tw;" not in wsic_text:
        replace_once(
            os.path.join(ws, "wsi_common.c"),
            """      if (wsi->sw) {
         wsi->WaitForFences(vk_device_to_handle(dev),
                            1, &swapchain->fences[image_index], true, ~0ull);
      }""",
            """      if (wsi->sw) {
         const uint64_t hb_tw = hb_tsc();
         wsi->WaitForFences(vk_device_to_handle(dev),
                            1, &swapchain->fences[image_index], true, ~0ull);
         hb_wait_cyc += hb_tsc() - hb_tw;
      }""",
            "wsi_common.c sw fence wait timing",
        )
    else:
        print("patch_mesa: already applied [wsi_common.c sw fence wait timing] in src/vulkan/wsi/wsi_common.c")

    x11p = os.path.join(ws, "wsi_common_x11.c")
    replace_once(
        x11p,
        """static VkResult
x11_present_to_x11_sw(struct x11_swapchain *chain, uint32_t image_index)
{""",
        """#include "hb_wsi_x11.h"

static VkResult
x11_present_to_x11_sw(struct x11_swapchain *chain, uint32_t image_index)
{""",
        "wsi_common_x11.c include hb_wsi_x11.h",
    )
    replace_once(
        x11p,
        """   uint64_t max_req_len = xcb_get_maximum_request_length(chain->conn);

   if (image->rectangle_count > 0) {""",
        """   uint64_t max_req_len = xcb_get_maximum_request_length(chain->conn);

   const uint64_t hb_t0 = hb_tsc();
   int hb_refused = 0;
   const int hb_so = hb_x11_scanout(chain, image_index, &hb_refused);
   if (hb_so)
      goto hb_after_put;

   if (image->rectangle_count > 0) {""",
        "wsi_common_x11.c scanout hook",
    )
    replace_once(
        x11p,
        """   xcb_flush(chain->conn);

   /* We don't have queued present here.""",
        """hb_after_put:
   if (hb_so) {
      hb_pstats_add(HB_PS_FLIP, hb_tsc() - hb_t0);
      xcb_discard_reply(chain->conn, geom_cookie.sequence);
      hb_x11_present_done(chain, image);
      hb_pstats_present(1, 0);
      wsi_queue_push(&chain->acquire_queue, image_index);
      return x11_swapchain_result(chain, VK_SUCCESS);
   }
   xcb_flush(chain->conn);
   hb_pstats_add(HB_PS_FLIP, hb_tsc() - hb_t0);

   /* We don't have queued present here.""",
        "wsi_common_x11.c hb_after_put",
    )
    replace_once(
        x11p,
        """   xcb_generic_error_t *err;

   xcb_get_geometry_reply_t *geom = xcb_get_geometry_reply(chain->conn, geom_cookie, &err);
   VkResult result = VK_SUCCESS;""",
        """   xcb_generic_error_t *err;

   const uint64_t hb_tg = hb_tsc();
   xcb_get_geometry_reply_t *geom = xcb_get_geometry_reply(chain->conn, geom_cookie, &err);
   hb_pstats_add(HB_PS_GEOM, hb_tsc() - hb_tg);
   hb_x11_present_done(chain, image);
   hb_pstats_present(2, hb_refused);
   VkResult result = VK_SUCCESS;""",
        "wsi_common_x11.c pstats after geom",
    )
    # Guard xcb_present_select_input when X server has no Present extension (XHOBBY)
    replace_once(
        x11p,
        """   chain->event_id = xcb_generate_id(chain->conn);
   uint32_t event_mask = XCB_PRESENT_EVENT_MASK_CONFIGURE_NOTIFY |
                         XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY;
   if (!chain->base.image_info.explicit_sync)
      event_mask |= XCB_PRESENT_EVENT_MASK_IDLE_NOTIFY;
   xcb_present_select_input(chain->conn, chain->event_id, chain->window, event_mask);

   /* Create an XCB event queue to hold present events outside of the usual
    * application event queue
    */
   chain->special_event =
      xcb_register_for_special_xge(chain->conn, &xcb_present_id,
                                   chain->event_id, NULL);""",
        """   if (wsi_conn->has_present) {
      chain->event_id = xcb_generate_id(chain->conn);
      uint32_t event_mask = XCB_PRESENT_EVENT_MASK_CONFIGURE_NOTIFY |
                            XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY;
      if (!chain->base.image_info.explicit_sync)
         event_mask |= XCB_PRESENT_EVENT_MASK_IDLE_NOTIFY;
      xcb_present_select_input(chain->conn, chain->event_id, chain->window, event_mask);

      /* Create an XCB event queue to hold present events outside of the usual
       * application event queue
       */
      chain->special_event =
         xcb_register_for_special_xge(chain->conn, &xcb_present_id,
                                      chain->event_id, NULL);
   }""",
        "wsi_common_x11.c guard present_select_input",
    )
    replace_once(
        x11p,
        """   xcb_void_cookie_t cookie;
   xcb_unregister_for_special_event(chain->conn, chain->special_event);
   cookie = xcb_present_select_input_checked(chain->conn, chain->event_id,
                                             chain->window,
                                             XCB_PRESENT_EVENT_MASK_NO_EVENT);
   xcb_discard_reply(chain->conn, cookie.sequence);""",
        """   if (chain->special_event) {
      xcb_void_cookie_t cookie;
      xcb_unregister_for_special_event(chain->conn, chain->special_event);
      cookie = xcb_present_select_input_checked(chain->conn, chain->event_id,
                                                chain->window,
                                                XCB_PRESENT_EVENT_MASK_NO_EVENT);
      xcb_discard_reply(chain->conn, cookie.sequence);
   }""",
        "wsi_common_x11.c guard present teardown",
    )
    replace_once(
        x11p,
        """#ifdef HAVE_X11_DRM
   xcb_present_query_capabilities_cookie_t present_query_cookie;
   xcb_present_query_capabilities_reply_t *present_query_reply;
   present_query_cookie = xcb_present_query_capabilities(conn, window);
   present_query_reply = xcb_present_query_capabilities_reply(conn, present_query_cookie, NULL);
   if (present_query_reply) {
      present_caps = present_query_reply->capabilities;
      free(present_query_reply);
   }
#endif""",
        """#ifdef HAVE_X11_DRM
   if (wsi_conn->has_present) {
      xcb_present_query_capabilities_cookie_t present_query_cookie;
      xcb_present_query_capabilities_reply_t *present_query_reply;
      present_query_cookie = xcb_present_query_capabilities(conn, window);
      present_query_reply = xcb_present_query_capabilities_reply(conn, present_query_cookie, NULL);
      if (present_query_reply) {
         present_caps = present_query_reply->capabilities;
         free(present_query_reply);
      }
   }
#endif""",
        "wsi_common_x11.c guard present_query_capabilities",
    )
    with open(x11p, "r", encoding="utf-8") as f:
        x11_text = f.read()
    if "HB_WSI_SYNC_PRESENT" not in x11_text:
        replace_once(
            x11p,
            """   wsi_queue_push(&chain->present_queue, image_index);
   return x11_swapchain_read_status_atomic(chain);""",
            """   if (chain->base.wsi->sw && !chain->has_mit_shm &&
       (hb_getenv("HB_WSI_SYNC_PRESENT") != NULL ||
        access("/sys/class/drm", F_OK) != 0)) {
      mtx_lock(&chain->thread_state_lock);
      VkResult res = x11_present_to_x11_sw(chain, image_index);
      res = x11_swapchain_result(chain, res);
      mtx_unlock(&chain->thread_state_lock);
      return res;
   }

   wsi_queue_push(&chain->present_queue, image_index);
   return x11_swapchain_read_status_atomic(chain);""",
            "wsi_common_x11.c synchronous sw queue_present",
        )
    else:
        print("patch_mesa: already applied [wsi_common_x11.c synchronous sw queue_present] in src/vulkan/wsi/wsi_common_x11.c")
    replace_once(
        x11p,
        """      if (assume_forward_progress) {""",
        """      if (assume_forward_progress && chain->special_event) {""",
        "wsi_common_x11.c guard special_event wait",
    )
    patch_wsi_async_present(src)


def patch_wsi_async_present(src):
    """HB_ASYNC_PRESENT: triple-buffered asynchronous sw/scanout present.

    HobbyOS runs the WSI in sw mode (BUFFER_BLIT + DRM_IOCTL_HOBBYOS_PRESENT).
    Upstream then waits for the blit fence on the *application* thread and our
    earlier patch also presented synchronously on it, so CPU frame N+1 never
    overlapped GPU frame N.  For IMMEDIATE/MAILBOX swapchains with >= 3 images
    we hand the image to Mesa's existing x11_manage_present_queue thread, which
    waits for the fence, scans out, signals present-wait and returns the image
    to the acquire queue.  FIFO stays synchronous (gl_probe exact checks).
    """
    ws = os.path.join(src, "src/vulkan/wsi")
    x11p = os.path.join(ws, "wsi_common_x11.c")
    replace_once(
        os.path.join(ws, "wsi_common_private.h"),
        """   VkSemaphore present_id_timeline;
   bool present_wait_enabled;
""",
        """   VkSemaphore present_id_timeline;
   bool present_wait_enabled;
   /* HB_ASYNC_PRESENT: sw present runs on the x11 queue-manager thread */
   bool hb_async_present;
""",
        "wsi_common_private.h hb_async_present",
    )
    replace_once(
        os.path.join(ws, "wsi_common.c"),
        """      if (wsi->sw) {
         const uint64_t hb_tw = hb_tsc();""",
        """      if (wsi->sw && !swapchain->hb_async_present) {
         const uint64_t hb_tw = hb_tsc();""",
        "wsi_common.c skip app-thread fence wait for async present",
    )
    replace_once(
        x11p,
        """   if (chain->base.wsi->sw && !chain->has_mit_shm &&
       (hb_getenv("HB_WSI_SYNC_PRESENT") != NULL ||""",
        """   if (chain->base.wsi->sw && !chain->has_mit_shm && !chain->base.hb_async_present &&
       (hb_getenv("HB_WSI_SYNC_PRESENT") != NULL ||""",
        "wsi_common_x11.c queue_present async bypass",
    )
    replace_once(
        x11p,
        """      if (result < 0)
         break;

      VkPresentModeKHR present_mode = chain->images[image_index].present_mode;""",
        """      if (result < 0)
         break;

      if (chain->base.hb_async_present) {
         /* HB_ASYNC_PRESENT: wait for the blit off the app thread, scan out,
          * signal present-wait and hand the image back to the acquire queue. */
         const uint64_t hb_tq = hb_tsc();
         result = chain->base.wsi->WaitForFences(chain->base.device, 1,
                                                 &chain->base.fences[image_index],
                                                 true, UINT64_MAX);
         hb_pstats_add(HB_PS_ACQ, hb_tsc() - hb_tq);
         if (result != VK_SUCCESS) {
            result = VK_ERROR_OUT_OF_DATE_KHR;
            break;
         }
         mtx_lock(&chain->thread_state_lock);
         if (chain->status < 0) {
            result = chain->status;
            mtx_unlock(&chain->thread_state_lock);
            break;
         }
         result = x11_present_to_x11_sw(chain, image_index);
         if (result < 0)
            x11_swapchain_notify_error(chain, result);
         result = x11_swapchain_result(chain, result);
         mtx_unlock(&chain->thread_state_lock);
         if (result < 0)
            break;
         continue;
      }

      VkPresentModeKHR present_mode = chain->images[image_index].present_mode;""",
        "wsi_common_x11.c async present in queue manager",
    )
    replace_once(
        x11p,
        """   chain->has_reliable_msc = !wsi_conn->is_xwayland;
""",
        """   chain->has_reliable_msc = !wsi_conn->is_xwayland;
   {
      /* HB_ASYNC_PRESENT: HobbyOS sw/scanout swapchains (>= 3 images,
       * IMMEDIATE/MAILBOX) present from the queue-manager thread.
       * HB_WSI_ASYNC_PRESENT=0/1 overrides, HB_WSI_SYNC_PRESENT forces sync. */
      const char *hb_ae = hb_getenv("HB_WSI_ASYNC_PRESENT");
      const bool hb_on = hb_ae ? (hb_ae[0] != '0')
                               : (access("/sys/class/drm", F_OK) != 0);
      chain->base.hb_async_present =
         hb_on && wsi_device->sw && !chain->has_mit_shm &&
         !chain->base.image_info.explicit_sync &&
         chain->base.image_count >= 3 &&
         (present_mode == VK_PRESENT_MODE_IMMEDIATE_KHR ||
          present_mode == VK_PRESENT_MODE_MAILBOX_KHR) &&
         hb_getenv("HB_WSI_SYNC_PRESENT") == NULL;
      if (chain->base.hb_async_present)
         fprintf(stderr, "[HBNVK] async present: images=%u mode=%d\\n",
                 chain->base.image_count, (int)present_mode);
   }
""",
        "wsi_common_x11.c async present enable",
    )


HB_LARGE_PAGE_HELPER = """
/* HB_LARGE_PAGE_ALIGN: align VRAM BOs and GPU VAs to 2 MiB / 64 KiB so the
 * kernel can map them with large PTEs (default on on HobbyOS, detected via
 * uname() release/version or absent /sys/class/drm; HB_NVK_LARGE_PAGES=0/1
 * overrides). */
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>
static inline bool
hb_is_hobbyos_kernel(void)
{
   struct utsname u;
   if (uname(&u) == 0) {
      if (strstr(u.release, "hobbyos") != NULL ||
          strstr(u.release, "HobbyOS") != NULL ||
          strstr(u.version, "HobbyOS") != NULL ||
          strstr(u.version, "hobbyos") != NULL)
         return true;
   }
   return access("/sys/class/drm", F_OK) != 0;
}

static inline bool
hb_nvk_large_pages(void)
{
   static int cached = -1;
   int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
   if (v < 0) {
      const char *e = getenv("HB_NVK_LARGE_PAGES");
      if (e && *e)
         v = (e[0] != '0');
      else
         v = hb_is_hobbyos_kernel() ? 1 : 0;
      __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
   }
   return v != 0;
}

/* BO alignment: 2 MiB for >= 8 MiB or 2 MiB multiples, else 64 KiB. */
static inline uint64_t
hb_nvk_bo_large_align(uint64_t size_B)
{
   if (size_B >= (8ull << 20) ||
       (size_B >= (2ull << 20) && (size_B & ((2ull << 20) - 1)) == 0))
      return 2ull << 20;
   if (size_B >= (64ull << 10))
      return 64ull << 10;
   return 0;
}

/* VA alignment costs nothing but address space. Enforce at least 64 KiB on
 * every non-fixed VA (even < 64 KiB allocations like OpenExistingHeap fallback)
 * so D3D12/vkd3d-proton 64 KiB heap alignment is satisfied and distinct VAs
 * never share a 64 KiB LPT slot. */
static inline uint64_t
hb_nvk_va_large_align(uint64_t size_B)
{
   if (size_B >= (2ull << 20))
      return 2ull << 20;
   return 64ull << 10;
}
"""


def patch_nvk_large_pages(src):
    d = os.path.join(src, "src/nouveau/vulkan/nvkmd/nouveau")
    memp = os.path.join(d, "nvkmd_nouveau_mem.c")
    vap = os.path.join(d, "nvkmd_nouveau_va.c")
    for p in (memp, vap):
        replace_once(p, '#include "vk_log.h"\n',
                     '#include "vk_log.h"\n' + HB_LARGE_PAGE_HELPER,
                     f"{os.path.basename(p)} large-page helper")
    replace_once(
        memp,
        """   align_B = MAX2(align_B, dev->base.pdev->bind_align_B);
   size_B = align64(size_B, align_B);""",
        """   align_B = MAX2(align_B, dev->base.pdev->bind_align_B);
   if ((domains & NOUVEAU_WS_BO_VRAM) && hb_nvk_large_pages())
      align_B = MAX2(align_B, hb_nvk_bo_large_align(size_B));
   size_B = align64(size_B, align_B);""",
        "nvkmd_nouveau_mem.c 2M/64K VRAM BO alignment",
    )
    replace_once(
        vap,
        """   result = alloc_heap_addr(dev, log_obj, flags, size_B, align_B,
                            fixed_addr, &va->base.addr);""",
        """   uint64_t hb_addr_align_B = align_B;
   if (!(flags & NVKMD_VA_ALLOC_FIXED) && hb_nvk_large_pages())
      hb_addr_align_B = MAX2(hb_addr_align_B, hb_nvk_va_large_align(size_B));
   result = alloc_heap_addr(dev, log_obj, flags, size_B, hb_addr_align_B,
                            fixed_addr, &va->base.addr);""",
        "nvkmd_nouveau_va.c 2M/64K VA alignment",
    )


def patch_nvk_memory_limits(src):
    """Raise NVK maxMemoryAllocationSize from 2 GiB to NVK_MAX_BUFFER_SIZE (4 GiB).

    Mesa 26.2.6 already exposes maxBufferSize = NVK_MAX_BUFFER_SIZE (4 GiB),
    and both NVK (nouveau_ws_bo_new / nvkmd) and HobbyOS nv_drm use 64-bit BO
    sizes, but maxMemoryAllocationSize remained hardcoded at (1u << 31).
    AAA DX12 titles via vkd3d-proton allocate single >2 GiB buffers/heaps
    (e.g. 0xFF000000 = 3.984 GiB) and check both maxBufferSize and
    maxMemoryAllocationSize.
    """
    p = os.path.join(src, "src/nouveau/vulkan/nvk_physical_device.c")
    replace_once(
        p,
        "      .maxMemoryAllocationSize = (1u << 31),\n",
        "      /* HB_NVK_MAX_ALLOC_4G: match NVK_MAX_BUFFER_SIZE (4 GiB) */\n"
        "      .maxMemoryAllocationSize = NVK_MAX_BUFFER_SIZE,\n",
        "nvk_physical_device.c 4 GiB maxMemoryAllocationSize",
    )


def patch_nvk_dgc_qmd_cb0_mask(src):
    """Mask out previous CB0 ADDR_UPPER bits before ORing root_addr in DGC CS.

    In Mesa 26.2.6 nvk_cmd_indirect.c:build_process_cs_cmd_seq(), patching the
    DGC compute QMD's CB0 root-descriptor address ORed root_addr's upper bits
    directly onto the template QMD's cb0_addr_hi_dw without clearing the old
    CONSTANT_BUFFER_ADDR_UPPER(0) bitfield first. When the template QMD came
    from nvk_cmd_flush_cs_qmd() (root_desc_addr in GART upload heap, e.g.
    0x3FD6xxxxxx) or an Indirect Execution Set (0xc0ffee000) and the DGC
    preprocess buffer landed in a different 4 GiB VA slab (e.g. VRAM
    0x3DCBB00xxx), old_hi | new_hi (0x3F | 0x3D = 0x3F) corrupted CB0 to the
    wrong VA, causing the dispatched compute shader to read NULL descriptors
    and fault with FAULT_PDE va=0x0 / SM MMU_NACK (Xid 31).
    """
    p = os.path.join(src, "src/nouveau/vulkan/nvk_cmd_indirect.c")
    replace_once(
        p,
        """            struct nak_qmd_cbuf_desc_layout cb0_layout =
               nak_get_qmd_cbuf_desc_layout(&pdev->info, 0);
            assert(cb0_layout.addr_lo_start % 32 == 0);
            assert(cb0_layout.addr_hi_start == cb0_layout.addr_lo_start + 32);
            const uint32_t cb0_addr_lo_dw = cb0_layout.addr_lo_start / 32;
            const uint32_t cb0_addr_hi_dw = cb0_layout.addr_hi_start / 32;
            nir_def *root_addr_shifted =
               nir_ushr_imm(b, root_addr, cb0_layout.addr_shift);
            qmd_repl[cb0_addr_lo_dw] =
               nir_unpack_64_2x32_split_x(b, root_addr_shifted);
            qmd_repl[cb0_addr_hi_dw] =
               nir_ior(b, load_global_dw(b, shader_qmd_addr, cb0_addr_hi_dw),
                          nir_unpack_64_2x32_split_y(b, root_addr_shifted));""",
        """            struct nak_qmd_cbuf_desc_layout cb0_layout =
               nak_get_qmd_cbuf_desc_layout(&pdev->info, 0);
            assert(cb0_layout.addr_lo_start % 32 == 0);
            assert(cb0_layout.addr_hi_start == cb0_layout.addr_lo_start + 32);
            assert(cb0_layout.addr_hi_end > cb0_layout.addr_hi_start);
            assert(cb0_layout.addr_hi_end - cb0_layout.addr_hi_start < 32);
            const uint32_t cb0_addr_lo_dw = cb0_layout.addr_lo_start / 32;
            const uint32_t cb0_addr_hi_dw = cb0_layout.addr_hi_start / 32;
            const uint32_t cb0_addr_hi_mask =
               BITFIELD_MASK(cb0_layout.addr_hi_end - cb0_layout.addr_hi_start);
            nir_def *root_addr_shifted =
               nir_ushr_imm(b, root_addr, cb0_layout.addr_shift);
            qmd_repl[cb0_addr_lo_dw] =
               nir_unpack_64_2x32_split_x(b, root_addr_shifted);
            /* HB_NVK_DGC_CB0_HI_MASK: clear template QMD's previous CB0
             * ADDR_UPPER bits before ORing in root_addr's upper bits so
             * cross-4GiB DGC preprocess buffers never inherit stale bits. */
            nir_def *old_cb0_hi =
               nir_iand_imm(b, load_global_dw(b, shader_qmd_addr, cb0_addr_hi_dw),
                            ~cb0_addr_hi_mask);
            qmd_repl[cb0_addr_hi_dw] =
               nir_ior(b, old_cb0_hi,
                          nir_iand_imm(b, nir_unpack_64_2x32_split_y(b, root_addr_shifted),
                                       cb0_addr_hi_mask));""",
        "nvk_cmd_indirect.c mask CB0 ADDR_UPPER before OR",
    )


def patch_nvk_slm_sync(src):
    """Sync queue->exec_ctx before unreffing a replaced qs->slm.mem BO.

    When a newly recorded shader grows dev->slm (nvk_slm_area_ensure), the
    queue's qs->slm.mem holds the last reference to the previous SLM BO. On the
    next vkQueueSubmit(), nvk_queue_state_update() unreffed qs->slm.mem
    immediately — issuing synchronous DRM_NOUVEAU_VM_BIND(OP_UNMAP,
    wait_count=0) + GEM_CLOSE — before prior in-flight pushes on
    queue->exec_ctx had finished executing with the old SET_SHADER_LOCAL_MEMORY
    base address. On HobbyOS (where handle_vm_bind unmaps PTEs and flushes GPU
    TLBs immediately without Linux nouveau's VM dma_resv wait), this caused a
    2 MiB-aligned FAULT_PDE / SM MMU_NACK (Xid 31).

    Drain queue->exec_ctx via nvkmd_ctx_sync() before dropping the old SLM ref;
    SLM size only grows monotonically (~3-8 times per device lifetime), and
    nvk_queue_state_update() runs before the new submit's waits are queued so
    syncing prior work is deadlock-free and zero-cost in steady state.
    """
    p = os.path.join(src, "src/nouveau/vulkan/nvk_queue.c")
    replace_once(
        p,
        """   mem = nvk_slm_area_get_mem_ref(&dev->slm, &bytes_per_warp, &bytes_per_tpc);
   if (qs->slm.mem != mem || qs->slm.bytes_per_warp != bytes_per_warp ||
       qs->slm.bytes_per_tpc != bytes_per_tpc) {
      if (qs->slm.mem)
         nvkmd_mem_unref(qs->slm.mem);
      qs->slm.mem = mem;""",
        """   mem = nvk_slm_area_get_mem_ref(&dev->slm, &bytes_per_warp, &bytes_per_tpc);
   if (qs->slm.mem != mem || qs->slm.bytes_per_warp != bytes_per_warp ||
       qs->slm.bytes_per_tpc != bytes_per_tpc) {
      if (qs->slm.mem) {
         /* HB_NVK_SLM_SYNC: drain prior in-flight GPU work on this queue
          * before dropping our ref on the previous SLM BO (which issues a
          * synchronous VM_BIND OP_UNMAP + GEM_CLOSE once refcnt hits 0). */
         if (qs->slm.mem != mem && queue->exec_ctx != NULL) {
            VkResult sync_res = nvkmd_ctx_sync(queue->exec_ctx, &queue->vk.base);
            if (sync_res != VK_SUCCESS) {
               if (mem)
                  nvkmd_mem_unref(mem);
               return sync_res;
            }
         }
         nvkmd_mem_unref(qs->slm.mem);
      }
      qs->slm.mem = mem;""",
        "nvk_queue.c sync exec_ctx before unreffing old SLM BO",
    )


def patch_nvk_wsi(src):
    p = os.path.join(src, "src/nouveau/vulkan/nvk_wsi.c")
    with open(p, "r", encoding="utf-8") as f:
        t = f.read()
    if "nvk_hobbyos_wsi_scanout" in t:
        print("patch_mesa: nvk_wsi.c already patched")
        return

    extra_hdrs = """#include "nvk_device.h"
#include "nvk_device_memory.h"
#include "nvkmd/nouveau/nvkmd_nouveau.h"
#include "nouveau_bo.h"
#include "drm-uapi/drm.h"
#include "hb_present_stats.h"
#include <errno.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifndef DRM_IOCTL_HOBBYOS_PRESENT
struct drm_hobbyos_present {
   uint32_t handle;
   uint32_t flags;
   uint32_t width;
   uint32_t height;
   uint32_t format;
   uint32_t stride;
   uint32_t window;
   uint32_t padding;
   uint64_t offset;
   uint64_t seqno;
   uint32_t set_us;
   uint32_t flush_us;
   uint64_t reserved[2];
};
#define DRM_IOCTL_HOBBYOS_PRESENT DRM_IOWR(DRM_COMMAND_BASE + 0x50, struct drm_hobbyos_present)
#endif

static int
nvk_hobbyos_wsi_scanout(VkDevice dev_h, VkDeviceMemory mem_h, uint32_t width,
                        uint32_t height, uint32_t stride, uint32_t format,
                        uint32_t window, uint32_t *set_us, uint32_t *flush_us)
{
   struct nvk_device *dev = nvk_device_from_handle(dev_h);
   struct nvk_device_memory *mem = nvk_device_memory_from_handle(mem_h);
   if (!dev || !dev->nvkmd || !mem || !mem->mem)
      return -EINVAL;
   int drm_fd = nvkmd_dev_get_drm_fd(dev->nvkmd);
   struct nouveau_ws_bo *bo = nvkmd_nouveau_mem(mem->mem)->bo;
   if (drm_fd < 0 || !bo || !bo->handle)
      return -EINVAL;

   struct drm_hobbyos_present req = {
      .handle = bo->handle,
      .flags = 0,
      .width = width,
      .height = height,
      .format = format,
      .stride = stride,
      .window = window,
      .offset = 0,
   };
   if (ioctl(drm_fd, DRM_IOCTL_HOBBYOS_PRESENT, &req) != 0)
      return -errno;
   if (set_us)
      *set_us = req.set_us;
   if (flush_us)
      *flush_us = req.flush_us;
   return 0;
}
"""
    t = t.replace('#include "nvk_wsi.h"\n', '#include "nvk_wsi.h"\n' + extra_hdrs, 1)

    old_init = """   struct wsi_device_options wsi_options = {
      .sw_device = false
   };"""
    new_init = """   const bool is_hobbyos = (hb_getenv("HB_SW_WSI") != NULL) ||
                           (access("/sys/class/drm", F_OK) != 0);
   struct wsi_device_options wsi_options = {
      .sw_device = is_hobbyos,
   };"""
    assert t.count(old_init) == 1
    t = t.replace(old_init, new_init, 1)

    old_scanout = "   pdev->wsi_device.supports_scanout = false;\n"
    new_scanout = (
        old_scanout
        + "   if (is_hobbyos)\n"
        + "      pdev->wsi_device.hobbyos_scanout = nvk_hobbyos_wsi_scanout;\n"
    )
    assert t.count(old_scanout) == 1
    t = t.replace(old_scanout, new_scanout, 1)

    with open(p, "w", encoding="utf-8") as f:
        f.write(t)
    print("patch_mesa: applied [nvk_wsi.c HobbyOS scanout + sw_device]")


def patch_libdrm_if_present(src):
    # Static subproject libdrm lives under subprojects/libdrm-* or subprojects/libdrm
    candidates = [os.path.join(src, "subprojects/libdrm/xf86drm.c")]
    sub_dir = os.path.join(src, "subprojects")
    if os.path.isdir(sub_dir):
        for name in sorted(os.listdir(sub_dir)):
            if name.startswith("libdrm"):
                c = os.path.join(sub_dir, name, "xf86drm.c")
                if c not in candidates:
                    candidates.append(c)
    target = next((c for c in candidates if os.path.isfile(c)), None)
    if not target:
        print("patch_mesa: note: subprojects/libdrm xf86drm.c not unpacked yet; skipping for now")
        return
    with open(target, "r", encoding="utf-8") as f:
        t = f.read()
    if "hb_query_nouveau_pci_id" in t:
        print("patch_mesa: xf86drm.c already patched (dynamic PCI ID)")
        return

    synth_helper = """
struct hb_nouveau_getparam {
   uint64_t param;
   uint64_t value;
};

/* Query PCI vendor/device IDs directly from /dev/dri/renderD128 via Nouveau
 * GETPARAM so RTX 4090 (0x2684), RTX 5090 (0x2b85), and RTX 6000 Ada (0x26b1)
 * all report their real PCI IDs to Mesa NVK without hardcoding. */
static void
hb_query_nouveau_pci_id(const char *node, uint16_t *vendor_out, uint16_t *device_out)
{
   static uint32_t cached_vd = 0; /* (vendor << 16) | device */
   uint32_t vd = __atomic_load_n(&cached_vd, __ATOMIC_RELAXED);
   if (vd != 0) {
      *vendor_out = (uint16_t)(vd >> 16);
      *device_out = (uint16_t)(vd & 0xFFFFu);
      return;
   }
   int fd = open(node, O_RDWR | O_CLOEXEC);
   if (fd < 0)
      return;
   uint16_t ven = *vendor_out;
   uint16_t dev = *device_out;
   int ok = 0;
   struct hb_nouveau_getparam gp;
   gp.param = 3ULL; /* NOUVEAU_GETPARAM_PCI_VENDOR */
   gp.value = 0;
   if (drmCommandWriteRead(fd, 0x00 /* DRM_NOUVEAU_GETPARAM */, &gp, sizeof(gp)) == 0 &&
       gp.value > 0 && gp.value <= 0xFFFFULL)
      ven = (uint16_t)gp.value;
   gp.param = 4ULL; /* NOUVEAU_GETPARAM_PCI_DEVICE */
   gp.value = 0;
   if (drmCommandWriteRead(fd, 0x00 /* DRM_NOUVEAU_GETPARAM */, &gp, sizeof(gp)) == 0 &&
       gp.value > 0 && gp.value <= 0xFFFFULL) {
      dev = (uint16_t)gp.value;
      ok = 1;
   }
   close(fd);
   *vendor_out = ven;
   *device_out = dev;
   if (ok)
      __atomic_store_n(&cached_vd, ((uint32_t)ven << 16) | dev, __ATOMIC_RELAXED);
}

/* HobbyOS fallback: synthesize /dev/dri/renderD128 drmDevice when /sys/class/drm
 * is absent in HobbyOS userspace. Returns NULL if /dev/dri/renderD128 cannot be
 * opened or does not exist. */
static drmDevicePtr
hb_synth_render_device(void)
{
   if (access("/sys/class/drm", F_OK) == 0)
      return NULL;
   const char *rnode = "/dev/dri/renderD128";
   const char *pnode = "/dev/dri/card0";
   const bool has_r = (access(rnode, F_OK) == 0);
   const bool has_p = (access(pnode, F_OK) == 0);
   if (!has_r && !has_p)
      return NULL;
   /* Allocate single contiguous drmDevice + pointers + strings block */
   const size_t rlen = strlen(rnode) + 1;
   const size_t plen = strlen(pnode) + 1;
   const size_t sz = sizeof(drmDevice) + sizeof(char *) * DRM_NODE_MAX +
                     sizeof(drmPciBusInfo) + sizeof(drmPciDeviceInfo) + rlen + plen;
   uint8_t *blk = calloc(1, sz);
   if (!blk)
      return NULL;
   drmDevicePtr dev = (drmDevicePtr)blk;
   char **nodes = (char **)(blk + sizeof(drmDevice));
   drmPciBusInfoPtr pbus = (drmPciBusInfoPtr)(nodes + DRM_NODE_MAX);
   drmPciDeviceInfoPtr pdev = (drmPciDeviceInfoPtr)(pbus + 1);
   char *rstr = (char *)(pdev + 1);
   char *pstr = rstr + rlen;
   if (has_r) {
      memcpy(rstr, rnode, rlen);
      nodes[DRM_NODE_RENDER] = rstr;
      dev->available_nodes |= (1 << DRM_NODE_RENDER);
   }
   if (has_p) {
      memcpy(pstr, pnode, plen);
      nodes[DRM_NODE_PRIMARY] = pstr;
      dev->available_nodes |= (1 << DRM_NODE_PRIMARY);
   }
   uint16_t vendor_id = 0x10de;
   uint16_t device_id = 0x26b1;
   hb_query_nouveau_pci_id(has_r ? rnode : pnode, &vendor_id, &device_id);
   pbus->domain = 0;
   pbus->bus = 1;
   pbus->dev = 0;
   pbus->func = 0;
   pdev->vendor_id = vendor_id;
   pdev->device_id = device_id;
   /* g_nv_name_released.h matches (0, 0) for RTX 4090/5090 and (0x16a1, 0x10de) for RTX 6000 Ada */
   pdev->subvendor_id = (device_id == 0x26b1) ? 0x10de : 0x0000;
   pdev->subdevice_id = (device_id == 0x26b1) ? 0x16a1 : 0x0000;
   pdev->revision_id = 0xa1;
   dev->nodes = nodes;
   dev->bustype = DRM_BUS_PCI;
   dev->businfo.pci = pbus;
   dev->deviceinfo.pci = pdev;
   return dev;
}
"""
    anchor = "drm_public int drmGetDeviceFromDevId("
    assert anchor in t, f"{anchor} not found in {target}"
    if "hb_synth_render_device" in t:
        # Idempotently upgrade an earlier hardcoded-0x26b1 xf86drm.c patch in place
        old_pat = re.compile(
            r"/\* HobbyOS fallback: synthesize /dev/dri/renderD128.*?static drmDevicePtr\s+hb_synth_render_device\(void\)\s*\{.*?\n\}\n",
            re.S,
        )
        t_new, n_rep = old_pat.subn(synth_helper.lstrip("\n"), t, count=1)
        assert n_rep == 1, f"failed to upgrade legacy hb_synth_render_device in {target}"
        with open(target, "w", encoding="utf-8") as f:
            f.write(t_new)
        print(f"patch_mesa: upgraded [libdrm HobbyOS dynamic PCI ID] in {os.path.relpath(target)}")
        return
    t = t.replace(anchor, synth_helper + "\n" + anchor, 1)

    # Hook drmGetDevices2 early when /sys/class/drm is missing
    m = re.search(r"drm_public int drmGetDevices2\([^)]*\)\s*\{", t)
    assert m, "drmGetDevices2 body start not found"
    inject = (
        "\n   if (access(\"/sys/class/drm\", F_OK) != 0) {\n"
        "      drmDevicePtr hb_dev = hb_synth_render_device();\n"
        "      if (!hb_dev) return 0;\n"
        "      if (devices && max_devices > 0) devices[0] = hb_dev;\n"
        "      else free(hb_dev);\n"
        "      return 1;\n"
        "   }\n"
    )
    t = t[:m.end()] + inject + t[m.end():]

    # Hook drmGetDevice2 / drmGetDeviceFromDevId if present
    for fn in ("drmGetDevice2", "drmGetDeviceFromDevId"):
        pat = re.search(rf"drm_public int {fn}\([^)]*\)\s*\{{", t)
        if pat:
            inj = (
                "\n   if (access(\"/sys/class/drm\", F_OK) != 0) {\n"
                "      drmDevicePtr hb_dev = hb_synth_render_device();\n"
                "      if (!hb_dev) return -ENODEV;\n"
                "      *device = hb_dev;\n"
                "      return 0;\n"
                "   }\n"
            )
            t = t[:pat.end()] + inj + t[pat.end():]

    with open(target, "w", encoding="utf-8") as f:
        f.write(t)
    print(f"patch_mesa: applied [libdrm HobbyOS renderD128 discovery] in {os.path.relpath(target)}")


def patch_vk_log(src):
    p = os.path.join(src, "src/vulkan/runtime/vk_log.c")
    with open(p, "r", encoding="utf-8") as f:
        t = f.read()
    if "HB_NVK_ERR_LOG" in t:
        print("patch_mesa: vk_log.c already patched")
        return

    helper = (
        "#include <unistd.h>\n"
        "#include <stdlib.h>\n"
        "#include <stdio.h>\n\n"
        "/* HB_NVK_ERR_LOG: always mirror Vulkan error logs to stderr on HobbyOS */\n"
        "static inline int hb_nvk_err_log_enabled(void)\n"
        "{\n"
        "   static int cached = -1;\n"
        "   if (cached < 0)\n"
        "      cached = (getenv(\"NVK_LOG_ERRORS\") != NULL ||\n"
        "                access(\"/sys/class/drm\", F_OK) != 0) ? 1 : 0;\n"
        "   return cached;\n"
        "}\n"
    )
    t = t.replace('#include "util/log.h"\n', '#include "util/log.h"\n' + helper, 1)

    old_dbg_guard = """#if !MESA_DEBUG
   if (unlikely(!instance) ||
       (likely(!instance->enable_debug_logging) &&
        likely(list_is_empty(&instance->debug_utils.callbacks)) &&
        likely(list_is_empty(&instance->debug_report.callbacks))))
      return;
#endif"""
    new_dbg_guard = """#if !MESA_DEBUG
   const bool hb_force_err =
      (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) &&
      hb_nvk_err_log_enabled();
   if (!hb_force_err &&
       (unlikely(!instance) ||
        (likely(!instance->enable_debug_logging) &&
         likely(list_is_empty(&instance->debug_utils.callbacks)) &&
         likely(list_is_empty(&instance->debug_report.callbacks)))))
      return;
#endif"""
    assert t.count(old_dbg_guard) == 1, "vk_log.c MESA_DEBUG guard not found"
    t = t.replace(old_dbg_guard, new_dbg_guard, 1)

    old_msg_id = '   char *message_idname = ralloc_asprintf(NULL, "%s:%d", file, line);\n'
    new_msg_id = (
        '   char *message_idname = ralloc_asprintf(NULL, "%s:%d", file, line);\n'
        '   if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) &&\n'
        '       hb_nvk_err_log_enabled()) {\n'
        '      fprintf(stderr, "[NVK_ERR] %s: %s\\n", message_idname, message);\n'
        '      fflush(stderr);\n'
        '   }\n'
    )
    assert t.count(old_msg_id) == 1, "vk_log.c message_idname not found"
    t = t.replace(old_msg_id, new_msg_id, 1)

    old_errv_body = """   if (format) {
      char *message = ralloc_vasprintf(NULL, format, va);

      if (object) {
         __vk_log(VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT,
                  VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
                  VK_LOG_OBJS(object), file, line,
                  "%s (%s)", message, error_str);
      } else {
         __vk_log(VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT,
                  VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
                  VK_LOG_NO_OBJS(instance), file, line,
                  "%s (%s)", message, error_str);
      }

      ralloc_free(message);
   } else {
      if (object) {
         __vk_log(VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT,
                  VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
                  VK_LOG_OBJS(object), file, line,
                  "%s", error_str);
      } else {
         __vk_log(VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT,
                  VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
                  VK_LOG_NO_OBJS(instance), file, line,
                  "%s", error_str);
      }
   }"""
    new_errv_body = """   if (format) {
      char *message = ralloc_vasprintf(NULL, format, va);
      if (error < 0 && hb_nvk_err_log_enabled()) {
         fprintf(stderr, "[NVK_ERR] %s:%d: %s (%s)\\n",
                 file, line, message ? message : "", error_str);
         fflush(stderr);
      }

      if (object) {
         __vk_log(VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT,
                  VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
                  VK_LOG_OBJS(object), file, line,
                  "%s (%s)", message, error_str);
      } else {
         __vk_log(VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT,
                  VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
                  VK_LOG_NO_OBJS(instance), file, line,
                  "%s (%s)", message, error_str);
      }

      ralloc_free(message);
   } else {
      if (error < 0 && hb_nvk_err_log_enabled()) {
         fprintf(stderr, "[NVK_ERR] %s:%d: %s\\n", file, line, error_str);
         fflush(stderr);
      }
      if (object) {
         __vk_log(VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT,
                  VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
                  VK_LOG_OBJS(object), file, line,
                  "%s", error_str);
      } else {
         __vk_log(VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT,
                  VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
                  VK_LOG_NO_OBJS(instance), file, line,
                  "%s", error_str);
      }
   }"""
    assert t.count(old_errv_body) == 1, "vk_log.c __vk_errorv body not found"
    t = t.replace(old_errv_body, new_errv_body, 1)

    with open(p, "w", encoding="utf-8") as f:
        f.write(t)
    print("patch_mesa: applied [vk_log stderr echo on HobbyOS]")


def patch_glx_client_only(src):
    # 1. src/glx/glxclient.h: add no_server_glx flag to struct glx_display
    replace_once(
        os.path.join(src, "src/glx/glxclient.h"),
        "   int minorVersion;\n   /*@} */",
        "   int minorVersion;\n   /*@} */\n   bool no_server_glx;",
        "glxclient.h no_server_glx field",
    )

    # 2. src/glx/glxext.c: allow client-side GLX (Kopper/Zink) when X server lacks GLX extension
    p_ext = os.path.join(src, "src/glx/glxext.c")
    with open(p_ext, "r", encoding="utf-8") as f:
        te = f.read()
    if "HB_CLIENT_ONLY_GLX" not in te:
        old_scr_init = """   psc->drawable_vtable = &glx_protocol_drawable_vtable;

   if (!getVisualConfigs(psc, priv, screen))
      return GL_FALSE;

   if (!getFBConfigs(psc, priv, screen))
      return GL_FALSE;"""
        new_scr_init = """   psc->drawable_vtable = &glx_protocol_drawable_vtable;

   if (priv->no_server_glx) {
      psc->serverGLXexts = strdup(
         "GLX_ARB_create_context GLX_ARB_create_context_profile "
         "GLX_EXT_no_config_context GLX_ARB_multisample "
         "GLX_EXT_framebuffer_sRGB GLX_MESA_swap_control "
         "GLX_EXT_swap_control GLX_SGI_swap_control GLX_EXT_buffer_age");
      psc->serverGLXvendor = strdup("Mesa Project and HobbyOS");
      psc->serverGLXversion = strdup("1.4");
      psc->visuals = NULL;
      psc->configs = NULL;
      return GL_TRUE;
   }

   if (!getVisualConfigs(psc, priv, screen))
      return GL_FALSE;

   if (!getFBConfigs(psc, priv, screen))
      return GL_FALSE;"""
        assert te.count(old_scr_init) == 1, "glxext.c glx_screen_init not found"
        te = te.replace(old_scr_init, new_scr_init, 1)

        old_init = """   codes = XInitExtension(dpy, __glXExtensionName);
   if (!codes) {
      free(dpyPriv);
      return NULL;
   }

   dpyPriv->codes = *codes;
   dpyPriv->dpy = dpy;

   /* This GLX implementation requires GLX 1.3 */
   if (!QueryVersion(dpy, dpyPriv->codes.major_opcode,
\t\t     &majorVersion, &dpyPriv->minorVersion)
       || (majorVersion != 1)
       || (majorVersion == 1 && dpyPriv->minorVersion < 3)) {
      free(dpyPriv);
      return NULL;
   }

   for (i = 0; i < __GLX_NUMBER_EVENTS; i++) {
      XESetWireToEvent(dpy, dpyPriv->codes.first_event + i, __glXWireToEvent);
      XESetEventToWire(dpy, dpyPriv->codes.first_event + i, __glXEventToWire);
   }

   XESetCloseDisplay(dpy, dpyPriv->codes.extension, __glXCloseDisplay);
   XESetErrorString (dpy, dpyPriv->codes.extension, __glXErrorString);"""
        new_init = """   /* HB_CLIENT_ONLY_GLX: synthesize client-side GLX when XHOBBY lacks GLX ext */
   codes = XInitExtension(dpy, __glXExtensionName);
   if (!codes) {
      const bool hb_client_glx =
         (access("/sys/class/drm", F_OK) != 0) ||
         debug_get_bool_option("HB_NO_SERVER_GLX", false);
      if (!hb_client_glx) {
         free(dpyPriv);
         return NULL;
      }
      codes = XAddExtension(dpy);
      if (!codes) {
         free(dpyPriv);
         return NULL;
      }
      dpyPriv->codes = *codes;
      dpyPriv->codes.major_opcode = 0;
      dpyPriv->no_server_glx = true;
      dpyPriv->dpy = dpy;
      dpyPriv->minorVersion = 4;
   } else {
      dpyPriv->codes = *codes;
      dpyPriv->dpy = dpy;

      /* This GLX implementation requires GLX 1.3 */
      if (!QueryVersion(dpy, dpyPriv->codes.major_opcode,
\t\t        &majorVersion, &dpyPriv->minorVersion)
          || (majorVersion != 1)
          || (majorVersion == 1 && dpyPriv->minorVersion < 3)) {
         free(dpyPriv);
         return NULL;
      }

      for (i = 0; i < __GLX_NUMBER_EVENTS; i++) {
         XESetWireToEvent(dpy, dpyPriv->codes.first_event + i, __glXWireToEvent);
         XESetEventToWire(dpy, dpyPriv->codes.first_event + i, __glXEventToWire);
      }
      XESetErrorString (dpy, dpyPriv->codes.extension, __glXErrorString);
   }

   XESetCloseDisplay(dpy, dpyPriv->codes.extension, __glXCloseDisplay);"""
        assert te.count(old_init) == 1, "glxext.c __glXInitialize block not found"
        te = te.replace(old_init, new_init, 1)

        te = te.replace(
            '   const bool hb_no_dri3_ok = access("/sys/class/drm", F_OK) != 0 ||\n'
            '      debug_get_bool_option("LIBGL_KOPPER_DRI2", false);',
            '   const bool hb_no_dri3_ok = dpyPriv->no_server_glx ||\n'
            '      access("/sys/class/drm", F_OK) != 0 ||\n'
            '      debug_get_bool_option("LIBGL_KOPPER_DRI2", false);',
            1,
        )

        old_ci = "   glxSendClientInfo(dpyPriv, -1);\n"
        new_ci = "   if (!dpyPriv->no_server_glx)\n      glxSendClientInfo(dpyPriv, -1);\n"
        assert te.count(old_ci) == 1, "glxext.c glxSendClientInfo not found"
        te = te.replace(old_ci, new_ci, 1)

        with open(p_ext, "w", encoding="utf-8") as f:
            f.write(te)
        print("patch_mesa: applied [glxext client-side GLX]")

    # 3. src/glx/dri_common.c: synthesize glx_config lists from driver_configs when no_server_glx
    p_dri = os.path.join(src, "src/glx/dri_common.c")
    with open(p_dri, "r", encoding="utf-8") as f:
        td = f.read()
    if "hb_build_configs_from_dri" not in td:
        helper_dri = """
static int
hb_glx_visual_type(int cls)
{
   switch (cls) {
   case TrueColor:   return GLX_TRUE_COLOR;
   case DirectColor: return GLX_DIRECT_COLOR;
   case PseudoColor: return GLX_PSEUDO_COLOR;
   case StaticColor: return GLX_STATIC_COLOR;
   case GrayScale:   return GLX_GRAY_SCALE;
   case StaticGray:  return GLX_STATIC_GRAY;
   default:          return GLX_TRUE_COLOR;
   }
}

static struct glx_config *
hb_dri_config_to_glx(const struct dri_config *dc, const XVisualInfo *vis,
                     int screen, int fbid, const struct dri_config *dri_ref)
{
   __GLXDRIconfigPrivate *driConfig = calloc(1, sizeof *driConfig);
   if (!driConfig)
      return NULL;
   struct glx_config *m = &driConfig->base;
   unsigned int attrib, value;
   int i = 0;

   m->visualID = vis ? (GLint)vis->visualid : GLX_DONT_CARE;
   m->visualType = vis ? hb_glx_visual_type(vis->class) : GLX_DONT_CARE;
   m->visualRating = GLX_NONE;
   m->transparentPixel = GLX_NONE;
   m->transparentRed = GLX_DONT_CARE;
   m->transparentGreen = GLX_DONT_CARE;
   m->transparentBlue = GLX_DONT_CARE;
   m->transparentAlpha = GLX_DONT_CARE;
   m->transparentIndex = GLX_DONT_CARE;
   m->xRenderable = GL_TRUE;
   m->drawableType = GLX_WINDOW_BIT | GLX_PIXMAP_BIT | GLX_PBUFFER_BIT;
   m->fbconfigID = fbid;
   m->screen = screen;
   m->bindToTextureRgb = GLX_DONT_CARE;
   m->bindToTextureRgba = GLX_DONT_CARE;
   m->bindToMipmapTexture = GLX_DONT_CARE;
   m->bindToTextureTargets = GLX_DONT_CARE;
   m->yInverted = GLX_DONT_CARE;
   m->sRGBCapable = GL_FALSE;
   m->maxPbufferWidth = 4096;
   m->maxPbufferHeight = 4096;
   m->maxPbufferPixels = 4096 * 4096;

   while (driIndexConfigAttrib(dc, i++, &attrib, &value)) {
      bool mapped = false;
      for (unsigned j = 0; j < ARRAY_SIZE(attribMap); j++) {
         if (attribMap[j].attrib == attrib) {
            *(unsigned int *)((char *)m + attribMap[j].offset) = value;
            mapped = true;
            break;
         }
      }
      if (mapped)
         continue;
      switch (attrib) {
      case __DRI_ATTRIB_RENDER_TYPE:
         m->renderType = 0;
         if (value & __DRI_ATTRIB_RGBA_BIT)
            m->renderType |= GLX_RGBA_BIT;
         if (value & __DRI_ATTRIB_COLOR_INDEX_BIT)
            m->renderType |= GLX_COLOR_INDEX_BIT;
         if (value & __DRI_ATTRIB_FLOAT_BIT)
            m->renderType |= GLX_RGBA_FLOAT_BIT_ARB;
         if (value & __DRI_ATTRIB_UNSIGNED_FLOAT_BIT)
            m->renderType |= GLX_RGBA_UNSIGNED_FLOAT_BIT_EXT;
         break;
      case __DRI_ATTRIB_CONFIG_CAVEAT:
         if (value & __DRI_ATTRIB_NON_CONFORMANT_CONFIG)
            m->visualRating = GLX_NON_CONFORMANT_CONFIG;
         else if (value & __DRI_ATTRIB_SLOW_BIT)
            m->visualRating = GLX_SLOW_CONFIG;
         else
            m->visualRating = GLX_NONE;
         break;
      case __DRI_ATTRIB_BIND_TO_TEXTURE_TARGETS:
         m->bindToTextureTargets = 0;
         if (value & __DRI_ATTRIB_TEXTURE_1D_BIT)
            m->bindToTextureTargets |= GLX_TEXTURE_1D_BIT_EXT;
         if (value & __DRI_ATTRIB_TEXTURE_2D_BIT)
            m->bindToTextureTargets |= GLX_TEXTURE_2D_BIT_EXT;
         if (value & __DRI_ATTRIB_TEXTURE_RECTANGLE_BIT)
            m->bindToTextureTargets |= GLX_TEXTURE_RECTANGLE_BIT_EXT;
         break;
      default:
         break;
      }
   }

   if (vis) {
      m->redMask = vis->red_mask;
      m->greenMask = vis->green_mask;
      m->blueMask = vis->blue_mask;
      m->alphaMask = (m->alphaBits && vis->depth == 32) ? 0xff000000U : 0;
   }
   driConfig->driConfig = dri_ref;
   return &driConfig->base;
}

static void
hb_build_configs_from_dri(Display *dpy, int screen,
                          const struct dri_config **driConfigs,
                          struct glx_config **configs_out,
                          struct glx_config **visuals_out)
{
   XVisualInfo tmpl = { .screen = screen };
   int nvis = 0;
   XVisualInfo *vinfo = XGetVisualInfo(dpy, VisualScreenMask, &tmpl, &nvis);
   XVisualInfo vis_list[16];
   int n_tc = 0;
   VisualID def_vid = XVisualIDFromVisual(DefaultVisual(dpy, screen));
   bool have_depth24 = false, have_depth32 = false;

   if (vinfo && nvis > 0) {
      for (int pass = 0; pass < 2 && n_tc < 16; pass++) {
         for (int i = 0; i < nvis && n_tc < 16; i++) {
            if (vinfo[i].class != TrueColor ||
                (vinfo[i].depth != 24 && vinfo[i].depth != 32))
               continue;
            if ((pass == 0) != (vinfo[i].visualid == def_vid))
               continue;
            vis_list[n_tc++] = vinfo[i];
            if (vinfo[i].depth == 24)
               have_depth24 = true;
            if (vinfo[i].depth == 32)
               have_depth32 = true;
         }
      }
      if (n_tc == 0) {
         for (int i = 0; i < nvis; i++) {
            if (vinfo[i].visualid == def_vid) {
               vis_list[n_tc++] = vinfo[i];
               break;
            }
         }
         if (n_tc == 0)
            vis_list[n_tc++] = vinfo[0];
      }
   }

   struct glx_config cfg_head = { .next = NULL }, *cfg_tail = &cfg_head;
   struct glx_config vis_head = { .next = NULL }, *vis_tail = &vis_head;
   int fbid = 1;

   for (int v = 0; v < n_tc; v++) {
      const XVisualInfo *vis = &vis_list[v];
      bool added_vis = false;
      const struct dri_config *best_dc = NULL;

      for (int i = 0; driConfigs[i]; i++) {
         struct glx_config *probe =
            hb_dri_config_to_glx(driConfigs[i], vis, screen, 0, driConfigs[i]);
         if (!probe)
            continue;
         bool keep = (probe->renderType & GLX_RGBA_BIT) &&
                     probe->redBits == 8 && probe->greenBits == 8 &&
                     probe->blueBits == 8 &&
                     (probe->alphaBits == 8 || probe->alphaBits == 0);
         if (keep && have_depth24 && have_depth32) {
            if (vis->depth == 24 && probe->alphaBits != 0)
               keep = false;
            if (vis->depth == 32 && probe->alphaBits != 8)
               keep = false;
         }
         if (keep) {
            if (!best_dc ||
                (probe->doubleBufferMode && probe->depthBits == 24 &&
                 probe->stencilBits == 8 && probe->samples == 0 &&
                 !probe->sRGBCapable &&
                 (probe->alphaBits == 8 || !have_depth32))) {
               best_dc = driConfigs[i];
            }
            probe->fbconfigID = fbid++;
            cfg_tail->next = probe;
            cfg_tail = probe;
         } else {
            free(probe);
         }
      }

      if (best_dc) {
         struct glx_config *vc =
            hb_dri_config_to_glx(best_dc, vis, screen, fbid++, best_dc);
         if (vc) {
            vis_tail->next = vc;
            vis_tail = vc;
            added_vis = true;
         }
      }
      (void)added_vis;
   }

   if (vinfo)
      XFree(vinfo);

   *configs_out = cfg_head.next;
   *visuals_out = vis_head.next;
}
"""
        old_conv_call = """   configs = driConvertConfigs(psc->configs, driver_configs);
   visuals = driConvertConfigs(psc->visuals, driver_configs);"""
        new_conv_call = """   if (priv->no_server_glx) {
      hb_build_configs_from_dri(priv->dpy, screen, driver_configs, &configs, &visuals);
   } else {
      configs = driConvertConfigs(psc->configs, driver_configs);
      visuals = driConvertConfigs(psc->visuals, driver_configs);
   }"""
        assert td.count(old_conv_call) == 1, "dri_common.c driConvertConfigs call not found"
        anchor = "struct glx_config *\ndriConvertConfigs("
        assert td.count(anchor) == 1, "dri_common.c driConvertConfigs anchor not found"
        td = td.replace(anchor, helper_dri + "\n" + anchor, 1)
        td = td.replace(old_conv_call, new_conv_call, 1)
        with open(p_dri, "w", encoding="utf-8") as f:
            f.write(td)
        print("patch_mesa: applied [dri_common client-side config builder]")

    # 4. src/glx/glxcmds.c: guard wire requests when no_server_glx
    p_cmds = os.path.join(src, "src/glx/glxcmds.c")
    with open(p_cmds, "r", encoding="utf-8") as f:
        tc = f.read()
    if "HB_GLXCMDS_NO_SERVER" not in tc:
        tc = tc.replace(
            "   gc->majorOpcode = __glXSetupForCommand(psc->display->dpy);\n"
            "   if (!gc->majorOpcode)\n"
            "      return False;",
            "   /* HB_GLXCMDS_NO_SERVER */\n"
            "   gc->majorOpcode = __glXSetupForCommand(psc->display->dpy);\n"
            "   if (!gc->majorOpcode && !psc->display->no_server_glx)\n"
            "      return False;",
            1,
        )
        old_isdir = """   c = XGetXCBConnection(dpy);
   reply = xcb_glx_is_direct_reply(c, xcb_glx_is_direct(c, contextID), &err);"""
        new_isdir = """   {
      struct glx_display *hb_priv = __glXInitialize(dpy);
      if (hb_priv && hb_priv->no_server_glx) {
         if (error)
            *error = False;
         return True;
      }
   }

   c = XGetXCBConnection(dpy);
   reply = xcb_glx_is_direct_reply(c, xcb_glx_is_direct(c, contextID), &err);"""
        assert tc.count(old_isdir) == 1, "glxcmds.c __glXIsDirect not found"
        tc = tc.replace(old_isdir, new_isdir, 1)

        old_createctx = """   LockDisplay(dpy);
   switch (code) {"""
        new_createctx = """   if (psc->display->no_server_glx) {
      gc->xid = XAllocID(dpy);
      gc->share_xid = shareList ? shareList->xid : None;
      gc->imported = GL_FALSE;
      return (GLXContext) gc;
   }

   LockDisplay(dpy);
   switch (code) {"""
        assert tc.count(old_createctx) == 1, "glxcmds.c CreateContext not found"
        tc = tc.replace(old_createctx, new_createctx, 1)

        old_dest = """static void
glx_send_destroy_context(Display *dpy, XID xid)
{
   CARD8 opcode = __glXSetupForCommand(dpy);"""
        new_dest = """static void
glx_send_destroy_context(Display *dpy, XID xid)
{
   struct glx_display *hb_priv = __glXInitialize(dpy);
   if (!hb_priv || hb_priv->no_server_glx)
      return;
   CARD8 opcode = __glXSetupForCommand(dpy);"""
        assert tc.count(old_dest) == 1, "glxcmds.c glx_send_destroy_context not found"
        tc = tc.replace(old_dest, new_dest, 1)

        old_qext = """   rv = XQueryExtension(dpy, GLX_EXTENSION_NAME, &major_op, &evb, &erb);
   if (rv) {"""
        new_qext = """   rv = XQueryExtension(dpy, GLX_EXTENSION_NAME, &major_op, &evb, &erb);
   if (!rv) {
      struct glx_display *hb_priv = __glXInitialize(dpy);
      if (hb_priv && hb_priv->no_server_glx) {
         if (errorBase)
            *errorBase = 0;
         if (eventBase)
            *eventBase = 0;
         return True;
      }
   }
   if (rv) {"""
        assert tc.count(old_qext) == 1, "glxcmds.c glXQueryExtension not found"
        tc = tc.replace(old_qext, new_qext, 1)

        old_qextstr = """   if (!psc->effectiveGLXexts) {
      if (!psc->serverGLXexts) {
         psc->serverGLXexts =
            __glXQueryServerString(dpy, screen, GLX_EXTENSIONS);
      }"""
        new_qextstr = """   if (!psc->effectiveGLXexts) {
      if (!psc->serverGLXexts && !priv->no_server_glx) {
         psc->serverGLXexts =
            __glXQueryServerString(dpy, screen, GLX_EXTENSIONS);
      }"""
        assert tc.count(old_qextstr) == 1, "glxcmds.c glXQueryExtensionsString not found"
        tc = tc.replace(old_qextstr, new_qextstr, 1)

        old_qsrv = """   if (*str == NULL) {
      *str = __glXQueryServerString(dpy, screen, name);
   }"""
        new_qsrv = """   if (*str == NULL) {
      *str = priv->no_server_glx ? strdup("") : __glXQueryServerString(dpy, screen, name);
   }"""
        assert tc.count(old_qsrv) == 1, "glxcmds.c glXQueryServerString not found"
        tc = tc.replace(old_qsrv, new_qsrv, 1)

        with open(p_cmds, "w", encoding="utf-8") as f:
            f.write(tc)
        print("patch_mesa: applied [glxcmds no_server_glx guards]")

    # 5. src/glx/create_context.c: skip wire X_GLXCreateContextAttribsARB when no_server_glx
    p_cc = os.path.join(src, "src/glx/create_context.c")
    with open(p_cc, "r", encoding="utf-8") as f:
        tcc = f.read()
    if "HB_NO_SERVER_GLX_CC" not in tcc:
        old_cc = """   xid = xcb_generate_id(c);
   share_xid = (share != NULL) ? share->xid : 0;"""
        new_cc = """   /* HB_NO_SERVER_GLX_CC */
   xid = xcb_generate_id(c);
   share_xid = (share != NULL) ? share->xid : 0;
   if (psc->display->no_server_glx) {
      gc->xid = xid;
      gc->share_xid = share_xid;
      free(attrib_list);
      return (GLXContext) gc;
   }"""
        assert tcc.count(old_cc) == 1, "create_context.c xcb_generate_id not found"
        tcc = tcc.replace(old_cc, new_cc, 1)
        with open(p_cc, "w", encoding="utf-8") as f:
            f.write(tcc)
        print("patch_mesa: applied [create_context no_server_glx guard]")

    # 6. src/glx/glx_pbuffer.c: skip wire drawable requests when no_server_glx
    p_pb = os.path.join(src, "src/glx/glx_pbuffer.c")
    with open(p_pb, "r", encoding="utf-8") as f:
        tp = f.read()
    if "HB_NO_SERVER_GLX_PB" not in tp:
        old_chg = """   opcode = __glXSetupForCommand(dpy);
   if (!opcode)
      return;

   LockDisplay(dpy);

   xGLXChangeDrawableAttributesReq *req;"""
        new_chg = """   /* HB_NO_SERVER_GLX_PB */
   if (!priv->no_server_glx) {
      opcode = __glXSetupForCommand(dpy);
      if (!opcode)
         return;

      LockDisplay(dpy);

      xGLXChangeDrawableAttributesReq *req;"""
        assert tp.count(old_chg) == 1, "glx_pbuffer.c ChangeDrawableAttribute start not found"
        tp = tp.replace(old_chg, new_chg, 1)

        old_chg_end = """   (void) memcpy(output, attribs, sizeof(CARD32) * 2 * num_attribs);

   UnlockDisplay(dpy);
   SyncHandle();"""
        new_chg_end = """      (void) memcpy(output, attribs, sizeof(CARD32) * 2 * num_attribs);

      UnlockDisplay(dpy);
      SyncHandle();
   }"""
        assert tp.count(old_chg_end) == 1, "glx_pbuffer.c ChangeDrawableAttribute end not found"
        tp = tp.replace(old_chg_end, new_chg_end, 1)

        old_qattr_op = """   opcode = __glXSetupForCommand(dpy);
   if (!opcode)
      return 0;"""
        new_qattr_op = """   if (!priv->no_server_glx) {
      opcode = __glXSetupForCommand(dpy);
      if (!opcode)
         return 0;
   }"""
        assert tp.count(old_qattr_op) == 1, "glx_pbuffer.c GetDrawableAttribute opcode not found"
        tp = tp.replace(old_qattr_op, new_qattr_op, 1)

        old_qattr_lock = """   LockDisplay(dpy);

   xGLXGetDrawableAttributesReq *req;"""
        new_qattr_lock = """   if (priv->no_server_glx) {
      if (pdraw && attribute == GLX_FBCONFIG_ID) {
         xcb_connection_t *conn = XGetXCBConnection(dpy);
         if (conn) {
            xcb_get_window_attributes_cookie_t cookie =
               xcb_get_window_attributes(conn, pdraw->xDrawable);
            xcb_get_window_attributes_reply_t *attr =
               xcb_get_window_attributes_reply(conn, cookie, NULL);
            if (attr) {
               struct glx_config *conf =
                  glx_config_find_visual(pdraw->psc->configs, attr->visual);
               free(attr);
               if (conf) {
                  *value = conf->fbconfigID;
                  return 1;
               }
            }
         }
      }
      return 0;
   }

   LockDisplay(dpy);

   xGLXGetDrawableAttributesReq *req;"""
        assert tp.count(old_qattr_lock) == 1, "glx_pbuffer.c GetDrawableAttribute lock not found"
        tp = tp.replace(old_qattr_lock, new_qattr_lock, 1)

        old_pdest = """   opcode = __glXSetupForCommand(dpy);
   if (!opcode)
      return;

   LockDisplay(dpy);

   GetReq(GLXDestroyPbuffer, req);"""
        new_pdest = """   struct glx_display *hb_priv = __glXInitialize(dpy);
   if (!hb_priv || hb_priv->no_server_glx)
      return;

   opcode = __glXSetupForCommand(dpy);
   if (!opcode)
      return;

   LockDisplay(dpy);

   GetReq(GLXDestroyPbuffer, req);"""
        assert tp.count(old_pdest) == 1, "glx_pbuffer.c protocolDestroyDrawable not found"
        tp = tp.replace(old_pdest, new_pdest, 1)

        old_cdraw = """   opcode = __glXSetupForCommand(dpy);
   if (!opcode)
      return None;

   /* Only window/pixmap drawables carry a client-side struct glx_drawable
    * (used to keep track of swap-buffer event serial numbers). */
   if (type != GLX_PBUFFER_BIT) {
      glxDraw = malloc(sizeof(*glxDraw));
      if (!glxDraw)
         return None;
   }

   LockDisplay(dpy);"""
        new_cdraw = """   struct glx_display *hb_priv = __glXInitialize(dpy);
   if (!hb_priv)
      return None;

   if (!hb_priv->no_server_glx) {
      opcode = __glXSetupForCommand(dpy);
      if (!opcode)
         return None;
   }

   /* Only window/pixmap drawables carry a client-side struct glx_drawable
    * (used to keep track of swap-buffer event serial numbers). */
   if (type != GLX_PBUFFER_BIT) {
      glxDraw = malloc(sizeof(*glxDraw));
      if (!glxDraw)
         return None;
   }

   if (hb_priv->no_server_glx) {
      xid = XAllocID(dpy);
      if (type == GLX_PBUFFER_BIT)
         destroyCode = X_GLXDestroyPbuffer;
      else if (type == GLX_WINDOW_BIT)
         destroyCode = X_GLXDestroyWindow;
      else
         destroyCode = X_GLXDestroyPixmap;
   } else {
      LockDisplay(dpy);"""
        assert tp.count(old_cdraw) == 1, "glx_pbuffer.c CreateDrawable start not found"
        tp = tp.replace(old_cdraw, new_cdraw, 1)

        old_cdraw_end = """   if (attrib_list)
      memcpy(data, attrib_list, 8 * i);

   UnlockDisplay(dpy);
   SyncHandle();"""
        new_cdraw_end = """      if (attrib_list)
         memcpy(data, attrib_list, 8 * i);

      UnlockDisplay(dpy);
      SyncHandle();
   }"""
        assert tp.count(old_cdraw_end) == 1, "glx_pbuffer.c CreateDrawable end not found"
        tp = tp.replace(old_cdraw_end, new_cdraw_end, 1)

        with open(p_pb, "w", encoding="utf-8") as f:
            f.write(tp)
        print("patch_mesa: applied [glx_pbuffer no_server_glx guards]")


def patch_zink_kopper(src):
    p = os.path.join(src, "src/gallium/drivers/zink/zink_kopper.c")
    with open(p, "r", encoding="utf-8") as f:
        t = f.read()
    if "HB_ZINK_KOPPER_SYNC" in t:
        print("patch_mesa: zink_kopper.c already patched")
        return

    hdr_inj = (
        "#include <stdio.h>\n"
        "#include <stdlib.h>\n"
        "#include <unistd.h>\n\n"
        "/* HB_ZINK_KOPPER_SYNC: run Kopper QueuePresentKHR synchronously on HobbyOS\n"
        " * so single-frame glXSwapBuffers + XSync completes before return and\n"
        " * background flush_queue threads do not race non-XInitThreads Xlib apps. */\n"
        "static inline bool hb_kopper_sync_present(void)\n"
        "{\n"
        "   static int cached = -1;\n"
        "   if (cached < 0)\n"
        "      cached = (getenv(\"HB_KOPPER_SYNC_PRESENT\") != NULL ||\n"
        "                access(\"/sys/class/drm\", F_OK) != 0) ? 1 : 0;\n"
        "   return cached != 0;\n"
        "}\n"
    )
    t = t.replace('#include "zink_kopper.h"\n', '#include "zink_kopper.h"\n' + hdr_inj, 1)

    old_async = """   cdt->async = util_queue_is_initialized(&screen->flush_queue) &&
                cdt->type != KOPPER_WAYLAND;"""
    new_async = """   cdt->async = !hb_kopper_sync_present() &&
                util_queue_is_initialized(&screen->flush_queue) &&
                cdt->type != KOPPER_WAYLAND;"""
    assert t.count(old_async) == 1, "zink_kopper.c cdt->async not found"
    t = t.replace(old_async, new_async, 1)

    old_cs_fail = """   if (error != VK_SUCCESS) {
      return VK_NULL_HANDLE;
   }"""
    new_cs_fail = """   if (error != VK_SUCCESS) {
      if (hb_kopper_sync_present())
         fprintf(stderr, "[ZINK_KOPPER] CreateSurface failed error=%d\\n", error);
      return VK_NULL_HANDLE;
   }"""
    assert t.count(old_cs_fail) == 1, "zink_kopper.c CreateSurface fail not found"
    t = t.replace(old_cs_fail, new_cs_fail, 1)

    old_us_fail = """   if (update_swapchain(screen, cdt, width, height) != VK_SUCCESS)
      goto out;"""
    new_us_fail = """   {
      VkResult us_err = update_swapchain(screen, cdt, width, height);
      if (us_err != VK_SUCCESS) {
         if (hb_kopper_sync_present())
            fprintf(stderr, "[ZINK_KOPPER] update_swapchain(%ux%u) failed err=%d\\n",
                    width, height, us_err);
         goto out;
      }
   }"""
    assert t.count(old_us_fail) == 1, "zink_kopper.c update_swapchain fail not found"
    t = t.replace(old_us_fail, new_us_fail, 1)

    old_qp = """   simple_mtx_lock(&swapchain->lock);
   VkResult error2 = VKSCR(QueuePresentKHR)(screen->queue, &cpi->info);"""
    new_qp = """   simple_mtx_lock(&swapchain->lock);
   VkResult error2 = VKSCR(QueuePresentKHR)(screen->queue, &cpi->info);
   if (error2 != VK_SUCCESS && hb_kopper_sync_present())
      fprintf(stderr, "[ZINK_KOPPER] QueuePresentKHR err=%d\\n", error2);"""
    assert t.count(old_qp) == 1, "zink_kopper.c QueuePresentKHR not found"
    t = t.replace(old_qp, new_qp, 1)

    with open(p, "w", encoding="utf-8") as f:
        f.write(t)
    print("patch_mesa: applied [zink_kopper sync present + diagnostics]")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", required=True, help="Unpacked Mesa 26.2.6 source dir")
    args = ap.parse_args()
    src = os.path.abspath(args.src)
    patch_u_debug(src)
    patch_os_misc(src)
    patch_disk_cache_os(src)
    patch_glx_xxf86vm_and_dri3(src)
    patch_kopper(src)
    patch_zink_kopper(src)
    patch_wsi(src)
    patch_nvk_wsi(src)
    patch_nvk_large_pages(src)
    patch_nvk_memory_limits(src)
    patch_nvk_dgc_qmd_cb0_mask(src)
    patch_nvk_slm_sync(src)
    patch_vk_log(src)
    patch_glx_client_only(src)
    patch_libdrm_if_present(src)


if __name__ == "__main__":
    main()
