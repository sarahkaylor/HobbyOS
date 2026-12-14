#ifndef LINUX_COMPAT_PROCFS_H
#define LINUX_COMPAT_PROCFS_H

#include <stdint.h>

struct file;
struct process;

/* Gate C1/C2: Linux virtual /proc and /etc/resolv.conf provider.
 * Deliberately excludes /proc/self/{fdinfo,status,uid_map,gid_map,setgroups},
 * which belong to the sandbox/cred subsystem. */

/* 1 if `path` is a virtual regular file served by linux_compat_procfs for `cur`
 * (when open_flags is read-only for /etc/resolv.conf, or any flags for /proc). */
int linux_procfs_is_file(struct process *cur, const char *path, int open_flags);

/* 1 if `path` is a virtual directory served by linux_compat_procfs for `cur`
 * (e.g. /proc/<pid>, /proc/<pid>/task, /proc/self/task, /proc/<pid>/task/<tid>,
 * /proc/<pid>/fd). */
int linux_procfs_is_dir(struct process *cur, const char *path);

/* If `path` is /proc/self/task or /proc/<pid>/task for a live process, sets
 * *target_grp_pid to its thread-group leader pid and returns 1; else 0. */
int linux_procfs_is_task_dir(struct process *cur, const char *path,
                             int *target_grp_pid);

/* If `path` is /proc/<pid>/fd (for own group), returns 1; else 0. */
int linux_procfs_is_pid_fd_dir(struct process *cur, const char *path);

/* If `path` is /proc/<pid>/maps (for own group), returns 1; else 0. */
int linux_procfs_is_pid_maps(struct process *cur, const char *path);

/* Read bytes from a FILE_TYPE_PROCINFO file served by linux_compat_procfs.
 * Returns >= 0 bytes read (0 at EOF), or -1 if `f->path` is not ours. */
int linux_procfs_read(struct process *cur, struct file *f, char *ubuf,
                      int size);

/* Emit getdents64 records for FILE_TYPE_PROCTASK (/proc/<pid>/task). */
int linux_procfs_task_getdents64(struct file *f, void *ubuf, int bufsize);

/* Cross-PID permission helper: 1 if caller euid == 0 or matches target euid. */
int linux_procfs_can_inspect(struct process *cur, struct process *target);

/* Open/stat helpers for /proc directories and permission-checked files:
 * open_dir returns 1 (handled, *target_pid_out + *err_out untouched),
 * -1 (error in *err_out, e.g. -EACCES / -ENOENT), or 0 (not matched). */
int linux_procfs_open_dir(struct process *cur, const char *path,
                          int *target_pid_out, int *err_out);
int linux_procfs_open_file_check(struct process *cur, const char *path,
                                 int *err_out);
int linux_procfs_procfd_getdents64(struct process *cur, struct file *f,
                                   void *ubuf, int bufsize);

#ifdef KERNEL_MODE_UNIT_TEST
void linux_procfs_test_suite(void);
#endif

#endif /* LINUX_COMPAT_PROCFS_H */
