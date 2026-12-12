/*
 * xt_null.c - the six X *extension* client libraries the Steam client links
 * against, as one source: libXrandr.so.2, libXrender.so.1, libXfixes.so.3,
 * libXtst.so.6, libXcomposite.so.1, libXdamage.so.1.
 *
 * WHY THIS FILE EXISTS (measured, Steam steamrt64 client, 2026-12)
 *
 *   `steamclient.so` (and `steamui.so`, `steamwebhelper`) carry DT_NEEDED edges
 *   on all six sonames, so ld.so refuses to map the client at all unless the
 *   files exist — an X extension being absent from the SERVER is survivable
 *   (XQueryExtension answers False and the client degrades), but a missing DSO
 *   is a hard load failure.  That is the same lesson as libXi (xi_null.c):
 *   the soname must exist, and every name the client resolves out of it must
 *   be a real function.
 *
 *   The union of names the Steam binaries import from these six is small and
 *   fully enumerated in required-xt.txt, which the Makefile gate checks against
 *   `llvm-nm --defined-only`, so a missing stub is a build error rather than a
 *   PC=0 in the guest.
 *
 * THE CONTRACT
 *
 *   HobbyOS's X server (XHOBBY.BIN) implements the core protocol only.  So:
 *     - every *QueryExtension* answers False (0) — the honest answer a client
 *       handles by not using the extension;
 *     - every *QueryVersion* answers Status 0 with the caller's request left
 *       untouched (a version out-param filled while the query failed is the
 *       exact state xi_null.c had to stop producing);
 *     - every constructor (GetScreenResources, GetCrtcInfo, GetOutputInfo,
 *       XFixesGetCursorImage, XCompositeNameWindowPixmap) answers NULL;
 *     - every "do it" call (XRRSelectInput, XFixesSelectCursorInput,
 *       XCompositeRedirectSubwindows, XDamageDestroy, the XTest fake-input
 *       family) is a no-op that reports failure where the prototype returns
 *       int.
 *   XTest is the one family with real semantics worth stating: answering 0
 *   means "the event was not synthesized", which is true — this X server has
 *   no XTEST and the desktop's input comes from the kernel's evdev ring.
 *
 *   These DSOs are Linux-ABI SysV objects with the real sonames, built
 *   -nostdlib from src/user/xcompat/Makefile.inc, so they carry no DT_NEEDED
 *   and speak to nobody — they only exist to satisfy the loader and to fail
 *   the way a client already knows how to handle.
 */

typedef struct _XDisplay Display;
typedef unsigned long Window;
typedef unsigned long Drawable;
typedef unsigned long Pixmap;
typedef unsigned long XID;
typedef unsigned long RROutput;
typedef unsigned long RRCrtc;
typedef unsigned long Damage;
typedef int Bool;
typedef int Status;

/* Opaque server-side structs the client only ever holds by pointer. */
typedef struct {
  int dummy;
} XRRScreenResources;
typedef struct {
  int dummy;
} XRROutputInfo;
typedef struct {
  int dummy;
} XRRCrtcInfo;
typedef struct {
  int dummy;
} XFixesCursorImage;
typedef struct {
  int dummy;
} XRenderPictFormat;
typedef struct {
  int dummy;
} Visual;

#define XAPI __attribute__((visibility("default")))

/* ---- libXrandr ---------------------------------------------------------- */
XAPI Bool XRRQueryExtension(Display *d, int *ev, int *err) {
  (void)d;
  if (ev) *ev = 0;
  if (err) *err = 0;
  return 0;
}
XAPI Status XRRQueryVersion(Display *d, int *major, int *minor) {
  (void)d;
  (void)major;
  (void)minor;
  return 0;
}
XAPI XRRScreenResources *XRRGetScreenResources(Display *d, Window w) {
  (void)d;
  (void)w;
  return 0;
}
XAPI void XRRFreeScreenResources(XRRScreenResources *r) { (void)r; }
XAPI XRROutputInfo *XRRGetOutputInfo(Display *d, XRRScreenResources *r,
                                     RROutput o) {
  (void)d;
  (void)r;
  (void)o;
  return 0;
}
XAPI XRRCrtcInfo *XRRGetCrtcInfo(Display *d, XRRScreenResources *r, RRCrtc c) {
  (void)d;
  (void)r;
  (void)c;
  return 0;
}
XAPI RROutput XRRGetOutputPrimary(Display *d, Window w) {
  (void)d;
  (void)w;
  return 0;
}
XAPI void XRRSelectInput(Display *d, Window w, int mask) {
  (void)d;
  (void)w;
  (void)mask;
}

/* ---- libXrender --------------------------------------------------------- */
XAPI XRenderPictFormat *XRenderFindVisualFormat(Display *d, const Visual *v) {
  (void)d;
  (void)v;
  return 0;
}

/* ---- libXfixes ---------------------------------------------------------- */
XAPI Bool XFixesQueryExtension(Display *d, int *ev, int *err) {
  (void)d;
  if (ev) *ev = 0;
  if (err) *err = 0;
  return 0;
}
XAPI Status XFixesQueryVersion(Display *d, int *major, int *minor) {
  (void)d;
  (void)major;
  (void)minor;
  return 0;
}
XAPI void XFixesSelectCursorInput(Display *d, Window w, unsigned long mask) {
  (void)d;
  (void)w;
  (void)mask;
}
XAPI XFixesCursorImage *XFixesGetCursorImage(Display *d) {
  (void)d;
  return 0;
}

/* ---- libXcomposite ----------------------------------------------------- */
XAPI Bool XCompositeQueryExtension(Display *d, int *ev, int *err) {
  (void)d;
  if (ev) *ev = 0;
  if (err) *err = 0;
  return 0;
}
XAPI void XCompositeRedirectSubwindows(Display *d, Window w, int update) {
  (void)d;
  (void)w;
  (void)update;
}
XAPI Pixmap XCompositeNameWindowPixmap(Display *d, Window w) {
  (void)d;
  (void)w;
  return 0;
}

/* ---- libXdamage -------------------------------------------------------- */
XAPI Bool XDamageQueryExtension(Display *d, int *ev, int *err) {
  (void)d;
  if (ev) *ev = 0;
  if (err) *err = 0;
  return 0;
}
XAPI Damage XDamageCreate(Display *d, Drawable dr, int level) {
  (void)d;
  (void)dr;
  (void)level;
  return 0;
}
XAPI void XDamageDestroy(Display *d, Damage dmg) {
  (void)d;
  (void)dmg;
}

/* ---- libXtst ----------------------------------------------------------- */
XAPI Bool XTestQueryExtension(Display *d, int *ev, int *err, int *maj,
                              int *min) {
  (void)d;
  if (ev) *ev = 0;
  if (err) *err = 0;
  if (maj) *maj = 0;
  if (min) *min = 0;
  return 0;
}
XAPI int XTestFakeKeyEvent(Display *d, unsigned int keycode, Bool down,
                           unsigned long delay) {
  (void)d;
  (void)keycode;
  (void)down;
  (void)delay;
  return 0;
}
XAPI int XTestFakeButtonEvent(Display *d, unsigned int button, Bool down,
                              unsigned long delay) {
  (void)d;
  (void)button;
  (void)down;
  (void)delay;
  return 0;
}
XAPI int XTestFakeMotionEvent(Display *d, int screen, int x, int y,
                              unsigned long delay) {
  (void)d;
  (void)screen;
  (void)x;
  (void)y;
  (void)delay;
  return 0;
}
XAPI int XTestFakeRelativeMotionEvent(Display *d, int x, int y,
                                      unsigned long delay) {
  (void)d;
  (void)x;
  (void)y;
  (void)delay;
  return 0;
}
