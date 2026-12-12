/*
 * xext_null.c - libXext.so.6, the X extension *library* itself.
 *
 * WHY IT EXISTS (measured, Steam steamrt64 client, 2026-12)
 *
 *   `steamclient.so` / `steamui.so` / `steamwebhelper` carry a DT_NEEDED edge
 *   on libXext.so.6, so the client cannot be mapped without the file.  Of the
 *   13 libXext names those binaries import, EIGHT are already implemented by
 *   HobbyOS's own compat libX11.so.6 (XShmAttach/Detach/CreateImage/
 *   QueryExtension, XShapeQueryExtension, XSync, XSynchronize) -- and those
 *   must keep resolving there, because they are the real shared-memory and
 *   shape paths that talk to XHOBBY.BIN.  This DSO therefore deliberately
 *   exports ONLY the six names libX11 does not have:
 *
 *     XShapeCombineRectangles  XShmGetImage
 *     XextAddDisplay  XextCreateExtension  XextFindDisplay  XextRemoveDisplay
 *
 *   Defining the other seven here would shadow the real implementations: with
 *   libXext ahead of libX11 in the global scope, a stub XShmAttach would
 *   silently disable MIT-SHM for every client in the session.
 *
 * THE CONTRACT: every name answers "no such extension / not supported".
 * XextAddDisplay/CreateExtension/FindDisplay return NULL (the caller's
 * XextFindDisplay check is exactly the "does this server have it" probe), and
 * the two drawing helpers are no-ops that report failure where the prototype
 * returns a status.  XShapeQueryExtension already answers False in libX11, so
 * no client should ever reach XShapeCombineRectangles in the first place; it
 * exists so a caller that does not check cannot jump to address 0.
 */

typedef struct _XDisplay Display;
typedef unsigned long Window;
typedef unsigned long Drawable;
typedef unsigned long XID;
typedef struct _XImage XImage;
typedef struct {
  short x, y;
  unsigned short width, height;
} XRectangle;
typedef int Status;

#define XAPI __attribute__((visibility("default")))

/* ---- shape (not implemented by this server) ----------------------------- */
XAPI void XShapeCombineRectangles(Display *d, Window w, int kind, int xo,
                                  int yo, XRectangle *rects, int n, int op,
                                  int ordering) {
  (void)d;
  (void)w;
  (void)kind;
  (void)xo;
  (void)yo;
  (void)rects;
  (void)n;
  (void)op;
  (void)ordering;
}

/* ---- MIT-SHM image read (attach/detach live in libX11) ------------------ */
XAPI Status XShmGetImage(Display *d, Drawable dr, XImage *img, int x, int y,
                         unsigned long plane_mask) {
  (void)d;
  (void)dr;
  (void)img;
  (void)x;
  (void)y;
  (void)plane_mask;
  return 0;
}

/* ---- the extension registry -------------------------------------------- */
XAPI void *XextCreateExtension(void) { return 0; }
XAPI void *XextAddDisplay(void *extinfo, Display *d, const char *name,
                          void *hooks, int nbytes, void *data) {
  (void)extinfo;
  (void)d;
  (void)name;
  (void)hooks;
  (void)nbytes;
  (void)data;
  return 0;
}
XAPI void *XextFindDisplay(void *extinfo, Display *d) {
  (void)extinfo;
  (void)d;
  return 0;
}
XAPI int XextRemoveDisplay(void *extinfo, Display *d) {
  (void)extinfo;
  (void)d;
  return 0;
}
