/*
 * src/kernel/linux_compat_misc.c — the file-API half of the Linux ABI that has
 * no home in the fd/mem/proc lanes: seek, scatter/gather reads, positioned I/O,
 * and the path syscalls that are a straight translation onto the VFS.
 *
 * WHY THIS EXISTS (measured, not planned): upstream Doom on HobbyOS loaded
 * /DOOM1.WAD, printed the Shareware banner and then reported
 * "W_GetNumForName: PNAMES not found!" while the same binary walks the same file
 * on Linux.  A WAD-directory probe (src/user/linux_probe_wad.c) named the
 * reason in one boot:
 *
 *     [LCOMPAT] ENOSYS nr=8            <- lseek
 *     [LP] wad raw size=-1 SHORT
 *     [LP] wad raw seek FAILED got=-1 want=4175796 errno=38
 *     [LP] wad raw first3=<garbage>    <- the directory was read from offset 0
 *
 * i.e. W_AddFile's fseek()/ftell() did nothing, so the lump table came from the
 * top of the file.  `readv` (19) is missing for the same reason and musl's stdio
 * uses it for buffered reads.
 *
 * Every handler here is a translation onto an existing kernel primitive
 * (file_seek / file_read / file_write / vfs_*); none is a second implementation.
 */

#include "linux_compat.h"

#include <stdint.h>

/* Enabled on both x86_64 and AArch64 (absent x86-only syscalls have nr=-1 and
   are skipped by linux_compat_dispatch). */
#if defined(__x86_64__) || defined(__aarch64__)

#include "arch/trap.h"
#include "errno.h"
#include "ext2_vfs.h"
#include "fs.h"
#include "linux_compat_ns.h"
#include "linux_syscall.h"

#include "process.h"
#include "vfs.h"
#include "tmpfs.h" /* cp/sys */

/* mknod 133 / mknodat 259 on x86_64.  Named here (not in linux_syscall.h) for
 * the same reason the other per-lane numbers are: this table is shared with
 * aarch64, and a number without a caller there is noise. */
#ifndef LM_SYS_mknod
#define LM_SYS_mknod 133
#endif
#ifndef LM_SYS_mknodat
#define LM_SYS_mknodat 259
#endif

#ifdef LINUX_ABI_ARM64
#define LM_SYS_symlink (-1)
#define LM_SYS_symlinkat L_SYS_symlinkat
#define LM_SYS_linkat L_SYS_linkat
#define LM_SYS_renameat L_SYS_renameat
#define LM_SYS_renameat2 L_SYS_renameat2
#define LM_SYS_truncate L_SYS_truncate
#define LM_SYS_ftruncate L_SYS_ftruncate
#define LM_SYS_fstatfs L_SYS_fstatfs
#define LM_SYS_sync 81
#define LM_SYS_syncfs 267
#define LM_SYS_personality 92
#else
#define LM_SYS_symlink 88
#define LM_SYS_symlinkat 266
#define LM_SYS_linkat 265
#define LM_SYS_renameat 264
#define LM_SYS_renameat2 316
#define LM_SYS_truncate 76
#define LM_SYS_ftruncate 77
#define LM_SYS_fstatfs 138
#define LM_SYS_sync 162
#define LM_SYS_syncfs 306
#define LM_SYS_personality 135
#endif

/* vfs.h does not declare rmdir (the native handler declares it locally); keep
   the same shape here rather than growing a shared header for one call. */
extern int vfs_rmdir(const char *path);

/* Linux caps a single readv/writev at 1024 iovecs; the same bound the legacy
   writev shim uses, so the two cannot disagree. */
#define L_MISC_MAX_IOV 1024

static int l_misc_ret(struct trap_frame *tf, int64_t v) {
  tf->regs[0] = (uint64_t)v;
  return 1;
}

/* ---- seek ---------------------------------------------------------------- */

static int l_misc_lseek(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  int64_t off = l_argi(tf, 1);
  int whence = (int)l_argi(tf, 2);
  int err = 0;
  int64_t r = file_seek(p, fd, off, whence, &err);
  return l_misc_ret(tf, r < 0 ? -(int64_t)err : r);
}

/* ---- scatter/gather ------------------------------------------------------ */

/* readv(fd, const struct iovec *iov, int cnt).  Parking follows the legacy
   writev contract: a parked segment (file_read returns -2) rewinds the 2-byte
   `syscall` and reschedules so the read RESTARTS on wake; if bytes were already
   transferred this becomes a short read (POSIX allows it). */
static int l_misc_readv(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t iov = l_arg(tf, 1);
  int64_t cnt = l_argi(tf, 2);
  if (cnt < 0 || cnt > L_MISC_MAX_IOV) return l_misc_ret(tf, -EINVAL);
  if (cnt == 0) return l_misc_ret(tf, 0);
  if (!l_user_ok(p, iov, (uint64_t)cnt * 16, 0)) return l_misc_ret(tf, -EFAULT);

  int64_t total = 0;
  for (int64_t i = 0; i < cnt; i++) {
    uint64_t base = 0, len = 0;
    if (l_copy_from_user(p, &base, iov + (uint64_t)i * 16, 8) != 0 ||
        l_copy_from_user(p, &len, iov + (uint64_t)i * 16 + 8, 8) != 0)
      return l_misc_ret(tf, -EFAULT);
    if (len == 0) continue;
    /* One segment is one read; the kernel's file_read takes an int size. */
    while (len > 0) {
      int chunk = len > 0x10000000ULL ? 0x10000000 : (int)len;
      /* GB-308 + P1 (cp-sync): into the caller's range through
         file_read_user (fs.c), which materializes it writable first. */
      int r = file_read_user(p, fd, base, chunk, tf);
      if (r == -2) {
        if (total > 0) {
          process_cancel_park(p); /* C1-k4: short read, not a park */
          return l_misc_ret(tf, total);
        }
#ifdef __x86_64__
        if ((tf->cs & 3) == 3) tf->elr -= 2;
#else
        tf->elr -= 4;
#endif
        save_context(p, tf);
        schedule(tf, 0);
        return 1;
      }
      if (r == -1) r = -EBADF; /* H4-kglitch K9: fs.c's generic -1 (closed fd), as read(2) */
      if (r < 0) return l_misc_ret(tf, total > 0 ? total : r);
      total += r;
      base += (uint64_t)r;
      len -= (uint64_t)r;
      if (r == 0) break; /* EOF: stop here, a short read is legal */
      if (r < chunk) break;
    }
  }
  return l_misc_ret(tf, total);
}

/* pread64/pwrite64: positioned I/O with no cursor change.  The native layer has
   only a cursor, so save it, do the operation, restore it. */
static int l_misc_pread64(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t buf = l_arg(tf, 1);
  int64_t n = l_argi(tf, 2);
  int64_t off = l_argi(tf, 3);
  if (n < 0) return l_misc_ret(tf, -EINVAL);
  /* GB-308: atomic positioned read (see file_pread_user): materialize, hold
     one lock over seek+read+restore so concurrent readers of one fd cannot
     read each other's offset. */
  int r = file_pread_user(p, fd, buf, n, off, tf);
  if (r == -2) {
    /* Parked: the restart redoes the whole positioned read from `off`. */
#ifdef __x86_64__
    if ((tf->cs & 3) == 3) tf->elr -= 2;
#else
    tf->elr -= 4;
#endif
    save_context(p, tf);
    schedule(tf, 0);
    return 1;
  }
  if (r == -1) r = -EBADF; /* H4-kglitch K9: was answered as -EPERM */
  return l_misc_ret(tf, r);
}

static int l_misc_pwrite64(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t buf = l_arg(tf, 1);
  int64_t n = l_argi(tf, 2);
  int64_t off = l_argi(tf, 3);
  if (n < 0) return l_misc_ret(tf, -EINVAL);
  int r = file_pwrite_user(p, fd, buf, n, off, tf);
  if (r == -2) {
#ifdef __x86_64__
    if ((tf->cs & 3) == 3) tf->elr -= 2;
#else
    tf->elr -= 4;
#endif
    save_context(p, tf);
    schedule(tf, 0);
    return 1;
  }
  /* H4-kglitch K9: fs.c's generic -1 was answered as -EPERM (a closed fd);
     a memfd/tmpfs write's -1 really is EPERM (K8) */
  if (r == -1) r = -file_fail_errno(p, fd);
  return l_misc_ret(tf, r);
}

/* ---- path operations ----------------------------------------------------- */

/* Copy a guest path into a kernel buffer.  FAT16 paths here are 8.3 and the VFS
   takes a plain char*, so 256 bytes is generous; a longer path is ENAMETOOLONG
   rather than a truncated name that could unlink the wrong file. */
static int l_misc_path(struct process *p, uint64_t uptr, char *kbuf,
                       uint64_t cap) {
  return l_copy_cstr(p, kbuf, uptr, cap);
}

static int l_misc_resolve(struct process *p, const char *path, char *abs,
                          uint64_t cap) {
  if (linux_ns_has_chroot(p))
    return linux_ns_resolve_path(p, L_AT_FDCWD, path, abs, (int)cap);
  int n = 0;
  while (path[n]) {
    if ((uint64_t)n >= cap - 1) return -ENAMETOOLONG;
    abs[n] = path[n];
    n++;
  }
  abs[n] = '\0';
  return 0;
}

static int l_misc_resolve_at(struct process *p, int dirfd, uint64_t upath,
                             char *abs, uint64_t cap) {
  if (linux_ns_has_chroot(p)) {
    char raw[VFS_PATH_MAX];
    int r = l_copy_cstr(p, raw, upath, sizeof raw);
    if (r != 0) return r;
    if (raw[0] == '\0') return -ENOENT;
    return linux_ns_resolve_path(p, dirfd, raw, abs, (int)cap);
  }
  return l_resolve_at_path(p, dirfd, upath, abs, cap);
}

static int l_misc_unlink(struct process *p, struct trap_frame *tf) {
  char resolved[VFS_PATH_MAX];
  int r = l_misc_resolve_at(p, L_AT_FDCWD, l_arg(tf, 0), resolved, sizeof resolved);
  if (r != 0) return l_misc_ret(tf, r);
  int rc = vfs_unlink(resolved);
  return l_misc_ret(tf, rc < 0 ? (rc == -1 ? -ENOENT : rc) : 0);
}

static int l_misc_rename(struct process *p, struct trap_frame *tf) {
  char oldr[VFS_PATH_MAX], newr[VFS_PATH_MAX];
  int r = l_misc_resolve_at(p, L_AT_FDCWD, l_arg(tf, 0), oldr, sizeof oldr);
  if (r != 0) return l_misc_ret(tf, r);
  r = l_misc_resolve_at(p, L_AT_FDCWD, l_arg(tf, 1), newr, sizeof newr);
  if (r != 0) return l_misc_ret(tf, r);
  int rc = vfs_rename(oldr, newr);
  return l_misc_ret(tf, rc < 0 ? (rc == -1 ? -ENOENT : rc) : 0);
}

static int l_misc_renameat_common(struct process *p, struct trap_frame *tf,
                                  int flags) {
  if (flags & ~1) return l_misc_ret(tf, -EINVAL);
  char oldr[VFS_PATH_MAX], newr[VFS_PATH_MAX];
  int r = l_misc_resolve_at(p, (int)l_argi(tf, 0), l_arg(tf, 1),
                            oldr, sizeof oldr);
  if (r != 0) return l_misc_ret(tf, r);
  r = l_misc_resolve_at(p, (int)l_argi(tf, 2), l_arg(tf, 3),
                        newr, sizeof newr);
  if (r != 0) return l_misc_ret(tf, r);
  int rc = vfs_rename_flags(oldr, newr, flags);
  return l_misc_ret(tf, rc < 0 ? (rc == -1 ? -ENOENT : rc) : 0);
}

static int l_misc_renameat(struct process *p, struct trap_frame *tf) {
  return l_misc_renameat_common(p, tf, 0);
}

static int l_misc_renameat2(struct process *p, struct trap_frame *tf) {
  return l_misc_renameat_common(p, tf, (int)l_argi(tf, 4));
}

static int l_misc_rmdir(struct process *p, struct trap_frame *tf) {
  char resolved[VFS_PATH_MAX];
  int r = l_misc_resolve_at(p, L_AT_FDCWD, l_arg(tf, 0), resolved, sizeof resolved);
  if (r != 0) return l_misc_ret(tf, r);
  int rc = vfs_rmdir(resolved);
  return l_misc_ret(tf, rc);
}

/* cp/sys: store an absolute directory path as the group's cwd.  The cwd
   buffer is VFS_PATH_MAX bytes (process.h, cp/exec); a longer path is refused
   rather than truncated (a truncated cwd names a different directory). */
static int l_misc_set_cwd(struct process *p, const char *abs) {
  struct process *grp = process_group(p);
  if (!grp) return -EINVAL;
  int n = 0;
  while (abs[n]) n++;
  if (n >= (int)sizeof grp->cwd) return -ENAMETOOLONG;
  for (int i = 0; i <= n; i++) grp->cwd[i] = abs[i];
  linux_ns_sync_fs_cwd(p, grp->cwd);
  return 0;
}

/* mkdir(2)/mkdirat(2).  The native layer has vfs_mkdir (8.3 FAT16), so javac
 * writing a PACKAGE (-d /OUT, package pkg -> /OUT/PKG) works; before this the
 * callers that only ever wrote to a pre-existing directory still passed, which
 * is exactly how the gap survived until a multi-source compile hit it:
 *   /T2/Alpha.java:9: error: error while writing Alpha:
 *   could not create parent directories. */
static int l_misc_mkdir(struct process *p, struct trap_frame *tf) {
  char path[256], resolved[VFS_PATH_MAX];
  int r = l_misc_path(p, l_arg(tf, 0), path, sizeof path);
  if (r != 0) return l_misc_ret(tf, r);
  r = l_misc_resolve(p, path, resolved, sizeof resolved);
  if (r != 0) return l_misc_ret(tf, r);
  return l_misc_ret(tf, file_mkdir_errno(p, resolved));
}

static int l_misc_mkdirat(struct process *p, struct trap_frame *tf) {
  int dirfd = (int)l_argi(tf, 0);
  uint64_t upath = l_arg(tf, 1);
  char resolved[VFS_PATH_MAX];
  int r = l_misc_resolve_at(p, dirfd, upath, resolved, sizeof resolved);
  if (r != 0) return l_misc_ret(tf, r);
  return l_misc_ret(tf, file_mkdir_errno(p, resolved));
}

/* mknod(2)/mknodat(2) — what a program uses to create a FIFO (mkfifo is
 * mknod(S_IFIFO|mode, 0)) or a device node.
 *
 * Measured need (Steam, steamrt64, 2026-12): the client bootstrapper creates
 * ~/.steam/steam.pipe with mkfifo() as its single-instance channel, and glibc
 * routes that through __xmknod → mknodat.  With the number unhandled it got
 * ENOSYS and the client asserted `m_NamedPipe >= 0`.
 *
 * Semantics: this kernel has no named-pipe objects (pipe.c is anonymous pairs
 * only), so S_IFIFO creates a REGULAR empty file in its place — the node
 * exists, open/stat/read behave, and a second instance's "am I alone?"
 * handshake sees EOF instead of ENOENT.  That is deliberately a placeholder,
 * not a FIFO: two processes writing the node share a file, not a stream.
 * S_IFCHR/S_IFBLK/S_IFSOCK answer -EPERM (Linux refuses them to non-CAP_MKNOD
 * callers too, and HobbyOS has one identity: root, which is the caller that
 * never asks).  S_IFREG answers -EPERM, as Linux does for the same reason. */
static int l_misc_mknod_common(struct process *p, const char *resolved,
                               int mode) {
  int fmt = mode & 0170000;
  if (fmt == 0010000 /* S_IFIFO */) {
    /* Create the placeholder and close it again: O_CREAT|O_EXCL is exactly
     * mknod's "fail with EEXIST if the name is taken" contract. */
    int fd = file_open_mode(p, resolved, 0100 /* O_CREAT */ | 0200 /* O_EXCL */ |
                                                 01 /* O_WRONLY */,
                            mode & 0777);
    if (fd < 0) return fd;
    file_close(p, fd);
    return 0;
  }
  return -EPERM;
}

static int l_misc_mknod(struct process *p, struct trap_frame *tf) {
  char path[256], resolved[VFS_PATH_MAX];
  int r = l_misc_path(p, l_arg(tf, 0), path, sizeof path);
  if (r != 0) return l_misc_ret(tf, r);
  r = l_misc_resolve(p, path, resolved, sizeof resolved);
  if (r != 0) return l_misc_ret(tf, r);
  return l_misc_ret(tf, l_misc_mknod_common(p, resolved, (int)l_arg(tf, 1)));
}

static int l_misc_mknodat(struct process *p, struct trap_frame *tf) {
  int dirfd = (int)l_argi(tf, 0);
  char resolved[VFS_PATH_MAX];
  int r = l_misc_resolve_at(p, dirfd, l_arg(tf, 1), resolved, sizeof resolved);
  if (r != 0) return l_misc_ret(tf, r);
  return l_misc_ret(tf, l_misc_mknod_common(p, resolved, (int)l_arg(tf, 2)));
}

static int l_misc_chdir(struct process *p, struct trap_frame *tf) {
  /* cp/exec: full-length paths (the cwd now holds VFS_PATH_MAX). */
  char path[VFS_PATH_MAX];
  int r = l_misc_path(p, l_arg(tf, 0), path, sizeof path);
  if (r != 0) return l_misc_ret(tf, r);
  struct process *grp = process_group(p);
  char new_cwd[VFS_PATH_MAX];
  if (!grp) return l_misc_ret(tf, -EINVAL);
  if (path[0] == '\0') return l_misc_ret(tf, -ENOENT);
  char abs[VFS_PATH_MAX];
  if (linux_ns_has_chroot(p)) {
    r = linux_ns_resolve_path(p, L_AT_FDCWD, path, abs, sizeof abs);
    if (r != 0) return l_misc_ret(tf, r);
  } else {
    if (vfs_abs_path(path, abs, sizeof abs) != 0)
      return l_misc_ret(tf, -ENAMETOOLONG);
  }
  /* Virtual procfs directory (e.g. chroot("/proc/self/fdinfo/"); chdir("/");). */
  if (linux_compat_procfs_is_dir(p, abs)) {
    return l_misc_ret(tf, l_misc_set_cwd(p, abs));
  }
  /* cp/sys: the compat /tmp.  A symlink there that leaves /tmp continues
     with the redirected path through the VFS below. */
  if (tmpfs_owns(abs)) {
    int tr = tmpfs_chdir(abs);
    if (tr != TMPFS_EXTERNAL) {
      if (tr != 0) return l_misc_ret(tf, tr);
      return l_misc_ret(tf, l_misc_set_cwd(p, abs));
    }
    if (linux_ns_has_chroot(p)) {
      char reroot[VFS_PATH_MAX];
      r = linux_ns_chroot_symlink(p, "/", abs, reroot, sizeof reroot);
      if (r != 0) return l_misc_ret(tf, r);
      for (int i = 0; i < (int)sizeof abs; i++) {
        abs[i] = reroot[i];
        if (!reroot[i]) break;
      }
    }
  }
  if (vfs_chdir(abs, new_cwd, sizeof new_cwd) != 0) return l_misc_ret(tf, -ENOENT);
  return l_misc_ret(tf, l_misc_set_cwd(p, new_cwd));
}

/* getcwd(2): the kernel ABI is `long getcwd(char *buf, unsigned long size)` and
   Linux returns the LENGTH of the path INCLUDING the terminating NUL
   (fs/d_path.c: do_getcwd() ends `return len;`, not `return buf;`).  It happens
   to be >= 0 either way, so "the buffer pointer" looked like success — until
   glibc compared it against `size`, decided the path was longer than the
   buffer, and fell into its ERANGE/ENAMETOOLONG retry, which cannot succeed
   either: measured, `getcwd()` returned NULL with a perfectly good "/" in the
   buffer, and OpenJDK died at startup with
   "java.lang.Error: Properties init: Could not determine current working
   directory".  libjava's java_props_md.c is the only caller that matters here. */
static int l_misc_getcwd(struct process *p, struct trap_frame *tf) {
  uint64_t ubuf = l_arg(tf, 0);
  int64_t size = l_argi(tf, 1);
  struct process *grp = process_group(p);
  if (!grp) return l_misc_ret(tf, -EINVAL);
  char out[VFS_PATH_MAX];
  linux_ns_strip_chroot(p, grp->cwd, out, sizeof out);
  int len = 0;
  while (out[len]) len++;
  if (size < (int64_t)len + 1) return l_misc_ret(tf, -ERANGE);
  if (l_copy_to_user(p, ubuf, out, (uint64_t)len + 1) != 0)
    return l_misc_ret(tf, -EFAULT);
  return l_misc_ret(tf, (int64_t)len + 1);
}

/* fchdir(2) (cp/sys).  Wine's NtQueryDirectoryFile brackets every directory
   read with fchdir(dir) ... fchdir(cwd) and fails the whole query with
   errno_to_status() when the first fchdir fails
   (dlls/ntdll/unix/file.c:2914-2934); the server also fchdir()s between its
   server and config directories to place temp files
   (server/mapping.c:374-378).  The VFS keeps the cwd as a path, and every
   open description records the path it was opened under (file_path_of), so
   fchdir is "make that path the cwd" after checking it is a directory:
   EBADF for a closed fd, ENOTDIR for a non-directory (Linux). */
static int l_misc_fchdir(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  int d = file_fd_is_dir(p, fd);
  if (d < 0) return l_misc_ret(tf, -EBADF);
  if (d == 0) return l_misc_ret(tf, -ENOTDIR);
  char abs[VFS_PATH_MAX];
  int r = file_path_of(p, fd, abs, sizeof abs);
  if (r != 0) return l_misc_ret(tf, r == -EBADF ? -EBADF : -ENOENT);
  return l_misc_ret(tf, l_misc_set_cwd(p, abs));
}

/* No write-back cache to flush: the FAT writer goes straight to the block
   device, so fsync on a regular file is honestly a successful no-op.
   GB-032: on /dev/fb0 it is the present verb — the same arm trap.c's number
   translation has — because linux_compat_dispatch() owns fsync(74) for a
   Linux-ABI process, so that arm never ran and a mapped frame stayed on the
   RAM buffer (measured: a correct draw + exit 0 with a black scanout). */
static int l_misc_fsync(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  extern int file_fd_is_devfb(struct process *, int);
  extern void virtio_gpu_flush(void);
  if (file_fd_is_devfb(p, fd))
    virtio_gpu_flush();
  return l_misc_ret(tf, 0);
}

/* unlinkat(dirfd, path, flags) — supports AT_FDCWD and real directory fds,
   flags 0 or AT_REMOVEDIR (0x200). */
static int l_misc_unlinkat(struct process *p, struct trap_frame *tf) {
  int dirfd = (int)l_argi(tf, 0);
  uint64_t upath = l_arg(tf, 1);
  int flags = (int)l_argi(tf, 2);
  if (flags != 0 && flags != 0x200) return l_misc_ret(tf, -EINVAL);
  char resolved[VFS_PATH_MAX];
  int r = l_misc_resolve_at(p, dirfd, upath, resolved, sizeof resolved);
  if (r != 0) return l_misc_ret(tf, r);
  if (flags == 0x200) return l_misc_ret(tf, vfs_rmdir(resolved));
  int rc = vfs_unlink(resolved);
  return l_misc_ret(tf, rc < 0 ? (rc == -1 ? -ENOENT : rc) : 0);
}

static int l_misc_symlink_common(struct process *p, struct trap_frame *tf,
                                 uint64_t utarget, int dirfd, uint64_t ulink) {
  char target[VFS_PATH_MAX];
  if (!utarget) return l_misc_ret(tf, -EFAULT);
  int r = l_copy_cstr(p, target, utarget, sizeof target);
  if (r != 0) return l_misc_ret(tf, r);
  if (target[0] == '\0') return l_misc_ret(tf, -ENOENT);
  char abs[VFS_PATH_MAX];
  r = l_misc_resolve_at(p, dirfd, ulink, abs, sizeof abs);
  if (r != 0) return l_misc_ret(tf, r);
  return l_misc_ret(tf, vfs_symlink(target, abs));
}

static int l_misc_symlink(struct process *p, struct trap_frame *tf) {
  return l_misc_symlink_common(p, tf, l_arg(tf, 0), L_AT_FDCWD, l_arg(tf, 1));
}

static int l_misc_symlinkat(struct process *p, struct trap_frame *tf) {
  return l_misc_symlink_common(p, tf, l_arg(tf, 0), (int)l_argi(tf, 1),
                               l_arg(tf, 2));
}

static int l_misc_link_common(struct process *p, struct trap_frame *tf,
                              int ofd, uint64_t uold, int nfd, uint64_t unew) {
  char a[VFS_PATH_MAX], b[VFS_PATH_MAX];
  int r = l_misc_resolve_at(p, ofd, uold, a, sizeof a);
  if (r != 0) return l_misc_ret(tf, r);
  r = l_misc_resolve_at(p, nfd, unew, b, sizeof b);
  if (r != 0) return l_misc_ret(tf, r);
  return l_misc_ret(tf, vfs_link(a, b));
}

static int l_misc_link(struct process *p, struct trap_frame *tf) {
  return l_misc_link_common(p, tf, L_AT_FDCWD, l_arg(tf, 0),
                            L_AT_FDCWD, l_arg(tf, 1));
}

static int l_misc_linkat(struct process *p, struct trap_frame *tf) {
  return l_misc_link_common(p, tf, (int)l_argi(tf, 0), l_arg(tf, 1),
                            (int)l_argi(tf, 2), l_arg(tf, 3));
}

static int l_misc_truncate(struct process *p, struct trap_frame *tf) {
  char abs[VFS_PATH_MAX];
  int r = l_misc_resolve_at(p, L_AT_FDCWD, l_arg(tf, 0), abs, sizeof abs);
  if (r != 0) return l_misc_ret(tf, r);
  int64_t len = l_argi(tf, 1);
  if (len < 0) return l_misc_ret(tf, -EINVAL);
  return l_misc_ret(tf, vfs_truncate(abs, len));
}

static int l_misc_ftruncate(struct process *p, struct trap_frame *tf) {
  return l_misc_ret(tf, file_ftruncate(p, (int)l_argi(tf, 0), l_argi(tf, 1)));
}

static void l_misc_put64(uint8_t *b, int off, uint64_t v) {
  for (int i = 0; i < 8; i++) b[off + i] = (uint8_t)(v >> (i * 8));
}

static int l_misc_statfs_copy(struct process *p, uint64_t uout,
                              const struct vfs_statfs *sf) {
  if (!uout) return -EFAULT;
  uint8_t b[120];
  for (unsigned i = 0; i < sizeof b; i++) b[i] = 0;
  l_misc_put64(b, 0, sf->f_type);
  l_misc_put64(b, 8, sf->bsize ? sf->bsize : 4096);
  l_misc_put64(b, 16, sf->blocks);
  l_misc_put64(b, 24, sf->bfree);
  l_misc_put64(b, 32, sf->bavail);
  l_misc_put64(b, 40, sf->files);
  l_misc_put64(b, 48, sf->ffree);
  l_misc_put64(b, 56, sf->fsid);
  l_misc_put64(b, 64, sf->namelen ? sf->namelen : 255);
  l_misc_put64(b, 72, sf->bsize ? sf->bsize : 4096);
  l_misc_put64(b, 80, sf->flags);
  return l_copy_to_user(p, uout, b, sizeof b) == 0 ? 0 : -EFAULT;
}

static int l_misc_fstatfs(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t uout = l_arg(tf, 1);
  char abs[VFS_PATH_MAX];
  int r = file_path_of(p, fd, abs, sizeof abs);
  if (r == -EBADF) return l_misc_ret(tf, -EBADF);
  struct vfs_statfs sf;
  uint8_t *z = (uint8_t *)&sf;
  for (unsigned i = 0; i < sizeof sf; i++) z[i] = 0;
  if (r == 0 && abs[0] == '/' && vfs_statfs_path(abs, &sf) == 0)
    return l_misc_ret(tf, l_misc_statfs_copy(p, uout, &sf));
  sf.f_type = 0x01021994ULL; /* TMPFS_MAGIC fallback for nameless pipe/memfd/sock */
  sf.bsize = 4096;
  sf.namelen = 255;
  return l_misc_ret(tf, l_misc_statfs_copy(p, uout, &sf));
}

static int l_misc_sync(struct process *p, struct trap_frame *tf) {
  (void)p;
  (void)ext2v_sync();
  return l_misc_ret(tf, 0);
}

static int l_misc_syncfs(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  int k = file_fd_is_ext2(p, fd);
  if (k < 0) return l_misc_ret(tf, -EBADF);
  if (k) (void)ext2v_sync();
  return l_misc_ret(tf, 0);
}

/* ---- deliberate refusals ------------------------------------------------ */

/* membarrier(2) and rseq(2) are the two memory-model syscalls a modern glibc
 * probes for and a 2.31 pin does not require.  Both are answered -ENOSYS ON
 * PURPOSE, because that is the protocol each caller implements a fallback for:
 *
 *  - membarrier: glibc's malloc() uses MEMBARRIER_CMD_PRIVATE_EXPEDITED and
 *    falls back to its pre-membarrier algorithm when the kernel says ENOSYS.
 *    HobbyOS has no cross-CPU instruction/TLB sync primitive to translate it
 *    onto, and returning 0 without doing the work would silently weaken the
 *    allocator's write barrier.
 *  - rseq: glibc >= 2.35 registers a restartable sequence per thread and
 *    disables the optimisation on ENOSYS (2.31, the pinned runtime, never asks).
 *    There is no per-thread rseq state in this kernel.
 *
 * Both are table rows rather than "falls through to the default" so the
 * behaviour is explicit and the numbers are named in the golden. */
static int l_misc_membarrier(struct process *p, struct trap_frame *tf) {
  (void)p;
  return l_misc_ret(tf, -ENOSYS);
}

static int l_misc_rseq(struct process *p, struct trap_frame *tf) {
  (void)p;
  (void)tf;
  return l_misc_ret(tf, -ENOSYS);
}

/* personality(135 x86_64 / 92 arm64): pulseaudio queries PER_LINUX(0) via
 * personality(0xFFFFFFFF). Report PER_LINUX(0). */
static int l_misc_personality(struct process *p, struct trap_frame *tf) {
  (void)p;
  uint32_t persona = (uint32_t)l_arg(tf, 0);
  if (persona == 0xFFFFFFFFu || persona == 0u ||
      (persona & 0xFFu) == 0u /* PER_LINUX */)
    return l_misc_ret(tf, 0);
  return l_misc_ret(tf, -EINVAL);
}

const struct l_sysent l_tab_misc[] = {
  {L_SYS_lseek, l_misc_lseek, "lseek"},
  {L_SYS_readv, l_misc_readv, "readv"},
  {L_SYS_pread64, l_misc_pread64, "pread64"},
  {L_SYS_pwrite64, l_misc_pwrite64, "pwrite64"},
  {L_SYS_unlink, l_misc_unlink, "unlink"},
  {L_SYS_unlinkat, l_misc_unlinkat, "unlinkat"},
  {L_SYS_rename, l_misc_rename, "rename"},
  {LM_SYS_renameat, l_misc_renameat, "renameat"},
  {LM_SYS_renameat2, l_misc_renameat2, "renameat2"},
  {LM_SYS_symlink, l_misc_symlink, "symlink"},
  {LM_SYS_symlinkat, l_misc_symlinkat, "symlinkat"},
  {L_SYS_link, l_misc_link, "link"},
  {LM_SYS_linkat, l_misc_linkat, "linkat"},
  {LM_SYS_truncate, l_misc_truncate, "truncate"},
  {LM_SYS_ftruncate, l_misc_ftruncate, "ftruncate"},
  {LM_SYS_fstatfs, l_misc_fstatfs, "fstatfs"},
  {LM_SYS_sync, l_misc_sync, "sync"},
  {LM_SYS_syncfs, l_misc_syncfs, "syncfs"},
  {L_SYS_mkdir, l_misc_mkdir, "mkdir"},
  {L_SYS_mkdirat, l_misc_mkdirat, "mkdirat"},
  /* Steam's mkfifo() for ~/.steam/steam.pipe arrives here (glibc __xmknod). */
  {LM_SYS_mknod, l_misc_mknod, "mknod"},
  {LM_SYS_mknodat, l_misc_mknodat, "mknodat"},
  {L_SYS_rmdir, l_misc_rmdir, "rmdir"},
  {L_SYS_chdir, l_misc_chdir, "chdir"},
  {L_SYS_getcwd, l_misc_getcwd, "getcwd"},
  {L_SYS_fsync, l_misc_fsync, "fsync"},
  {L_SYS_membarrier, l_misc_membarrier, "membarrier"},
  {L_SYS_rseq, l_misc_rseq, "rseq"},
  {LM_SYS_personality, l_misc_personality, "personality"},
#ifdef LINUX_ABI_ARM64
  {L_SYS_fchdir, l_misc_fchdir, "fchdir"},
#else
  {81 /* fchdir */, l_misc_fchdir, "fchdir"},
#endif
  L_SYSENT_END
};

#endif /* __x86_64__ || __aarch64__ */
