/* flock.c — advisory locking is not implemented by the HobbyOS VFS. */
#include <sys/file.h>

int flock(int fd, int operation) {
  (void)fd;
  (void)operation;
  return 0;
}
