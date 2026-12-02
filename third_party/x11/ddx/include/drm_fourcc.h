/*
 * drm_fourcc.h -- Minimal Linux DRM pixel format & modifier constants for
 * X.Org DRI3 on HobbyOS (third_party/x11/ddx/include/drm_fourcc.h).
 *
 * Values match Linux UAPI <drm/drm_fourcc.h> exactly.
 */
#ifndef HOBBYOS_DRM_FOURCC_H
#define HOBBYOS_DRM_FOURCC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define fourcc_code(a, b, c, d)                                       \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) |   \
     ((uint32_t)(d) << 24))

/* 8 bpp */
#define DRM_FORMAT_C8           fourcc_code('C', '8', ' ', ' ')

/* 16 bpp RGB */
#define DRM_FORMAT_RGB565       fourcc_code('R', 'G', '1', '6')
#define DRM_FORMAT_BGR565       fourcc_code('B', 'G', '1', '6')

/* 32 bpp RGB */
#define DRM_FORMAT_XRGB8888     fourcc_code('X', 'R', '2', '4')
#define DRM_FORMAT_XBGR8888     fourcc_code('X', 'B', '2', '4')
#define DRM_FORMAT_RGBX8888     fourcc_code('R', 'X', '2', '4')
#define DRM_FORMAT_BGRX8888     fourcc_code('B', 'X', '2', '4')

#define DRM_FORMAT_ARGB8888     fourcc_code('A', 'R', '2', '4')
#define DRM_FORMAT_ABGR8888     fourcc_code('A', 'B', '2', '4')
#define DRM_FORMAT_RGBA8888     fourcc_code('R', 'A', '2', '4')
#define DRM_FORMAT_BGRA8888     fourcc_code('B', 'A', '2', '4')

/* 10-bit RGB */
#define DRM_FORMAT_XRGB2101010  fourcc_code('X', 'R', '3', '0')
#define DRM_FORMAT_XBGR2101010  fourcc_code('X', 'B', '3', '0')
#define DRM_FORMAT_ARGB2101010  fourcc_code('A', 'R', '3', '0')
#define DRM_FORMAT_ABGR2101010  fourcc_code('A', 'B', '3', '0')

/* 16-bit float RGB */
#define DRM_FORMAT_XRGB16161616F fourcc_code('X', 'R', '4', 'H')
#define DRM_FORMAT_XBGR16161616F fourcc_code('X', 'B', '4', 'H')
#define DRM_FORMAT_ARGB16161616F fourcc_code('A', 'R', '4', 'H')
#define DRM_FORMAT_ABGR16161616F fourcc_code('A', 'B', '4', 'H')

/* Common YUV */
#define DRM_FORMAT_NV12         fourcc_code('N', 'V', '1', '2')
#define DRM_FORMAT_YUV420       fourcc_code('Y', 'U', '1', '2')

/* Format modifiers */
#define DRM_FORMAT_MOD_VENDOR_NONE 0
#define fourcc_mod_code(vendor, val) \
    ((((uint64_t)(vendor)) << 56) | ((val) & 0x00ffffffffffffffULL))

#define DRM_FORMAT_MOD_INVALID \
    fourcc_mod_code(DRM_FORMAT_MOD_VENDOR_NONE, 0x00ffffffffffffffULL)
#define DRM_FORMAT_MOD_LINEAR \
    fourcc_mod_code(DRM_FORMAT_MOD_VENDOR_NONE, 0ULL)

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_DRM_FOURCC_H */
