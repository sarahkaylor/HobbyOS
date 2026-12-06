/*
 * pread.c — positional read/write over the fd API.
 *
 * HobbyOS has no pread/pwrite syscall; the VFS cursor is per-fd.  These
 * wrappers save/restore the cursor around read/write.  They are not atomic
 * against another thread using the same fd (documented limitation); VLC
 * uses pread on its own file descriptors.
 */
#include <errno.h>
#include <unistd.h>

ssize_t pread(int fd, void *buf, size_t count, off_t offset) {
  off_t cur = lseek(fd, 0, SEEK_CUR);
  ssize_t r;
  int saved;
  if (cur < 0) return -1;
  if (lseek(fd, offset, SEEK_SET) < 0) return -1;
  r = read(fd, buf, count);
  saved = errno;
  (void)lseek(fd, cur, SEEK_SET);
  errno = saved;
  return r;
}

ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset) {
  off_t cur = lseek(fd, 0, SEEK_CUR);
  ssize_t r;
  int saved;
  if (cur < 0) return -1;
  if (lseek(fd, offset, SEEK_SET) < 0) return -1;
  r = write(fd, buf, count);
  saved = errno;
  (void)lseek(fd, cur, SEEK_SET);
  errno = saved;
  return r;
}
