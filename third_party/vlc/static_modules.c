/*
 * HobbyOS: VLC has no upstream static-module mode.  The build links only the
 * module archives below into the vlc binary and uses this table as the
 * replacement for the dynamic plugin bank.
 */
#include <stddef.h>

typedef int (*hb_vlc_set_cb)(void *, void *, int, ...);
typedef int (*hb_vlc_plugin_cb)(hb_vlc_set_cb, void *);

#define ENTRY(name) \
    extern int vlc_entry__##name(hb_vlc_set_cb, void *);

ENTRY(filesystem)
ENTRY(wav)
ENTRY(avi)
ENTRY(araw)
ENTRY(rawvideo)
ENTRY(afile)
ENTRY(yuv)
ENTRY(idummy)
ENTRY(dummy)
ENTRY(file)
ENTRY(avcodec)
ENTRY(avformat)
ENTRY(xcb_x11)
ENTRY(xcb_window)
ENTRY(ncurses)
ENTRY(i420_rgb)
ENTRY(i420_yuy2)
ENTRY(yuy2_i420)

hb_vlc_plugin_cb vlc_static_modules[] = {
    vlc_entry__filesystem,
    vlc_entry__wav,
    vlc_entry__avi,
    vlc_entry__araw,
    vlc_entry__rawvideo,
    vlc_entry__afile,
    vlc_entry__yuv,
    vlc_entry__idummy,
    vlc_entry__dummy,
    vlc_entry__file,
    vlc_entry__avcodec,
    vlc_entry__avformat,
    vlc_entry__xcb_x11,
    vlc_entry__xcb_window,
    vlc_entry__ncurses,
    vlc_entry__i420_rgb,
    vlc_entry__i420_yuy2,
    vlc_entry__yuy2_i420,
    NULL
};
