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
#include "fs.h"
#include "linux_compat_ns.h"
#include "linux_syscall.h"
#include "process.h"
#include "vfs.h"
#include "tmpfs.h" /* cp/sys */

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

static int l_misc_unlink(struct process *p, struct trap_frame *tf) {
  char path[256], resolved[VFS_PATH_MAX];
  int r = l_misc_path(p, l_arg(tf, 0), path, sizeof path);
  if (r != 0) return l_misc_ret(tf, r);
  r = l_misc_resolve(p, path, resolved, sizeof resolved);
  if (r != 0) return l_misc_ret(tf, r);
  int rc = vfs_unlink(resolved);
  return l_misc_ret(tf, rc < 0 ? -ENOENT : 0);
}

static int l_misc_rename(struct process *p, struct trap_frame *tf) {
  char oldp[256], newp[256], oldr[VFS_PATH_MAX], newr[VFS_PATH_MAX];
  int r = l_misc_path(p, l_arg(tf, 0), oldp, sizeof oldp);
  if (r != 0) return l_misc_ret(tf, r);
  r = l_misc_path(p, l_arg(tf, 1), newp, sizeof newp);
  if (r != 0) return l_misc_ret(tf, r);
  r = l_misc_resolve(p, oldp, oldr, sizeof oldr);
  if (r != 0) return l_misc_ret(tf, r);
  r = l_misc_resolve(p, newp, newr, sizeof newr);
  if (r != 0) return l_misc_ret(tf, r);
  int rc = vfs_rename(oldr, newr);
  return l_misc_ret(tf, rc < 0 ? -ENOENT : 0);
}

static int l_misc_rmdir(struct process *p, struct trap_frame *tf) {
  char path[256], resolved[VFS_PATH_MAX];
  int r = l_misc_path(p, l_arg(tf, 0), path, sizeof path);
  if (r != 0) return l_misc_ret(tf, r);
  r = l_misc_resolve(p, path, resolved, sizeof resolved);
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
  char path[256], resolved[VFS_PATH_MAX];
  int r = l_misc_path(p, upath, path, sizeof path);
  if (r != 0) return l_misc_ret(tf, r);
  /* Relative paths are resolved against the cwd by l_misc_path; a path that
   * is relative to some other directory fd is refused rather than silently
   * created in the wrong place. */
  if (path[0] != '/' && dirfd != -100 /* AT_FDCWD */) return l_misc_ret(tf, -EINVAL);
  r = l_misc_resolve(p, path, resolved, sizeof resolved);
  if (r != 0) return l_misc_ret(tf, r);
  return l_misc_ret(tf, file_mkdir_errno(p, resolved));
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

/* unlinkat(dirfd, path, flags) — AT_FDCWD only, flags 0 or AT_REMOVEDIR
   (0x200); anything else is -EINVAL rather than a silent rmdir. */
static int l_misc_unlinkat(struct process *p, struct trap_frame *tf) {
  int dirfd = (int)l_argi(tf, 0);
  uint64_t upath = l_arg(tf, 1);
  int flags = (int)l_argi(tf, 2);
  if (dirfd != -100 /* AT_FDCWD */) return l_misc_ret(tf, -EBADF);
  if (flags != 0 && flags != 0x200) return l_misc_ret(tf, -EINVAL);
  char path[256], resolved[VFS_PATH_MAX];
  int r = l_misc_path(p, upath, path, sizeof path);
  if (r != 0) return l_misc_ret(tf, r);
  r = l_misc_resolve(p, path, resolved, sizeof resolved);
  if (r != 0) return l_misc_ret(tf, r);
  if (flags == 0x200) {
    int rc = vfs_rmdir(resolved);
    return l_misc_ret(tf, rc);
  }
  int rc = vfs_unlink(resolved);
  return l_misc_ret(tf, rc < 0 ? -ENOENT : 0);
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

const struct l_sysent l_tab_misc[] = { {L_SYS_lseek, l_misc_lseek, "lseek"}, {L_SYS_readv, l_misc_readv, "readv"}, {L_SYS_pread64, l_misc_pread64, "pread64"}, {L_SYS_pwrite64, l_misc_pwrite64, "pwrite64"}, {L_SYS_unlink, l_misc_unlink, "unlink"}, {L_SYS_unlinkat, l_misc_unlinkat, "unlinkat"}, {L_SYS_rename, l_misc_rename, "rename"}, {L_SYS_mkdir, l_misc_mkdir, "mkdir"}, {L_SYS_mkdirat, l_misc_mkdirat, "mkdirat"}, {L_SYS_rmdir, l_misc_rmdir, "rmdir"}, {L_SYS_chdir, l_misc_chdir, "chdir"}, {L_SYS_getcwd, l_misc_getcwd, "getcwd"}, {L_SYS_fsync, l_misc_fsync, "fsync"}, {L_SYS_membarrier, l_misc_membarrier, "membarrier"}, {L_SYS_rseq, l_misc_rseq, "rseq"},
#ifdef LINUX_ABI_ARM64
  {L_SYS_fchdir, l_misc_fchdir, "fchdir"},
#else
  {81 /* fchdir */, l_misc_fchdir, "fchdir"},
#endif
  L_SYSENT_END
};

#endif /* __x86_64__ || __aarch64__ */
