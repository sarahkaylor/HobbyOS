/*
 * fnmatch.h — POSIX pathname/pattern matching for the HobbyOS sysroot.
 * GLib's GIO uses it for glob-style file matching.  Implemented in
 * src/libc/src/fnmatch.c.
 */
#ifndef HOBBYOS_FNMATCH_H
#define HOBBYOS_FNMATCH_H

#ifdef __cplusplus
extern "C" {
#endif

#define FNM_NOMATCH 1

#define FNM_NOESCAPE 0x01
#define FNM_PATHNAME 0x02
#define FNM_PERIOD   0x04
#define FNM_FILE_NAME FNM_PATHNAME
#define FNM_LEADING_DIR 0x08
#define FNM_CASEFOLD    0x10

int fnmatch(const char *pattern, const char *string, int flags);

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_FNMATCH_H */
