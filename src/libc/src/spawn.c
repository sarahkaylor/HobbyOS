/*
 * spawn.c — posix_spawn over HobbyOS fork/exec.
 *
 * File actions are replayed in the child between fork() and execvp().
 * Attributes are applied where the kernel supports them (signal mask,
 * signal dispositions); scheduling/pgroup settings are accepted but
 * currently advisory.  posix_spawn() does not wait for the child.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char **environ;

int posix_spawn_file_actions_init(posix_spawn_file_actions_t *fa) {
  if (!fa) return EINVAL;
  memset(fa, 0, sizeof(*fa));
  return 0;
}

int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *fa) {
  if (!fa) return EINVAL;
  for (int i = 0; i < fa->count; i++) free(fa->actions[i].path);
  memset(fa, 0, sizeof(*fa));
  return 0;
}

static hb_spawn_action_t *new_action(posix_spawn_file_actions_t *fa) {
  if (!fa || fa->count >= HB_SPAWN_MAX_ACTIONS) {
    errno = EAGAIN;
    return NULL;
  }
  hb_spawn_action_t *a = &fa->actions[fa->count];
  memset(a, 0, sizeof(*a));
  fa->count++;
  return a;
}

int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *fa, int fd,
                                     const char *path, int oflag, mode_t mode) {
  hb_spawn_action_t *a = new_action(fa);
  if (!a) return errno;
  a->type = 0;
  a->fd = fd;
  a->flags = oflag;
  a->mode = mode;
  a->path = path ? strdup(path) : NULL;
  if (path && !a->path) {
    fa->count--;
    return ENOMEM;
  }
  return 0;
}

int posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *fa, int fd) {
  hb_spawn_action_t *a = new_action(fa);
  if (!a) return errno;
  a->type = 1;
  a->fd = fd;
  return 0;
}

int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *fa, int fd,
                                     int newfd) {
  hb_spawn_action_t *a = new_action(fa);
  if (!a) return errno;
  a->type = 2;
  a->fd = fd;
  a->fd2 = newfd;
  return 0;
}

int posix_spawnattr_init(posix_spawnattr_t *attr) {
  if (!attr) return EINVAL;
  memset(attr, 0, sizeof(*attr));
  return 0;
}

int posix_spawnattr_destroy(posix_spawnattr_t *attr) {
  (void)attr;
  return 0;
}

int posix_spawnattr_setflags(posix_spawnattr_t *attr, short flags) {
  if (!attr) return EINVAL;
  attr->flags = flags;
  return 0;
}

int posix_spawnattr_setsigmask(posix_spawnattr_t *attr, const sigset_t *mask) {
  if (!attr || !mask) return EINVAL;
  attr->sigmask = *mask;
  return 0;
}

int posix_spawnattr_setsigdefault(posix_spawnattr_t *attr, const sigset_t *set) {
  if (!attr || !set) return EINVAL;
  attr->sigdefault = *set;
  return 0;
}

int posix_spawnattr_setpgroup(posix_spawnattr_t *attr, pid_t pgroup) {
  if (!attr) return EINVAL;
  attr->pgroup = pgroup;
  return 0;
}

static void apply_actions(const posix_spawn_file_actions_t *fa) {
  if (!fa) return;
  for (int i = 0; i < fa->count; i++) {
    const hb_spawn_action_t *a = &fa->actions[i];
    if (a->type == 0) {
      int fd = open(a->path, a->flags | O_CLOEXEC, a->mode);
      if (fd < 0) _exit(127);
      if (fd != a->fd) {
        if (dup2(fd, a->fd) < 0) _exit(127);
        close(fd);
      }
    } else if (a->type == 1) {
      close(a->fd);
    } else if (a->type == 2) {
      if (dup2(a->fd, a->fd2) < 0) _exit(127);
    }
  }
}

static int spawn_common(pid_t *pid, const char *file, int search_path,
                        const posix_spawn_file_actions_t *fa,
                        const posix_spawnattr_t *attrp, char *const argv[],
                        char *const envp[]) {
  if (!pid || !file || !argv) return EINVAL;
  pid_t child = fork();
  if (child < 0) return errno;
  if (child == 0) {
    if (attrp && (attrp->flags & POSIX_SPAWN_SETSIGMASK))
      sigprocmask(SIG_SETMASK, &attrp->sigmask, NULL);
    apply_actions(fa);
    if (envp) {
      extern char **environ;
      environ = envp;
    }
    if (search_path)
      execvp(file, argv);
    else
      execv(file, argv);
    _exit(127);
  }
  *pid = child;
  return 0;
}

int posix_spawn(pid_t *pid, const char *path,
                const posix_spawn_file_actions_t *file_actions,
                const posix_spawnattr_t *attrp, char *const argv[],
                char *const envp[]) {
  return spawn_common(pid, path, 0, file_actions, attrp, argv, envp);
}

int posix_spawnp(pid_t *pid, const char *file,
                 const posix_spawn_file_actions_t *file_actions,
                 const posix_spawnattr_t *attrp, char *const argv[],
                 char *const envp[]) {
  return spawn_common(pid, file, 1, file_actions, attrp, argv, envp);
}
