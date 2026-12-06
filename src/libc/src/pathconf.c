/*
 * pathconf.c — POSIX path configuration limits.
 *
 * HobbyOS's VFS has one namespace (FAT16/ext4) with no per-directory limits
 * worth reporting; VLC probes NAME_MAX/PATH_MAX/pipe sizes at startup.  The
 * values below match what the kernel actually enforces/supports.
 */
#include <errno.h>
#include <unistd.h>

static long hb_pathconf_value(int name) {
  switch (name) {
  case _PC_LINK_MAX: return 1;
  case _PC_MAX_CANON: return 255;
  case _PC_MAX_INPUT: return 255;
  case _PC_NAME_MAX: return 255;
  case _PC_PATH_MAX: return 4096;
  case _PC_PIPE_BUF: return 4096;
  case _PC_CHOWN_RESTRICTED: return 1;
  case _PC_NO_TRUNC: return 1;
  case _PC_VDISABLE: return 0;
  case _PC_SYNC_IO: return 1;
  case _PC_ASYNC_IO: return 0;
  case _PC_PRIO_IO: return 0;
  case _PC_FILESIZEBITS: return 64;
  case _PC_2_SYMLINKS: return 0;
  default:
    errno = EINVAL;
    return -1;
  }
}

long pathconf(const char *path, int name) {
  (void)path;
  errno = 0;
  return hb_pathconf_value(name);
}

long fpathconf(int fd, int name) {
  (void)fd;
  errno = 0;
  return hb_pathconf_value(name);
}
