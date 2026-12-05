/*
 * sysvipc.c — SysV shared-memory stubs (see sys/shm.h).
 * The HobbyOS X server implements no MIT-SHM extension; cairo probes
 * XShmQueryExtension first, and the SHM path therefore never runs.  If it
 * ever did, these answer ENOSYS instead of corrupting anything.
 */
#include <errno.h>
#include <sys/shm.h>

int shmget(key_t key, size_t size, int shmflg) {
  (void)key;
  (void)size;
  (void)shmflg;
  errno = ENOSYS;
  return -1;
}

void *shmat(int shmid, const void *shmaddr, int shmflg) {
  (void)shmid;
  (void)shmaddr;
  (void)shmflg;
  errno = ENOSYS;
  return (void *)-1;
}

int shmdt(const void *shmaddr) {
  (void)shmaddr;
  errno = ENOSYS;
  return -1;
}

int shmctl(int shmid, int cmd, struct shmid_ds *buf) {
  (void)shmid;
  (void)cmd;
  (void)buf;
  errno = ENOSYS;
  return -1;
}
