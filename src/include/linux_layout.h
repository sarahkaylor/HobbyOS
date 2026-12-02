/*
 * src/include/linux_layout.h — Linux x86_64 ABI struct layouts for the compat
 * layer (GB-015).
 *
 * These are the layouts the ELF-compat layer believes a musl guest believes the
 * kernel has: musl passes these structs by pointer straight to the syscall, and
 * the compat shims must fill (or read) them at exactly these sizes/offsets.  A
 * wrong layout does not fail loudly — it corrupts a struct the guest then
 * trusts.  So every size and offset here is LOCKED by src/host/linux_layout_test.c
 * against tests/fixtures/abi/linux_layouts.golden, which is measured on a real
 * Linux x86_64 box by tools/linux-abi/gen_abi_golden.py (the "Rule 1 — numbers
 * are measured, never remembered" rule of docs/linux-abi.md).  Never edit a
 * number here from memory; change it, regenerate the golden, and the test either
 * agrees or fails.
 *
 * Naming: linux_*_t suffixed types are the compat view; they deliberately do
 * not collide with the native HobbyOS sysroot types (src/libc/include/...),
 * which have their own, different layouts.  Two-arch rule: x64-only, guarded by
 * __x86_64__ where it is included into a build that also compiles for arm.
 */
#ifndef HOBBYOS_LINUX_LAYOUT_H
#define HOBBYOS_LINUX_LAYOUT_H

#include <stdint.h>

#if defined(LINUX_ABI_TARGET_ARM64) || \
    (defined(__aarch64__) && !defined(HOST_TEST) && !defined(LINUX_ABI_TARGET_X86_64))
#define LINUX_LAYOUT_ARM64 1
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* file timestamps use this on 64-bit Linux (two 64-bit words) */
typedef struct {
  int64_t  tv_sec;
  int64_t  tv_nsec;
} linux_timespec_t;

typedef struct {
  int64_t  tv_sec;
  int64_t  tv_usec;
} linux_timeval_t;

#ifdef LINUX_LAYOUT_ARM64
/* struct stat, AArch64 asm-generic layout (128 B).
 * Measured from Debian 13 Trixie arm64 (libc6-dev 2.41) and locked by
 * src/host/linux_arm64_abi_test.c against linux_arm64_layouts.golden. */
typedef struct {
  uint64_t st_dev;             /* 0   */
  uint64_t st_ino;             /* 8   */
  uint32_t st_mode;            /* 16  */
  uint32_t st_nlink;           /* 20  */
  uint32_t st_uid;             /* 24  */
  uint32_t st_gid;             /* 28  */
  uint64_t st_rdev;            /* 32  */
  uint64_t __pad1;             /* 40  */
  int64_t  st_size;            /* 48  */
  int32_t  st_blksize;         /* 56  */
  int32_t  __pad2;             /* 60  */
  int64_t  st_blocks;          /* 64  */
  linux_timespec_t st_atim;    /* 72  */
  linux_timespec_t st_mtim;    /* 88  */
  linux_timespec_t st_ctim;    /* 104 */
  uint32_t __pad_unused[2];    /* 120 (avoid Darwin <sys/cdefs.h> __unused macro) */
} linux_stat_t;                /* 128 */
#else
/* struct stat, x86_64 asm-generic-derived layout (144 B) — NOT the
 * asm-generic ordering, per docs/linux-abi.md §6. */
typedef struct {
  uint64_t st_dev;
  uint64_t st_ino;
  uint64_t st_nlink;
  uint32_t st_mode;
  uint32_t st_uid;
  uint32_t st_gid;
  uint32_t __pad0;             /* padding to align st_rdev at 40 */
  uint64_t st_rdev;
  int64_t  st_size;
  int64_t  st_blksize;
  int64_t  st_blocks;
  linux_timespec_t st_atim;
  linux_timespec_t st_mtim;
  linux_timespec_t st_ctim;
  int64_t  __glibc_reserved[3];
} linux_stat_t;
#endif

/* struct statx (256 B) — mask/size/mode pinned; the rest is demand-driven. */
typedef struct {
  uint32_t stx_mask;
  uint32_t stx_blksize;
  uint64_t stx_attributes;
  uint32_t stx_nlink;
  uint32_t stx_uid;
  uint32_t stx_gid;
  uint16_t stx_mode;
  uint16_t __spare0;
  uint64_t stx_ino;
  uint64_t stx_size;
  uint64_t stx_blocks;
  uint64_t stx_attributes_mask;
  linux_timespec_t stx_atime;
  linux_timespec_t stx_btime;
  linux_timespec_t stx_ctime;
  linux_timespec_t stx_mtime;
  uint32_t stx_rdev_major;
  uint32_t stx_rdev_minor;
  uint32_t stx_dev_major;
  uint32_t stx_dev_minor;
  uint64_t stx_mnt_id;
  uint32_t stx_dio_mem_align;
  uint32_t stx_dio_offset_align;
  uint64_t __spare3[12];
} linux_statx_t;

/* sigset_t the compat layer sees: 128 bytes on x86_64 (glibc __sigset_t is 16
 * unsigned longs; musl mirrors it so the fields after it line up — sa_flags at
 * 136, sa_restorer at 144, sizeof 152).  The 8-byte sigset used by the
 * rt_sigprocmask SYSCALL is a separate, kernel-side quantity (the shim
 * marshals between them). */
typedef struct {
  uint64_t __bits[16];
} linux_sigset_t;

/* struct sigaction, x86_64 (152 B): handler union @0, sa_mask @8,
 * sa_flags @136, sa_restorer @144 (docs/linux-abi.md §6/§8).
 *
 * <sys/signal.h> on Darwin #defines sa_handler and sa_sigaction as member
 * accessors, so a HOST_TEST TU sees "void (*(__sigaction_u.__sa_handler))(int)"
 * and the parser stops at "expected ')'".  The member names are the Linux ABI
 * we are describing, so clear the host macros (both are re-defined by any
 * header the host TU includes afterwards). */
#if defined(__APPLE__)
# undef sa_handler
# undef sa_sigaction
#endif
typedef union {
  void (*sa_handler)(int);
  void (*sa_sigaction)(int, void *, void *);
} linux_sigaction_handler_t;

typedef struct {
  linux_sigaction_handler_t sa_handler_u;   /* 0 */
  linux_sigset_t sa_mask;                   /* 8 */
  int      sa_flags;                        /* 136 */
  void     (*sa_restorer)(void);            /* 144 */
} linux_sigaction_t;                        /* 152 */

typedef struct {
  void     *ss_sp;
  int       ss_flags;
  /* size_t */ uint64_t ss_size;
} linux_stack_t;

#ifdef LINUX_LAYOUT_ARM64
/* AArch64 sigcontext / fpsimd_context / mcontext_t (4384 B) / ucontext_t (4560 B). */
typedef struct {
  uint32_t magic;
  uint32_t size;
} linux_aarch64_ctx_t;

typedef struct {
  linux_aarch64_ctx_t head;            /* 0  */
  uint32_t fpsr;                       /* 8  */
  uint32_t fpcr;                       /* 12 */
  struct {
    uint64_t lo;
    uint64_t hi;
  } __attribute__((aligned(16))) vregs[32]; /* 16..528 */
} linux_fpsimd_context_t;              /* 528 */

typedef struct {
  uint64_t fault_address;              /* 0   */
  uint64_t regs[31];                   /* 8   */
  uint64_t sp;                         /* 256 */
  uint64_t pc;                         /* 264 */
  uint64_t pstate;                     /* 272 */
  uint8_t  __reserved[4096] __attribute__((aligned(16))); /* 288 */
} linux_mcontext_t;                    /* 4384 */

typedef struct {
  uint64_t         uc_flags;           /* 0   */
  void            *uc_link;            /* 8   */
  linux_stack_t    uc_stack;           /* 16  */
  linux_sigset_t   uc_sigmask;         /* 40  */
  /* 8 bytes alignment padding because uc_mcontext has 16-byte alignment */
  linux_mcontext_t uc_mcontext;        /* 176 */
} linux_ucontext_t;                    /* 4560 */
#else
/* ucontext_t (968 B); mcontext_t gregs is a 23-entry greg_t[23] @0, fpregs ptr
 * @184.  Only the fields musl's rt_sigreturn needs are fully pinned. */
typedef struct {
  uint64_t gregs[23];
  void    *fpregs;
  uint64_t __reserved1[8];
} linux_mcontext_t;

typedef struct {
  uint64_t       uc_flags;
  void          *uc_link;
  linux_stack_t  uc_stack;
  linux_mcontext_t uc_mcontext;
  linux_sigset_t uc_sigmask;
  /* glibc carries a full FP-state suffix (struct _fpstate + padding) so the
     struct is 968 B; musl mirrors the size.  Only the fields above are pinned
     by docs/linux-abi.md §6; this pad reproduces the measured total. */
  uint64_t __fpregs_mem[68];   /* 544 B -> total 968 */
} linux_ucontext_t;
#endif

/* struct termios, x86_64 (60 B): c_line @16 (1 byte), c_cc @17; glibc's c_cc is
 * 32 bytes (NCCS) which carries the offsets: c_ispeed @52, c_ospeed @56.
 * docs/linux-abi.md §6 pins c_cc @17, c_ispeed @52, c_ospeed @56. */
typedef struct {
  uint32_t c_iflag;
  uint32_t c_oflag;
  uint32_t c_cflag;
  uint32_t c_lflag;
  uint8_t  c_line;
  uint8_t  c_cc[32];
  uint32_t c_ispeed;
  uint32_t c_ospeed;
} linux_termios_t;

/* struct winsize (8 B) */
typedef struct {
  uint16_t ws_row;
  uint16_t ws_col;
  uint16_t ws_xpixel;
  uint16_t ws_ypixel;
} linux_winsize_t;

#ifdef LINUX_LAYOUT_ARM64
/* struct epoll_event — AArch64 is naturally aligned, 16 B: events @0, data @8. */
typedef struct {
  uint32_t events;
  uint32_t __pad;
  uint64_t data;
} linux_epoll_event_t;
#else
/* struct epoll_event — x86_64 is PACKED, 12 B: events @0, data @4. */
typedef struct {
  uint32_t events;
  /* epoll_data_t = union{void*ptr;int fd;uint32_t u32;uint64_t u64;} -> 8 B */
  uint64_t data;
} __attribute__((packed)) linux_epoll_event_t;
#endif

/* struct pollfd (8 B) */
typedef struct {
  int fd;
  short events;
  short revents;
} linux_pollfd_t;

/* struct iovec (16 B) */
typedef struct {
  void    *iov_base;
  uint64_t iov_len;
} linux_iovec_t;

/* struct dirent64 (280 B): d_ino @0, d_off @8, d_reclen @16, d_type @18, d_name @19 */
typedef struct {
  uint64_t d_ino;
  int64_t  d_off;
  uint16_t d_reclen;
  uint8_t  d_type;
  char     d_name[256];
} linux_dirent64_t;

/* --- resource / process-identity structs the W0 shims fill (docs §6) ------ */

/* struct rlimit (16 B): rlim_cur @0, rlim_max @8 (both u64). */
typedef struct {
  uint64_t rlim_cur;
  uint64_t rlim_max;
} linux_rlimit_t;

/* struct rusage (144 B) — only the total size is pinned; glibc fills the
 * per-process resource counters. */
typedef struct {
  uint8_t _p[144];
} linux_rusage_t;

/* struct itimerval (32 B): it_interval (timeval) @0, it_value (timeval) @16. */
typedef struct {
  linux_timeval_t it_interval;
  linux_timeval_t it_value;
} linux_itimerval_t;

/* struct sysinfo (112 B) — only the total size is pinned here. */
typedef struct {
  uint8_t _p[112];
} linux_sysinfo_t;

/* struct utsname (390 B): six 65-byte NUL-padded char arrays. */
typedef struct {
  char sysname[65];     /* 0   */
  char nodename[65];    /* 65  */
  char release[65];     /* 130 */
  char version[65];     /* 195 */
  char machine[65];     /* 260 */
  char domainname[65];  /* 325 */
} linux_utsname_t;      /* 390 */

/* struct flock (32 B): l_type @0, l_whence @2, l_start @8, l_len @16, l_pid @24. */
typedef struct {
  short   l_type;    /* 0  */
  short   l_whence;  /* 2  */
  int64_t l_start;   /* 8  */
  int64_t l_len;     /* 16 */
  int     l_pid;     /* 24 */
} linux_flock_t;     /* 32 */

/* struct timezone (8 B): two ints (tz_minuteswest, tz_dsttime), pinned by
 * gettimeofday's tz argument. */
typedef struct {
  int tz_minuteswest;  /* 0 */
  int tz_dsttime;      /* 4 */
} linux_timezone_t;    /* 8 */

/* struct dirent, x86_64 -- same on-disk shape as dirent64 (280 B: d_ino @0,
 * d_off @8, d_reclen @16, d_type @18, d_name @19); kept as a separate compat
 * struct because musl/glibc may reference either name for getdents/getdents64. */
typedef struct {
  uint64_t d_ino;
  int64_t  d_off;
  uint16_t d_reclen;
  uint8_t  d_type;
  char     d_name[256];
} linux_dirent_t;    /* 280 */

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_LINUX_LAYOUT_H */
