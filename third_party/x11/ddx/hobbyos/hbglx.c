/*
 * hw/hobbyos/hbglx.c -- Direct-rendering GLX 1.4 + GLVND ("mesa") X11 server
 * extension for HobbyOS's X.Org server (XHOBBY.BIN).
 *
 * Unmodified Google Chrome 158 (--ozone-platform=x11) initializes ANGLE via
 * GLX (DisplayGLX -> libGLX.so.0 -> libGLX_mesa.so.0 -> Zink/Kopper -> NVK
 * over DRI3 + Present). All OpenGL rendering executes client-side via Mesa
 * DRI3/Present; the X server only needs to advertise the GLX 1.4 extension,
 * report GLX_VENDOR_NAMES_EXT="mesa" for libglvnd, expose matching TrueColor
 * VisualConfigs / FBConfigs for depth-24 and depth-32 Composite visuals, and
 * track GLXWindow / GLXPixmap / GLXPbuffer / GLXContext XIDs.
 *
 * Uses only the standard <GL/glxproto.h> / <GL/glxtokens.h> wire definitions
 * shipped by xorgproto (zero server-side libGL or dlopen("swrast_dri.so") dep).
 */
#ifdef HAVE_DIX_CONFIG_H
#include <dix-config.h>
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <X11/X.h>
#include <X11/Xmd.h>
#include <X11/Xproto.h>

/* glxproto.h expects standard GL typedefs when <GL/gl.h> is not present. */
#ifndef GL_TRUE
#define GL_TRUE  1
#define GL_FALSE 0
#endif
typedef uint32_t GLenum;
typedef uint8_t  GLboolean;
typedef uint32_t GLbitfield;
typedef int8_t   GLbyte;
typedef int16_t  GLshort;
typedef int32_t  GLint;
typedef int32_t  GLsizei;
typedef uint8_t  GLubyte;
typedef uint16_t GLushort;
typedef uint32_t GLuint;
typedef float    GLfloat;
typedef float    GLclampf;
typedef double   GLdouble;
typedef double   GLclampd;
typedef void     GLvoid;

#include <GL/glxmd.h>
#include <GL/glxproto.h>
#include <GL/glxtokens.h>

#include "dix.h"
#include "dixstruct.h"
#include "extinit.h"
#include "extnsionst.h"
#include "misc.h"
#include "pixmapstr.h"
#include "resource.h"
#include "scrnintstr.h"
#include "windowstr.h"

#include "hobbyos.h"

#ifndef GLX_VENDOR_NAMES_EXT
#define GLX_VENDOR_NAMES_EXT 0x20F6
#endif
#ifndef GLX_STEREO_TREE_EXT
#define GLX_STEREO_TREE_EXT 0x20F5
#endif
#ifndef GLX_DRAWABLE_TYPE
#define GLX_DRAWABLE_TYPE 0x8010
#endif
#ifndef GLX_OPTIMAL_PBUFFER_WIDTH_SGIX
#define GLX_OPTIMAL_PBUFFER_WIDTH_SGIX 0x8019
#endif
#ifndef GLX_OPTIMAL_PBUFFER_HEIGHT_SGIX
#define GLX_OPTIMAL_PBUFFER_HEIGHT_SGIX 0x801A
#endif
#ifndef GLX_VISUAL_SELECT_GROUP_SGIX
#define GLX_VISUAL_SELECT_GROUP_SGIX 0x8028
#endif
#ifndef GLX_TEXTURE_TARGET_EXT
#define GLX_TEXTURE_TARGET_EXT 0x20D6
#endif
#ifndef GLX_TEXTURE_FORMAT_EXT
#define GLX_TEXTURE_FORMAT_EXT 0x20D5
#endif
#ifndef GLX_TEXTURE_2D_EXT
#define GLX_TEXTURE_2D_EXT 0x20DC
#endif
#ifndef GLX_TEXTURE_RECTANGLE_EXT
#define GLX_TEXTURE_RECTANGLE_EXT 0x20DD
#endif
#ifndef GLX_TEXTURE_1D_BIT_EXT
#define GLX_TEXTURE_1D_BIT_EXT 0x00000001
#define GLX_TEXTURE_2D_BIT_EXT 0x00000002
#define GLX_TEXTURE_RECTANGLE_BIT_EXT 0x00000004
#endif
#ifndef GLX_SWAP_UNDEFINED_OML
#define GLX_SWAP_UNDEFINED_OML 0x8063
#endif
#ifndef GLX_MAX_PBUFFER_WIDTH
#define GLX_MAX_PBUFFER_WIDTH  0x8016
#define GLX_MAX_PBUFFER_HEIGHT 0x8017
#define GLX_MAX_PBUFFER_PIXELS 0x8018
#endif

#define HB_GLX_PAD(a) (((a) + 3U) & ~3U)

/* Match X.Org glx/glxcmds.c wire attribute counts verbatim. */
#define HB_GLX_VIS_CONFIG_UNPAIRED 18
#define HB_GLX_VIS_CONFIG_PAIRED   22
#define HB_GLX_VIS_CONFIG_TOTAL    (HB_GLX_VIS_CONFIG_UNPAIRED + HB_GLX_VIS_CONFIG_PAIRED)
#define HB_GLX_FBCONFIG_PAIRS      44
#define HB_GLX_FBCONFIG_LEN        (HB_GLX_FBCONFIG_PAIRS * 2)

#define HB_GLX_MAX_PBUFFER_DIM     16384U
#define HB_GLX_MAX_CONFIGS         128
#define HB_GLX_MAX_VISUALS         16

#define HB_GLX_DRAW_WINDOW         0
#define HB_GLX_DRAW_PIXMAP         1
#define HB_GLX_DRAW_PBUFFER        2

static const char kHbGlxVendor[] = "Mesa Project and SGI";
static const char kHbGlxVersion[] = "1.4";
static const char kHbGlxGlvndVendor[] = "mesa";
static const char kHbGlxExtensions[] =
    "GLX_ARB_create_context "
    "GLX_ARB_create_context_no_error "
    "GLX_ARB_create_context_profile "
    "GLX_ARB_create_context_robustness "
    "GLX_ARB_fbconfig_float "
    "GLX_ARB_framebuffer_sRGB "
    "GLX_ARB_multisample "
    "GLX_EXT_create_context_es_profile "
    "GLX_EXT_create_context_es2_profile "
    "GLX_EXT_fbconfig_packed_float "
    "GLX_EXT_framebuffer_sRGB "
    "GLX_EXT_import_context "
    "GLX_EXT_libglvnd "
    "GLX_EXT_no_config_context "
    "GLX_EXT_texture_from_pixmap "
    "GLX_EXT_visual_info "
    "GLX_EXT_visual_rating "
    "GLX_MESA_copy_sub_buffer "
    "GLX_OML_swap_method "
    "GLX_SGI_make_current_read "
    "GLX_SGIS_multisample "
    "GLX_SGIX_fbconfig "
    "GLX_SGIX_pbuffer "
    "GLX_SGIX_visual_select_group ";

typedef struct {
    CARD32 visualID;
    CARD32 fbconfigID;
    CARD32 visualType;        /* GLX_TRUE_COLOR */
    CARD32 xVisualClass;      /* TrueColor */
    CARD32 rgbBits;           /* 24 or 32 */
    CARD32 redBits;
    CARD32 greenBits;
    CARD32 blueBits;
    CARD32 alphaBits;
    CARD32 depthBits;
    CARD32 stencilBits;
    CARD32 doubleBuffer;
    CARD32 samples;
    CARD32 sampleBuffers;
    CARD32 sRGBCapable;
    CARD32 drawableType;
    CARD32 renderType;
    CARD32 bindToTextureRgb;
    CARD32 bindToTextureRgba;
} HbGlxConfigRec;

typedef struct {
    Bool           built;
    int            numVisuals;
    HbGlxConfigRec visuals[HB_GLX_MAX_VISUALS];
    int            numFBConfigs;
    HbGlxConfigRec fbconfigs[HB_GLX_MAX_CONFIGS];
} HbGlxScreenRec;

typedef struct {
    XID       glxId;
    XID       xDrawId;
    int       type;           /* HB_GLX_DRAW_* */
    int       screenNum;
    CARD32    fbconfigID;
    CARD32    eventMask;
    CARD32    preserved;
    CARD32    textureTarget;
    PixmapPtr pPixmap;        /* non-NULL (refcounted) for PIXMAP & PBUFFER */
} HbGlxDrawableRec;

typedef struct {
    XID    ctxId;
    int    screenNum;
    CARD32 fbconfigID;
    CARD32 renderType;
    Bool   isDirect;
} HbGlxContextRec;

static int            hbGlxErrorBase;
static RESTYPE        hbGlxDrawableRes;
static RESTYPE        hbGlxContextRes;
static unsigned long  hbGlxGeneration;
static HbGlxScreenRec hbGlxScreens[MAXSCREENS];

static inline int
hbGlxErr(int glxErr)
{
    return hbGlxErrorBase + glxErr;
}

static void
hbGlxAddFBConfig(HbGlxScreenRec *gs, VisualID vid, CARD32 rgbBits,
                 CARD32 alphaBits, CARD32 db, CARD32 depthBits,
                 CARD32 stencilBits, CARD32 samples, CARD32 srgb)
{
    HbGlxConfigRec *c;

    if (gs->numFBConfigs >= HB_GLX_MAX_CONFIGS)
        return;
    c = &gs->fbconfigs[gs->numFBConfigs];
    memset(c, 0, sizeof(*c));
    c->visualID          = (CARD32)vid;
    c->fbconfigID        = 0x100U + (CARD32)gs->numFBConfigs;
    c->visualType        = GLX_TRUE_COLOR;
    c->xVisualClass      = TrueColor;
    c->rgbBits           = rgbBits;
    c->redBits           = 8;
    c->greenBits         = 8;
    c->blueBits          = 8;
    c->alphaBits         = alphaBits;
    c->depthBits         = depthBits;
    c->stencilBits       = stencilBits;
    c->doubleBuffer      = db;
    c->samples           = samples;
    c->sampleBuffers     = samples > 0 ? 1 : 0;
    c->sRGBCapable       = srgb;
    c->drawableType      = GLX_WINDOW_BIT | GLX_PIXMAP_BIT |
                           (db ? GLX_PBUFFER_BIT : 0U);
    c->renderType        = GLX_RGBA_BIT;
    c->bindToTextureRgb  = GL_TRUE;
    c->bindToTextureRgba = GL_TRUE;
    gs->numFBConfigs++;
}

static HbGlxScreenRec *
hbGlxGetScreen(unsigned int screenNum)
{
    ScreenPtr pScreen;
    HbGlxScreenRec *gs;
    int i, d;

    if (screenNum >= (unsigned int)screenInfo.numScreens || screenNum >= MAXSCREENS)
        return NULL;
    gs = &hbGlxScreens[screenNum];
    if (gs->built)
        return gs;

    pScreen = screenInfo.screens[screenNum];
    memset(gs, 0, sizeof(*gs));
    gs->built = TRUE;

    /* Walk every TrueColor depth-24 and depth-32 visual on the screen (this
     * runs lazily after CompositeExtensionInit, so both the root depth-24
     * visual and Composite's depth-32 ARGB visual are discovered). */
    for (d = 0; d < pScreen->numDepths; d++) {
        DepthPtr pDepth = &pScreen->allowedDepths[d];
        int depth = pDepth->depth;
        if (depth != 24 && depth != 32)
            continue;
        for (i = 0; i < pDepth->numVids; i++) {
            VisualID vid = pDepth->vids[i];
            VisualPtr pVis = NULL;
            int v;
            for (v = 0; v < pScreen->numVisuals; v++) {
                if (pScreen->visuals[v].vid == vid) {
                    pVis = &pScreen->visuals[v];
                    break;
                }
            }
            if (!pVis || pVis->class != TrueColor)
                continue;

            /* Visual config entry (1 per TrueColor visual, matching standard
             * double-buffered 24-bit depth + 8-bit stencil). */
            if (gs->numVisuals < HB_GLX_MAX_VISUALS) {
                HbGlxConfigRec *vc = &gs->visuals[gs->numVisuals++];
                memset(vc, 0, sizeof(*vc));
                vc->visualID          = (CARD32)vid;
                vc->fbconfigID        = (CARD32)vid;
                vc->visualType        = GLX_TRUE_COLOR;
                vc->xVisualClass      = TrueColor;
                vc->rgbBits           = (depth == 32) ? 32 : 24;
                vc->redBits           = 8;
                vc->greenBits         = 8;
                vc->blueBits          = 8;
                vc->alphaBits         = (depth == 32) ? 8 : 0;
                vc->depthBits         = 24;
                vc->stencilBits       = 8;
                vc->doubleBuffer      = 1;
                vc->drawableType      = GLX_WINDOW_BIT | GLX_PIXMAP_BIT | GLX_PBUFFER_BIT;
                vc->renderType        = GLX_RGBA_BIT;
                vc->bindToTextureRgb  = GL_TRUE;
                vc->bindToTextureRgba = GL_TRUE;
            }

            /* FBConfig matrix covering XRGB8888 (alpha=0, rgb=24) and ARGB8888
             * (alpha=8, rgb=32) across depth/stencil, sRGB, and MSAA so Mesa
             * driConvertConfigs() matches all Zink/NVK & ANGLE configs cleanly.
             *
             * Advertise double-buffered (db=1) FBConfigs only, matching modern
             * composited/DRI3 X servers: per GLX 1.4 fbconfig_compare, an empty
             * glXChooseFBConfig(dpy, scr, []) query (used by Chrome/ANGLE for
             * its shared GL context + dummy Pbuffer) sorts db=0 ahead of db=1.
             * Binding a db=0 context to a db=1 window in Mesa Kopper/drisw sets
             * GL_DRAW_BUFFER=GL_FRONT, causing every glXSwapBuffers to emit 2
             * PresentPixmaps (glFlush front + unrendered back swap) — halving
             * 60 Hz to 30 FPS with backwards-in-time frame replay. Clients that
             * explicitly want front-buffer drawing still have glDrawBuffer(GL_FRONT). */
            static const CARD32 ds[][2] = {
                { 0, 0 }, { 16, 0 }, { 24, 0 }, { 24, 8 }
            };
            int k, srgb;
            if (depth == 24) {
                for (srgb = 0; srgb <= 1; srgb++) {
                    for (k = 0; k < 4; k++) {
                        hbGlxAddFBConfig(gs, vid, 24, 0, 1,
                                         ds[k][0], ds[k][1], 0, (CARD32)srgb);
                    }
                }
                /* Also offer alpha=8 (rgb=32) + MSAA 4x/8x on the depth-24 visual
                 * for clients/DRI drivers matching B8G8R8A8 configs on root windows. */
                hbGlxAddFBConfig(gs, vid, 32, 8, 1, 24, 8, 0, 0);
                hbGlxAddFBConfig(gs, vid, 32, 8, 1, 24, 8, 0, 1);
                hbGlxAddFBConfig(gs, vid, 32, 8, 1, 0, 0, 0, 0);
                hbGlxAddFBConfig(gs, vid, 24, 0, 1, 24, 8, 4, 0);
                hbGlxAddFBConfig(gs, vid, 24, 0, 1, 24, 8, 4, 1);
                hbGlxAddFBConfig(gs, vid, 24, 0, 1, 24, 8, 8, 0);
                hbGlxAddFBConfig(gs, vid, 24, 0, 1, 0, 0, 4, 0);
            } else {
                for (srgb = 0; srgb <= 1; srgb++) {
                    for (k = 0; k < 4; k++) {
                        hbGlxAddFBConfig(gs, vid, 32, 8, 1,
                                         ds[k][0], ds[k][1], 0, (CARD32)srgb);
                    }
                }
                hbGlxAddFBConfig(gs, vid, 32, 8, 1, 24, 8, 4, 0);
                hbGlxAddFBConfig(gs, vid, 32, 8, 1, 24, 8, 4, 1);
                hbGlxAddFBConfig(gs, vid, 32, 8, 1, 24, 8, 8, 0);
                hbGlxAddFBConfig(gs, vid, 32, 8, 1, 0, 0, 4, 0);
            }
        }
    }

    /* Secondary screens such as HobbyOS's depth-8 PseudoColor :0.1 (or
     * HB_XDEPTH=8) have no depth-24/32 TrueColor visuals.  Mesa libGLX_mesa
     * initializes every screen in ScreenCount(dpy) during __glXInitialize()
     * and dereferences priv->screens[i]->serverGLXexts in glxSendClientInfo()
     * — returning 0 visuals/fbconfigs leaves priv->screens[i] == NULL and
     * SIGSEGVs Chrome's GPU process on 2-screen sessions.  Advertise a valid
     * RGBA visual/fbconfig fallback so every screen initializes cleanly. */
    if (gs->numVisuals == 0) {
        static const CARD32 ds[][2] = {
            { 0, 0 }, { 16, 0 }, { 24, 0 }, { 24, 8 }
        };
        VisualID vid = pScreen->rootVisual;
        HbGlxConfigRec *vc = &gs->visuals[gs->numVisuals++];
        int k, srgb;

        memset(vc, 0, sizeof(*vc));
        vc->visualID          = (CARD32)vid;
        vc->fbconfigID        = (CARD32)vid;
        vc->visualType        = GLX_TRUE_COLOR;
        vc->xVisualClass      = TrueColor;
        vc->rgbBits           = 24;
        vc->redBits           = 8;
        vc->greenBits         = 8;
        vc->blueBits          = 8;
        vc->alphaBits         = 0;
        vc->depthBits         = 24;
        vc->stencilBits       = 8;
        vc->doubleBuffer      = 1;
        vc->drawableType      = GLX_WINDOW_BIT | GLX_PIXMAP_BIT | GLX_PBUFFER_BIT;
        vc->renderType        = GLX_RGBA_BIT;
        vc->bindToTextureRgb  = GL_TRUE;
        vc->bindToTextureRgba = GL_TRUE;

        for (srgb = 0; srgb <= 1; srgb++) {
            for (k = 0; k < 4; k++) {
                hbGlxAddFBConfig(gs, vid, 24, 0, 1,
                                 ds[k][0], ds[k][1], 0, (CARD32)srgb);
            }
        }
    }

    LogMessage(X_INFO, "hobbyos: glx: screen %u: %d visual(s), %d fbconfig(s) (vendor=mesa)\n",
               screenNum, gs->numVisuals, gs->numFBConfigs);
    return gs;
}

static Bool
hbGlxScreenHasDepth(ScreenPtr pScreen, int depth)
{
    int d;
    if (!pScreen)
        return FALSE;
    for (d = 0; d < pScreen->numDepths; d++) {
        if (pScreen->allowedDepths[d].depth == depth)
            return TRUE;
    }
    return FALSE;
}

static const HbGlxConfigRec *
hbGlxFindFBConfig(HbGlxScreenRec *gs, CARD32 fbconfigID)
{
    int i;
    if (!gs)
        return NULL;
    for (i = 0; i < gs->numFBConfigs; i++) {
        if (gs->fbconfigs[i].fbconfigID == fbconfigID)
            return &gs->fbconfigs[i];
    }
    return NULL;
}

static int
hbGlxDrawableFree(void *data, XID id)
{
    HbGlxDrawableRec *drw = (HbGlxDrawableRec *)data;

    (void)id;
    if (!drw)
        return Success;
    if (drw->pPixmap) {
        ScreenPtr pScreen = drw->pPixmap->drawable.pScreen;
        if (pScreen && pScreen->DestroyPixmap)
            (*pScreen->DestroyPixmap)(drw->pPixmap);
        drw->pPixmap = NULL;
    }
    free(drw);
    return Success;
}

static int
hbGlxContextFree(void *data, XID id)
{
    (void)id;
    free(data);
    return Success;
}

/* ---- GLX Request Handlers ------------------------------------------------ */

static int
hbGlxQueryVersion(ClientPtr client)
{
    xGLXQueryVersionReply rep;

    REQUEST_SIZE_MATCH(xGLXQueryVersionReq);
    memset(&rep, 0, sizeof(rep));
    rep.type = X_Reply;
    rep.sequenceNumber = client->sequence;
    rep.length = 0;
    rep.majorVersion = 1;
    rep.minorVersion = 4;
    WriteToClient(client, sz_xGLXQueryVersionReply, &rep);
    return Success;
}

static int
hbGlxWriteStringReply(ClientPtr client, const char *str)
{
    size_t n = strlen(str) + 1;
    size_t padded = HB_GLX_PAD(n);
    xGLXQueryServerStringReply rep;
    char *buf;

    buf = calloc(1, padded);
    if (!buf)
        return BadAlloc;
    memcpy(buf, str, n);

    memset(&rep, 0, sizeof(rep));
    rep.type = X_Reply;
    rep.sequenceNumber = client->sequence;
    rep.length = (CARD32)(padded >> 2);
    rep.n = (CARD32)n;

    WriteToClient(client, sz_xGLXQueryServerStringReply, &rep);
    WriteToClient(client, (int)padded, buf);
    free(buf);
    return Success;
}

static int
hbGlxQueryExtensionsString(ClientPtr client)
{
    REQUEST(xGLXQueryExtensionsStringReq);
    REQUEST_SIZE_MATCH(xGLXQueryExtensionsStringReq);
    if (!hbGlxGetScreen(stuff->screen))
        return BadValue;
    return hbGlxWriteStringReply(client, kHbGlxExtensions);
}

static int
hbGlxQueryServerString(ClientPtr client)
{
    REQUEST(xGLXQueryServerStringReq);
    const char *str = NULL;

    REQUEST_SIZE_MATCH(xGLXQueryServerStringReq);
    if (!hbGlxGetScreen(stuff->screen))
        return BadValue;

    switch (stuff->name) {
    case GLX_VENDOR:
        str = kHbGlxVendor;
        break;
    case GLX_VERSION:
        str = kHbGlxVersion;
        break;
    case GLX_EXTENSIONS:
        str = kHbGlxExtensions;
        break;
    case GLX_VENDOR_NAMES_EXT:
        str = kHbGlxGlvndVendor;
        break;
    default:
        return BadValue;
    }
    return hbGlxWriteStringReply(client, str);
}

static int
hbGlxGetVisualConfigs(ClientPtr client)
{
    REQUEST(xGLXGetVisualConfigsReq);
    HbGlxScreenRec *gs;
    xGLXGetVisualConfigsReply rep;
    CARD32 buf[HB_GLX_VIS_CONFIG_TOTAL];
    int i;

    REQUEST_SIZE_MATCH(xGLXGetVisualConfigsReq);
    gs = hbGlxGetScreen(stuff->screen);
    if (!gs)
        return BadValue;

    memset(&rep, 0, sizeof(rep));
    rep.type = X_Reply;
    rep.sequenceNumber = client->sequence;
    rep.numVisuals = (CARD32)gs->numVisuals;
    rep.numProps = HB_GLX_VIS_CONFIG_TOTAL;
    rep.length = (CARD32)(gs->numVisuals * HB_GLX_VIS_CONFIG_TOTAL);
    WriteToClient(client, sz_xGLXGetVisualConfigsReply, &rep);

    for (i = 0; i < gs->numVisuals; i++) {
        const HbGlxConfigRec *m = &gs->visuals[i];
        int p = 0;

        memset(buf, 0, sizeof(buf));
        buf[p++] = m->visualID;
        buf[p++] = m->xVisualClass;
        buf[p++] = GL_TRUE; /* RGBA */
        buf[p++] = m->redBits;
        buf[p++] = m->greenBits;
        buf[p++] = m->blueBits;
        buf[p++] = m->alphaBits;
        buf[p++] = 0; /* accumRed */
        buf[p++] = 0; /* accumGreen */
        buf[p++] = 0; /* accumBlue */
        buf[p++] = 0; /* accumAlpha */
        buf[p++] = m->doubleBuffer;
        buf[p++] = 0; /* stereo */
        buf[p++] = m->rgbBits;
        buf[p++] = m->depthBits;
        buf[p++] = m->stencilBits;
        buf[p++] = 0; /* auxBuffers */
        buf[p++] = 0; /* level */

        /* Paired extension attributes (padded to HB_GLX_VIS_CONFIG_TOTAL) */
        buf[p++] = GLX_VISUAL_CAVEAT_EXT;        buf[p++] = GLX_NONE;
        buf[p++] = GLX_TRANSPARENT_TYPE;         buf[p++] = GLX_NONE;
        buf[p++] = GLX_TRANSPARENT_RED_VALUE;    buf[p++] = 0;
        buf[p++] = GLX_TRANSPARENT_GREEN_VALUE;  buf[p++] = 0;
        buf[p++] = GLX_TRANSPARENT_BLUE_VALUE;   buf[p++] = 0;
        buf[p++] = GLX_TRANSPARENT_ALPHA_VALUE;  buf[p++] = 0;
        buf[p++] = GLX_TRANSPARENT_INDEX_VALUE;  buf[p++] = 0;
        buf[p++] = GLX_SAMPLES_SGIS;             buf[p++] = m->samples;
        buf[p++] = GLX_SAMPLE_BUFFERS_SGIS;      buf[p++] = m->sampleBuffers;
        buf[p++] = GLX_VISUAL_SELECT_GROUP_SGIX; buf[p++] = 0;
        if (m->sRGBCapable) {
            buf[p++] = GLX_FRAMEBUFFER_SRGB_CAPABLE_EXT;
            buf[p++] = m->sRGBCapable;
        }
        WriteToClient(client, (int)(sizeof(CARD32) * HB_GLX_VIS_CONFIG_TOTAL), buf);
    }
    return Success;
}

static int
hbGlxSendFBConfigs(ClientPtr client, unsigned int screen)
{
    HbGlxScreenRec *gs = hbGlxGetScreen(screen);
    xGLXGetFBConfigsReply rep;
    CARD32 buf[HB_GLX_FBCONFIG_LEN];
    int i;

    if (!gs)
        return BadValue;

    memset(&rep, 0, sizeof(rep));
    rep.type = X_Reply;
    rep.sequenceNumber = client->sequence;
    rep.numFBConfigs = (CARD32)gs->numFBConfigs;
    rep.numAttribs = HB_GLX_FBCONFIG_PAIRS;
    rep.length = (CARD32)(gs->numFBConfigs * HB_GLX_FBCONFIG_LEN);
    WriteToClient(client, sz_xGLXGetFBConfigsReply, &rep);

    for (i = 0; i < gs->numFBConfigs; i++) {
        const HbGlxConfigRec *m = &gs->fbconfigs[i];
        int p = 0;

        memset(buf, 0, sizeof(buf));
#define WP(tag, val) do { buf[p++] = (CARD32)(tag); buf[p++] = (CARD32)(val); } while (0)
        WP(GLX_VISUAL_ID, m->visualID);
        WP(GLX_FBCONFIG_ID, m->fbconfigID);
        WP(GLX_X_RENDERABLE, GL_TRUE);
        WP(GLX_RGBA, GL_TRUE);
        WP(GLX_RENDER_TYPE, m->renderType);
        WP(GLX_DOUBLEBUFFER, m->doubleBuffer);
        WP(GLX_STEREO, GL_FALSE);
        WP(GLX_BUFFER_SIZE, m->rgbBits);
        WP(GLX_LEVEL, 0);
        WP(GLX_AUX_BUFFERS, 0);
        WP(GLX_RED_SIZE, m->redBits);
        WP(GLX_GREEN_SIZE, m->greenBits);
        WP(GLX_BLUE_SIZE, m->blueBits);
        WP(GLX_ALPHA_SIZE, m->alphaBits);
        WP(GLX_ACCUM_RED_SIZE, 0);
        WP(GLX_ACCUM_GREEN_SIZE, 0);
        WP(GLX_ACCUM_BLUE_SIZE, 0);
        WP(GLX_ACCUM_ALPHA_SIZE, 0);
        WP(GLX_DEPTH_SIZE, m->depthBits);
        WP(GLX_STENCIL_SIZE, m->stencilBits);
        WP(GLX_X_VISUAL_TYPE, m->visualType);
        WP(GLX_CONFIG_CAVEAT, GLX_NONE);
        WP(GLX_TRANSPARENT_TYPE, GLX_NONE);
        WP(GLX_TRANSPARENT_RED_VALUE, 0);
        WP(GLX_TRANSPARENT_GREEN_VALUE, 0);
        WP(GLX_TRANSPARENT_BLUE_VALUE, 0);
        WP(GLX_TRANSPARENT_ALPHA_VALUE, 0);
        WP(GLX_TRANSPARENT_INDEX_VALUE, 0);
        WP(GLX_SWAP_METHOD_OML, GLX_SWAP_UNDEFINED_OML);
        WP(GLX_SAMPLES_SGIS, m->samples);
        WP(GLX_SAMPLE_BUFFERS_SGIS, m->sampleBuffers);
        WP(GLX_VISUAL_SELECT_GROUP_SGIX, 0);
        WP(GLX_DRAWABLE_TYPE, m->drawableType);
        WP(GLX_BIND_TO_TEXTURE_RGB_EXT, m->bindToTextureRgb);
        WP(GLX_BIND_TO_TEXTURE_RGBA_EXT, m->bindToTextureRgba);
        WP(GLX_BIND_TO_MIPMAP_TEXTURE_EXT, GL_TRUE);
        WP(GLX_BIND_TO_TEXTURE_TARGETS_EXT,
           GLX_TEXTURE_1D_BIT_EXT | GLX_TEXTURE_2D_BIT_EXT |
               GLX_TEXTURE_RECTANGLE_BIT_EXT);
        WP(GLX_Y_INVERTED_EXT, GLX_DONT_CARE);
        if (m->drawableType & GLX_PBUFFER_BIT) {
            WP(GLX_MAX_PBUFFER_WIDTH, HB_GLX_MAX_PBUFFER_DIM);
            WP(GLX_MAX_PBUFFER_HEIGHT, HB_GLX_MAX_PBUFFER_DIM);
            WP(GLX_MAX_PBUFFER_PIXELS, HB_GLX_MAX_PBUFFER_DIM * HB_GLX_MAX_PBUFFER_DIM);
        } else {
            WP(GLX_MAX_PBUFFER_WIDTH, 0);
            WP(GLX_MAX_PBUFFER_HEIGHT, 0);
            WP(GLX_MAX_PBUFFER_PIXELS, 0);
        }
        WP(GLX_OPTIMAL_PBUFFER_WIDTH_SGIX, 0);
        WP(GLX_OPTIMAL_PBUFFER_HEIGHT_SGIX, 0);
        if (m->sRGBCapable)
            WP(GLX_FRAMEBUFFER_SRGB_CAPABLE_EXT, m->sRGBCapable);
#undef WP

        WriteToClient(client, (int)(sizeof(CARD32) * HB_GLX_FBCONFIG_LEN), buf);
    }
    return Success;
}

static int
hbGlxGetFBConfigs(ClientPtr client)
{
    REQUEST(xGLXGetFBConfigsReq);
    REQUEST_SIZE_MATCH(xGLXGetFBConfigsReq);
    return hbGlxSendFBConfigs(client, stuff->screen);
}

static int
hbGlxCreateWindow(ClientPtr client)
{
    REQUEST(xGLXCreateWindowReq);
    HbGlxScreenRec *gs;
    WindowPtr pWin = NULL;
    HbGlxDrawableRec *drw;
    int rc;

    REQUEST_AT_LEAST_SIZE(xGLXCreateWindowReq);
    if (stuff->numAttribs > (UINT32_MAX >> 3))
        return BadValue;
    REQUEST_FIXED_SIZE(xGLXCreateWindowReq, (size_t)stuff->numAttribs * 8U);
    LEGAL_NEW_RESOURCE(stuff->glxwindow, client);

    gs = hbGlxGetScreen(stuff->screen);
    if (!gs)
        return BadValue;
    if (!hbGlxFindFBConfig(gs, stuff->fbconfig))
        return hbGlxErr(GLXBadFBConfig);

    rc = dixLookupWindow(&pWin, stuff->window, client, DixGetAttrAccess);
    if (rc != Success)
        return rc;

    drw = calloc(1, sizeof(*drw));
    if (!drw)
        return BadAlloc;
    drw->glxId = stuff->glxwindow;
    drw->xDrawId = stuff->window;
    drw->type = HB_GLX_DRAW_WINDOW;
    drw->screenNum = (int)stuff->screen;
    drw->fbconfigID = stuff->fbconfig;
    drw->textureTarget = GLX_TEXTURE_2D_EXT;

    if (!AddResource(stuff->glxwindow, hbGlxDrawableRes, drw))
        return BadAlloc;
    return Success;
}

static int
hbGlxCreatePixmapCommon(ClientPtr client, unsigned int screenNum,
                        CARD32 fbconfigID, XID pixmapId, XID glxPixmapId,
                        const CARD32 *attrs, CARD32 numAttrs)
{
    HbGlxScreenRec *gs;
    PixmapPtr pPix = NULL;
    HbGlxDrawableRec *drw;
    CARD32 i;
    int rc;

    LEGAL_NEW_RESOURCE(glxPixmapId, client);
    gs = hbGlxGetScreen(screenNum);
    if (!gs)
        return BadValue;

    rc = dixLookupResourceByType((void **)&pPix, pixmapId, RT_PIXMAP,
                                 client, DixReadAccess);
    if (rc != Success || !pPix)
        return BadPixmap;

    if (fbconfigID == 0 && gs->numFBConfigs > 0)
        fbconfigID = gs->fbconfigs[0].fbconfigID;
    else if (!hbGlxFindFBConfig(gs, fbconfigID))
        return hbGlxErr(GLXBadFBConfig);

    drw = calloc(1, sizeof(*drw));
    if (!drw)
        return BadAlloc;
    pPix->refcnt++;
    drw->glxId = glxPixmapId;
    drw->xDrawId = pixmapId;
    drw->type = HB_GLX_DRAW_PIXMAP;
    drw->screenNum = (int)screenNum;
    drw->fbconfigID = fbconfigID;
    drw->textureTarget = GLX_TEXTURE_2D_EXT;
    drw->pPixmap = pPix;

    for (i = 0; i < numAttrs; i++) {
        if (attrs[i * 2] == GLX_TEXTURE_TARGET_EXT)
            drw->textureTarget = attrs[i * 2 + 1];
    }

    if (!AddResource(glxPixmapId, hbGlxDrawableRes, drw))
        return BadAlloc;
    return Success;
}

static int
hbGlxCreatePixmap(ClientPtr client)
{
    REQUEST(xGLXCreatePixmapReq);
    CARD32 numAttrs;
    const CARD32 *attrs;

    REQUEST_AT_LEAST_SIZE(xGLXCreatePixmapReq);
    numAttrs = stuff->numAttribs;
    if (numAttrs > (UINT32_MAX >> 3))
        return BadValue;
    REQUEST_FIXED_SIZE(xGLXCreatePixmapReq, (size_t)numAttrs * 8U);
    attrs = (const CARD32 *)(stuff + 1);
    return hbGlxCreatePixmapCommon(client, stuff->screen, stuff->fbconfig,
                                   stuff->pixmap, stuff->glxpixmap,
                                   attrs, numAttrs);
}

static int
hbGlxCreateGLXPixmap(ClientPtr client)
{
    REQUEST(xGLXCreateGLXPixmapReq);
    REQUEST_SIZE_MATCH(xGLXCreateGLXPixmapReq);
    return hbGlxCreatePixmapCommon(client, stuff->screen, 0,
                                   stuff->pixmap, stuff->glxpixmap, NULL, 0);
}

static int
hbGlxCreatePbufferCommon(ClientPtr client, unsigned int screenNum,
                         CARD32 fbconfigID, XID pbufferId,
                         int width, int height, CARD32 preserved)
{
    HbGlxScreenRec *gs;
    const HbGlxConfigRec *cfg;
    ScreenPtr pScreen;
    PixmapPtr pPix;
    HbGlxDrawableRec *drw;
    int depth;

    LEGAL_NEW_RESOURCE(pbufferId, client);
    gs = hbGlxGetScreen(screenNum);
    if (!gs)
        return BadValue;
    cfg = hbGlxFindFBConfig(gs, fbconfigID);
    if (!cfg)
        return hbGlxErr(GLXBadFBConfig);

    if (width < 0 || height < 0 ||
        (unsigned int)width > HB_GLX_MAX_PBUFFER_DIM ||
        (unsigned int)height > HB_GLX_MAX_PBUFFER_DIM)
        return BadValue;
    if (width == 0)
        width = 1;
    if (height == 0)
        height = 1;

    pScreen = screenInfo.screens[screenNum];
    depth = (cfg->rgbBits >= 32) ? 32 : 24;
    if (!hbGlxScreenHasDepth(pScreen, depth))
        depth = pScreen->rootDepth;
    pPix = (*pScreen->CreatePixmap)(pScreen, width, height, depth, 0);
    if (!pPix)
        return BadAlloc;
    pPix->drawable.id = pbufferId;

    if (!AddResource(pbufferId, RT_PIXMAP, pPix))
        return BadAlloc;

    drw = calloc(1, sizeof(*drw));
    if (!drw) {
        FreeResourceByType(pbufferId, RT_PIXMAP, FALSE);
        return BadAlloc;
    }
    pPix->refcnt++;
    drw->glxId = pbufferId;
    drw->xDrawId = pbufferId;
    drw->type = HB_GLX_DRAW_PBUFFER;
    drw->screenNum = (int)screenNum;
    drw->fbconfigID = fbconfigID;
    drw->preserved = preserved;
    drw->textureTarget = GLX_TEXTURE_2D_EXT;
    drw->pPixmap = pPix;

    if (!AddResource(pbufferId, hbGlxDrawableRes, drw)) {
        FreeResourceByType(pbufferId, RT_PIXMAP, FALSE);
        return BadAlloc;
    }
    return Success;
}

static int
hbGlxCreatePbuffer(ClientPtr client)
{
    REQUEST(xGLXCreatePbufferReq);
    CARD32 numAttrs, i;
    const CARD32 *attrs;
    int width = 0, height = 0;
    CARD32 preserved = GL_TRUE;

    REQUEST_AT_LEAST_SIZE(xGLXCreatePbufferReq);
    numAttrs = stuff->numAttribs;
    if (numAttrs > (UINT32_MAX >> 3))
        return BadValue;
    REQUEST_FIXED_SIZE(xGLXCreatePbufferReq, (size_t)numAttrs * 8U);
    attrs = (const CARD32 *)(stuff + 1);
    for (i = 0; i < numAttrs; i++) {
        switch (attrs[i * 2]) {
        case GLX_PBUFFER_WIDTH:
            width = (int)attrs[i * 2 + 1];
            break;
        case GLX_PBUFFER_HEIGHT:
            height = (int)attrs[i * 2 + 1];
            break;
        case GLX_PRESERVED_CONTENTS:
            preserved = attrs[i * 2 + 1];
            break;
        default:
            break;
        }
    }
    return hbGlxCreatePbufferCommon(client, stuff->screen, stuff->fbconfig,
                                    stuff->pbuffer, width, height, preserved);
}

static int
hbGlxDestroyDrawable(ClientPtr client, XID id, int expectType)
{
    HbGlxDrawableRec *drw = NULL;
    int rc = dixLookupResourceByType((void **)&drw, id, hbGlxDrawableRes,
                                     client, DixDestroyAccess);
    if (rc != Success || !drw || drw->type != expectType) {
        if (expectType == HB_GLX_DRAW_WINDOW)
            return hbGlxErr(GLXBadWindow);
        if (expectType == HB_GLX_DRAW_PIXMAP)
            return hbGlxErr(GLXBadPixmap);
        return hbGlxErr(GLXBadPbuffer);
    }
    FreeResourceByType(id, hbGlxDrawableRes, FALSE);
    if (expectType == HB_GLX_DRAW_PBUFFER)
        FreeResourceByType(id, RT_PIXMAP, FALSE);
    return Success;
}

static int
hbGlxSendDrawableAttributes(ClientPtr client, XID drawId)
{
    HbGlxDrawableRec *drw = NULL;
    DrawablePtr pDraw = NULL;
    xGLXGetDrawableAttributesReply rep;
    CARD32 attrs[20];
    int num = 0;
    int rc;

    rc = dixLookupResourceByType((void **)&drw, drawId, hbGlxDrawableRes,
                                 client, DixGetAttrAccess);
    if (rc == Success && drw) {
        if (drw->pPixmap) {
            pDraw = &drw->pPixmap->drawable;
        } else {
            rc = dixLookupDrawable(&pDraw, drw->xDrawId, client, 0, DixGetAttrAccess);
            if (rc != Success)
                return hbGlxErr(GLXBadDrawable);
        }
    } else {
        drw = NULL;
        rc = dixLookupDrawable(&pDraw, drawId, client, 0, DixGetAttrAccess);
        if (rc != Success)
            return hbGlxErr(GLXBadDrawable);
    }

#define ATTR(k, v) do { attrs[num * 2] = (CARD32)(k); attrs[num * 2 + 1] = (CARD32)(v); num++; } while (0)
    ATTR(GLX_Y_INVERTED_EXT, GL_FALSE);
    ATTR(GLX_WIDTH, pDraw->width);
    ATTR(GLX_HEIGHT, pDraw->height);
    ATTR(GLX_SCREEN, pDraw->pScreen->myNum);
    if (drw) {
        ATTR(GLX_TEXTURE_TARGET_EXT, drw->textureTarget);
        ATTR(GLX_EVENT_MASK, drw->eventMask);
        ATTR(GLX_FBCONFIG_ID, drw->fbconfigID);
        if (drw->type == HB_GLX_DRAW_PBUFFER)
            ATTR(GLX_PRESERVED_CONTENTS, drw->preserved);
        if (drw->type == HB_GLX_DRAW_WINDOW)
            ATTR(GLX_STEREO_TREE_EXT, 0);
    }
    if (!drw || drw->type == HB_GLX_DRAW_WINDOW)
        ATTR(GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT);
    else if (drw->type == HB_GLX_DRAW_PIXMAP)
        ATTR(GLX_DRAWABLE_TYPE, GLX_PIXMAP_BIT);
    else
        ATTR(GLX_DRAWABLE_TYPE, GLX_PBUFFER_BIT);
#undef ATTR

    memset(&rep, 0, sizeof(rep));
    rep.type = X_Reply;
    rep.sequenceNumber = client->sequence;
    rep.length = (CARD32)(num * 2);
    rep.numAttribs = (CARD32)num;
    WriteToClient(client, sz_xGLXGetDrawableAttributesReply, &rep);
    WriteToClient(client, (int)(sizeof(CARD32) * (size_t)num * 2U), attrs);
    return Success;
}

static int
hbGlxChangeDrawableAttributesCommon(ClientPtr client, XID drawId,
                                    CARD32 numAttrs, const CARD32 *attrs)
{
    HbGlxDrawableRec *drw = NULL;
    CARD32 i;
    int rc = dixLookupResourceByType((void **)&drw, drawId, hbGlxDrawableRes,
                                     client, DixSetAttrAccess);
    if (rc != Success || !drw) {
        DrawablePtr pDraw = NULL;
        if (dixLookupDrawable(&pDraw, drawId, client, 0, DixGetAttrAccess) != Success)
            return hbGlxErr(GLXBadDrawable);
        return Success;
    }
    for (i = 0; i < numAttrs; i++) {
        if (attrs[i * 2] == GLX_EVENT_MASK)
            drw->eventMask = attrs[i * 2 + 1];
        else if (attrs[i * 2] == GLX_PRESERVED_CONTENTS)
            drw->preserved = attrs[i * 2 + 1];
    }
    return Success;
}

static int
hbGlxCreateContextCommon(ClientPtr client, XID ctxId, unsigned int screenNum,
                         CARD32 fbconfigID, CARD32 renderType, Bool isDirect)
{
    HbGlxScreenRec *gs = hbGlxGetScreen(screenNum);
    HbGlxContextRec *ctx;

    LEGAL_NEW_RESOURCE(ctxId, client);
    if (!gs)
        return BadValue;

    ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return BadAlloc;
    ctx->ctxId = ctxId;
    ctx->screenNum = (int)screenNum;
    ctx->fbconfigID = fbconfigID ? fbconfigID
                                 : (gs->numFBConfigs > 0 ? gs->fbconfigs[0].fbconfigID : 0);
    ctx->renderType = renderType ? renderType : GLX_RGBA_TYPE;
    ctx->isDirect = isDirect ? xTrue : xFalse;

    if (!AddResource(ctxId, hbGlxContextRes, ctx))
        return BadAlloc;
    return Success;
}

static int
hbGlxVendorPrivate(ClientPtr client, Bool withReply)
{
    REQUEST(xGLXVendorPrivateReq);
    const CARD32 *payload;
    size_t payloadBytes;

    REQUEST_AT_LEAST_SIZE(xGLXVendorPrivateReq);
    payload = (const CARD32 *)(stuff + 1);
    payloadBytes = ((size_t)client->req_len << 2) - sizeof(xGLXVendorPrivateReq);

    switch (stuff->vendorCode) {
    case X_GLXvop_GetFBConfigsSGIX:
        if (!withReply || payloadBytes < 4)
            return BadLength;
        return hbGlxSendFBConfigs(client, payload[0]);

    case X_GLXvop_GetDrawableAttributesSGIX:
        if (!withReply || payloadBytes < 4)
            return BadLength;
        return hbGlxSendDrawableAttributes(client, payload[0]);

    case X_GLXvop_ChangeDrawableAttributesSGIX: {
        CARD32 numAttrs;
        if (payloadBytes < 8)
            return BadLength;
        numAttrs = payload[1];
        if (numAttrs > (payloadBytes - 8) / 8)
            return BadLength;
        return hbGlxChangeDrawableAttributesCommon(client, payload[0],
                                                   numAttrs, payload + 2);
    }

    case X_GLXvop_CreateGLXPbufferSGIX:
        if (payloadBytes < 20)
            return BadLength;
        return hbGlxCreatePbufferCommon(client, payload[0], payload[1],
                                        payload[2], (int)payload[3],
                                        (int)payload[4], GL_TRUE);

    case X_GLXvop_DestroyGLXPbufferSGIX:
        if (payloadBytes < 4)
            return BadLength;
        return hbGlxDestroyDrawable(client, payload[0], HB_GLX_DRAW_PBUFFER);

    default:
        return hbGlxErr(GLXUnsupportedPrivateRequest);
    }
}

static int
hbGlxDispatch(ClientPtr client)
{
    const xReq *req = (const xReq *)client->requestBuffer;

    switch (req->data) {
    case X_GLXQueryVersion:
        return hbGlxQueryVersion(client);
    case X_GLXQueryExtensionsString:
        return hbGlxQueryExtensionsString(client);
    case X_GLXQueryServerString:
        return hbGlxQueryServerString(client);
    case X_GLXGetVisualConfigs:
        return hbGlxGetVisualConfigs(client);
    case X_GLXGetFBConfigs:
        return hbGlxGetFBConfigs(client);
    case X_GLXClientInfo:
    case X_GLXSetClientInfoARB:
    case X_GLXSetClientInfo2ARB:
        return Success;
    case X_GLXCreateWindow:
        return hbGlxCreateWindow(client);
    case X_GLXDestroyWindow: {
        REQUEST(xGLXDestroyWindowReq);
        REQUEST_SIZE_MATCH(xGLXDestroyWindowReq);
        return hbGlxDestroyDrawable(client, stuff->glxwindow, HB_GLX_DRAW_WINDOW);
    }
    case X_GLXCreatePixmap:
        return hbGlxCreatePixmap(client);
    case X_GLXCreateGLXPixmap:
        return hbGlxCreateGLXPixmap(client);
    case X_GLXDestroyPixmap: {
        REQUEST(xGLXDestroyPixmapReq);
        REQUEST_SIZE_MATCH(xGLXDestroyPixmapReq);
        return hbGlxDestroyDrawable(client, stuff->glxpixmap, HB_GLX_DRAW_PIXMAP);
    }
    case X_GLXDestroyGLXPixmap: {
        REQUEST(xGLXDestroyGLXPixmapReq);
        REQUEST_SIZE_MATCH(xGLXDestroyGLXPixmapReq);
        return hbGlxDestroyDrawable(client, stuff->glxpixmap, HB_GLX_DRAW_PIXMAP);
    }
    case X_GLXCreatePbuffer:
        return hbGlxCreatePbuffer(client);
    case X_GLXDestroyPbuffer: {
        REQUEST(xGLXDestroyPbufferReq);
        REQUEST_SIZE_MATCH(xGLXDestroyPbufferReq);
        return hbGlxDestroyDrawable(client, stuff->pbuffer, HB_GLX_DRAW_PBUFFER);
    }
    case X_GLXGetDrawableAttributes: {
        REQUEST(xGLXGetDrawableAttributesReq);
        REQUEST_SIZE_MATCH(xGLXGetDrawableAttributesReq);
        return hbGlxSendDrawableAttributes(client, stuff->drawable);
    }
    case X_GLXChangeDrawableAttributes: {
        REQUEST(xGLXChangeDrawableAttributesReq);
        CARD32 numAttrs;
        REQUEST_AT_LEAST_SIZE(xGLXChangeDrawableAttributesReq);
        numAttrs = stuff->numAttribs;
        if (numAttrs > (UINT32_MAX >> 3))
            return BadValue;
        REQUEST_FIXED_SIZE(xGLXChangeDrawableAttributesReq, (size_t)numAttrs * 8U);
        return hbGlxChangeDrawableAttributesCommon(client, stuff->drawable,
                                                   numAttrs,
                                                   (const CARD32 *)(stuff + 1));
    }
    case X_GLXCreateContext: {
        REQUEST(xGLXCreateContextReq);
        REQUEST_SIZE_MATCH(xGLXCreateContextReq);
        return hbGlxCreateContextCommon(client, stuff->context, stuff->screen,
                                        0, GLX_RGBA_TYPE, stuff->isDirect != 0);
    }
    case X_GLXCreateNewContext: {
        REQUEST(xGLXCreateNewContextReq);
        REQUEST_SIZE_MATCH(xGLXCreateNewContextReq);
        return hbGlxCreateContextCommon(client, stuff->context, stuff->screen,
                                        stuff->fbconfig, stuff->renderType,
                                        stuff->isDirect != 0);
    }
    case X_GLXCreateContextAttribsARB: {
        REQUEST(xGLXCreateContextAttribsARBReq);
        REQUEST_AT_LEAST_SIZE(xGLXCreateContextAttribsARBReq);
        return hbGlxCreateContextCommon(client, stuff->context, stuff->screen,
                                        stuff->fbconfig, GLX_RGBA_TYPE,
                                        stuff->isDirect != 0);
    }
    case X_GLXDestroyContext: {
        REQUEST(xGLXDestroyContextReq);
        HbGlxContextRec *ctx = NULL;
        int rc;
        REQUEST_SIZE_MATCH(xGLXDestroyContextReq);
        rc = dixLookupResourceByType((void **)&ctx, stuff->context,
                                     hbGlxContextRes, client, DixDestroyAccess);
        if (rc != Success || !ctx)
            return hbGlxErr(GLXBadContext);
        FreeResourceByType(stuff->context, hbGlxContextRes, FALSE);
        return Success;
    }
    case X_GLXIsDirect: {
        REQUEST(xGLXIsDirectReq);
        HbGlxContextRec *ctx = NULL;
        xGLXIsDirectReply rep;
        int rc;
        REQUEST_SIZE_MATCH(xGLXIsDirectReq);
        rc = dixLookupResourceByType((void **)&ctx, stuff->context,
                                     hbGlxContextRes, client, DixGetAttrAccess);
        if (rc != Success || !ctx)
            return hbGlxErr(GLXBadContext);
        memset(&rep, 0, sizeof(rep));
        rep.type = X_Reply;
        rep.sequenceNumber = client->sequence;
        rep.isDirect = ctx->isDirect ? xTrue : xFalse;
        WriteToClient(client, sz_xGLXIsDirectReply, &rep);
        return Success;
    }
    case X_GLXQueryContext: {
        REQUEST(xGLXQueryContextReq);
        HbGlxContextRec *ctx = NULL;
        xGLXQueryContextReply rep;
        CARD32 pairs[6];
        int rc;
        REQUEST_SIZE_MATCH(xGLXQueryContextReq);
        rc = dixLookupResourceByType((void **)&ctx, stuff->context,
                                     hbGlxContextRes, client, DixGetAttrAccess);
        if (rc != Success || !ctx)
            return hbGlxErr(GLXBadContext);
        pairs[0] = GLX_FBCONFIG_ID; pairs[1] = ctx->fbconfigID;
        pairs[2] = GLX_RENDER_TYPE; pairs[3] = ctx->renderType;
        pairs[4] = GLX_SCREEN;      pairs[5] = (CARD32)ctx->screenNum;
        memset(&rep, 0, sizeof(rep));
        rep.type = X_Reply;
        rep.sequenceNumber = client->sequence;
        rep.length = 6;
        rep.n = 3;
        WriteToClient(client, sz_xGLXQueryContextReply, &rep);
        WriteToClient(client, sizeof(pairs), pairs);
        return Success;
    }
    case X_GLXSwapBuffers:
    case X_GLXWaitGL:
    case X_GLXWaitX:
        return Success;
    case X_GLXVendorPrivate:
        return hbGlxVendorPrivate(client, FALSE);
    case X_GLXVendorPrivateWithReply:
        return hbGlxVendorPrivate(client, TRUE);
    default:
        return BadRequest;
    }
}

static int
hbGlxSDispatch(ClientPtr client)
{
    /* HobbyOS is strictly little-endian (x86_64 & AArch64); byte-swapped
     * clients are not supported. */
    (void)client;
    return BadRequest;
}

static void
hbGlxReset(ExtensionEntry *extEntry)
{
    (void)extEntry;
    memset(hbGlxScreens, 0, sizeof(hbGlxScreens));
}

static void
hbGlxExtensionInit(void)
{
    ExtensionEntry *ext;

    if (hbGlxGeneration != serverGeneration) {
        memset(hbGlxScreens, 0, sizeof(hbGlxScreens));
        hbGlxDrawableRes = CreateNewResourceType(hbGlxDrawableFree, "GLXDrawable");
        hbGlxContextRes = CreateNewResourceType(hbGlxContextFree, "GLXContext");
        hbGlxGeneration = serverGeneration;
    }
    if (!hbGlxDrawableRes || !hbGlxContextRes)
        return;

    ext = AddExtension("GLX", __GLX_NUMBER_EVENTS, __GLX_NUMBER_ERRORS,
                       hbGlxDispatch, hbGlxSDispatch, hbGlxReset,
                       StandardMinorOpcode);
    if (!ext) {
        ErrorF("hobbyos: glx: AddExtension(\"GLX\") failed\n");
        return;
    }
    hbGlxErrorBase = ext->errorBase;
    LogMessage(X_INFO, "hobbyos: GLX 1.4 direct-rendering + GLVND (\"mesa\") extension registered (opcode=%d)\n",
               ext->base);
}

static const ExtensionModule hbGlxExtModule = {
    hbGlxExtensionInit,
    "GLX",
    NULL,
};

void
hbGlxRegisterExtension(void)
{
    static Bool registered = FALSE;
    if (!registered) {
        LoadExtensionList(&hbGlxExtModule, 1, TRUE);
        registered = TRUE;
    }
}
