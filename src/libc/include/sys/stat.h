/*
 * HobbyOS Phase-3 sysroot: sys/stat.h — struct stat and file-status
 * predicates.  The kernel implements stat/fstat/lseek (SYS_STAT/SYS_FSTAT/
 * SYS_LSEEK) and fills this exact layout via the k_stat ABI mirror in
 * fs.h — keep the two in sync.  Under HOST_TEST we let the host's
 * sys/stat.h supply the real layout (so host ports get glibc's
 * struct stat).
 */
#ifndef __HB_SYS_STAT_H
#define __HB_SYS_STAT_H

#include <sys/types.h>
#include <time.h>   /* struct timespec for utimensat() */

#ifdef HOST_TEST
#include_next <sys/stat.h>
#else

#ifdef __cplusplus
extern "C" {
#endif

#define st_mtime st_mtime_s     /* userland needs nothing beyond size now */

  struct stat {
    dev_t st_dev;               /* device (0; kernel has one FS namespace) */
    ino_t st_ino;               /* synthesized file identity (FAT16 dir-entry
                                   location / NFS file-handle fold; 0 pipes) */
    mode_t st_mode;             /* S_IF* bits only (no numeric perms yet) */
    nlink_t st_nlink;           /* 1 */
    uid_t st_uid;               /* 0 */
    gid_t st_gid;               /* 0 */
    dev_t st_rdev;
    off_t st_size;              /* byte size at open time, -1 if unknown */
    long st_blksize;
    long st_blocks;
    long st_atime, st_mtime_s, st_ctime;
  };

#define S_IFMT   0170000
#define S_IFDIR  0040000
#define S_IFCHR  0020000
#define S_IFBLK  0060000
#define S_IFREG  0100000
#define S_IFLNK  0120000
#define S_IFIFO  0010000
#define S_IFSOCK 0140000

#define S_ISUID  04000
#define S_ISGID  02000
#define S_ISVTX  01000

#define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
#define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#define S_ISCHR(m)  (((m) & S_IFMT) == S_IFCHR)
#define S_ISBLK(m)  (((m) & S_IFMT) == S_IFBLK)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)

  int stat(const char *path, struct stat *buf);
  int fstat(int fd, struct stat *buf);

  /* No symlinks on this VFS: lstat is stat. */
  int lstat(const char *path, struct stat *buf);

#define UTIME_NOW  ((1l << 30) - 1l)
#define UTIME_OMIT ((1l << 30) - 2l)

  /* glib's gio: set file times via timespecs (UTIME_NOW/UTIME_OMIT). */
  int utimensat(int dirfd, const char *path, const struct timespec times[2], int flags);
  int fstatat(int dirfd, const char *path, struct stat *buf, int flags);
  int futimens(int fd, const struct timespec times[2]);

  /* No permission bits on fat16: chmod()/fchmod() succeed as no-ops
   * (like many FAT implementations) so permission-preserving tools run
   * unchanged. */
  int chmod(const char *path, mode_t mode);
  int fchmod(int fd, mode_t mode);

  /* No mtime setting on the VFS yet: futimens() fails with ENOSYS, which
   * callers treat as a shrug (nano ignores it when restoring a backup's
   * timestamps). */
#ifndef __hb_timespec_defined
#define __hb_timespec_defined
  struct timespec {
    time_t tv_sec;
    long tv_nsec;
  };
#endif
  int futimens(int fd, const struct timespec times[2]);

  /* No permission bits are enforced; the standard names exist so code that
   * builds masks (nano's RW_FOR_ALL) compiles.  Values are the POSIX
   * octal bits. */
#define S_IRWXU 00700
#define S_IRUSR 00400
#define S_IWUSR 00200
#define S_IXUSR 00100
#define S_IRWXG 00070
#define S_IRGRP 00040
#define S_IWGRP 00020
#define S_IXGRP 00010
#define S_IRWXO 00007
#define S_IROTH 00004
#define S_IWOTH 00002
#define S_IXOTH 00001

  /* No permission bits on fat16: umask() records the mask (so callers
   * like GNU sed's temp-file path see POSIX behavior) but files are
   * created wide open regardless. */
  mode_t umask(mode_t mask);

#ifdef __cplusplus
}
#endif

#endif /* !HOST_TEST */

#endif /* __HB_SYS_STAT_H */
