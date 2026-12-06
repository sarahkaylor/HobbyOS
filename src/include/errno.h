#ifndef ERRNO_H
#define ERRNO_H

/*
 * Error numbers, Linux-compatible values.
 *
 * The kernel returns -errno from POSIX-shaped syscalls (see syscall.h); the
 * userland libc converts a negative result into the global `errno` and
 * returns -1. Keeping Linux's numbering lets host-side tests compare errno
 * against glibc directly. The kernel includes this header for the constants
 * only; the `extern int errno` declaration is inert there.
 *
 * Userland storage is per-thread (P1, design section 6), served through
 * __errno_location() (the glibc/musl model): errno is a macro over a
 * __thread int in libc.c.  The macro form keeps every existing source
 * compiling unchanged -- including `extern int errno;` declarations in
 * vendored code, where the macro text is a valid function declaration.
 * The accessor also performs the lazy TLS install for crt0-less programs,
 * so no errno access ever touches an unset TP.
 */

#define EPERM        1
#define ENOENT       2
#define ESRCH        3
#define EINTR        4
#define EIO          5
#define ENXIO        6
#define E2BIG        7
#define ENOEXEC      8
#define EBADF        9
#define ECHILD      10
#define EAGAIN      11
#define ENOMEM      12
#define EACCES      13
#define EFAULT      14
#define ENOTBLK     15
#define EBUSY       16
#define EEXIST      17
#define EXDEV       18
#define ENODEV      19
#define ENOTDIR     20
#define EISDIR      21
#define EINVAL      22
#define ENFILE      23
#define ENOTSUP     95
#define EMFILE      24
#define ENOTTY      25
#define ETXTBSY     26
#define EFBIG       27
#define ENOSPC      28
#define ESPIPE      29
#define EROFS       30
#define EMLINK      31
#define EPIPE       32
#define EDOM        33
#define ERANGE      34
#define ENAMETOOLONG 36
#define ENOSYS      38
#define ENOTEMPTY   39
#define ELOOP       40
#define ENODATA     61 /* Linux value (glib/gnulib wide-char checks) */
#define EPROTO      71 /* Linux value; VLC HTTP/2 socket errors */
#define EOVERFLOW   75 /* Linux value (gnulib vasnprintf) */
#define ETIME       62 /* Linux Timer expired (DRM_IOCTL_SYNCOBJ_WAIT) */
#define ELIBBAD     80 /* cp/exec: execve of an interpreter that is not ELF */
#define EILSEQ      84
#define EOPNOTSUPP  95 /* Linux value; acl-errno-valid.c */ /* Linux value; used by the byte-mode wide-char layer */

/* Networking / socket errnos (Linux values; Phase F1, browser.md A.1a). */
#define ENOTSOCK      88
#define EMSGSIZE      90 /* P4 design D13 (consent 2026-09-30); Linux value */
#define ENOPROTOOPT   92
#define EADDRINUSE    98
#define ENETUNREACH  101
#define ECONNRESET   104
#define ENOTCONN     107 /* P4/P5 designs (D13/D2); Linux value */
#define ETIMEDOUT    110
#define ECONNREFUSED 111
#define EHOSTUNREACH 113
#define EINPROGRESS  115
#define EPROTONOSUPPORT 93
#define EAFNOSUPPORT    97
#define EWOULDBLOCK  EAGAIN
/* IceWM M1 (icewm.md section 4.1): named AF_UNIX surface (Linux values). */
#define EDESTADDRREQ  89
#define EPROTOTYPE    91
#define ESOCKTNOSUPPORT 94
#define EADDRNOTAVAIL 99
#define ENETDOWN     100
#define ECONNABORTED 103
#define ENOBUFS      105
#define EISCONN      106
#define ESHUTDOWN    108
#define EALREADY     114

#ifndef HOST_TEST
#ifdef __cplusplus
extern "C" {
#endif
  int *__errno_location(void);
#ifdef __cplusplus
}
#endif
#define errno (*__errno_location())

/* M4/L5: glibc's program_invocation_name / program_invocation_short_name.
 * Mesa's src/util/u_process.c reads them when /proc is unavailable; libc.a
 * defines neither, so src/user/xcompat/gl_stubs.c supplies writable globals
 * (initially NULL - Mesa falls back to "unknown" and then to its own
 * constructor-set name). */
extern char *program_invocation_name;
extern char *program_invocation_short_name;
#else
/* Host tests link against glibc, where `errno` is a TLS macro, not a
 * variable. Some host rules compile with -Isrc/include, which shadows
 * glibc's <errno.h> with this header; #include_next escapes back to
 * glibc's so the TLS relocation is used (a non-TLS `int errno` would
 * mismatch libc.so.6's .tbss and fail the link). Same numbering either
 * way. */
#include_next <errno.h>
#endif

#endif /* ERRNO_H */
