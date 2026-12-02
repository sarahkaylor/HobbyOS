#ifndef LINUX_COMPAT_INOTIFY_H
#define LINUX_COMPAT_INOTIFY_H

#include <stdint.h>

/* Linux ABI inotify constants (identical on x86_64 and AArch64). */
#define L_IN_ACCESS        0x00000001u
#define L_IN_MODIFY        0x00000002u
#define L_IN_ATTRIB        0x00000004u
#define L_IN_CLOSE_WRITE   0x00000008u
#define L_IN_CLOSE_NOWRITE 0x00000010u
#define L_IN_OPEN          0x00000020u
#define L_IN_MOVED_FROM    0x00000040u
#define L_IN_MOVED_TO      0x00000080u
#define L_IN_CREATE        0x00000100u
#define L_IN_DELETE        0x00000200u
#define L_IN_DELETE_SELF   0x00000400u
#define L_IN_MOVE_SELF     0x00000800u
#define L_IN_ALL_EVENTS    0x00000FFFu

#define L_IN_UNMOUNT       0x00002000u
#define L_IN_Q_OVERFLOW    0x00004000u
#define L_IN_IGNORED       0x00008000u

#define L_IN_ONLYDIR       0x01000000u
#define L_IN_DONT_FOLLOW   0x02000000u
#define L_IN_EXCL_UNLINK   0x04000000u
#define L_IN_MASK_CREATE   0x10000000u
#define L_IN_MASK_ADD      0x20000000u
#define L_IN_ISDIR         0x40000000u
#define L_IN_ONESHOT       0x80000000u

#define L_IN_NONBLOCK      0x00000800u /* O_NONBLOCK */
#define L_IN_CLOEXEC       0x00080000u /* O_CLOEXEC */

#define L_INOTIFY_HDR_SIZE 16u

struct file;
struct process;

/* Instance lifecycle + fd operations called by fs.c / linux_compat_fd.c. */
int l_inotify_new(int flags);
void l_inotify_release(int slot);
int l_inotify_add_watch(int slot, const char *abs_path, uint32_t mask, int is_dir);
int l_inotify_rm_watch(int slot, int wd);
int l_inotify_read(struct file *f, void *buf, int size);
int l_inotify_avail(int slot);
int l_inotify_ready(int slot);
const void *l_inotify_key(int slot);
uint32_t l_inotify_rx_gen(int slot);

/* Syscall-level helpers for linux_compat_fd.c. */
int l_inotify_sys_init1(struct process *p, int flags);
int l_inotify_sys_add_watch(struct process *p, int fd, const char *path,
                            uint32_t mask);
int l_inotify_sys_rm_watch(struct process *p, int fd, int wd);

#ifdef KERNEL_MODE_UNIT_TEST
void inotify_test_suite(void);
#endif

#endif /* LINUX_COMPAT_INOTIFY_H */
