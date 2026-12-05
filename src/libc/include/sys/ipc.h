/*
 * sys/ipc.h — System V IPC keys.  HobbyOS has no SysV IPC; the header
 * exists so ported X11 code (cairo's MIT-SHM path) compiles, and the
 * calls themselves answer ENOSYS (see sys/shm.h).
 */
#ifndef HOBBYOS_SYS_IPC_H
#define HOBBYOS_SYS_IPC_H

#include <sys/types.h>

#ifndef HOBBYOS_KEY_T
#define HOBBYOS_KEY_T
typedef int key_t;
#endif

struct ipc_perm {
  key_t __key;
  unsigned short uid, gid, cuid, cgid;
  unsigned short mode;
};

#define IPC_PRIVATE 0
#define IPC_CREAT   01000
#define IPC_EXCL    02000
#define IPC_NOWAIT  04000
#define IPC_RMID    0
#define IPC_SET     1
#define IPC_STAT    2

#endif /* HOBBYOS_SYS_IPC_H */
