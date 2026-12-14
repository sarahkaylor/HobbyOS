#ifndef VFS_H
#define VFS_H

#include <stdint.h>
#include "nfs.h"

/*
 * vfs.h - Path routing between the FAT-16 boot volume and mounted NFS
 * exports.
 *
 * The kernel keeps the process cwd as a canonical absolute path string; the
 * mount table maps prefixes of that space onto NFS exports.  Every
 * path-based syscall resolves its argument to an absolute path, checks
 * whether it falls under a mount, and dispatches to either the FAT-16
 * driver or the NFS client.  Mount points themselves must exist as plain
 * directories on the FAT volume (the mount syscall creates them on demand),
 * which is what makes them visible in directory listings.
 *
 * Only read operations are routed to NFS: mutations there fail with -1.
 */

/* cp/ext2b: 1024 (was 256).  Wine prefix paths (Windows MAX_PATH 260 below
 * /EXT/<prefix>/drive_c) do not fit 256.  This is the size of every kernel
 * path buffer that holds a canonical absolute path (struct file.path, the
 * ext2 resolver, the compat path rows); a path that does not fit is refused
 * (-1 / -ENAMETOOLONG), never truncated.  Not raised further: several of these
 * buffers live on the 64 KiB kernel stack at once (a rename holds five).
 * The process cwd and /proc/self/exe path (struct process.cwd/exe_path) hold
 * the same VFS_PATH_MAX since cp/exec (PROC_PATH_MAX, process.h). */
#define VFS_PATH_MAX 1024
#define VFS_MAX_MOUNTS 16
#define VFS_MAX_SYMLINK_HOPS 40

/* Cross-mount symlink redirect sentinel (matches EXT2_EXTERNAL / TMPFS_EXTERNAL). */
#define VFS_REDIRECT 1

/* Mount flags for struct vfs_mount.flags */
#define VFS_MNT_RO         0x01u /* read-only filesystem mount */
#define VFS_MNT_LINUX_ONLY 0x02u /* visible only to PROC_FLAG_LINUX_ABI processes */
#define VFS_MNT_CI         0x04u /* case-insensitive mountpoint/dentry matching */

enum vfs_fs_type {
  VFS_FS_FAT16 = 1,
  VFS_FS_EXT2  = 2,
  VFS_FS_TMPFS = 3,
  VFS_FS_NFS   = 4
};

struct file;
struct k_stat;
struct vm_object;
struct vfs_mount;
struct vfs_setattr;

struct vfs_statfs {
  uint64_t f_type;
  uint64_t bsize;
  uint64_t blocks;
  uint64_t bfree;
  uint64_t bavail;
  uint64_t files;
  uint64_t ffree;
  uint64_t fsid;
  uint64_t namelen;
  uint64_t flags;
};

struct vfs_vnode {
  struct vfs_mount *mnt;
  uint64_t ino;
  uint32_t mode;
  uint32_t uid;
  uint32_t gid;
  uint64_t size;
  int64_t atime;
  int64_t mtime;
  int64_t ctime;
  uint32_t nlink;
  volatile int32_t ref_count;
  void *fs_priv;
  struct vm_object *page_cache;
};

/* Common filesystem operations contract.
 * Path-based ops receive (mnt, rel, ...) where `rel` is canonical relative to
 * the mountpoint ("/" for the mount root itself).  Ops that follow symlinks
 * return VFS_REDIRECT (1) with `redir` populated with a canonical absolute
 * path when a symlink leads outside `mnt`.
 * readlink uses `len_out` so a 1-byte target ("/") never collides with
 * VFS_REDIRECT (1). */
struct vfs_fs_ops {
  int (*unmount)(struct vfs_mount *mnt);
  int (*open)(struct vfs_mount *mnt, const char *rel, int flags, int mode,
              struct file *f, char *redir, int redir_cap);
  int (*close)(struct vfs_mount *mnt, struct file *f);
  int (*read)(struct vfs_mount *mnt, struct file *f, void *buf, int size);
  int (*write)(struct vfs_mount *mnt, struct file *f, const void *buf, int size);
  int (*pread)(struct vfs_mount *mnt, struct file *f, void *buf, int size,
               int64_t off);
  int (*pwrite)(struct vfs_mount *mnt, struct file *f, const void *buf, int size,
                int64_t off);
  int (*stat)(struct vfs_mount *mnt, const char *rel, int follow,
              struct k_stat *st, char *redir, int redir_cap);
  int (*fstat)(struct vfs_mount *mnt, struct file *f, struct k_stat *st);
  int (*setattr)(struct vfs_mount *mnt, const char *rel, int follow,
                 const struct vfs_setattr *sa, char *redir, int redir_cap);
  int (*fsetattr)(struct vfs_mount *mnt, struct file *f,
                  const struct vfs_setattr *sa);
  int (*access)(struct vfs_mount *mnt, const char *rel, int mode, int follow,
                char *redir, int redir_cap);
  int (*mkdir)(struct vfs_mount *mnt, const char *rel, int mode,
               char *redir, int redir_cap);
  int (*mknod)(struct vfs_mount *mnt, const char *rel, int mode,
               char *redir, int redir_cap);
  int (*rmdir)(struct vfs_mount *mnt, const char *rel,
               char *redir, int redir_cap);
  int (*unlink)(struct vfs_mount *mnt, const char *rel,
                char *redir, int redir_cap);
  int (*rename)(struct vfs_mount *mnt, const char *old_rel,
                const char *new_rel, int flags);
  int (*link)(struct vfs_mount *mnt, const char *old_rel, const char *new_rel);
  int (*symlink)(struct vfs_mount *mnt, const char *target,
                 const char *link_rel, char *redir, int redir_cap);
  int (*readlink)(struct vfs_mount *mnt, const char *rel, char *buf, int cap,
                  int *len_out, char *redir, int redir_cap);
  int (*truncate)(struct vfs_mount *mnt, const char *rel, int64_t len,
                  char *redir, int redir_cap);
  int (*ftruncate)(struct vfs_mount *mnt, struct file *f, int64_t len);
  int (*fsync)(struct vfs_mount *mnt, struct file *f);
  int (*getdents64)(struct vfs_mount *mnt, struct file *f, void *ubuf,
                    int bufsize);
  int (*read_dir)(struct vfs_mount *mnt, const char *rel, int index,
                  char *name, int ncap, uint8_t *attr, uint32_t *size,
                  char *redir, int redir_cap);
  int (*chdir)(struct vfs_mount *mnt, const char *rel, char *out_abs,
               int out_cap, char *redir, int redir_cap);
  int (*statfs)(struct vfs_mount *mnt, const char *rel,
                struct vfs_statfs *out);
  int (*read_image)(struct vfs_mount *mnt, const char *rel, uint8_t **buf_out,
                    uint32_t *size_out, uint32_t *pages_out, uint32_t max,
                    char *redir, int redir_cap);
  int (*read_page)(struct vfs_mount *mnt, struct vfs_vnode *vn, uint64_t off,
                   void *page_buf);
  int (*write_page)(struct vfs_mount *mnt, struct vfs_vnode *vn, uint64_t off,
                    const void *page_buf);
};

struct vfs_mount {
  int id;
  int active;
  uint32_t flags;
  enum vfs_fs_type type;
  char mountpoint[256];
  char source[128];
  const struct vfs_fs_ops *ops;
  void *fs_data;
  uint64_t gen;
};

struct vfs_cache_stats {
  uint64_t hits;
  uint64_t misses;
  uint64_t neg_hits;
  uint64_t inserts;
  uint64_t evictions;
  uint64_t invalidations;
  uint32_t capacity;
  uint32_t live;
};

/* Kernel-facing mount info for sysinfo(8). */
struct vfs_mountinfo {
  char point[64];
  char source[64];
  int  type;          /* 1 = NFS */
};

void vfs_init(void);
void vfs_cache_init(void);
void vfs_cache_stats(struct vfs_cache_stats *out);

/* Unified mount table management & longest-prefix resolution. */
struct vfs_mount *vfs_mount_register(enum vfs_fs_type type,
                                     const char *mountpoint,
                                     const char *source, uint32_t flags,
                                     const struct vfs_fs_ops *ops,
                                     void *fs_data);
int vfs_mount_unregister(struct vfs_mount *mnt);
struct vfs_mount *vfs_resolve_mount(const char *abs, const char **rel);
struct vfs_mount *vfs_mount_by_id(int id);
struct vfs_mount *vfs_mount_at(int idx);
int vfs_rel_from_mount(const struct vfs_mount *mnt, const char *abs,
                       const char **rel_out);

/* Dentry cache operations & invalidation hooks. */
int vfs_dcache_lookup(struct vfs_mount *mnt, const char *rel, int follow,
                      struct k_stat *st_out, int *neg_out);
void vfs_dcache_insert(struct vfs_mount *mnt, const char *rel, int follow,
                       const struct k_stat *st, int is_neg);
void vfs_dcache_invalidate_path(struct vfs_mount *mnt, const char *rel);
void vfs_dcache_invalidate_ino(struct vfs_mount *mnt, uint64_t ino);
void vfs_dcache_invalidate_mount(struct vfs_mount *mnt);
void vfs_dcache_invalidate_file(struct vfs_mount *mnt, const char *abs_path);
void vfs_dcache_flush(void);

/* Canonicalise `path` against the current process cwd ("." / ".." / "//"
 * collapsed) into `out`.  Always yields an absolute path starting with '/'. */
int vfs_abs_path(const char *path, char *out, int cap);

/* Route an absolute path: 1 when the path is inside an NFS mount (fills
 * *mount_idx and *rel, which points into that mount, "/" for its root). */
int vfs_route(const char *abs, int *mount_idx, const char **rel);

/* Mount/unmount NFS exports.  The target directory is created if needed. */
int vfs_mount(const char *source, const char *target);   /* 0 / -1 */
int vfs_umount(const char *target);                      /* 0 / -1 */
int vfs_mount_count(void);
int vfs_mount_info(int idx, struct vfs_mountinfo *out);

/* Path operations dispatched through the unified VFS mount table. */
int vfs_open(const char *path, int flags, int mode, struct file *f);
int vfs_stat(const char *path, int follow, struct k_stat *st);
int vfs_access(const char *path, int mode, int follow);
int vfs_chdir(const char *path, char *out_new_cwd, int cap);
int vfs_read_dir(const char *path, int index, char *name, int ncap,
                 uint8_t *attr, uint32_t *size);
int vfs_unlink(const char *path);
int vfs_rmdir(const char *path);
int vfs_rename(const char *oldp, const char *newp);
int vfs_rename_flags(const char *oldp, const char *newp, int flags);
int vfs_link(const char *oldp, const char *newp);
int vfs_symlink(const char *target, const char *linkpath);
int vfs_readlink(const char *path, char *buf, int cap);
int vfs_truncate(const char *path, int64_t len);
int vfs_mkdir(const char *path);
int vfs_mkdir_mode(const char *path, int mode);
int vfs_mknod(const char *path, int mode);
int vfs_statfs_path(const char *path, struct vfs_statfs *out);
int vfs_read_image(const char *path, uint8_t **buf_out, uint32_t *size_out,
                   uint32_t *pages_out, uint32_t max);

/* Statistics for the filesystem holding the current cwd. */
int vfs_stats(uint64_t *total, uint64_t *free_bytes);

/* Is the filesystem containing the cwd writable? (NFS mounts are not.) */
int vfs_cwd_writable(void);

/* ---- cp/ext2b: the generic attribute-change operation (setattr) --------
 *
 * One small operation behind chmod/fchmod/fchmodat, chown/fchown/lchown/
 * fchownat and utimensat/futimens/utimes (docs/cp-ext2b.md section 2, the
 * contract a new filesystem implements).  The caller (the compat rows in
 * vfs_compat.c) has already decoded the Linux arguments: uid/gid -1 ("leave
 * alone") is simply not in `valid`, UTIME_OMIT is not in `valid`, UTIME_NOW
 * is the *_NOW bit.  A backend:
 *   - changes exactly the fields named in `valid`, and sets ctime to "now"
 *     whenever `valid` is non-empty (an empty set is a successful no-op);
 *   - MODE replaces the 07777 bits and keeps the file type;
 *   - a UID or GID change on a non-directory clears S_ISUID, and S_ISGID if
 *     S_IXGRP is set (Linux notify_change, ATTR_KILL_SUID/SGID);
 *   - stores times at its own granularity (ext2: seconds, clamped to the
 *     signed 32-bit range), never rounding a value up;
 *   - answers -EROFS on a read-only volume, -ENOENT/-ENOTDIR/-ELOOP from the
 *     lookup, and never -EPERM for these fields: the compat class runs as
 *     uid 0 (CAP_CHOWN/CAP_FOWNER), so no permission check applies.
 * Backends today: ext2 (stored), FAT16 (closest Linux vfat answer, below),
 * NFS (-EROFS: the mounts are read-only), every other fd type (accepted for
 * mode/times, chown only to the owner it already reports: uid/gid 0).
 * tmpfs (lane C2-sys) adds its case to vfs_setattr_file/vfs_setattr_path. */
#define VFS_SA_MODE      0x01 /* mode: 07777 bits */
#define VFS_SA_UID       0x02
#define VFS_SA_GID       0x04
#define VFS_SA_ATIME     0x08 /* atime = atime_sec/atime_nsec */
#define VFS_SA_MTIME     0x10 /* mtime = mtime_sec/mtime_nsec */
#define VFS_SA_ATIME_NOW 0x20 /* atime = the filesystem's clock */
#define VFS_SA_MTIME_NOW 0x40 /* mtime = the filesystem's clock */
struct vfs_setattr {
  uint32_t valid;
  uint32_t mode;
  uint32_t uid, gid;
  int64_t atime_sec, mtime_sec;
  uint32_t atime_nsec, mtime_nsec;
};

struct file;
/* Path form: `path` is canonicalised (binds applied); `follow` = 0 changes a
 * symlink itself (lchown, AT_SYMLINK_NOFOLLOW).  0 or -errno. */
int vfs_setattr_path(const char *path, int follow, const struct vfs_setattr *sa);
/* Open-file form (fchmod/fchown/futimens). 0 or -errno. */
int vfs_setattr_file(struct file *f, const struct vfs_setattr *sa);

/* Open `path` for the VFS layer:
 *   0  the path is not on NFS: the caller should use fat16_open()
 *   1  opened on NFS into f->nfs
 *  -1  the path is on NFS but the open failed */
int vfs_open_routed(const char *path, struct file *f);

/* OS-neutral filesystem change event notifications (optional consumer such as
 * linux_compat_inotify overrides the weak no-op stubs in vfs.c). */
#define VFS_EV_MODIFY      0x00000002u
#define VFS_EV_ATTRIB      0x00000004u
#define VFS_EV_CLOSE_WRITE 0x00000008u
#define VFS_EV_MOVED_FROM  0x00000040u
#define VFS_EV_MOVED_TO    0x00000080u
#define VFS_EV_CREATE      0x00000100u
#define VFS_EV_DELETE      0x00000200u
#define VFS_EV_DELETE_SELF 0x00000400u
#define VFS_EV_MOVE_SELF   0x00000800u

void vfs_notify_event(const char *abs_path, uint32_t events, int is_dir);
void vfs_notify_rename(const char *old_abs, const char *new_abs, int is_dir);

#endif /* VFS_H */
