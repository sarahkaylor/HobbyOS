/*
 * sys/shm.h — System V shared memory.  HobbyOS has no SysV SHM: the X
 * server does not advertise MIT-SHM, so cairo's SHM surface probes fail
 * and fall back to XPutImage.  Every entry point answers ENOSYS.
 */
#ifndef HOBBYOS_SYS_SHM_H
#define HOBBYOS_SYS_SHM_H

#include <sys/types.h>
#include <sys/ipc.h>
#include <stddef.h>

struct shmid_ds {
  struct ipc_perm shm_perm;
  size_t shm_segsz;
  int shm_atime, shm_dtime, shm_ctime;
};

#define SHM_RDONLY 010000
#define SHM_RND    020000

#ifdef __cplusplus
extern "C" {
#endif

int shmget(key_t key, size_t size, int shmflg);
void *shmat(int shmid, const void *shmaddr, int shmflg);
int shmdt(const void *shmaddr);
int shmctl(int shmid, int cmd, struct shmid_ds *buf);

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_SYS_SHM_H */
