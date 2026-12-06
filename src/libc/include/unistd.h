#ifndef HOBBYOS_UNISTD_H
#define HOBBYOS_UNISTD_H

/* HobbyOS Phase-2 sysroot: unistd.h — the fd-based POSIX I/O surface.
 * read/write/close/open are legacy SYS_* wrappers; lseek/access/dup/
 * ftruncate land with the Phase-2 syscalls (currently declared, with
 * stubs that return -1/errno until the kernel side lands). */

#include <stddef.h>
#include <sys/types.h> /* ssize_t via the sysroot */

#ifdef __cplusplus
extern "C" {
#endif

#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

  /* POSIX.1-2008 realtime timers are provided (clock_gettime, nanosleep,
   * CLOCK_MONOTONIC; see time.h), so advertise them like glibc does.
   * libc++'s <chrono> selects its CLOCK_MONOTONIC steady_clock branch via
   * "#if _POSIX_TIMERS > 0" (see libcxx/src/chrono.cpp). */
#define _POSIX_TIMERS 200809L
#define _POSIX_MONOTONIC_CLOCK 200809L

  /* POSIX seek whence values (also in stdio.h) */
#ifndef SEEK_SET
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#endif

  ssize_t read(int fd, void *buf, size_t count);
  ssize_t write(int fd, const void *buf, size_t count);
  int close(int fd);
  int open(const char *path, int flags, ...); /* mode is unused today */
  off_t lseek(int fd, off_t offset, int whence);
  int dup(int oldfd);
  int dup2(int oldfd, int newfd);
  int access(const char *path, int mode);
  int unlink(const char *path);
  int isatty(int fd);
  int getpagesize(void);
  /* creat(2): open(path, O_CREAT|O_WRONLY|O_TRUNC, mode). */
  int creat(const char *path, mode_t mode);
  ssize_t pread(int fd, void *buf, size_t count, off_t offset);
  ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset);
  long pathconf(const char *path, int name);
  long fpathconf(int fd, int name);
  int faccessat(int dirfd, const char *path, int mode, int flags);
  unsigned int sleep(unsigned int seconds);
  int usleep(unsigned int useconds);

  /* selfhost W2-7: POSIX surface the LLVM toolchain link closure needs
   * (docs/selfhost/lanes/l1-dep-surface.txt B).  Implementations live in
   * src/user/libc.c and under src/libc/src. */
#ifndef HOST_TEST
  /* mkdir is variadic on purpose: HobbyOS's legacy call sites pass one
   * argument, POSIX ports pass (path, mode) — mode is ignored on this
   * permissionless VFS either way, and a variadic prototype accepts both
   * without re-declaration conflicts.  Skipped under HOST_TEST: host C++
   * TUs reach glibc's <sys/stat.h> (via include_next) whose non-variadic
   * __THROW mkdir clashes with this shape; the host mock instead lives in
   * src/host/compat.c and user_include/libc.h remaps mkdir for it. */
  int mkdir(const char *path, ...);
#endif
  int link(const char *oldpath, const char *newpath);
  int symlink(const char *target, const char *linkpath);
  int pipe(int fds[2]);
  pid_t setsid(void);
  unsigned int alarm(unsigned int seconds);
  int fchown(int fd, uid_t owner, gid_t group);
  int chown(const char *path, uid_t owner, gid_t group);
  int lchown(const char *path, uid_t owner, gid_t group);
  /* Linux-shaped variadic raw-syscall dispatcher (src/libc/src/syscall.c):
   * syscall(number, ...) forwards up to 6 pointer-width args to the trap. */
  long syscall(long number, ...);

  /* P6.1 (browser.md section 6): file resize + sync.  ftruncate reaches
   * the kernel resize (row 33: FAT16 regular files + S4 memfds); every
   * FAT16 write is synchronous (no page cache), so fsync/fdatasync
   * validate the fd and succeed. */
  int ftruncate(int fd, off_t length);
  int fsync(int fd);
  /* M4/L5: POSIX sync().  HobbyOS has no dirty page cache (every FAT16 write
   * is synchronous), so the implementation in gl_stubs.c is a no-op; Mesa's
   * ddebug driver calls it after writing its dump files. */
  void sync(void);
  int fdatasync(int fd);

  /* P6.1: single-user identity — HobbyOS has no accounts, uid/gid 0. */
  unsigned int getuid(void);
  unsigned int geteuid(void);
  unsigned int getgid(void);
  unsigned int getegid(void);
  int getgroups(int size, unsigned int list[]);

  /* P6.1: sysconf() bits.  Names carry glibc's numbering; unsupported
   * names return -1/EINVAL like glibc. */
  long sysconf(int name);
/* pathconf() names (POSIX).  HobbyOS has one namespace with no
 * per-directory limits; pathconf.c reports the enforced values. */
#define _PC_LINK_MAX          0
#define _PC_MAX_CANON         1
#define _PC_MAX_INPUT         2
#define _PC_NAME_MAX          3
#define _PC_PATH_MAX          4
#define _PC_PIPE_BUF          5
#define _PC_CHOWN_RESTRICTED  6
#define _PC_NO_TRUNC          7
#define _PC_VDISABLE          8
#define _PC_SYNC_IO           9
#define _PC_ASYNC_IO          10
#define _PC_PRIO_IO           11
#define _PC_FILESIZEBITS      12
#define _PC_2_SYMLINKS        13

#define _SC_ARG_MAX           0
#define _SC_CHILD_MAX         1
#define _SC_CLK_TCK           2
#define _SC_NGROUPS_MAX       3
#define _SC_OPEN_MAX          4
#define _SC_JOB_CONTROL       7
#define _SC_SAVED_IDS         8
#define _SC_VERSION           29
#define _SC_PAGESIZE          30
#define _SC_PAGE_SIZE         _SC_PAGESIZE
  /* M4/L5: physical memory queries (glibc 31/32).  Mesa's util/os_misc.c
   * calls sysconf(_SC_PHYS_PAGES) to report the machine's RAM; HobbyOS's
   * sysconf() answers -1 for names it does not know, which Mesa treats as
   * "unknown", so declaring them is safe.  _SC_PHYS_PAGES is wired to the
   * kernel's sysinfo in gl_stubs.c only if a caller needs a real value. */
#define _SC_PHYS_PAGES        31
#define _SC_AVPHYS_PAGES      32
#define _SC_GETPW_R_SIZE_MAX  70
#define _SC_GETGR_R_SIZE_MAX  71
#define _SC_LOGIN_NAME_MAX    73
#define _SC_TTY_NAME_MAX      74
#define _SC_NPROCESSORS_CONF  83
#define _SC_NPROCESSORS_ONLN  84
#define _SC_ATEXIT_MAX        87
#define _SC_MONOTONIC_CLOCK   149
#define _SC_HOST_NAME_MAX     180

  /* Phase 3 (posix.md): process identity + exec. */
  int getpid(void);
  int getppid(void);
  pid_t fork(void);
  int setuid(uid_t uid);
  int setgid(gid_t gid);
  int execl(const char *path, const char *arg0, ...);
  int execlp(const char *file, const char *arg0, ...);
  int execle(const char *path, const char *arg0, ...);
  int execv(const char *path, char *const argv[]);
  int execve(const char *path, char *const argv[], char *const envp[]);
  /* P6.3: bare-name search through $PATH ("/" when unset; see stdlib.c). */
  int execvp(const char *file, char *const argv[]);
  int execvpe(const char *file, char *const argv[], char *const envp[]);

  /* Phase 4 (posix.md): heap break control. */
  void _exit(int status) __attribute__((noreturn)); /* POSIX: exit w/o atexit */

  int brk(void *addr);         /* 0 on success, -1 (ENOMEM) if out of range */
  void *sbrk(intptr_t delta);  /* old break on success, (void *)-1 on error */

  /* Path target of a symbolic link (no symlinks exist here, so this
   * always fails with EINVAL, like Linux on a non-link path). */
  long readlink(const char *path, char *buf, unsigned long bufsiz);

  /* Working directory (implemented in user/libc.c over SYS_GETCWD/SYS_CHDIR;
   * declared here so sysroot-built programs can use them). */
  char *getcwd(char *buf, size_t size);
  int chdir(const char *path);

  /* icewm.md M2: fixed native identity ($HOSTNAME or "hobbyos"),
   * src/libc/src/utsname.c. */
  int gethostname(char *name, size_t len);

  /* icewm.md M2 (xlibs-ext): glibc also declares getentropy() here (expat's
   * entropy probe includes only <unistd.h>).  Same prototype as
   * <sys/random.h>; implemented in src/user/libc.c over SYS_GETRANDOM. */
  int getentropy(void *buf, size_t length);

  /* icewm.md M2 (xlibs-ext): remove an empty directory over SYS_RMDIR
   * (src/libc/src/fsext.c). */
  int rmdir(const char *path);

#define F_OK 0
#define R_OK 4
#define W_OK 2
#define X_OK 1

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_UNISTD_H */
