#ifndef EXT2_VFS_H
#define EXT2_VFS_H

/*
 * ext2_vfs.h - the kernel side of the ext2 data disk (docs/cp-ext2.md).
 *
 * One ext2 filesystem, on the optional data disk (blk_data_*: NVMe namespace
 * 2 on x86_64), mounted at EXT2V_MNT when the disk is present and its
 * superblock is acceptable.  With no data disk nothing is mounted and every
 * function below reports "not mine" (ext2v_owns() == 0), so the VFS behaves
 * exactly as before.
 *
 * Every entry point takes the single ext2 lock (a ylock: it is held across
 * device I/O) and flushes the cache before returning from a mutating call,
 * so the on-disk image is consistent at every syscall boundary (fsync is
 * then a formality that still flushes).
 *
 * Path arguments are CANONICAL ABSOLUTE paths (vfs_abs_path output) in a
 * caller buffer of VFS_PATH_MAX bytes.  Return values: 0 (success, incl.
 * "opened") / a count, -errno (Linux numbering), or EXT2_EXTERNAL: a symlink inside the
 * ext2 tree led OUTSIDE it, the buffer now holds the redirected canonical
 * path, and the caller continues with its non-ext2 (FAT16/NFS) handling.
 */

#include <stdint.h>
#include "ext2.h"

#define EXT2V_MNT "/EXT"
#define EXT2V_MAX_MOUNTS 8

struct file;
struct k_stat;
struct vfs_setattr;
struct vfs_mount;
struct vfs_fs_ops;

extern const struct vfs_fs_ops ext2_vfs_ops;

/* Multi-instance ext2 mount API (Requirement 3). */
struct vfs_mount *ext2v_mount_dev(const char *mountpoint, const char *source,
                                  const struct ext2_dev *dev, int force_ro,
                                  uint32_t cache_cap, int start_flusher);
struct vfs_mount *ext2v_ext_mount(void);
struct vfs_mount *ext2v_init_root(uint64_t part_lba, uint64_t part_nsecs);
struct vfs_mount *ext2v_init_root_ro(uint64_t part_lba, uint64_t part_nsecs);
struct vfs_mount *ext2v_root_mount(void);
int ext2v_boot_fsck_root(uint64_t part_lba, uint64_t part_nsecs);
int ext2v_part_sb_info(uint64_t part_lba, uint64_t part_nsecs,
                       int *is_ext4_out, uint16_t *s_errors_out);
int ext2v_root_info(int *is_ext4, int *is_ro, uint16_t *sb_magic);
void ext2v_shutdown_all(void);

void ext2v_init(void);
int ext2v_mounted(void);
int ext2v_readonly(void);
/* 1 when `abs` is EXT2V_MNT or below it AND the filesystem is mounted. */
int ext2v_owns(const char *abs);

/* ---- open files (struct file: FILE_TYPE_EXT2 / FILE_TYPE_EXT2DIR) ---- */
int ext2v_open(char *abs, int flags, int mode, struct file *f);
void ext2v_close(struct file *f);
int ext2v_read(struct file *f, void *buf, int size);
int ext2v_write(struct file *f, const void *buf, int size);
/* cp/ext2w: positioned I/O (the cursor is untouched).  These and read/write
 * touch user memory with NO lock held (ext2_lock, f->lock, pos_lock): a
 * fault that parks or kills the thread there must not leave a lock behind. */
int ext2v_pread(struct file *f, void *buf, int size, int64_t off);
int ext2v_pwrite(struct file *f, const void *buf, int size, int64_t off);
int64_t ext2v_size(struct file *f);
int ext2v_ftruncate(struct file *f, int64_t len);
int ext2v_fsync(struct file *f);
int ext2v_fstat(struct file *f, struct k_stat *st);
int ext2v_getdents64(struct file *f, void *ubuf, int bufsize);

/* ---- path operations --------------------------------------------------- */
int ext2v_stat(char *abs, int follow, struct k_stat *st);
int ext2v_mkdir(char *abs, int mode);
int ext2v_rmdir(char *abs);
int ext2v_unlink(char *abs);
/* rename/link: both paths must be on ext2 (else -EXDEV).
 * flags: 1 = RENAME_NOREPLACE. */
int ext2v_rename(char *from, char *to, int flags);
int ext2v_link(char *from, char *to);
int ext2v_symlink(const char *target, char *linkpath);
int ext2v_readlink(char *abs, char *buf, int cap);
int ext2v_truncate(char *abs, int64_t len);
/* chdir target check: 0 when a directory (abs rewritten to its resolved
 * physical path), -ENOTDIR/-ENOENT, or EXT2_EXTERNAL. */
int ext2v_chdir(char *abs);
/* native SYS_READ_DIR: the index-th entry ("." and ".." skipped). */
int ext2v_read_dir(char *abs, int index, char *name, int ncap, uint8_t *attr,
                   uint32_t *size);
int ext2v_statfs(struct ext2_statfs *out);

/* ---- cp/ext2b ------------------------------------------------------------ */
/* setattr (vfs.h contract).  Path form may return EXT2_EXTERNAL (abs
 * rewritten), like every path operation here. */
int ext2v_setattr(char *abs, int follow, const struct vfs_setattr *sa);
int ext2v_fsetattr(struct file *f, const struct vfs_setattr *sa);
/* access(2)/faccessat(2) for uid 0: F_OK = exists; X_OK needs an x bit on a
 * non-directory; W_OK on a read-only volume is -EROFS.  0 / -errno /
 * EXT2_EXTERNAL. */
int ext2v_access(char *abs, int mode, int follow);

/* exec: read a whole regular file into a fresh contiguous frame range
 * (`pages` frames, caller frees each).  Needs an x bit (execve, uid 0).
 * 0, -errno (-ENOEXEC: empty or larger than `max`), or EXT2_EXTERNAL (abs
 * rewritten to the target off the volume). */
int ext2v_read_image(char *abs, uint8_t **buf_out, uint32_t *size_out,
                     uint32_t *pages_out, uint32_t max);

/* Demand-paged exec: resolve `abs` on any mounted ext2 filesystem (checking
 * S_IFREG and execute bits, following symlinks) and return a ref-counted
 * page-cache vm_object covering the file without copying it into RAM.
 * Returns 0 on success, EXT2_EXTERNAL (abs rewritten) if a symlink leaves
 * the mount, -ENOSYS if not on an ext2 mount / pcache unready, or -errno. */
struct vm_object;
int ext2v_open_exec_obj(char *abs, int cap, struct vm_object **obj_out,
                        uint64_t *size_out);

/* Internal to the ext2 kernel glue (ext2_obj.c, the VM object): the single
 * ext2 lock and the mounted filesystem.  ext2v_unlock(1) flushes first. */
void ext2v_lock(void);
void ext2v_unlock(int flush);
struct ext2_fs *ext2v_fs(void);
int ext2v_sync(void);

/* Swap backing support: flush dirty data/metadata, verify regular non-sparse
 * file on a writable disk-backed ext2 mount, pin inode via ext2_iget(), and
 * emit each 4 KiB page's absolute 512-byte disk LBA via `on_page`.
 * Release the pin on swapoff with ext2v_unpin_file(). */
int ext2v_pin_file_extents(struct vfs_mount *mnt, const char *rel_path,
                           int (*on_page)(void *cb_ctx, uint32_t page_idx,
                                          uint64_t abs_lba),
                           void *cb_ctx, uint32_t *num_pages_out,
                           int *dev_id_out, uint32_t *pinned_ino_out);
void ext2v_unpin_file(struct vfs_mount *mnt, uint32_t ino);

#endif /* EXT2_VFS_H */
