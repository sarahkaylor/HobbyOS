/* Host-test libc shim for compiling tools/rtx6000/rtxlaunch.c directly on the
 * host against a real temporary guest filesystem and real src/kernel/vfs_bind.c.
 */
#ifndef RTX_HOST_SHIM_LIBC_H
#define RTX_HOST_SHIM_LIBC_H

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Route guest VFS/process calls in rtxlaunch.c to the harness hooks. */
int rtx_host_open(const char *path, int flags, ...);
int rtx_host_stat(const char *path, struct stat *st);
int rtx_host_mkdir(const char *path, ...);
int rtx_host_chdir(const char *path);
int rtx_host_unlink(const char *path);
int rtx_host_mount(const char *src, const char *target);
int rtx_host_vfs_bind(const char *from, const char *to);
int rtx_host_spawn_ex(const char *path, char *const argv[], char *const envp[],
                      const int fdmap[][2], int n);
int rtx_host_waitpid(int pid, int *status, int options);
int rtx_host_kill(int pid, int sig);
ssize_t rtx_host_write(int fd, const void *buf, size_t len);
int rtx_host_usleep(unsigned int usec);

#undef open
#define open rtx_host_open
#undef stat
#define stat(p, s) rtx_host_stat((p), (s))
#undef mkdir
#define mkdir rtx_host_mkdir
#undef chdir
#define chdir rtx_host_chdir
#undef unlink
#define unlink rtx_host_unlink
#undef mount
#define mount rtx_host_mount
#undef vfs_bind
#define vfs_bind rtx_host_vfs_bind
#undef spawn_ex
#define spawn_ex rtx_host_spawn_ex
#undef waitpid
#define waitpid rtx_host_waitpid
#undef kill
#define kill rtx_host_kill
#undef write
#define write rtx_host_write
#undef usleep
#define usleep rtx_host_usleep

#endif /* RTX_HOST_SHIM_LIBC_H */
