#!/usr/bin/env python3
"""Patch unpacked Mesa 26.2.6 source for HobbyOS NVK + Zink + glibc 2.31 compat.

Every patch is safe to run on Linux (VM 210) AND HobbyOS (VM 211): runtime checks
detect HobbyOS when /sys/class/drm is absent (or HB_SW_WSI=1), keeping native
DRI3 + sysfs behavior intact on Linux VM 210 while enabling zero-copy
DRM_IOCTL_HOBBYOS_PRESENT, Zink auto-enable without DRI3, X11 without
libXxf86vm/Present, sysinfo() RAM fallback, PT_TLS <= 1664, and synthesized
/dev/dri/renderD128 discovery on HobbyOS VM 211.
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
    if "HB_SYSINFO_FALLBACK" in t:
        print("patch_mesa: os_misc.c already patched")
        return
    old_inc = '#include "macros.h"\n'
    if "#include <sys/sysinfo.h>" not in t:
        assert old_inc in t, "os_misc.c macros.h include not found"
        t = t.replace(old_inc, old_inc + "#if defined(__linux__)\n#include <sys/sysinfo.h> /* HB_SYSINFO_FALLBACK */\n#endif\n", 1)
    old_fn = """#if DETECT_OS_LINUX
   char *meminfo = os_read_file("/proc/meminfo", NULL);
   if (!meminfo)
      return false;"""
    new_fn = """#if DETECT_OS_LINUX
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
    assert t.count(old_fn) == 1, "os_misc.c meminfo pattern not found"
    t = t.replace(old_fn, new_fn, 1)
    with open(p, "w", encoding="utf-8") as f:
        f.write(t)
    print("patch_mesa: applied [os_misc sysinfo fallback]")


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
    if "hb_synth_render_device" in t:
        print("patch_mesa: xf86drm.c already patched")
        return

    synth_helper = """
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
   pbus->domain = 0;
   pbus->bus = 1;
   pbus->dev = 0;
   pbus->func = 0;
   /* RTX 6000 Ada PCI IDs (matching @gpu-core /dev/dri/renderD128) */
   pdev->vendor_id = 0x10de;
   pdev->device_id = 0x26b1;
   pdev->subvendor_id = 0x10de;
   pdev->subdevice_id = 0x16a2;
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


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", required=True, help="Unpacked Mesa 26.2.6 source dir")
    args = ap.parse_args()
    src = os.path.abspath(args.src)
    patch_u_debug(src)
    patch_os_misc(src)
    patch_glx_xxf86vm_and_dri3(src)
    patch_kopper(src)
    patch_wsi(src)
    patch_nvk_wsi(src)
    patch_libdrm_if_present(src)


if __name__ == "__main__":
    main()
