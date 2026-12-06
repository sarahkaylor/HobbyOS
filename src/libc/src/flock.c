/* flock.c -- whole-file advisory locks over HobbyOS record locks. */
#include <sys/file.h>
#include <fcntl.h>

int flock(int fd, int op) {
  struct flock fl;

  fl.l_type = (op & LOCK_UN) ? F_UNLCK
                             : ((op & LOCK_SH) ? F_RDLCK : F_WRLCK);
  fl.l_whence = 0; /* SEEK_SET */
  fl.l_start = 0;
  fl.l_len = 0;    /* whole file */
  return fcntl(fd, (op & LOCK_NB) ? F_SETLK : F_SETLKW, &fl);
}
