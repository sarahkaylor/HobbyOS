/*
 * iconv.h — HobbyOS sysroot character-set conversion.
 *
 * GLib (and therefore Pango/GTK) builds its g_convert() family on iconv.
 * HobbyOS ships a small built-in converter covering the charsets a
 * C-locale desktop actually meets: UTF-8, ASCII, ISO-8859-1, UTF-16
 * (LE/BE, BOM-aware), UCS-4/UTF-32 (LE/BE) and WCHAR_T.  Unsupported
 * names fail iconv_open with EINVAL, which GLib reports as a failed
 * conversion — every caller in the GTK stack falls back or passes UTF-8
 * through unchanged.
 */
#ifndef HOBBYOS_ICONV_H
#define HOBBYOS_ICONV_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void *iconv_t;

iconv_t iconv_open(const char *tocode, const char *fromcode);
size_t iconv(iconv_t cd, char **inbuf, size_t *inbytesleft,
             char **outbuf, size_t *outbytesleft);
int iconv_close(iconv_t cd);

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_ICONV_H */
