#ifndef FS_H
#define FS_H

#include <stdint.h>
#include "fat16.h"
#include "lock.h"
#include "process.h"
#include "nfs.h"
#include "ipc_proto.h"
#include "vfs.h"

struct socket_pcb;
struct usock;

/**
 * Types of files supported by the VFS layer.
 */
typedef enum {
  FILE_TYPE_EMPTY,    /**< Unallocated file slot */
  FILE_TYPE_FAT16,    /**< Regular file on FAT16 filesystem */
  FILE_TYPE_PIPE,     /**< Anonymous pipe for IPC */
  FILE_TYPE_SOCKET,   /**< Network socket */
  FILE_TYPE_NFS,      /**< Regular file on a mounted NFS export (read-only) */
  FILE_TYPE_UNIXSOCK, /**< P4: AF_UNIX socketpair end (struct usock) */
  FILE_TYPE_MEMFD,    /**< P2.4 (S4): memory file backed by a vm_object */
  FILE_TYPE_DEVNULL,  /**< GB-017: /dev/null — write-sink, EOF-on-read */
  FILE_TYPE_DEVURANDO,/**< GB-017: /dev/urandom — entropy file (F1.4 pool) */
  FILE_TYPE_DEVINPUT, /**< GB-171: /dev/input/event0 — evdev key records */
  FILE_TYPE_DEVFB,    /**< GB-167 / GB-025 M3: /dev/fb0 — framebuffer info
                           ioctls, write-sink.  read/write refuse it; mmap maps
                           the scanout smem at USER_FB_BASE_V2 (the same mapping
                           SYS_MAP_FB installs) and the compat ioctl route
                           answers FBIOGET_VSCREENINFO/FSCREENINFO + FBIOBLANK
                           (docs/linux-abi.md §9).  One enumerator: upstream
                           GB-167 and this branch's M3 both added the node. */
  /* SEC-6: freshly allocated slot whose real type the caller has not set
     yet.  Distinct from FILE_TYPE_EMPTY (= free): an abandoned UNINIT slot
     must never be mistaken for a usable FAT16 file with garbage fields.
     Appended last so existing values do not shift. */
  FILE_TYPE_UNINIT,
  /* GB-020: an OPEN DIRECTORY fd (getdents64 reads it).  Distinct from
     FILE_TYPE_FAT16 so readers/writers refuse it (a dir has no data read
     path) and so O_TRUNC can never reach fat16_truncate on it.  Appended
     after UNINIT: never shifts the values above. */
  FILE_TYPE_FAT16DIR,
  /* GB-020: virtual /proc/<pid>/fd directory.  getdents64 lists the
     process's open fds; read/write refuse it.  Distinct from FAT16DIR
     because there is no on-disk dir entry.  Appended last so the values
     above never shift. */
  FILE_TYPE_PROCFD,
  /* M6 launch plumbing: the virtual /proc/self/maps text stream.  read()
     renders this process's real vm_region list; fstat reports a 0444
     regular file of size 0, which is what Linux reports (the content has
     no stored length).  Appended last so existing values never shift. */
  FILE_TYPE_PROCMAPS,
  /* M2 stdio: /dev/console -- a character device for stdin/stdout/stderr.
     read() is EOF (0); write() goes through console_write_user() (the same
     serial sink file_write's fd-1/2 fallback uses); fstat reports
     S_IFCHR|0644; mmap is refused.  Every compat spawn gets this node
     installed on any of fds 0/1/2 that its parent left unassigned: Mono's
     System.Console ctor wraps each stdio fd in a FileStream, and FileStream
     fstat()s the handle -- a bare fd number with no file object behind it
     throws ArgumentException ("handle"/"Invalid") before the first managed
     statement.  Appended last: no values shift. */
  FILE_TYPE_CONSOLE,
  /* L49: a timerfd (src/kernel/linux_compat_timers.c).  Readable when it has
     unread expirations; read(2) drains them as one u64. */
  FILE_TYPE_TIMERFD,
  /* L49: an epoll instance (src/kernel/linux_compat_timers.c). */
  FILE_TYPE_EPOLL,
  /* L54: a DIRECTORY on a mounted NFS export.  Mono's
     DirectoryInfo.GetDirectories() over /NFS used to reach fat16_open_dir()
     and fail with ENOENT, so Verse.ModLister's type initializer threw
     DirectoryNotFoundException and the main menu never appeared.  An NFSDIR
     fd has no data path; getdents64 walks nfs_list_dir() and stat reports a
     directory.  Appended last: no values shift. */
  FILE_TYPE_NFSDIR,
  /* M1 (docs/gpu-abi.md): /dev/gpu -- the virtio-gpu 3D userspace ABI.
     read/write refuse it; the compat ioctl(16) route answers the GPU_IOC_*
     requests through gpu_abi.c.  mmap is refused in M1 (no blob resources).
     Appended last: no values shift. */
  FILE_TYPE_DEVGPU,
  /* cp/ext2 (docs/cp-ext2.md): a regular file / a directory on the ext2 data
     disk mounted at /EXT (src/kernel/ext2_vfs.c).  The file keeps the inode
     number and a 64-bit cursor; the inode is referenced (ext2_iget) for the
     life of the description, so an unlinked-while-open file survives until
     its last close.  Appended last: no values shift. */
  FILE_TYPE_EXT2,
  FILE_TYPE_EXT2DIR,
  /* cp/sys (docs/cp-sys.md): a regular file / a directory on the compat
     /tmp tmpfs (src/kernel/tmpfs.c).  The description references its node
     (unlinked-while-open survives to the last close); a regular file's data
     is a vm_object shared with every MAP_SHARED mapping of it.  Appended
     last: no values shift. */
  FILE_TYPE_TMPFS,
  FILE_TYPE_TMPFSDIR,
  /* cp/sys: an eventfd counter (linux_compat_fd.c owns the slot table). */
  FILE_TYPE_EVENTFD,
  /* C1-k6: a signalfd (linux_compat_fd.c reads it: the reader's pending
     signals in the fd's mask, dequeued as signalfd_siginfo records). */
  FILE_TYPE_SIGNALFD,
  /* C2-ntsync: /dev/ntsync or one of its objects (sem / mutex / event);
     linux_compat_ntsync.c owns the object (f->ntsync.obj). */
  FILE_TYPE_NTSYNC,
  /* C4-audio (docs/cp-audio.md): an ALSA node, /dev/snd/controlC0 or
     /dev/snd/pcmC0D0p (linux_snd.c); exists only with a virtio-sound device.
     read/write refuse it, ioctl goes to linux_snd_ioctl(), mmap is refused. */
  FILE_TYPE_DEVSND,
  /* AD102 DRM /dev/dri/renderD128, /dev/dri/card0, sync_file, PRIME fds
     plus virtual /dev/dri directory (nv_drm.c / nv_sync.c). */
  FILE_TYPE_DRM,
  FILE_TYPE_DRIDIR,
  /* Virtual /proc/cpuinfo and /sys/devices/system/{cpu,node} topology text
     streams (reuses f->path + f->maps_cursor).  Appended last: no shifts. */
  FILE_TYPE_PROCINFO,
  /* /dev/hbrdp remote desktop device (previously #defined in fs.c as
     FILE_TYPE_PROCINFO + 1; kept in the enum so subsequent types never alias). */
  FILE_TYPE_HBRDP,
  /* Gate C2: inotify(7) instance fd (linux_compat_inotify.c owns slot state).
     Appended last: no shifts. */
  FILE_TYPE_INOTIFY,
  /* Gate C1/C2: pidfd(2) handle to a process (pid + slot allocation seq).
     Appended last: no shifts. */
  FILE_TYPE_PIDFD,
  /* Gate C1/C2: /dev/zero (reads zeroes, swallows writes) & /proc/<pid>/task dir. */
  FILE_TYPE_DEVZERO,
  FILE_TYPE_PROCTASK,
  /* Raw block device nodes (/dev/disk0 .. /dev/disk15). */
  FILE_TYPE_BLKDEV,
  /* Linux PTY endpoints (/dev/ptmx master, /dev/pts/<N> slave) & /dev/pts dir. */
  FILE_TYPE_PTY,
  FILE_TYPE_PTSDIR,
  /* Linux-ABI named pipe (S_IFIFO) open description. */
  FILE_TYPE_FIFO,
  /* virtio-serial port (/dev/virtio-ports/<name>), vport.port_id names it. */
  FILE_TYPE_VPORT
} file_type_t;

struct vm_object;

/**
 * Represents an open file instance in the global file table.
 * Contains type-specific data and synchronization primitives.
 */
struct file {
  file_type_t type;   /**< Type of the file */
  int ref_count;      /**< Number of processes currently using this file */
  ylock_t lock;       /**< Per-slot lock.  ylock_t, NOT a spinlock: the
                       *   critical sections under it do device I/O (close's
                       *   fat16 write-back, truncate, read/write), and it was
                       *   measured holding interrupts off for 435 ms in one
                       *   window -- the worst in the kernel.  Process context
                       *   only; no IRQ handler touches a file slot. */
  /* GB-019: the O_* flags this file was opened with (access mode + status bits).
     Linux F_GETFL (and compat ioctl F_GETFL) must return these on ANY fd, not
     just sockets; without it a regular file //dev/null answers -ENOTSOCK instead
     of its flags.  Set at open, read by file_fcntl F_GETFL, written by F_SETFL. */
  uint32_t open_flags;
  /* M6 launch plumbing: the absolute path this fd was opened from, as the
     VFS resolved it.  /proc/self/fd/N must answer exactly that string on
     readlink, and opening /proc/self/fd/N re-opens the same file by path
     (fresh open file description, offset 0 — NOT dup semantics).  Empty
     when the open had no name (a memfd without one, an internal slot). */
  char path[VFS_PATH_MAX];
  /* Mount-namespace anchor (mnt_id, rel within mount) recorded at open so
     readlink(/proc/self/fd/N) and openat(dirfd, ...) stay anchored across
     pivot_root and overlapping bind sources (e.g. srt-bwrap /oldroot vs
     /run/host).  linux_mnt_id == 0 means untagged (fall back to path). */
  uint32_t linux_mnt_id;
  char linux_mnt_rel[VFS_PATH_MAX];
  /* /proc/self/maps streaming cursor: (region_index << 8) | byte offset
     inside that region's rendered line.  A line is < 192 bytes by
     construction, so 8 bits are enough. */
  uint32_t maps_cursor;
  struct vfs_mount *vfs_mnt;       /**< VFS mount serving this fd (NULL for virtual/IPC fds) */
  union {
    struct {
      struct fat16_dir_entry entry; /**< FAT16 directory entry copy */
      uint32_t dir_sector;         /**< Sector on disk containing the entry */
      uint32_t dir_offset;         /**< Offset within the sector */
      uint32_t cursor;             /**< Current read/write position */
      int dirty;                   /**< Entry changed since open; close must sync */
      /* SEC-5: exact bytes this slot held at open / after our last write-back.
         fat16_sync_entry() only rewrites the slot while it still matches this
         snapshot — a rename/recreate by anyone else diverges it and blocks a
         stale clobber of cluster/size fields we never touched. */
      struct fat16_dir_entry disk_seen;
    } fat16;
    struct {
      struct pipe *ptr;            /**< Pointer to the pipe structure */
      int end;                     /**< 0 for read end, 1 for write end */
    } pipe;
    struct {
      struct socket_pcb *pcb;      /**< Pointer to the protocol control block */
    } socket;
    struct {
      struct usock *ptr;           /**< P4: AF_UNIX pair object */
      int end;                     /**< 0|1: which half this fd is */
    } usock;
    struct {
      struct nfs_fh fh;            /**< NFSv3 file handle */
      uint64_t size;               /**< Size from the open attributes */
      uint64_t cursor;             /**< Current read position (cp/nfs2: 64-bit,
                                        files > 4 GiB; a directory's getdents
                                        resume index) */
      uint64_t ra_next;            /**< L76: end of the previous read */
      int ra_seq;                  /**< L76: consecutive sequential reads */
      int is_dir;                  /**< Opened entry is a directory */
      int mount_idx;               /**< Index of the mount serving it */
    } nfs;
    struct {
      struct vm_object *obj;       /**< P2.4 (S4): memfd backing object;
                                        holds one object ref per fd instance */
      int mfd_flags;               /**< MFD_* passed at create (recorded) */
      uint64_t cursor;             /**< cp/sys: read/write/lseek offset */
    } memfd;
    struct {
      int node;                    /**< cp/sys: tmpfs node index */
      uint64_t ino;                /**< its inode number (reuse guard) */
      uint64_t cursor;             /**< offset / getdents position */
    } tmpfs;
    struct {
      int slot;                    /**< cp/sys: eventfd counter slot */
    } eventfd;
    struct {
      uint32_t ino;                /**< cp/ext2: inode number */
      uint64_t cursor;             /**< file offset / getdents byte position */
    } ext2;
    struct {
      int slot;                    /**< L49: index into linux_compat_timers'
                                        timer table */
    } timerfd;
    struct {
      int slot;                    /**< L49: index into linux_compat_timers'
                                        epoll table */
    } epollfd;
    struct {
      int minor;                   /**< C4-audio: ALSA minor (linux_snd.h) */
    } snd;
    struct {
      uint64_t mask;               /**< C1-k6: signals this signalfd reads
                                        (bit sig-1; never SIGKILL/SIGSTOP) */
    } sigfd;
    struct {
      void *obj;                   /**< C2-ntsync: struct ns_obj (device or
                                        object); one reference per slot */
    } ntsync;
    struct {
      int kind;                    /**< NV_DRM_FD_* sub-kind */
      void *priv;                  /**< client / sync / prime state */
    } drm;
    struct {
      uint32_t cursor;             /**< /dev/dri directory getdents cursor */
    } dridir;
    struct {
      int slot;                    /**< Gate C2: linux_compat_inotify slot */
    } inotify;
    struct {
      int pid;                     /**< Gate C1/C2: target thread-group leader pid */
      uint32_t seq;                /**< process_slot_seq() snapshot at open */
    } pidfd;
    struct {
      int target_pid;              /**< Gate C1/C2: /proc/<pid>/task group leader */
      int cursor;                  /**< getdents64 resume position */
    } proctask;
    struct {
      int target_pid;              /**< target group leader pid for /proc/<pid>/fd|fdinfo */
      uint32_t cursor;             /**< getdents64 resume position */
    } procfd;
    struct {
      int dev_id;                  /**< blkdev registry id (0..15) */
      uint64_t cursor;             /**< current byte offset */
    } blkdev;
    struct {
      int slot;                    /**< Linux PTY pair index (0..31) */
      int is_master;               /**< 1 = /dev/ptmx master, 0 = /dev/pts/N slave */
    } pty;
    struct {
      uint32_t cursor;             /**< /dev/pts directory getdents64 cursor */
    } ptsdir;
    struct {
      int slot;                    /**< Linux named-pipe (FIFO) slot index */
      uint32_t acc;                /**< 0=RDONLY, 1=WRONLY, 2=RDWR, 3=O_PATH */
      uint32_t seen_w;             /**< Writer-open counter snapshot for POLLHUP */
    } fifo;
    struct {
      int port_id;                 /**< virtio-serial host port id */
    } vport;
  };
  int gidx;                        /**< C1-k5: this slot's global index (the
                                        table is chunked, fs.c gfile) */
  ylock_t pos_lock;                /**< C1-k5: the positioned-I/O lock (was
                                        fs.c's static f1_pos_locks[]) */
};

/* L55: 512, not 128.  MAX_OPEN_FDS is now 256 per process, and this table is
 * the one every local fd indexes: leaving it at 128 would have made the wider
 * per-process table unusable (a single process could still only reach 128
 * distinct open files, and the desktop/launcher/socket slots share the rest).
 * One slot is ~400 B, so the extra 384 slots cost ~150 KiB of BSS.
 * C1-k5: 16384 on x86_64 (Wine: ~3 pipes = 6 files per thread, in two
 * processes).  Only GFT_STATIC slots are static; the rest are frame-pool
 * chunks allocated on demand (fs.c gfile, docs/cp-k5.md §1).  ARM stays at
 * 512, all static. */
/* Both x86_64 and ARM64 support 16384 global open files (GFT_STATIC=512 stay
 * static; chunks beyond 512 come from the frame pool on demand). */
#define MAX_GLOBAL_FILES 16384
#define GFT_STATIC 512

void fs_init(void);
/* Park sentinel returned by file_open_mode / file_reopen_fd for blocking
 * operations (must be < -4095 so it never aliases -ENOENT == -2). */
#define FS_OPEN_PARKED (-100003)
struct trap_frame;
int file_open(struct process *p, const char *filename, int flags);
/* cp/ext2: open(2) with its mode argument (stored only by the ext2 volume;
 * file_open() passes 0666, the umask 022 then applies). */
int file_open_mode(struct process *p, const char *filename, int flags,
                   int mode);
/* M5 exec-from-NFS: read a whole program image into a contiguous frame range
 * via the same VFS route open() uses.  1 = NFS (buf/size/pages filled, caller
 * frees the frames), 0 = FAT16 path (use the legacy cluster loader), <0 = a
 * real failure. */
int fs_read_image(const char *path, uint8_t **buf_out, uint32_t *size_out,
                  uint32_t *pages_out);
/* cp/ext2b: read an ELF interpreter that lives on /EXT (1 read / 0 not an
 * ext2 path / <0 error); see fs.c. */
int fs_read_ext2_file(const char *path, uint8_t **buf_out, uint32_t *size_out,
                      uint32_t *pages_out, uint32_t max);
int file_close(struct process *p, int fd);
int file_dup(struct process *p, int fd);
int file_reopen_fd(struct process *p, int fd, int kflags, int cloexec);
int file_dup2(struct process *p, int oldfd, int newfd);
/* C1-k5: F_DUPFD -- lowest free fd >= minfd below RLIMIT_NOFILE. */
int file_dup_min(struct process *p, int fd, int minfd);
int file_gfd_is_pipe(int gfd);
int file_read(struct process *p, int fd, void *buf, int size, struct trap_frame *tf);
/* GB-308: read into a USER virtual range.  cp-sync: materializes the range
 * writable (vm_range_ok, P1) and then reads into it directly, so an unbacked
 * destination page cannot fault in kernel mode (main's bounce buffer split
 * 64 KiB NFS reads; see fs.c). */
int file_read_user(struct process *cur, int fd, uint64_t ubuf, int64_t size,
                   struct trap_frame *tf);
/* GB-308: positioned I/O that is atomic and cursor-neutral (the native layer
 * has only a cursor, so this serialises seek+read/write+restore). */
int file_pread_user(struct process *p, int fd, uint64_t ubuf, int64_t n,
                    int64_t off, struct trap_frame *tf);
int file_pwrite_user(struct process *p, int fd, uint64_t ubuf, int64_t n,
                     int64_t off, struct trap_frame *tf);
int file_write(struct process *p, int fd, const void *buf, int size, struct trap_frame *tf);
/* H4-kglitch K8/K9: the Linux errno for fs.c's generic -1 on this fd
   (EPERM for a memfd/tmpfs write, whose only -1 is a seal; else EBADF). */
int file_fail_errno(struct process *p, int fd);

/* GB-308: open flags of an fd (-EBADF if absent), for the mmap access check. */
int file_open_flags(struct process *p, int fd, uint32_t *out);
/* WK-1 M3: length-bounded console write from user space, shared by
 * SYS_WRITE_CONSOLE (0001) and the fd-1/2 console fallback in file_write
 * (0002).  Emits exactly `size` bytes and returns size; -EFAULT on an
 * out-of-range user pointer (full range check, not just the first byte). */
int console_write_user(struct process *p, const void *buf, int size);
int file_pipe(struct process *p, int fds[2]);
int file_fd_is_pipe_or_fifo(struct process *cur, int fd);
int fs_fd_stat(struct process *owner, int fd, struct k_stat *st, int *errp);
int fs_fd_info(struct process *owner, int fd, uint32_t *open_flags_out,
               uint64_t *ino_out);
int fs_fd_link_target(struct process *owner, int fd, char *out, int cap);
int file_available(struct process *p, int fd);
/* P2.4 (S4, design section 4.3): memfd objects.  file_memfd_create
 * installs a FILE_TYPE_MEMFD fd (fd or -errno); file_memfd_obj resolves
 * an fd to its backing object (NULL when not a memfd); file_ftruncate
 * (below) sets a memfd's object size (SHRINK/GROW seals enforced). */
int file_memfd_create(struct process *p, const char *name, int flags);
struct vm_object *file_memfd_obj(struct process *p, int fd);
int file_memfd_seals(struct process *p, int fd, int cmd, int arg);
/* cp/sys: an eventfd fd over linux_compat_fd.c's counter slots. */
int file_eventfd_create(struct process *p, unsigned int initval, int flags);
/* C1-k6: signalfd.  create: a new fd (flags SFD_CLOEXEC|SFD_NONBLOCK) or
   -errno; set_mask: replace an existing signalfd's mask (-EINVAL when fd is
   not one, -EBADF when closed). */
int file_signalfd_create(struct process *p, uint64_t mask, int flags);
int file_signalfd_set_mask(struct process *p, int fd, uint64_t mask);
/* Gate C2: inotify(7) fd over linux_compat_inotify.c's instance table. */
int file_inotify_create(struct process *p, int flags);
int file_inotify_slot(struct process *p, int fd);
/* cp/sys: 1 when `fd` is an open directory (any filesystem), 0 when it is
 * some other open fd, -EBADF when it is not open.  fchdir(2) uses it. */
int file_fd_is_dir(struct process *p, int fd);
int file_connect(struct process *p, uint32_t ip, uint16_t port, int protocol);
int file_mkdir(struct process *p, const char *path);
/* mkdir with POSIX errnos (0 / -EEXIST / -ENOENT); see file_mkdir_errno. */
int file_mkdir_errno(struct process *p, const char *path);

// Helpers for process management
/**
 * Increments the reference count of a global file.
 */
void fs_reopen(int global_fd);
/**
 * Duplicates a file descriptor (not currently used in the main logic).
 */
int fs_duplicate_fd(int global_fd);

/**
 * Reads a directory entry by index from the FAT16 root directory.
 *
 * Parameters:
 *   index    - The 0-based index of the file in the directory.
 *   out_name - Buffer to store the resulting filename (at least 12 bytes).
 *
 * Returns:
 *   0 on success, -1 if no more entries exist.
 */
void fs_close_global(int g_fd);

/* --- Phase 3: lseek/stat support ------------------------------------- */

/* ABI mirror of the sysroot's struct stat (LP64: sys/types.h typedefs a
 * dev_t/ino_t/off_t as long and mode_t/uid_t/gid_t as unsigned int).
 * Member-for-member identical layout; the kernel fills one of these
 * directly into user memory (validated at the trap layer).  st_ino is
 * synthesized per backend: FAT16 directory-entry location, NFS file-handle
 * fold, 0 for pipes/sockets. */
struct k_stat {
  unsigned long st_dev;
  unsigned long st_ino;
  unsigned int  st_mode;
  long          st_nlink;
  unsigned int  st_uid;
  unsigned int  st_gid;
  unsigned long st_rdev;
  long          st_size;
  long          st_blksize;
  long          st_blocks;
  long          st_atime, st_mtime, st_ctime;
};

#define K_S_IFMT  0170000
#define K_S_IFDIR 0040000
#define K_S_IFREG 0100000
#define K_S_IFLNK 0120000
#define K_S_IFIFO 0010000
#define K_S_IFSOCK 0140000
#ifndef K_DEV_SOCK
#define K_DEV_SOCK 0x00000404u
#endif
#define K_S_IFCHR 0020000
#define K_S_IFBLK 0060000

/* --- Phase F1 (browser.md A.1a — frozen): socket/select syscall support -- */

/* select() mask width is frozen at FD_SETSIZE 256 (the A.1a amendment):
 * eight 32-bit words per set, same layout as the userland fd_set. */
#define K_FD_SETSIZE 256
#define K_FD_SET_WORDS (K_FD_SETSIZE / 32)

struct fd_set_k {
  uint32_t bits[K_FD_SET_WORDS];
};

/* Values mirroring the userland ABI (libc.h): AF_INET, SOCK_STREAM/DGRAM,
 * IPPROTO_TCP/UDP, SOL_SOCKET, SO_ERROR/TYPE/REUSEADDR, fcntl cmds/flags. */
#define K_AF_INET      2
#define K_SOCK_STREAM  1
#define K_SOCK_DGRAM   2
#define K_IPPROTO_TCP  6
#define K_IPPROTO_UDP  17
/* IPPROTO_TCP option numbers (Linux values).  This stack has no Nagle
 * batching (a write becomes segments immediately) and no keepalive timer, so
 * these are accepted as no-ops.  They cannot be refused: java.net's
 * NioSocketImpl sets TCP_NODELAY on every TCP socket and maps ENOPROTOOPT to
 * "SocketException: Protocol not available", which made the whole Java
 * networking path unusable (tools/jdk/tests/TcpProbe,
 * obj/jdk/nettest-tcp.log). */
#define K_TCP_NODELAY      1
#define K_TCP_MAXSEG       2
#define K_TCP_KEEPIDLE     4
#define K_TCP_KEEPINTVL    5
#define K_TCP_KEEPCNT      6
#define K_TCP_USER_TIMEOUT 18
#define K_SOL_SOCKET   1
#define K_SO_REUSEADDR 2
#define K_SO_TYPE      3
#define K_SO_ERROR     4
#define K_F_GETFD      1
#define K_F_SETFD      2
#define K_F_GETFL      3
#define K_F_SETFL      4
#define K_FD_CLOEXEC   1
#define K_O_NONBLOCK   0x800
/* GB-019: O_APPEND — Linux value (02000 = 0x400), distinct from the userlibc's
 * 8.  F_GETFL returns it; F_SETFL(O_APPEND) sets it on the stored word. */
#define K_O_APPEND    0x400
#define K_O_DIRECT    0x4000
/* P2.4 (S4, design section 4.3): memfd sealing commands + seal bits
 * (Linux numbers; SHRINK/GROW enforced at ftruncate, WRITE advisory). */
#define K_F_ADD_SEALS  1033
#define K_F_GET_SEALS  1034
#define K_F_SEAL_SEAL  0x0001
#define K_F_SEAL_SHRINK 0x0002
#define K_F_SEAL_GROW  0x0004
#define K_F_SEAL_WRITE 0x0008
/* memfd_create(2) flags (recorded; MFD_CLOEXEC also arms fd_cloexec). */
#define K_MFD_CLOEXEC      0x0001
#define K_MFD_ALLOW_SEALING 0x0002

/* P6.1 (browser.md section 6): advisory record locks (SQLite).  The
 * commands ride the EXISTING SYS_FCNTL number (68) -- no new syscall
 * rows -- and the numbers match the sysroot's fcntl.h (Linux numbering).
 * The argument is a user pointer to the LP64 struct flock (32 bytes,
 * 8-byte natural alignment), which the kernel parses byte-wise; the
 * commands/lock types mirror <fcntl.h>. */
#define K_F_GETLK      5
#define K_F_SETLK      6
#define K_F_SETLKW     7
#define K_F_RDLCK      0
#define K_F_WRLCK      1
#define K_F_UNLCK      2

/* Size of the user-ABI LP64 struct flock the lock commands marshal in the
 * fcntl argument (2 + 2 + 8 + 8 + 4 bytes + 4 pad). */
#define K_FLOCK_SIZE   32

/* P4 (docs/browser/p4-ipc-design.md sections 2-6): AF_UNIX + fd flags. */
#define K_AF_UNIX       1
#define K_SOCK_RAW      3
#define K_SOCK_SEQPACKET 5
#define K_SOCK_CLOEXEC  0x80000
#define K_SO_DOMAIN     39
/* IceWM M1 (icewm.md section 4.1): named AF_UNIX (Linux values). */
#define K_SOCK_NONBLOCK 0x800
#define K_SO_SNDBUF        7
#define K_SO_RCVBUF        8
#define K_SO_KEEPALIVE     9
#define K_SO_PRIORITY      12
#define K_SO_PASSCRED      16
#define K_SO_PEERCRED      17
#define K_SO_ATTACH_FILTER 26
#define K_SO_DETACH_FILTER 27
#define K_SO_ACCEPTCONN    30
#define K_SO_SNDBUFFORCE   32
#define K_SO_RCVBUFFORCE   33
#define K_IPPROTO_IP       0
#define K_IP_RECVERR       11
#define K_UCRED_SIZE       12 /* struct ucred { pid_t; uid_t; gid_t; } */

/* SYS_SOCKET: create a socket and install it in the process fd table.
 * Returns the user fd (>= 0) or -errno (EAFNOSUPPORT, EPROTONOSUPPORT,
 * EMFILE, ENFILE). */
int file_socket(struct process *p, int domain, int type, int protocol);

/* SYS_CONNECT_FD on an existing socket fd (ip/port in network byte order).
 * Returns 0 (connected — or handshake started for UDP), -EINPROGRESS when a
 * non-blocking TCP handshake is under way, or -errno (EBADF, ENOTSOCK,
 * ECONNREFUSED, ETIMEDOUT, ...). */
int file_socket_connect(struct process *p, int fd, uint32_t ip_be,
                        uint16_t port_be);

/* SYS_FCNTL: F_GETFL / F_SETFL over a socket fd (O_NONBLOCK stored on the
 * PCB); any other command, or a non-socket fd, is -EINVAL.  P6.1 adds the
 * record-lock commands (K_F_GETLK/K_F_SETLK/K_F_SETLKW) over regular FAT16
 * files; `arg` carries either an int flag word or a user pointer to the
 * LP64 struct flock, so it is passed with its full 64-bit width. */
int file_fcntl(struct process *p, int fd, int cmd, uint64_t arg);

/* P6.1: release every record lock owned by process `pid` on the file
 * identified by `file_id` (dir-entry identity).  Callers hold proc_lock
 * or are single-threaded (close/exit paths). */
void file_locks_release(int pid, uint64_t file_id);

/* P6.1: drop every record lock owned by `pid` (process teardown sweep). */
void file_locks_release_pid(int pid);

/* P6.1: SYS_FTRUNCATE (row 33) -- resize an open regular file.  Extends
 * with zero fill, shrinks by freeing whole trailing clusters.  Returns 0
 * or -errno (EBADF/ESPIPE/EINVAL/ENOSPC). */
int file_ftruncate(struct process *p, int fd, int64_t length);
int file_fsync(struct process *p, int fd);

/* SYS_SELECT engine (F1.2).  Returns the number of ready descriptors with
 * the masks rewritten to hold only the ready fds; 0 on timeout; -2 when the
 * caller must restart the syscall after the process was parked (the caller
 * rewinds its ELR and schedules, like pipe_read's -2); -errno on error
 * (EBADF for an fd outside the table, EINVAL for nfds out of range).
 *
 * Wake-up strategy: no busy-spin.  A select with nothing ready parks the
 * process through the scheduler exactly like sys_sleep (PROC_STATE_BLOCKED
 * + wake_ms) for a short 10ms slice and the syscall restarts on wake; the
 * deadline is remembered per pid so the caller's timeout is exact.  Each
 * restart also polls the sockets, which is what drives non-blocking connect
 * SYN retransmission while a program waits in select(). */
int file_select(struct process *p, int nfds, struct fd_set_k *rd,
                struct fd_set_k *wr, struct fd_set_k *ex, int timeout_ms);
/* C1-k5: the same engine over sets of nwords 32-bit words (<= MAX_OPEN_FDS
 * bits); the compat select/pselect6 path. */
/* C1-k6: the engines in microseconds (-1 = forever); the ms forms wrap them. */
int file_select_words_us(struct process *p, int nfds, uint32_t *rd, uint32_t *wr,
                         uint32_t *ex, int nwords, int64_t timeout_us);
int file_poll_us(struct process *p, struct k_pollfd *fds, int nfds,
                 int64_t timeout_us);
int file_select_words(struct process *p, int nfds, uint32_t *rd, uint32_t *wr,
                      uint32_t *ex, int nwords, int timeout_ms);

/* P1: drop a pid's remembered select deadline (group teardown / thread
 * death: a parked select must not resurrect a dead thread's slice). */
void file_select_forget(int pid);

/* Socket PCB behind an fd, or NULL when the fd is not an open socket.
 * Kernel-internal (slice barriers/tests): the returned pointer must not
 * outlive the fd. */
struct socket_pcb *file_socket_pcb(struct process *p, int fd);

/* SYS_GETSOCKOPT / SYS_SETSOCKOPT (SOL_SOCKET only).  SO_ERROR and SO_TYPE
 * are real; SO_REUSEADDR is accepted as a no-op.  Unknown option or level:
 * -ENOPROTOOPT. */
int file_socket_getopt(struct process *p, int fd, int level, int optname,
                       void *val, int *len);
int file_socket_setopt(struct process *p, int fd, int level, int optname,
                       const void *val, int len);

/* Reposition the read cursor of an open file (FAT16/NFS).  Pipes report
 * ESPIPE via *errp.  Returns the new absolute position, or -1 on error. */
int64_t file_seek(struct process *p, int fd, int64_t offset, int whence,
                  int *errp);
/* Fill *st for an open fd or a path.  Return 0 on success, -1 with *errp
 * set (EBADF/ENOENT/EINVAL). */
int file_stat_fd(struct process *p, int fd, struct k_stat *st, int *errp);
int file_fd_is_devfb(struct process *p, int fd);   /* GB-167: /dev/fb0 node? */
int file_is_blkdev(struct process *p, int fd);
int file_blkdev_ioctl(struct process *p, int fd, unsigned long req, uint64_t arg);
int file_fd_is_ext2(struct process *p, int fd);    /* cp/ext2: 1/0, -1 = bad fd */
/* cp/ext2b: fchmod/fchown/futimens (vfs.h setattr contract); 0 / -errno. */
struct vfs_setattr;
int file_setattr_fd(struct process *p, int fd, const struct vfs_setattr *sa);
/* cp/ext2b: lock key, open-description owner (slot + 1) and O_* flags of an
 * fd, for the compat fcntl/flock rows (vfs_lock.h).  0 / -EBADF. */
struct vfs_lock_key;
int file_lock_target(struct process *p, int fd, struct vfs_lock_key *key,
                     int *desc, uint32_t *open_flags);
int file_stat_path(struct process *p, const char *path, struct k_stat *st,
                   int *errp);
int file_stat_path_ex(struct process *p, const char *path, int follow_links,
                      struct k_stat *st, int *errp);
/* M6 launch plumbing: the absolute path an open fd was opened from, for
 * readlink("/proc/self/fd/N") and for re-opening through that link.
 * Returns 0, or -EBADF (no such fd) / -ENOENT (fd has no name). */
int file_path_of(struct process *p, int fd, char *out, int cap);
int file_set_mnt_anchor(struct process *p, int fd, uint32_t mnt_id,
                        const char *rel);
int file_get_mnt_anchor(struct process *p, int fd, uint32_t *mnt_id_out,
                        char *rel_out, int rel_cap);

/* GB-020: getdents64 over an open directory fd.  (p, fd, ubuf, bufsize) ->
 * bytes written (0 at end) | negative errno (-EBADF/-ENOTDIR/-EINVAL). */
int file_getdents64(struct process *p, int fd, void *ubuf, int bufsize);

/* --- P4 (docs/browser/p4-ipc-design.md; freeze consented 2026-09-30) ----- */

/* SYS_SOCKETPAIR (77): AF_UNIX pair.  Returns 0 with ufds[0]/ufds[1] filled
 * (user pointers already range-checked by the trap layer) or -errno
 * (EAFNOSUPPORT/EPROTONOSUPPORT/EINVAL/EMFILE/EFAULT). */
int file_socketpair(struct process *p, int domain, int type, int proto,
                    int *ufds);

/* SYS_SENDMSG (78) / SYS_RECVMSG (79): `umsg` points at a user msghdr whose
 * storage the trap layer has range-checked for sizeof(struct k_msghdr);
 * the iovec array and control block are validated and copied to kernel
 * scratch here.  Returns bytes / -errno (-EOPNOTSUPP for INET sockets,
 * -ENOTSOCK for pipes/files, -ENOTCONN for an unconnected unix endpoint). */
int file_sendmsg(struct process *p, int fd, uint64_t umsg, int flags);
int file_recvmsg(struct process *p, int fd, uint64_t umsg, int flags);
/* IA-32 syscall bridge for AF_UNIX SCM_RIGHTS / SCM_CREDENTIALS.  The
 * iov array is already copied from the 32-bit process; ctrl is the raw
 * i386 control block (12-byte cmsghdr layout). */
int file_is_unix_socket(struct process *p, int fd);
int file_sendmsg32_unix(struct process *p, int fd, const struct k_iovec *iov,
                        int iovlen, const uint8_t *ctrl, uint32_t ctrllen,
                        int flags);
int file_recvmsg32_unix(struct process *p, int fd, const struct k_iovec *iov,
                        int iovlen, uint8_t *out_ctrl, uint32_t *out_ctrllen,
                        uint32_t ctrl_cap, int32_t *out_flags, int flags);
int file_unix_recv_peek(struct process *p, int fd, uint64_t ubuf, int len,
                        int nonblock);
#ifdef KERNEL_MODE_UNIT_TEST
struct usock *file_test_unix_get(struct process *p, int fd, int *end_out);
#endif

/* SYS_POLL (76) engine: probes every entry, rewrites revents, parks
 * (returns -2) through the shared select deadline table.  `fds` is user
 * memory (range-checked, aligned) accessed directly.  Returns the number of
 * entries with nonzero revents, 0 on timeout, -errno (EINVAL/EFAULT). */
int file_poll(struct process *p, struct k_pollfd *fds, int nfds,
              int timeout_ms);
int file_poll_fd(struct process *p, int fd, short events);
int file_poll_fd_ex(struct process *p, int fd, short events,
                    uint32_t *rx_gen, uint32_t *tx_gen);

/* --- IceWM M1 (icewm.md section 4.1): named AF_UNIX stream sockets ------
 * Kernel-buffer forms (unit tests drive these directly): `sa` is a struct
 * sockaddr (sockaddr_un for unix fds, sockaddr_in for INET connect) of
 * `salen` bytes in kernel memory; outputs are K_UNIX_SUN_LEN-byte kernel
 * buffers with the Linux address length in *salen_out.  Return 0 / an fd /
 * -errno; -2 means "parked, restart the syscall" (blocking accept/connect).
 * INET fds: connect routes to file_socket_connect; bind/listen/accept/
 * getsockname/getpeername/shutdown answer -EOPNOTSUPP (unchanged INET). */
int file_bind(struct process *p, int fd, const uint8_t *sa, int salen);
void file_usock_set_path_mode(struct process *p, int fd, uint32_t mode);
int file_listen(struct process *p, int fd, int backlog);
int file_accept(struct process *p, int fd, int flags, uint8_t *sa_out,
                int *salen_out);
int file_connect_sa(struct process *p, int fd, const uint8_t *sa, int salen);
int file_sockname(struct process *p, int fd, int peer, uint8_t *sa_out,
                  int *salen_out);
int file_shutdown(struct process *p, int fd, int how);

/* User-pointer forms for the trap layer (SYS_BIND..SYS_GETPEERNAME):
 * every user range is validated here before any state changes; `ulenp`
 * is a user socklen_t* (value-result). */
int file_bind_user(struct process *p, int fd, uint64_t usa, int salen);
int file_connect_user(struct process *p, int fd, uint64_t usa, int salen);
int file_accept_user(struct process *p, int fd, uint64_t usa, uint64_t ulenp,
                     int flags);
int file_sockname_user(struct process *p, int fd, int peer, uint64_t usa,
                       uint64_t ulenp);

/* 1 when the global slot holds an IPC endpoint end (pipe or unix socket
 * end): the spawn2 default-stderr exclusion class. */
int file_gfd_is_ipc_endpoint(int gfd);

/* SCM_RIGHTS fd machine (§4.2): take a message-owned reference to an open
 * global fd (validate + ref++ + per-fd type reopen under that file's lock);
 * install a message-owned reference into the receiver group's table as the
 * lowest free user fd (no ref bump: the reference transfers). */
int fs_msg_ref_gfd(int gfd);
int fs_msg_install_gfd(struct process *p, int gfd);

/* Gate C1/C2: pidfd + generic fd type + kernel-buffer I/O for sendfile/copy_file_range. */
int file_pidfd_create(struct process *cur, int target_pid, int flags);
int file_pidfd_pid(struct process *p, int fd, uint32_t *seq_out);
int file_pidfd_live(void);
int file_fd_type(struct process *p, int fd);
int file_read_kbuf(struct process *p, int fd, void *kbuf, int len,
                   int64_t *off, struct trap_frame *tf);
int file_write_kbuf(struct process *p, int fd, const void *kbuf, int len,
                    int64_t *off, struct trap_frame *tf);

#endif // FS_H
