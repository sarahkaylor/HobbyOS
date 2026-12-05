/* dirfd()/rewinddir()/openat()/fstatat()/faccessat() for the HobbyOS IceWM
 * build.  The repo libc's DIR is path based (src/libc/src/dirent.c keeps
 * `char *path; int index;` as its first members and re-reads entries by
 * index), and the kernel has no directory fds, so:
 *   dirfd(d)      registers d->path and returns a pseudo descriptor
 *                 HB_DIRFD_BASE + slot (never a real fd; close() is not
 *                 needed -- slots are recycled by path);
 *   *at(fd, p)    with an absolute p or AT_FDCWD use the plain call, with
 *                 a pseudo fd join "<dir>/<p>", anything else is EBADF;
 *   rewinddir(d)  resets the entry index.
 * The layout mirror below must track src/libc/src/dirent.c. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* dirfd()/openat()/fstatat()/faccessat()/rewinddir() now live in the libc
 * (src/libc/src/dirent.c), which implements the same pseudo-dirfd scheme for
 * every consumer.  Nothing is left to define here. */
