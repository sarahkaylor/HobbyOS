#ifndef HOBBYOS_LINUX_IA32_H
#define HOBBYOS_LINUX_IA32_H

#include <stdint.h>

/*
 * Linux IA-32 (i386, int $0x80 / __kernel_vsyscall) UAPI syscall numbers and
 * 32-bit struct definitions for x86_64 IA-32e compatibility mode.
 *
 * Verified against Debian 13 (i386-linux-gnu / asm/unistd_32.h) and
 * cross-checked by src/host/linux_ia32_abi_test.c.
 */

/* ---- IA-32 Syscall Numbers (arch/x86/entry/syscalls/syscall_32.tbl) ---- */
#define L_IA32_SYS_restart_syscall        0
#define L_IA32_SYS_exit                   1
#define L_IA32_SYS_fork                   2
#define L_IA32_SYS_read                   3
#define L_IA32_SYS_write                  4
#define L_IA32_SYS_open                   5
#define L_IA32_SYS_close                  6
#define L_IA32_SYS_waitpid                7
#define L_IA32_SYS_creat                  8
#define L_IA32_SYS_link                   9
#define L_IA32_SYS_unlink                 10
#define L_IA32_SYS_execve                 11
#define L_IA32_SYS_chdir                  12
#define L_IA32_SYS_time                   13
#define L_IA32_SYS_mknod                  14
#define L_IA32_SYS_chmod                  15
#define L_IA32_SYS_lchown                 16
#define L_IA32_SYS_oldstat                18
#define L_IA32_SYS_lseek                  19
#define L_IA32_SYS_getpid                 20
#define L_IA32_SYS_mount                  21
#define L_IA32_SYS_umount                 22
#define L_IA32_SYS_setuid                 23
#define L_IA32_SYS_getuid                 24
#define L_IA32_SYS_pause                  29
#define L_IA32_SYS_utime                  30
#define L_IA32_SYS_access                 33
#define L_IA32_SYS_nice                   34
#define L_IA32_SYS_sync                   36
#define L_IA32_SYS_kill                   37
#define L_IA32_SYS_rename                 38
#define L_IA32_SYS_mkdir                  39
#define L_IA32_SYS_rmdir                  40
#define L_IA32_SYS_dup                    41
#define L_IA32_SYS_pipe                   42
#define L_IA32_SYS_times                  43
#define L_IA32_SYS_brk                    45
#define L_IA32_SYS_setgid                 46
#define L_IA32_SYS_getgid                 47
#define L_IA32_SYS_signal                 48
#define L_IA32_SYS_geteuid                49
#define L_IA32_SYS_getegid                50
#define L_IA32_SYS_umount2                52
#define L_IA32_SYS_ioctl                  54
#define L_IA32_SYS_fcntl                  55
#define L_IA32_SYS_setpgid                57
#define L_IA32_SYS_umask                  60
#define L_IA32_SYS_chroot                 61
#define L_IA32_SYS_dup2                   63
#define L_IA32_SYS_getppid                64
#define L_IA32_SYS_getpgrp                65
#define L_IA32_SYS_setsid                 66
#define L_IA32_SYS_sigaction              67
#define L_IA32_SYS_setreuid               70
#define L_IA32_SYS_setregid               71
#define L_IA32_SYS_sigsuspend             72
#define L_IA32_SYS_sigpending             73
#define L_IA32_SYS_sethostname            74
#define L_IA32_SYS_setrlimit              75
#define L_IA32_SYS_getrlimit              76
#define L_IA32_SYS_getrusage              77
#define L_IA32_SYS_gettimeofday           78
#define L_IA32_SYS_settimeofday           79
#define L_IA32_SYS_getgroups              80
#define L_IA32_SYS_setgroups              81
#define L_IA32_SYS_select                 82
#define L_IA32_SYS_symlink                83
#define L_IA32_SYS_oldlstat               84
#define L_IA32_SYS_readlink               85
#define L_IA32_SYS_mmap                   90
#define L_IA32_SYS_munmap                 91
#define L_IA32_SYS_truncate               92
#define L_IA32_SYS_ftruncate              93
#define L_IA32_SYS_fchmod                 94
#define L_IA32_SYS_fchown                 95
#define L_IA32_SYS_getpriority            96
#define L_IA32_SYS_setpriority            97
#define L_IA32_SYS_statfs                 99
#define L_IA32_SYS_fstatfs                100
#define L_IA32_SYS_socketcall             102
#define L_IA32_SYS_syslog                 103
#define L_IA32_SYS_setitimer              104
#define L_IA32_SYS_getitimer              105
#define L_IA32_SYS_stat                   106
#define L_IA32_SYS_lstat                  107
#define L_IA32_SYS_fstat                  108
#define L_IA32_SYS_wait4                  114
#define L_IA32_SYS_sysinfo                116
#define L_IA32_SYS_ipc                    117
#define L_IA32_SYS_fsync                  118
#define L_IA32_SYS_sigreturn              119
#define L_IA32_SYS_clone                  120
#define L_IA32_SYS_setdomainname          121
#define L_IA32_SYS_uname                  122
#define L_IA32_SYS_mprotect               125
#define L_IA32_SYS_sigprocmask            126
#define L_IA32_SYS_getpgid                132
#define L_IA32_SYS_fchdir                 133
#define L_IA32_SYS_personality            136
#define L_IA32_SYS_setfsuid               138
#define L_IA32_SYS_setfsgid               139
#define L_IA32_SYS__llseek                140
#define L_IA32_SYS_getdents               141
#define L_IA32_SYS__newselect             142
#define L_IA32_SYS_flock                  143
#define L_IA32_SYS_msync                  144
#define L_IA32_SYS_readv                  145
#define L_IA32_SYS_writev                 146
#define L_IA32_SYS_getsid                 147
#define L_IA32_SYS_fdatasync              148
#define L_IA32_SYS_mlock                  150
#define L_IA32_SYS_munlock                151
#define L_IA32_SYS_mlockall               152
#define L_IA32_SYS_munlockall             153
#define L_IA32_SYS_sched_setparam         154
#define L_IA32_SYS_sched_getparam         155
#define L_IA32_SYS_sched_setscheduler     156
#define L_IA32_SYS_sched_getscheduler     157
#define L_IA32_SYS_sched_yield            158
#define L_IA32_SYS_sched_get_priority_max 159
#define L_IA32_SYS_sched_get_priority_min 160
#define L_IA32_SYS_sched_rr_get_interval  161
#define L_IA32_SYS_nanosleep              162
#define L_IA32_SYS_mremap                 163
#define L_IA32_SYS_setresuid              164
#define L_IA32_SYS_getresuid              165
#define L_IA32_SYS_poll                   168
#define L_IA32_SYS_setresgid              170
#define L_IA32_SYS_getresgid              171
#define L_IA32_SYS_prctl                  172
#define L_IA32_SYS_rt_sigreturn           173
#define L_IA32_SYS_rt_sigaction           174
#define L_IA32_SYS_rt_sigprocmask         175
#define L_IA32_SYS_rt_sigpending          176
#define L_IA32_SYS_rt_sigtimedwait        177
#define L_IA32_SYS_rt_sigqueueinfo        178
#define L_IA32_SYS_rt_sigsuspend          179
#define L_IA32_SYS_pread64                180
#define L_IA32_SYS_pwrite64               181
#define L_IA32_SYS_chown                  182
#define L_IA32_SYS_getcwd                 183
#define L_IA32_SYS_capget                 184
#define L_IA32_SYS_capset                 185
#define L_IA32_SYS_sigaltstack            186
#define L_IA32_SYS_sendfile               187
#define L_IA32_SYS_vfork                  190
#define L_IA32_SYS_ugetrlimit             191
#define L_IA32_SYS_mmap2                  192
#define L_IA32_SYS_truncate64             193
#define L_IA32_SYS_ftruncate64            194
#define L_IA32_SYS_stat64                 195
#define L_IA32_SYS_lstat64                196
#define L_IA32_SYS_fstat64                197
#define L_IA32_SYS_lchown32               198
#define L_IA32_SYS_getuid32               199
#define L_IA32_SYS_getgid32               200
#define L_IA32_SYS_geteuid32              201
#define L_IA32_SYS_getegid32              202
#define L_IA32_SYS_setreuid32             203
#define L_IA32_SYS_setregid32             204
#define L_IA32_SYS_getgroups32            205
#define L_IA32_SYS_setgroups32            206
#define L_IA32_SYS_fchown32               207
#define L_IA32_SYS_setresuid32            208
#define L_IA32_SYS_getresuid32            209
#define L_IA32_SYS_setresgid32            210
#define L_IA32_SYS_getresgid32            211
#define L_IA32_SYS_chown32                212
#define L_IA32_SYS_setuid32               213
#define L_IA32_SYS_setgid32               214
#define L_IA32_SYS_setfsuid32             215
#define L_IA32_SYS_setfsgid32             216
#define L_IA32_SYS_mincore                218
#define L_IA32_SYS_madvise                219
#define L_IA32_SYS_getdents64             220
#define L_IA32_SYS_fcntl64                221
#define L_IA32_SYS_gettid                 224
#define L_IA32_SYS_readahead              225
#define L_IA32_SYS_setxattr               226
#define L_IA32_SYS_lsetxattr              227
#define L_IA32_SYS_fsetxattr              228
#define L_IA32_SYS_getxattr               229
#define L_IA32_SYS_lgetxattr              230
#define L_IA32_SYS_fgetxattr              231
#define L_IA32_SYS_listxattr              232
#define L_IA32_SYS_llistxattr             233
#define L_IA32_SYS_flistxattr             234
#define L_IA32_SYS_removexattr            235
#define L_IA32_SYS_lremovexattr           236
#define L_IA32_SYS_fremovexattr           237
#define L_IA32_SYS_tkill                  238
#define L_IA32_SYS_sendfile64             239
#define L_IA32_SYS_futex                  240
#define L_IA32_SYS_sched_setaffinity      241
#define L_IA32_SYS_sched_getaffinity      242
#define L_IA32_SYS_set_thread_area        243
#define L_IA32_SYS_get_thread_area        244
#define L_IA32_SYS_fadvise64              250
#define L_IA32_SYS_exit_group             252
#define L_IA32_SYS_epoll_create           254
#define L_IA32_SYS_epoll_ctl              255
#define L_IA32_SYS_epoll_wait             256
#define L_IA32_SYS_set_tid_address        258
#define L_IA32_SYS_timer_create           259
#define L_IA32_SYS_timer_settime          260
#define L_IA32_SYS_timer_gettime          261
#define L_IA32_SYS_timer_getoverrun       262
#define L_IA32_SYS_timer_delete           263
#define L_IA32_SYS_clock_settime          264
#define L_IA32_SYS_clock_gettime          265
#define L_IA32_SYS_clock_getres           266
#define L_IA32_SYS_clock_nanosleep        267
#define L_IA32_SYS_statfs64               268
#define L_IA32_SYS_fstatfs64              269
#define L_IA32_SYS_tgkill                 270
#define L_IA32_SYS_utimes                 271
#define L_IA32_SYS_fadvise64_64           272
#define L_IA32_SYS_waitid                 284
#define L_IA32_SYS_inotify_init           291
#define L_IA32_SYS_inotify_add_watch      292
#define L_IA32_SYS_inotify_rm_watch       293
#define L_IA32_SYS_openat                 295
#define L_IA32_SYS_mkdirat                296
#define L_IA32_SYS_mknodat                297
#define L_IA32_SYS_fchownat               298
#define L_IA32_SYS_futimesat              299
#define L_IA32_SYS_fstatat64              300
#define L_IA32_SYS_unlinkat               301
#define L_IA32_SYS_renameat               302
#define L_IA32_SYS_linkat                 303
#define L_IA32_SYS_symlinkat              304
#define L_IA32_SYS_readlinkat             305
#define L_IA32_SYS_fchmodat               306
#define L_IA32_SYS_faccessat              307
#define L_IA32_SYS_pselect6               308
#define L_IA32_SYS_ppoll                  309
#define L_IA32_SYS_unshare                310
#define L_IA32_SYS_set_robust_list        311
#define L_IA32_SYS_get_robust_list        312
#define L_IA32_SYS_splice                 313
#define L_IA32_SYS_getcpu                 318
#define L_IA32_SYS_epoll_pwait            319
#define L_IA32_SYS_utimensat              320
#define L_IA32_SYS_signalfd               321
#define L_IA32_SYS_timerfd_create         322
#define L_IA32_SYS_eventfd                323
#define L_IA32_SYS_fallocate              324
#define L_IA32_SYS_timerfd_settime        325
#define L_IA32_SYS_timerfd_gettime        326
#define L_IA32_SYS_signalfd4              327
#define L_IA32_SYS_eventfd2               328
#define L_IA32_SYS_epoll_create1          329
#define L_IA32_SYS_dup3                   330
#define L_IA32_SYS_pipe2                  331
#define L_IA32_SYS_inotify_init1          332
#define L_IA32_SYS_preadv                 333
#define L_IA32_SYS_pwritev                334
#define L_IA32_SYS_rt_tgsigqueueinfo      335
#define L_IA32_SYS_recvmmsg               337
#define L_IA32_SYS_prlimit64              340
#define L_IA32_SYS_syncfs                 344
#define L_IA32_SYS_sendmmsg               345
#define L_IA32_SYS_setns                  346
#define L_IA32_SYS_renameat2              353
#define L_IA32_SYS_seccomp                354
#define L_IA32_SYS_getrandom              355
#define L_IA32_SYS_memfd_create           356
#define L_IA32_SYS_execveat               358
#define L_IA32_SYS_socket                 359
#define L_IA32_SYS_socketpair             360
#define L_IA32_SYS_bind                   361
#define L_IA32_SYS_connect                362
#define L_IA32_SYS_listen                 363
#define L_IA32_SYS_accept4                364
#define L_IA32_SYS_getsockopt             365
#define L_IA32_SYS_setsockopt             366
#define L_IA32_SYS_getsockname            367
#define L_IA32_SYS_getpeername            368
#define L_IA32_SYS_sendto                 369
#define L_IA32_SYS_sendmsg                370
#define L_IA32_SYS_recvfrom               371
#define L_IA32_SYS_recvmsg                372
#define L_IA32_SYS_shutdown               373
#define L_IA32_SYS_membarrier             375
#define L_IA32_SYS_mlock2                 376
#define L_IA32_SYS_copy_file_range        377
#define L_IA32_SYS_preadv2                378
#define L_IA32_SYS_pwritev2               379
#define L_IA32_SYS_statx                  383
#define L_IA32_SYS_arch_prctl             384
#define L_IA32_SYS_rseq                   386
#define L_IA32_SYS_semget                 393
#define L_IA32_SYS_semctl                 394
#define L_IA32_SYS_shmget                 395
#define L_IA32_SYS_shmctl                 396
#define L_IA32_SYS_shmat                  397
#define L_IA32_SYS_shmdt                  398
#define L_IA32_SYS_msgget                 399
#define L_IA32_SYS_msgsnd                 400
#define L_IA32_SYS_msgrcv                 401
#define L_IA32_SYS_msgctl                 402
#define L_IA32_SYS_clock_gettime64        403
#define L_IA32_SYS_clock_settime64        404
#define L_IA32_SYS_clock_adjtime64        405
#define L_IA32_SYS_clock_getres_time64    406
#define L_IA32_SYS_clock_nanosleep_time64 407
#define L_IA32_SYS_timer_gettime64        408
#define L_IA32_SYS_timer_settime64        409
#define L_IA32_SYS_timerfd_gettime64      410
#define L_IA32_SYS_timerfd_settime64      411
#define L_IA32_SYS_utimensat_time64       412
#define L_IA32_SYS_pselect6_time64        413
#define L_IA32_SYS_ppoll_time64           414
#define L_IA32_SYS_recvmmsg_time64        417
#define L_IA32_SYS_rt_sigtimedwait_time64 421
#define L_IA32_SYS_futex_time64           422
#define L_IA32_SYS_sched_rr_get_interval_time64 423
#define L_IA32_SYS_pidfd_send_signal      424
#define L_IA32_SYS_pidfd_open             434
#define L_IA32_SYS_clone3                 435
#define L_IA32_SYS_close_range            436
#define L_IA32_SYS_openat2                437
#define L_IA32_SYS_pidfd_getfd            438
#define L_IA32_SYS_faccessat2             439
#define L_IA32_SYS_epoll_pwait2           441
#define L_IA32_SYS_fchmodat2              452
#define L_IA32_SYS_futex_wake             454
#define L_IA32_SYS_futex_wait             455
#define L_IA32_SYS_futex_requeue          456

/* ---- socketcall(102) subcommands ---- */
#define L_IA32_SC_SOCKET      1
#define L_IA32_SC_BIND        2
#define L_IA32_SC_CONNECT     3
#define L_IA32_SC_LISTEN      4
#define L_IA32_SC_ACCEPT      5
#define L_IA32_SC_GETSOCKNAME 6
#define L_IA32_SC_GETPEERNAME 7
#define L_IA32_SC_SOCKETPAIR  8
#define L_IA32_SC_SEND        9
#define L_IA32_SC_RECV        10
#define L_IA32_SC_SENDTO      11
#define L_IA32_SC_RECVFROM    12
#define L_IA32_SC_SHUTDOWN    13
#define L_IA32_SC_SETSOCKOPT  14
#define L_IA32_SC_GETSOCKOPT  15
#define L_IA32_SC_SENDMSG     16
#define L_IA32_SC_RECVMSG     17
#define L_IA32_SC_ACCEPT4     18
#define L_IA32_SC_RECVMMSG    19
#define L_IA32_SC_SENDMMSG    20

/* ---- ipc(117) subcommands ---- */
#define L_IA32_IPC_SEMOP      1
#define L_IA32_IPC_SEMGET     2
#define L_IA32_IPC_SEMCTL     3
#define L_IA32_IPC_SEMTIMEDOP 4
#define L_IA32_IPC_MSGSND     11
#define L_IA32_IPC_MSGRCV     12
#define L_IA32_IPC_MSGGET     13
#define L_IA32_IPC_MSGCTL     14
#define L_IA32_IPC_SHMAT      21
#define L_IA32_IPC_SHMDT      22
#define L_IA32_IPC_SHMGET     23
#define L_IA32_IPC_SHMCTL     24

/* ---- fcntl64(221) commands beyond standard fcntl ---- */
#define L_IA32_F_GETLK64      12
#define L_IA32_F_SETLK64      13
#define L_IA32_F_SETLKW64     14

/* ---- 32-bit AT_SYSINFO auxv ---- */
#define L_AT_SYSINFO          32u
#define L_AT_SYSINFO_EHDR     33u

/* ---- Virtual memory / vDSO / Stack layout (< 4 GiB) ---- */
#define L_IA32_VA_LO          0x00010000ULL
#define L_IA32_VA_HI          0xFFFF0000ULL
#define L_IA32_VDSO_VA        0xFFFFE000ULL
#define L_IA32_VDSO_SYSCALL_OFF   0x0000u
#define L_IA32_VDSO_SIGRET_OFF    0x0020u
#define L_IA32_VDSO_RTSIGRET_OFF  0x0040u
#define L_IA32_STACK_TOP      0xFFFEE000ULL
#define L_IA32_STACK_BASE     0xFF800000ULL
#define L_IA32_EXE_PIE_BASE   0x08000000ULL
#define L_IA32_INTERP_HI      0xFF000000ULL
#define L_IA32_INTERP_LO      0xF7000000ULL

/* ---- 32-bit UAPI structs (i386 alignment rules: max align 4) ---- */

struct l_ia32_stat {
  uint32_t st_dev;
  uint32_t st_ino;
  uint16_t st_mode;
  uint16_t st_nlink;
  uint16_t st_uid;
  uint16_t st_gid;
  uint32_t st_rdev;
  uint32_t st_size;
  uint32_t st_blksize;
  uint32_t st_blocks;
  uint32_t l_st_atime;
  uint32_t l_st_atime_nsec;
  uint32_t l_st_mtime;
  uint32_t l_st_mtime_nsec;
  uint32_t l_st_ctime;
  uint32_t l_st_ctime_nsec;
  uint32_t __unused4;
  uint32_t __unused5;
};

struct l_ia32_stat64 {
  uint64_t st_dev;
  uint8_t  __pad0[4];
  uint32_t __st_ino;
  uint32_t st_mode;
  uint32_t st_nlink;
  uint32_t st_uid;
  uint32_t st_gid;
  uint64_t st_rdev;
  uint8_t  __pad3[4];
  int64_t  st_size;
  uint32_t st_blksize;
  uint64_t st_blocks;
  uint32_t l_st_atime;
  uint32_t l_st_atime_nsec;
  uint32_t l_st_mtime;
  uint32_t l_st_mtime_nsec;
  uint32_t l_st_ctime;
  uint32_t l_st_ctime_nsec;
  uint64_t st_ino;
} __attribute__((packed, aligned(4)));

struct l_ia32_statfs {
  uint32_t f_type;
  uint32_t f_bsize;
  uint32_t f_blocks;
  uint32_t f_bfree;
  uint32_t f_bavail;
  uint32_t f_files;
  uint32_t f_ffree;
  uint32_t f_fsid[2];
  uint32_t f_namelen;
  uint32_t f_frsize;
  uint32_t f_flags;
  uint32_t f_spare[4];
};

struct l_ia32_statfs64 {
  uint32_t f_type;
  uint32_t f_bsize;
  uint64_t f_blocks;
  uint64_t f_bfree;
  uint64_t f_bavail;
  uint64_t f_files;
  uint64_t f_ffree;
  uint32_t f_fsid[2];
  uint32_t f_namelen;
  uint32_t f_frsize;
  uint32_t f_flags;
  uint32_t f_spare[4];
} __attribute__((packed, aligned(4)));

struct l_ia32_user_desc {
  int32_t  entry_number;
  uint32_t base_addr;
  uint32_t limit;
  uint32_t flags;
};

/* l_ia32_user_desc.flags bits (matches <asm/ldt.h> bitfields on little-endian) */
#define L_UD_SEG_32BIT       (1u << 0)
#define L_UD_CONTENTS_SHIFT  1u
#define L_UD_CONTENTS_MASK   (3u << 1)
#define L_UD_READ_EXEC_ONLY  (1u << 3)
#define L_UD_LIMIT_IN_PAGES  (1u << 4)
#define L_UD_SEG_NOT_PRESENT (1u << 5)
#define L_UD_USEABLE         (1u << 6)

struct l_ia32_mmap_arg_struct {
  uint32_t addr;
  uint32_t len;
  uint32_t prot;
  uint32_t flags;
  uint32_t fd;
  uint32_t offset;
};

struct l_ia32_iovec {
  uint32_t iov_base;
  uint32_t iov_len;
};

struct l_ia32_msghdr {
  uint32_t msg_name;
  int32_t  msg_namelen;
  uint32_t msg_iov;
  uint32_t msg_iovlen;
  uint32_t msg_control;
  uint32_t msg_controllen;
  uint32_t msg_flags;
};

struct l_ia32_cmsghdr {
  uint32_t cmsg_len;
  int32_t  cmsg_level;
  int32_t  cmsg_type;
};

struct l_ia32_timespec32 {
  int32_t tv_sec;
  int32_t tv_nsec;
};

struct l_ia32_timespec64 {
  int64_t tv_sec;
  int64_t tv_nsec;
} __attribute__((packed, aligned(4)));

#define L_IA32_UTIME_NOW  ((1LL << 30) - 1LL)
#define L_IA32_UTIME_OMIT ((1LL << 30) - 2LL)

struct l_ia32_timeval32 {
  int32_t tv_sec;
  int32_t tv_usec;
};

struct l_ia32_itimerval32 {
  struct l_ia32_timeval32 it_interval;
  struct l_ia32_timeval32 it_value;
};

struct l_ia32_rlimit32 {
  uint32_t rlim_cur;
  uint32_t rlim_max;
};

struct l_ia32_rusage32 {
  struct l_ia32_timeval32 ru_utime;
  struct l_ia32_timeval32 ru_stime;
  int32_t ru_maxrss;
  int32_t ru_ixrss;
  int32_t ru_idrss;
  int32_t ru_isrss;
  int32_t ru_minflt;
  int32_t ru_majflt;
  int32_t ru_nswap;
  int32_t ru_inblock;
  int32_t ru_oublock;
  int32_t ru_msgsnd;
  int32_t ru_msgrcv;
  int32_t ru_nsignals;
  int32_t ru_nvcsw;
  int32_t ru_nivcsw;
};

struct l_ia32_flock {
  int16_t l_type;
  int16_t l_whence;
  int32_t l_start;
  int32_t l_len;
  int32_t l_pid;
};

struct l_ia32_flock64 {
  int16_t l_type;
  int16_t l_whence;
  int64_t l_start;
  int64_t l_len;
  int32_t l_pid;
} __attribute__((packed, aligned(4)));

struct l_ia32_epoll_event {
  uint32_t events;
  uint64_t data;
} __attribute__((packed, aligned(4)));

struct l_ia32_sysinfo {
  int32_t  uptime;
  uint32_t loads[3];
  uint32_t totalram;
  uint32_t freeram;
  uint32_t sharedram;
  uint32_t bufferram;
  uint32_t totalswap;
  uint32_t freeswap;
  uint16_t procs;
  uint16_t pad;
  uint32_t totalhigh;
  uint32_t freehigh;
  uint32_t mem_unit;
  uint8_t  _f[8];
};

struct l_ia32_ipc_kludge {
  uint32_t msgp;
  int32_t  msgtyp;
};

struct l_ia32_sigaction {
  uint32_t l_sa_handler;
  uint32_t l_sa_mask;
  uint32_t l_sa_flags;
  uint32_t l_sa_restorer;
};

struct l_ia32_rt_sigaction {
  uint32_t l_sa_handler;
  uint32_t l_sa_flags;
  uint32_t l_sa_restorer;
  uint32_t l_sa_mask[2];
};

struct l_ia32_stack32 {
  uint32_t ss_sp;
  int32_t  ss_flags;
  uint32_t ss_size;
};

struct l_ia32_sigcontext {
  uint16_t gs, __gsh;
  uint16_t fs, __fsh;
  uint16_t es, __esh;
  uint16_t ds, __dsh;
  uint32_t di;
  uint32_t si;
  uint32_t bp;
  uint32_t sp;
  uint32_t bx;
  uint32_t dx;
  uint32_t cx;
  uint32_t ax;
  uint32_t trapno;
  uint32_t err;
  uint32_t ip;
  uint16_t cs, __csh;
  uint32_t flags;
  uint32_t sp_at_signal;
  uint16_t ss, __ssh;
  uint32_t fpstate;
  uint32_t oldmask;
  uint32_t cr2;
};

struct l_ia32_ucontext {
  uint32_t                 uc_flags;
  uint32_t                 uc_link;
  struct l_ia32_stack32    uc_stack;
  struct l_ia32_sigcontext uc_mcontext;
  uint32_t                 uc_sigmask[2];
};

struct l_ia32_siginfo {
  int32_t si_signo;
  int32_t si_errno;
  int32_t si_code;
  uint32_t _fields[29];
};

struct l_ia32_fpreg {
  uint16_t significand[4];
  uint16_t exponent;
};

struct l_ia32_fpxreg {
  uint16_t significand[4];
  uint16_t exponent;
  uint16_t padding[3];
};

struct l_ia32_xmmreg {
  uint32_t element[4];
};

struct l_ia32_fpx_sw_bytes {
  uint32_t magic1;
  uint32_t extended_size;
  uint64_t xfeatures;
  uint32_t xstate_size;
  uint32_t padding[7];
};

struct l_ia32_fpstate {
  uint32_t            cw;
  uint32_t            sw;
  uint32_t            tag;
  uint32_t            ipoff;
  uint32_t            cssel;
  uint32_t            dataoff;
  uint32_t            datasel;
  struct l_ia32_fpreg _st[8];
  uint16_t            status;
  uint16_t            magic;
  uint32_t            _fxsr_env[6];
  uint32_t            mxcsr;
  uint32_t            reserved;
  struct l_ia32_fpxreg _fxsr_st[8];
  struct l_ia32_xmmreg _xmm[8];
  uint32_t            padding1[44];
  uint32_t            padding2[12];
};

struct l_ia32_sigframe {
  uint32_t                 pretcode;
  int32_t                  sig;
  struct l_ia32_sigcontext sc;
  struct l_ia32_fpstate    fpstate;
  uint32_t                 extramask;
  uint8_t                  retcode[8];
};

struct l_ia32_rt_sigframe {
  uint32_t               pretcode;
  int32_t                sig;
  uint32_t               pinfo;
  uint32_t               puc;
  struct l_ia32_siginfo  info;
  struct l_ia32_ucontext uc;
  uint8_t                retcode[8];
  struct l_ia32_fpstate  fpstate;
};

/* Helper: encode a 32-bit base/limit/flags user_desc into an 8-byte x86 GDT
 * descriptor. Returns 0 (null descriptor) when seg_not_present or empty. */
static inline uint64_t l_ia32_encode_user_desc(const struct l_ia32_user_desc *d) {
  if (!d) return 0;
  uint32_t flags = d->flags;
  if ((flags & L_UD_SEG_NOT_PRESENT) || (d->base_addr == 0 && d->limit == 0 && flags == 0))
    return 0;
  uint64_t desc = 0;
  uint32_t base = d->base_addr;
  uint32_t limit = d->limit & 0xFFFFFu;
  uint8_t contents = (uint8_t)((flags & L_UD_CONTENTS_MASK) >> L_UD_CONTENTS_SHIFT);
  uint8_t type = 0x10u; /* S=1 (code/data) */
  /* Type nibble: A=1 (accessed) | E/C/W/R bits */
  if (contents == 2u) {
    /* code segment: X=1, R=!(read_exec_only) */
    type |= 0x09u | ((flags & L_UD_READ_EXEC_ONLY) ? 0u : 0x02u);
  } else {
    /* data segment: W=!(read_exec_only), ED=(contents==1) */
    type |= 0x01u | ((flags & L_UD_READ_EXEC_ONLY) ? 0u : 0x02u) | ((contents == 1u) ? 0x04u : 0u);
  }
  uint8_t access = (uint8_t)(type | (3u << 5) | 0x80u); /* DPL=3, P=1 */
  uint8_t gran = (uint8_t)(((flags & L_UD_USEABLE) ? 0x10u : 0u) |
                           ((flags & L_UD_SEG_32BIT) ? 0x40u : 0u) |
                           ((flags & L_UD_LIMIT_IN_PAGES) ? 0x80u : 0u) |
                           ((limit >> 16) & 0x0Fu));
  desc |= (uint64_t)(limit & 0xFFFFu);
  desc |= (uint64_t)(base & 0xFFFFFFu) << 16;
  desc |= (uint64_t)access << 40;
  desc |= (uint64_t)gran << 48;
  desc |= (uint64_t)((base >> 24) & 0xFFu) << 56;
  return desc;
}

static inline int l_ia32_user_desc_empty(const struct l_ia32_user_desc *d) {
  if (!d) return 1;
  uint32_t f = d->flags & ~L_UD_USEABLE;
  return (d->base_addr == 0 && d->limit == 0 &&
          (f == 0 || (f & L_UD_SEG_NOT_PRESENT) != 0));
}

#endif /* HOBBYOS_LINUX_IA32_H */
