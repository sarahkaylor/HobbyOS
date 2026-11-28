#ifndef HB_WSI_X11_H
#define HB_WSI_X11_H

/* HobbyOS zero-copy WSI scanout hook for NVK + Zink/Kopper in
 * src/vulkan/wsi/wsi_common_x11.c.
 *
 * When WSI runs on the sw/scanout path (BUFFER_BLIT into a linear NVK BO),
 * passes image->base.blit.memory (or image->base.memory) to
 * wsi->hobbyos_scanout -> DRM_IOCTL_HOBBYOS_PRESENT, bypassing XPutImage
 * completely while falling back cleanly on -EPERM/-EBUSY.
 */
#include "hb_present_stats.h"

static int hb_x11_scanout_state; /* 0 unread env, 1 on, -1 off */

static uint32_t
hb_x11_scanout_format(VkFormat f)
{
   switch (f) {
   case VK_FORMAT_B8G8R8A8_UNORM:
   case VK_FORMAT_B8G8R8A8_SRGB:
      return 2;   /* B8G8R8X8 */
   case VK_FORMAT_R8G8B8A8_UNORM:
   case VK_FORMAT_R8G8B8A8_SRGB:
      return 134; /* R8G8B8X8 */
   default:
      return 0;
   }
}

static int
hb_x11_scanout(struct x11_swapchain *chain, uint32_t image_index, int *refused)
{
   const struct wsi_device *wsi = chain->base.wsi;
   *refused = 0;
   if (!wsi->hobbyos_scanout || !wsi->sw || hb_x11_scanout_state < 0)
      return 0;
   if (hb_x11_scanout_state == 0) {
      const char *e = hb_getenv("HB_SCANOUT");
      hb_x11_scanout_state = (e && e[0] == '0') ? -1 : 1;
      if (hb_x11_scanout_state < 0)
         return 0;
   }
   struct x11_image *image = &chain->images[image_index];
   const uint32_t fmt = hb_x11_scanout_format(chain->base.image_info.create.format);
   VkDeviceMemory mem = chain->base.blit.type == WSI_SWAPCHAIN_BUFFER_BLIT
                           ? image->base.blit.memory
                           : image->base.memory;
   if (!fmt || mem == VK_NULL_HANDLE || chain->depth < 24 ||
       chain->base.blit.type == WSI_SWAPCHAIN_IMAGE_BLIT)
      return 0;

   uint32_t set_us = 0, flush_us = 0;
   int r = wsi->hobbyos_scanout(chain->base.device, mem, chain->extent.width,
                                chain->extent.height, image->base.row_pitches[0],
                                fmt, chain->window, &set_us, &flush_us);
   if (r == 0) {
      static int taken;
      if (!taken) {
         taken = 1;
         fprintf(stderr,
                 "[HBNVK] scanout active win=0x%x %ux%u pitch=%u fmt=%u (set=%uus flush=%uus)\n",
                 chain->window, chain->extent.width, chain->extent.height,
                 image->base.row_pitches[0], fmt, set_us, flush_us);
      }
      return 1;
   }
   if (r == -EPERM || r == -EBUSY) {
      *refused = 1;
      return 0;
   }
   fprintf(stderr, "[HBNVK] scanout off for this process: %s (%d)\n", strerror(-r), r);
   hb_x11_scanout_state = -1;
   return 0;
}

static void
hb_x11_present_done(struct x11_swapchain *chain, struct x11_image *image)
{
   uint64_t id = image->present_id;
   if (!id)
      return;
   mtx_lock(&chain->present_progress_mutex);
   if (id > chain->present_id) {
      chain->present_id = id;
      u_cnd_monotonic_broadcast(&chain->present_progress_cond);
   }
   mtx_unlock(&chain->present_progress_mutex);
}

#endif /* HB_WSI_X11_H */
