#ifndef LIBC_H
#define LIBC_H

/* Phase 1 sysroot umbrella: legacy apps include only libc.h, so pull in the
 * standard sysroot headers here. Under HOST_TEST these resolve to glibc's
 * (no -Isrc/libc/include on the host path); on the bare-metal targets they
 * resolve to src/libc/include/. The declarations do not collide with the
 * hand-rolled per-app helpers in existing programs. */
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>

#include <stddef.h>
#include <stdint.h>

#include "../include/sysstat.h"
#include "malloc.h"
/* errno.h (in-tree, src/include) is the errno source on the bare-metal
 * targets. Under HOST_TEST the compiler resolves "errno.h" to glibc's, whose
 * `errno` is a macro, so let the host keep glibc's (values are identical —
 * the in-tree header uses Linux numbering). */
#ifndef HOST_TEST
#include "errno.h"
#endif

/* C++ translation units see C linkage for everything below (the HOST_TEST
 * ho_* declarations included): every function in this header is a C-ABI
 * syscall wrapper.  The device-only blocks further down (sockets/select,
 * resolv.h, time.h) are the same kind of surface, so the block stays open
 * to the end of the file. */
#ifdef __cplusplus
extern "C" {
#endif

#ifdef HOST_TEST
#define open ho_open
#define read ho_read
#define write ho_write
#define close ho_close
  /* mkdir: glibc's <sys/stat.h> (reachable whenever a host TU includes it)
   * declares (const char *, mode_t); the mock in compat.c is the 1-arg
   * HobbyOS shape, so the two conflict in a shared TU in C and C++ alike.
   * The macro renames both the declaration below and every call site, and
   * stops the mock from interposing the real mkdir symbol at static link. */
#define mkdir ho_mkdir
#define exit ho_exit
#define kill ho_kill
#define fork ho_fork
#define pipe ho_pipe
#define net_connect ho_connect
#define sleep ho_sleep
  /* Host-side mocks live in src/host/compat.c; these declarations make the
   * renamed symbols callable from legacy apps compiled under HOST_TEST. */
  int ho_open(const char *filename, int flags, ...);
  int ho_close(int fd);
  ssize_t ho_read(int fd, void *buf, size_t size);
  ssize_t ho_write(int fd, const void *buf, size_t size);
  void ho_exit(int status);
  int ho_kill(int pid, int sig);
  int ho_fork(void);
  int ho_pipe(int fds[2]);
  int ho_connect(uint32_t ip, uint16_t port, int protocol);
  void ho_sleep(int ms);
#endif

  void print(const char *str);
  void print_console(const char *str);
  void print_hex(long val);
  void print_dec(long val);
  void exit(int status);
  /* GB-094: flush buffered (incomplete) stdout to the console now.  Newline-less
   * prompts (sh's "$ ") call this before blocking on read so the prompt is
   * visible even though nothing has a newline yet.  Device builds line-buffer
   * fd 1; host builds are already immediate (no-op). */
  void hb_stdout_flush(void);
  int fork(void);

  int kill(int pid, int sig);
  void yield(void);
  /* Legacy F0 one-shot "socket + connect" (ip/port host order, protocol
   * 6/17) -> fd.  Renamed from connect() by IceWM M1 (icewm.md 4.1) so the
   * POSIX connect(fd, sockaddr*, socklen_t) in <sys/socket.h> owns the
   * name; same SYS_CONNECT syscall, same behaviour. */
  int net_connect(uint32_t ip, uint16_t port, int protocol);
  int dup(int fd);
  int dup2(int oldfd, int newfd);
  int spawn(const char *filename, const char *args);
  /* P6.3: spawn2() takes a literal path (no PATH search; the kernel
   * resolves relative names against the cwd) and has no envp parameter:
   * children inherit the group's environment blob, which execve(envp)
   * writes.  execv() forwards the caller's `environ`, so setenv()+execv()
   * propagates a changed environment.  execvpe()/execvp() add the PATH
   * search at the libc layer. */
  int spawn2(const char *filename, int stdin_fd, int stdout_fd, int stderr_fd, const char *args);
  /* P5 S5 (D4, row 86): spawn_ex() -- literal path, explicit argv/envp
   * (envp == NULL = empty environment) and an fd map: the child starts
   * with a copy of the parent's fd table, the n {src, dst} pairs apply
   * like dup2 in the child, then remaining FD_CLOEXEC fds are closed.
   * Returns the child pid, or -1 with errno set. */
  int spawn_ex(const char *path, char *const argv[], char *const envp[],
               const int fdmap[][2], int n);
  int pipe(int fds[2]);
  int get_args(char *buf, int size);

  /* Phase 3 (posix.md): process identity + waitpid/exec. Implemented in
   * src/user/libc.c (device only — the host has real glibc ones). */
  int getpid(void);
  int getppid(void);
  int waitpid(int pid, int *status, int options);
  int wait(int *status);
  int execv(const char *path, char *const argv[]);
  int execve(const char *path, char *const argv[], char *const envp[]);
  /* P6.3: PATH search for bare names (rules in src/libc/src/stdlib.c);
   * execvp() forwards the caller's environment, execvpe() the given one. */
  int execvp(const char *file, char *const argv[]);
  int execvpe(const char *file, char *const argv[], char *const envp[]);

  /* Native extension: copy the process's binary name into buf (for crt0
   * argv[0]). Returns 0 on success, -1 on failure (no errno set).
   * P6.3: the name is exactly the string passed to spawn2()/the
   * exec-family (path included when the caller gave one) -- this OS's
   * executable-path primitive (there is no /proc/self/exe), so e.g. the
   * WebKit port derives currentExecutablePath() from it. */
  int get_progname(char *buf, int size);

  /* Native extension: read the process's positional parameters (argv),
   * stored by the kernel at spawn/exec time (SYS_GETARGV). idx == -1
   * returns the argument count; idx >= 0 copies that argument (NUL-
   * terminated) into buf (size bytes) and returns its length, or -1 when
   * out of range. Unlike the flat args string, elements keep their own
   * length, so quoted words with spaces round-trip via fork+execv. */
  int get_argv(int idx, char *buf, int size);

  void gui_add_menu(int idx, const char* name, const char* items);

  void *map_fb(void);
  void flush_fb(void);

  /* GB-025: /dev/fb0 Linux fb ioctl surface.  FBIOGET_VSCREENINFO (0x4600)
   * / FBIOGET_FSCREENINFO (0x4602) copy a Linux-layout fb struct out to
   * arg (src/include/linux_fb.h shapes); FBIOBLANK (0x4611) takes a blank
   * level value.  All values are the Linux x86_64 ABI (linux-abi.md §9). */
  struct fb_var { uint32_t xres, yres, xres_virtual, yres_virtual; };
  int fb_ioctl(unsigned long req, void *arg);
  #define FBIOGET_VSCREENINFO 0x4600
  #define FBIOGET_FSCREENINFO 0x4602
  #define FBIOBLANK 0x4611u

  /* GX (docs/graphics-accel.md): damage-rect present.  flush_fb_rects()
   * presents the listed screen-space rects (up to 32; the covered pixels
   * end up identical to a full flush_fb()); flush_fb_rect() is the
   * single-rect convenience wrapper.  Return 0 or -errno. */
  struct fb_rect { int32_t x, y, w, h; };
  int flush_fb_rect(int x, int y, int w, int h);
  int flush_fb_rects(const struct fb_rect *rects, int count);

  int get_cpuid(void);

#define EV_SYN 0x00
#define EV_KEY 0x01
#define EV_REL 0x02
#define EV_ABS 0x03

#define ABS_X 0x00
#define ABS_Y 0x01

  struct virtio_input_event {
    uint16_t type;
    uint16_t code;
    uint32_t value;
  };

  int get_events(void *buf, int max_events);
  /* GB-173: hand one key to the process that owns /dev/input/event0. */
  int evdev_push(int code, int value);
  /* GB-027: compat /dev/input/event* node (see src/user/libc.c). */
  int input_ioctl(unsigned long req, void *arg);
  int read_input_events(void *buf, int max_events);
  int available(int fd);
  struct sys_dirent {
    char name[32];
    uint8_t attr;
    uint32_t size;
  } __attribute__((packed));

  int read_dir(const char *path, int index, struct sys_dirent *ent);
  /* selfhost W2-7: variadic — legacy call sites pass one arg, POSIX ports
   * pass (path, mode); the mode is ignored on this permissionless VFS. */
  int mkdir(const char *path, ...);
  char *getcwd(char *buf, size_t size);
  int chdir(const char *path);

  int parse_args(char *arg_str, char *argv[], int max_args);

  struct sys_meminfo {
    uint64_t total_bytes;
    uint64_t free_bytes;
  };

  struct sys_procinfo {
    int pid;
    int parent_pid;
    int state;
    char name[32];
  };

  struct sys_netinfo {
    uint32_t ip;
    uint32_t subnet_mask;
    uint32_t gateway;
    uint8_t mac[6];
    /* F1.7 (DHCP → DNS hand-off): DNS server learned from DHCP, network byte
     * order; 0 when unknown.  Appended to the F0 layout — callers passing a
     * buffer of the pre-extension size still get the original fields. */
    uint32_t dns;
  };

  struct sys_cpuinfo {
    uint64_t uptime_ms;
    uint64_t total_idle_ms;
    int num_cpus;
  };

  /* cmd 6: wall-clock time (RTC). epoch = seconds since 1970-01-01 UTC;
   * weekday: 0=Sunday .. 6=Saturday. If the platform has no RTC the kernel
   * returns -1 (callers should fall back to uptime via cmd 1). */
  struct sys_time {
    uint64_t epoch;
    int year;    /* e.g. 2026 */
    int month;   /* 1-12 */
    int day;     /* 1-31 */
    int hour;    /* 0-23 */
    int minute;  /* 0-59 */
    int second;  /* 0-59 */
    int weekday; /* 0=Sunday .. 6=Saturday */
  };

  /* cmd 7: filesystem statistics for the filesystem containing the process
   * cwd (the FAT-16 volume, or the NFS server's FSSTAT when cwd is inside an
   * NFS mount). */
  struct sys_fsinfo {
    uint64_t total_bytes;
    uint64_t free_bytes;
  };

  /* cmd 8: snapshot of the kernel mount table. The kernel fills up to
   * size / sizeof(struct sys_mountinfo) entries and returns the number it
   * filled (0 = no mounts, -1 = error). type: 0 = FAT16 (local), 1 = NFS. */
  struct sys_mountinfo {
    char point[64];     /* mount point path, e.g. "/nfs"                    */
    char source[64];    /* "local" or "server:/export"                      */
    int  type;          /* 0 = FAT16, 1 = NFS                               */
  };

  /* cmd 9: block-level read cache statistics (docs/blk-cache.md).  The cache
   * is demand-filled at 4 KiB granularity and reclaimed under memory
   * pressure; writes are never cached.  Counters are approximate while
   * several CPUs are doing I/O — use deltas/bounds, not exact equalities.
   * Mirrors struct blk_cache_stats in src/include/blk_cache.h. */
  struct sys_blkcache_stats {
    uint64_t hits;          /* requested sectors served from cache          */
    uint64_t misses;        /* requested sectors that needed a fill         */
    uint64_t fill_ops;      /* device read ops issued by the cache          */
    uint64_t raw_sectors;   /* sectors read from the device by fills        */
    uint64_t evictions;     /* units discarded by pressure/flush            */
    uint64_t invalidations; /* units dropped by write coherence             */
    uint64_t entries;       /* units currently cached                       */
    uint64_t bytes;         /* entries * 4096                               */
    uint64_t passthrough;   /* whole reads that bypassed the cache          */
  };

  /* cmd 10 (L35): NFS READ traffic counters — bytes returned by READ RPCs
   * and the number of READ RPCs issued, since boot.  Deltas across a read
   * give the per-RPC payload and the RPC rate a throughput number needs. */
  struct sys_nfsio {
    uint64_t bytes;
    uint64_t ops;
  };

  int sysinfo(int cmd, void *buf, int size);
  int sysstat(struct sys_stat *out, size_t size);
  int unlink(const char *filename);
  int rename(const char *oldname, const char *newname);

  /* Mount an NFS export at `target` (created if missing). `source` has the
   * form "server:/export/path" where server is a dotted-quad IPv4 address
   * and the export path may be omitted ("server:/" or "server"). Returns 0
   * on success, -1 on failure (bad source, unreachable server, bad target,
   * target inside another mount, target "/", ...). */
  int mount(const char *source, const char *target);

  /* Unmount the NFS export mounted exactly at `target`. 0 on success. */
  int umount(const char *target);

  /* M5c: serve the VFS subtree at `from` from the path `to`.  After this,
     opening "/from/x" resolves to "/to/x", so a tree that has to be
     mmap-able can live on the FAT volume while its callers keep using the
     original (e.g. NFS) path.  Path resolution only: nothing is copied and
     no filesystem is mounted, so `to` must already exist on a real
     filesystem.  Both arguments must be canonical absolute paths.  Returns 0
     on success, -1 with errno EINVAL (malformed, would recurse, or the
     4-entry table is full). */
  int vfs_bind(const char *from, const char *to);

  /* ---- Phase F1 (browser.md A.1a — frozen): sockets + select -------------
   * Device-only: these are declarations over syscalls 65-71; HOST_TEST builds
   * use glibc's own socket/select surface instead, so the block is excluded
   * there (avoids clashing with glibc's prototypes and fd_set).
   * Every call returns -1 and sets errno on failure (POSIX-shaped wrappers). */
#ifndef HOST_TEST

#define AF_INET      2
#define AF_UNIX      1   /* reserved for P4 (socketpair) */
#define SOCK_STREAM  1
#define SOCK_DGRAM   2
#define IPPROTO_TCP  6
#define IPPROTO_UDP  17

  /* setsockopt/getsockopt levels + options (Linux numbering). */
#define SOL_SOCKET   1
#define SO_REUSEADDR 2
#define SO_TYPE      3
#define SO_ERROR     4

  /* fcntl() commands (Linux numbering; the flag values live in <fcntl.h>, and
   * F_GETFL returns the open status flags incl. O_NONBLOCK for sockets). */
#define F_GETFL      3
#define F_SETFL      4
#define O_NONBLOCK   0x800

  int socket(int domain, int type, int protocol);
  /* connect_fd: ip and port are both in NETWORK byte order (the wire form,
   * as in struct sockaddr_in) — the syscall boundary converts to the host
   * order the network stack uses internally.  htons() the port. */
  int connect_fd(int fd, uint32_t ip_be, uint16_t port_be);
  /* P6.1: variadic like glibc — F_GETLK/F_SETLK/F_SETLKW pass a pointer to
   * struct flock (<fcntl.h>), which the full-width syscall arg preserves. */
  int fcntl(int fd, int cmd, ...);
  /* socklen_t-compatible (unsigned int) since IceWM M1, so these match the
   * POSIX prototypes in <sys/socket.h> when a TU includes both. */
  int getsockopt(int fd, int level, int optname, void *val,
                 unsigned int *len);
  int setsockopt(int fd, int level, int optname, const void *val,
                 unsigned int len);
  ssize_t getrandom(void *buf, size_t len, unsigned int flags);

  /* select() over the frozen syscall: masks are FD_SETSIZE (256) wide —
   * eight 32-bit words.  timeout_ms < 0 waits forever, 0 polls.  Returns the
   * number of ready descriptors, 0 on timeout, -1/errno on error. */
#define FD_SETSIZE 256
  /* `fds_bits` aliases `bits` (same storage) -- see <sys/select.h>. */
  typedef struct {
    union {
      unsigned int bits[FD_SETSIZE / 32];
      unsigned int fds_bits[FD_SETSIZE / 32];
    };
  } fd_set;
#define FD_ZERO(set)       memset((set), 0, sizeof(fd_set))
#define FD_SET(fd, set)    ((set)->bits[(fd) / 32] |= (1u << ((fd) % 32)))
#define FD_CLR(fd, set)    ((set)->bits[(fd) / 32] &= ~(1u << ((fd) % 32)))
#define FD_ISSET(fd, set)  (((set)->bits[(fd) / 32] & (1u << ((fd) % 32))) != 0)
  int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
             int timeout_ms);

  /* ---- F2.2/F2.3 (browser.md §6): resolver + IPv4 conversion -------------
   * Full contract in resolv.h; legacy libc.h-only programs see the surface
   * here (device-only, like the socket block above — the host has glibc's). */
#include "resolv.h"

  /* ---- F2.3: wall/monotonic clocks + calendar time ----------------------
   * The sysroot <time.h>/<sys/time.h> carry the declarations (clock_gettime,
   * gettimeofday, mktime/timegm/gmtime_r/localtime_r — implemented in
   * libc.c and src/libc/src/time_math.c).  Device-only, like the blocks
   * above: HOST_TEST builds use glibc's time surface. */
#include <time.h>
#include <sys/time.h>

  /* ---- P1 (browser.md A.1b): threads, futex-lite, TLS -------------------
   * Kernel-thread wrappers + the TLS bootstrap shared by crt0 and
   * src/libc/src/pthread.c.  Device-only: the host validates the pthread
   * layer's *tests* against glibc, not this implementation. */
  int ho_thread_create(void *entry, void *arg, void *stack_top, int flags);
  int ho_futex_wait(volatile int *uaddr, int val, int timeout_ms);
  int ho_futex_wake(volatile int *uaddr, int count);
  void ho_futex_wake_all(volatile int *uaddr);
  int ho_set_tls_raw(long tls);
  int ho_yield_raw(void);
  void ho_thread_exit_raw(int retval);
  void ho_tls_setup_initial(void);
  void ho_tls_mark_installed(void);
  int ho_tls_installed(void);
  extern int ho_tls_ready_flag;

  /* ---- L8 ABI ext (row 88): main-thread kernel-created stack region ----
   * Backs pthread_getattr_np() for the main thread so WebKit's StackBounds
   * UNIX branch works unchanged.  Returns 0 (base/size filled) or -1 with
   * errno set.  Device-only: the host resolves the same *test* logic
   * against glibc's pthread_getattr_np().  struct hb_stackinfo mirrors
   * the kernel's copy (src/{arch}/trap.c) — keep them 16 bytes. */
  struct hb_stackinfo {
    uint64_t base;
    uint64_t size;
  };
  int ho_get_stack_bounds(uint64_t *base, uint64_t *size);

#endif /* !HOST_TEST */

#ifdef __cplusplus
}
#endif

#endif
