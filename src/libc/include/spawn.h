/*
 * spawn.h — POSIX process spawning for the HobbyOS sysroot.
 *
 * HobbyOS has fork/exec but no kernel posix_spawn; spawn.c implements the
 * POSIX API on top of fork + file actions + execvp.  Signal attributes are
 * recorded and applied best-effort; HobbyOS's per-process signal model has
 * no per-thread masks yet.
 */
#ifndef HOBBYOS_SPAWN_H
#define HOBBYOS_SPAWN_H

#include <signal.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define POSIX_SPAWN_RESETIDS       0x0001
#define POSIX_SPAWN_SETPGROUP      0x0002
#define POSIX_SPAWN_SETSIGDEF      0x0004
#define POSIX_SPAWN_SETSIGMASK     0x0008
#define POSIX_SPAWN_SETSCHEDPARAM  0x0010
#define POSIX_SPAWN_SETSCHEDULER   0x0020
#define POSIX_SPAWN_USEVFORK       0x0040

#define HB_SPAWN_MAX_ACTIONS 16

typedef struct {
  int type; /* 0 = open, 1 = close, 2 = dup2 */
  int fd;
  int fd2;
  int flags;
  mode_t mode;
  char *path;
} hb_spawn_action_t;

typedef struct {
  int count;
  hb_spawn_action_t actions[HB_SPAWN_MAX_ACTIONS];
} posix_spawn_file_actions_t;

typedef struct {
  int flags;
  pid_t pgroup;
  sigset_t sigmask;
  sigset_t sigdefault;
} posix_spawnattr_t;

int posix_spawn(pid_t *pid, const char *path,
                const posix_spawn_file_actions_t *file_actions,
                const posix_spawnattr_t *attrp, char *const argv[],
                char *const envp[]);
int posix_spawnp(pid_t *pid, const char *file,
                 const posix_spawn_file_actions_t *file_actions,
                 const posix_spawnattr_t *attrp, char *const argv[],
                 char *const envp[]);

int posix_spawn_file_actions_init(posix_spawn_file_actions_t *fa);
int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *fa);
int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *fa, int fd,
                                     const char *path, int oflag, mode_t mode);
int posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *fa, int fd);
int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *fa, int fd,
                                     int newfd);

int posix_spawnattr_init(posix_spawnattr_t *attr);
int posix_spawnattr_destroy(posix_spawnattr_t *attr);
int posix_spawnattr_setflags(posix_spawnattr_t *attr, short flags);
int posix_spawnattr_setsigmask(posix_spawnattr_t *attr, const sigset_t *mask);
int posix_spawnattr_setsigdefault(posix_spawnattr_t *attr,
                                  const sigset_t *set);
int posix_spawnattr_setpgroup(posix_spawnattr_t *attr, pid_t pgroup);

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_SPAWN_H */
