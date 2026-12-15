#ifndef LINUX_SYSCALL_H
#define LINUX_SYSCALL_H

/*
 * GB-014 — Linux x86_64 syscall numbers for the compat layer (gaming.md §2.2 #2).
 *
 * This is the ONLY number source for the translation table.  Every value was
 * measured on a real Linux x86_64 box (tools/linux-abi/probe_abi.c) and is
 * locked by a golden host test (src/host/linux_abi_test.c against
 * tests/fixtures/abi/linux_syscalls.golden) — a typo here is a test failure, not
 * a mystery ENOENT at runtime.
 *
 * Contract (docs/linux-abi.md §2/§4):
 *  - a compat process's `syscall` traps route here by %rax, NEVER to the native
 *    HobbyOS chain (which has its own, different, numbers — src/include/syscall.h)
 *  - a number with no shim must return -ENOSYS (38).  Falling through to a native
 *    handler would silently execute a different operation with the same number.
 *  - the HobbyOS-side names are deliberately prefixed L_SYS_ so they can never be
 *    confused with the native SYS_* set in the same translation unit.
 */

/* Target selector:
 *  - ARCH=arm kernel (__aarch64__, not HOST_TEST) -> LINUX_ABI_ARM64
 *  - Host tests compiled with -DLINUX_ABI_TARGET_ARM64 -> LINUX_ABI_ARM64
 *  - ARCH=intel kernel and existing x86_64 HOST_TESTs (even on Apple Silicon
 *    macOS!) -> x86_64 ABI tables (zero drift on existing golden tests). */
#if defined(LINUX_ABI_TARGET_ARM64) || \
    (defined(__aarch64__) && !defined(HOST_TEST) && !defined(LINUX_ABI_TARGET_X86_64))
#define LINUX_ABI_ARM64 1
#endif

#ifdef LINUX_ABI_ARM64

/* --- Linux AArch64 (asm-generic) syscall numbers --------------------------
 * Every value measured from Debian 13 Trixie arm64 (linux-libc-dev 6.12.107-1)
 * via tools/linux-abi/gen_arm64_goldens.py and locked by
 * src/host/linux_arm64_abi_test.c against tests/fixtures/abi/linux_arm64_*.golden.
 * Legacy x86-only syscalls absent on AArch64 are -1 (skipped by dispatcher). */
#define L_SYS_getcwd 17
#define L_SYS_eventfd2 19
#define L_SYS_epoll_create1 20
#define L_SYS_epoll_ctl 21
#define L_SYS_epoll_pwait 22
#define L_SYS_dup 23
#define L_SYS_dup3 24
#define L_SYS_fcntl 25
#define L_SYS_inotify_init1 26
#define L_SYS_inotify_add_watch 27
#define L_SYS_inotify_rm_watch 28
#define L_SYS_ioctl 29
#define L_SYS_flock 32
#define L_SYS_mkdirat 34
#define L_SYS_unlinkat 35
#define L_SYS_symlinkat 36
#define L_SYS_linkat 37
#define L_SYS_renameat 38
#define L_SYS_statfs 43
#define L_SYS_fstatfs 44
#define L_SYS_truncate 45
#define L_SYS_ftruncate 46
#define L_SYS_fallocate 47
#define L_SYS_faccessat 48
#define L_SYS_chdir 49
#define L_SYS_fchdir 50
#define L_SYS_chroot 51
#define L_SYS_fchmod 52
#define L_SYS_fchmodat 53
#define L_SYS_fchownat 54
#define L_SYS_fchown 55
#define L_SYS_openat 56
#define L_SYS_close 57
#define L_SYS_pipe2 59
#define L_SYS_getdents64 61
#define L_SYS_lseek 62
#define L_SYS_read 63
#define L_SYS_write 64
#define L_SYS_readv 65
#define L_SYS_writev 66
#define L_SYS_pread64 67
#define L_SYS_pwrite64 68
#define L_SYS_preadv 69
#define L_SYS_pwritev 70
#define L_SYS_sendfile 71
#define L_SYS_pselect6 72
#define L_SYS_ppoll 73
#define L_SYS_signalfd4 74
#define L_SYS_splice 76
#define L_SYS_tee 77
#define L_SYS_readlinkat 78
#define L_SYS_newfstatat 79
#define L_SYS_fstat 80
#define L_SYS_fsync 82
#define L_SYS_fdatasync 83
#define L_SYS_sync_file_range 84
#define L_SYS_timerfd_create 85
#define L_SYS_timerfd_settime 86
#define L_SYS_timerfd_gettime 87
#define L_SYS_utimensat 88
#define L_SYS_capget 90
#define L_SYS_capset 91
#define L_SYS_exit 93
#define L_SYS_exit_group 94
#define L_SYS_waitid 95
#define L_SYS_set_tid_address 96
#define L_SYS_unshare 97
#define L_SYS_futex 98
#define L_SYS_set_robust_list 99
#define L_SYS_get_robust_list 100
#define L_SYS_nanosleep 101
#define L_SYS_getitimer 102
#define L_SYS_setitimer 103
#define L_SYS_timer_create 107
#define L_SYS_timer_gettime 108
#define L_SYS_timer_getoverrun 109
#define L_SYS_timer_settime 110
#define L_SYS_timer_delete 111
#define L_SYS_clock_gettime 113
#define L_SYS_clock_getres 114
#define L_SYS_clock_nanosleep 115
#define L_SYS_sched_setscheduler 119
#define L_SYS_sched_getscheduler 120
#define L_SYS_sched_getparam 121
#define L_SYS_sched_setaffinity 122
#define L_SYS_sched_getaffinity 123
#define L_SYS_sched_yield 124
#define L_SYS_sched_get_priority_max 125
#define L_SYS_sched_get_priority_min 126
#define L_SYS_sched_rr_get_interval 127
#define L_SYS_kill 129
#define L_SYS_tkill 130
#define L_SYS_tgkill 131
#define L_SYS_sigaltstack 132
#define L_SYS_rt_sigsuspend 133
#define L_SYS_rt_sigaction 134
#define L_SYS_rt_sigprocmask 135
#define L_SYS_rt_sigpending 136
#define L_SYS_rt_sigtimedwait 137
#define L_SYS_rt_sigreturn 139
#define L_SYS_setpriority 140
#define L_SYS_getpriority 141
#define L_SYS_setregid 143
#define L_SYS_setgid 144
#define L_SYS_setreuid 145
#define L_SYS_setuid 146
#define L_SYS_setresuid 147
#define L_SYS_getresuid 148
#define L_SYS_setresgid 149
#define L_SYS_getresgid 150
#define L_SYS_setfsuid 151
#define L_SYS_setfsgid 152
#define L_SYS_times 153
#define L_SYS_setpgid 154
#define L_SYS_getpgid 155
#define L_SYS_getsid 156
#define L_SYS_setsid 157
#define L_SYS_getgroups 158
#define L_SYS_setgroups 159
#define L_SYS_uname 160
#define L_SYS_getrlimit 163
#define L_SYS_setrlimit 164
#define L_SYS_getrusage 165
#define L_SYS_umask 166
#define L_SYS_prctl 167
#define L_SYS_getcpu 168
#define L_SYS_gettimeofday 169
#define L_SYS_getpid 172
#define L_SYS_getppid 173
#define L_SYS_getuid 174
#define L_SYS_geteuid 175
#define L_SYS_getgid 176
#define L_SYS_getegid 177
#define L_SYS_gettid 178
#define L_SYS_sysinfo 179
#define L_SYS_semget 190
#define L_SYS_semctl 191
#define L_SYS_semtimedop 192
#define L_SYS_semop 193
#define L_SYS_shmget 194
#define L_SYS_shmctl 195
#define L_SYS_shmat 196
#define L_SYS_shmdt 197
#define L_SYS_socket 198
#define L_SYS_socketpair 199
#define L_SYS_bind 200
#define L_SYS_listen 201
#define L_SYS_accept 202
#define L_SYS_connect 203
#define L_SYS_getsockname 204
#define L_SYS_getpeername 205
#define L_SYS_sendto 206
#define L_SYS_recvfrom 207
#define L_SYS_setsockopt 208
#define L_SYS_getsockopt 209
#define L_SYS_shutdown 210
#define L_SYS_sendmsg 211
#define L_SYS_recvmsg 212
#define L_SYS_brk 214
#define L_SYS_munmap 215
#define L_SYS_mremap 216
#define L_SYS_clone 220
#define L_SYS_execve 221
#define L_SYS_mmap 222
#define L_SYS_fadvise64 223
#define L_SYS_mprotect 226
#define L_SYS_msync 227
#define L_SYS_mlock 228
#define L_SYS_munlock 229
#define L_SYS_mincore 232
#define L_SYS_madvise 233
#define L_SYS_accept4 242
#define L_SYS_recvmmsg 243
#define L_SYS_wait4 260
#define L_SYS_prlimit64 261
#define L_SYS_setns 268
#define L_SYS_sendmmsg 269
#define L_SYS_renameat2 276
#define L_SYS_seccomp 277
#define L_SYS_getrandom 278
#define L_SYS_memfd_create 279
#define L_SYS_execveat 281
#define L_SYS_membarrier 283
#define L_SYS_copy_file_range 285
#define L_SYS_statx 291
#define L_SYS_rseq 293
#define L_SYS_pidfd_open 434
#define L_SYS_clone3 435
#define L_SYS_close_range 436
#define L_SYS_openat2 437
#define L_SYS_faccessat2 439
#define L_SYS_process_madvise 440
#define L_SYS_mount_setattr 442
#define L_SYS_epoll_pwait2 441
#define L_SYS_fchmodat2 452

/* Legacy x86-only syscalls absent from AArch64 asm-generic (<asm/unistd.h>). */
#define L_SYS_open (-1)
#define L_SYS_stat (-1)
#define L_SYS_lstat (-1)
#define L_SYS_poll (-1)
#define L_SYS_access (-1)
#define L_SYS_pipe (-1)
#define L_SYS_select (-1)
#define L_SYS_dup2 (-1)
#define L_SYS_pause (-1)
#define L_SYS_alarm (-1)
#define L_SYS_fork (-1)
#define L_SYS_vfork (-1)
#define L_SYS_rename (-1)
#define L_SYS_mkdir (-1)
#define L_SYS_rmdir (-1)
#define L_SYS_creat (-1)
#define L_SYS_link (-1)
#define L_SYS_unlink (-1)
#define L_SYS_readlink (-1)
#define L_SYS_chmod (-1)
#define L_SYS_arch_prctl (-1)
#define L_SYS_time (-1)
#define L_SYS_epoll_create (-1)
#define L_SYS_epoll_wait (-1)
#define L_SYS_signalfd (-1)
#define L_SYS_eventfd (-1)
#define L_SYS_getpgrp (-1)

#define L_SYS_MAX_KNOWN 452

#else /* x86_64 */

/* --- files & descriptors -------------------------------------------------- */
#define L_SYS_read 0
#define L_SYS_write 1
#define L_SYS_open 2
#define L_SYS_close 3
#define L_SYS_stat 4
#define L_SYS_fstat 5
#define L_SYS_lstat 6
#define L_SYS_poll 7
#define L_SYS_lseek 8
#define L_SYS_mmap 9
#define L_SYS_mprotect 10
#define L_SYS_munmap 11
#define L_SYS_brk 12
#define L_SYS_ioctl 16
#define L_SYS_pread64 17
#define L_SYS_pwrite64 18
#define L_SYS_readv 19
#define L_SYS_writev 20
#define L_SYS_access 21
#define L_SYS_pipe 22
#define L_SYS_select 23
#define L_SYS_sched_yield 24
#define L_SYS_mremap 25
#define L_SYS_msync 26
#define L_SYS_mincore 27
#define L_SYS_madvise 28
#define L_SYS_dup 32
#define L_SYS_dup2 33
#define L_SYS_pause 34
#define L_SYS_nanosleep 35
#define L_SYS_getitimer 36
#define L_SYS_alarm 37
#define L_SYS_setitimer 38

/* --- POSIX timers and timerfd ---------------------------------------------
 * Measured against the x86_64 ABI (tools/linux-abi + src/user/linux_probe_timers.c
 * agrees with the host row for row): 222..226 are timer_create..timer_delete,
 * 283/286/287 are timerfd_create/settime/gettime.  Nothing in the tree defined
 * these before L49, so every one of them answered ENOSYS. */
#define L_SYS_timer_create 222
#define L_SYS_timer_settime 223
#define L_SYS_timer_gettime 224
#define L_SYS_timer_getoverrun 225
#define L_SYS_timer_delete 226
#define L_SYS_timerfd_create 283
#define L_SYS_timerfd_settime 286
#define L_SYS_timerfd_gettime 287

/* --- sockets: the AF_UNIX transport an X11 client (libX11's Xtrans) talks
 * over.  The numbers are the x86_64 ones (probe-measured, docs/linux-abi.md
 * §4): 41..55 are one contiguous run, accept4 is 288 and the msg-passing
 * pair is 46/47.  The handlers live in src/kernel/linux_compat_fd.c and
 * translate onto the native unix-socket engine (src/kernel/unix.c) — they
 * are not a second socket stack. */
#define L_SYS_socket 41
#define L_SYS_connect 42
#define L_SYS_accept 43
#define L_SYS_sendto 44
#define L_SYS_recvfrom 45
#define L_SYS_sendmsg 46
#define L_SYS_recvmsg 47
#define L_SYS_shutdown 48
#define L_SYS_bind 49
#define L_SYS_listen 50
#define L_SYS_getsockname 51
#define L_SYS_getpeername 52
#define L_SYS_socketpair 53
#define L_SYS_setsockopt 54
#define L_SYS_getsockopt 55
#define L_SYS_accept4 288

/* --- process / scheduling ------------------------------------------------- */
#define L_SYS_getpid 39
#define L_SYS_clone 56
#define L_SYS_fork 57
#define L_SYS_vfork 58
#define L_SYS_execve 59
#define L_SYS_execveat 322 /* cp/exec */
#define L_SYS_exit 60
#define L_SYS_wait4 61
#define L_SYS_kill 62
#define L_SYS_uname 63
#define L_SYS_fcntl 72
#define L_SYS_fsync 74
#define L_SYS_fdatasync 75
#define L_SYS_getcwd 79
#define L_SYS_chdir 80
#define L_SYS_rename 82
#define L_SYS_mkdir 83
#define L_SYS_rmdir 84
#define L_SYS_creat 85
#define L_SYS_link 86
#define L_SYS_unlink 87
#define L_SYS_readlink 89
#define L_SYS_chmod 90
#define L_SYS_fchmod 91
/* fchown(2): glibc's ld.so and libc startup chown nothing, but portable code
   that copies a tree (tar/cp -p) reaches it; FAT16 carries no owner, so the
   handler validates the fd and reports the truth (see linux_compat_fd.c). */
#define L_SYS_fchown 93
#define L_SYS_umask 95
#define L_SYS_gettimeofday 96
#define L_SYS_getrlimit 97
#define L_SYS_getrusage 98
#define L_SYS_sysinfo 99
#define L_SYS_times 100
#define L_SYS_getuid 102
#define L_SYS_getgid 104
#define L_SYS_setuid 105
#define L_SYS_setgid 106
#define L_SYS_geteuid 107
#define L_SYS_getegid 108
#define L_SYS_setpgid 109
#define L_SYS_getppid 110
/* glibc 2.31's ld.so/libc startup asks about its job control context: setsid
   (112), getpgid (121), getsid (124).  HobbyOS has one process group per
   spawn tree and no session layer, so the handlers translate onto the group
   anchor (process_group) and SAY SO in linux_compat_proc.c rather than
   growing a second, fake pgid table. */
#define L_SYS_setsid 112
#define L_SYS_setreuid 113
#define L_SYS_setregid 114
#define L_SYS_getgroups 115
#define L_SYS_setgroups 116
#define L_SYS_setresuid 117
#define L_SYS_getresuid 118
#define L_SYS_setresgid 119
#define L_SYS_getresgid 120
#define L_SYS_getpgid 121
#define L_SYS_setfsuid 122
#define L_SYS_setfsgid 123
#define L_SYS_getsid 124
#define L_SYS_capget 125
#define L_SYS_capset 126
/* sigaltstack(2) and setrlimit(2) sit in the same 100..200 band as the rest
   of the identity/limit rows on x86_64 (131 / 160). */
#define L_SYS_sigaltstack 131
/* Nice values: the native scheduler has one priority class, so getpriority
   reports 0 (raw return 20) and setpriority accepts only the direction that
   cannot need a capability (see linux_compat_proc.c). */
#define L_SYS_getpriority 140
#define L_SYS_setpriority 141
/* prctl(2): glibc's pthreads set the 16-byte comm (PR_SET_NAME/PR_GET_NAME) and
   dumpability; Mono's crash reporter reads both.  Only the ops listed in
   linux_compat_proc.c are answered; the rest are -EINVAL, as Linux does for an
   unknown option. */
#define L_SYS_prctl 157
#define L_SYS_arch_prctl 158
#define L_SYS_setrlimit 160
#define L_SYS_chroot 161
#define L_SYS_pivot_root 155
#define L_SYS_mount 165
#define L_SYS_umount2 166
#define L_SYS_gettid 186
/* tkill(2): musl's raise() uses tkill(tid, sig), not tgkill — an ENOSYS here
   makes raise()/abort() silently do nothing. */
#define L_SYS_tkill 200
/* time(2): Mono's `mono_time_get`/DateTime fallbacks and glibc's __libc_start
   call it; an ENOSYS here is survivable but poisons every wall-clock read the
   managed layer makes (measured: one [LCOMPAT] ENOSYS nr=201 in the launch).
   Answered from the kernel's boot-anchored RTC epoch (time.c), not uptime. */
#define L_SYS_time 201
/* set_tid_address(2): musl's __init_tp stores its result as the thread id and
   pthread_join/exit paths read it back.  ENOSYS is survivable for a
   single-threaded program but leaks a negative tid into musl's own TLS, so the
   compat layer answers it (returns the process's pid). */
#define L_SYS_set_tid_address 218

/* --- threads / signals / time / ipc --------------------------------------- */
#define L_SYS_rt_sigaction 13
#define L_SYS_rt_sigprocmask 14
#define L_SYS_rt_sigreturn 15
#define L_SYS_rt_sigpending 127
#define L_SYS_futex 202
#define L_SYS_sched_setaffinity 203
#define L_SYS_sched_getaffinity 204
#define L_SYS_epoll_create 213
/* GB-020: getdents64(fd, dirp, count) — the x86_64 Linux dirent64 reader. */
#define L_SYS_getdents64 217
#define L_SYS_fadvise64 221
#define L_SYS_clock_gettime 228
#define L_SYS_rt_sigtimedwait 128
#define L_SYS_rt_sigsuspend 130
#define L_SYS_statfs 137
#define L_SYS_sched_get_priority_max 146
#define L_SYS_sched_get_priority_min 147
#define L_SYS_sched_rr_get_interval 148

#define L_SYS_sched_getparam 143
#define L_SYS_sched_setscheduler 144
#define L_SYS_sched_getscheduler 145
#define L_SYS_clock_getres 229
#define L_SYS_clock_nanosleep 230
#define L_SYS_exit_group 231
#define L_SYS_epoll_wait 232
#define L_SYS_epoll_ctl 233
#define L_SYS_tgkill 234
#define L_SYS_openat 257
#define L_SYS_mkdirat 258
#define L_SYS_newfstatat 262
#define L_SYS_unlinkat 263
#define L_SYS_renameat 264
#define L_SYS_readlinkat 267
#define L_SYS_fchmodat 268
#define L_SYS_faccessat 269
#define L_SYS_pselect6 270
#define L_SYS_ppoll 271
#define L_SYS_unshare 272
#define L_SYS_set_robust_list 273
#define L_SYS_get_robust_list 274
#define L_SYS_splice 275
#define L_SYS_tee 276
#define L_SYS_utimensat 280
#define L_SYS_epoll_pwait 281
#define L_SYS_signalfd 282
#define L_SYS_eventfd 284
#define L_SYS_fallocate 285
#define L_SYS_eventfd2 290
#define L_SYS_epoll_create1 291
#define L_SYS_dup3 292
#define L_SYS_pipe2 293
#define L_SYS_inotify_init1 294
#define L_SYS_preadv 295
#define L_SYS_pwritev 296
#define L_SYS_prlimit64 302
#define L_SYS_getcpu 309
#define L_SYS_seccomp 317
#define L_SYS_getrandom 318
#define L_SYS_memfd_create 319
/* membarrier(2): glibc's malloc() uses MEMBARRIER_CMD_PRIVATE_EXPEDITED and
   falls back to its pre-membarrier algorithm on -ENOSYS.  That fallback is the
   supported protocol (membarrier is a performance hint), and HobbyOS has no
   cross-CPU TLB/instruction-sync primitive to translate it onto, so the answer
   is deliberately -ENOSYS rather than a lie. */
#define L_SYS_membarrier 324
/* statx(2): glibc 2.31's stat()/fstatat() TRY statx first and fall back to
   newfstatat (262) on -ENOSYS.  Answering ENOSYS is the protocol, not a gap;
   the 256-byte statx layout is a second struct that would have to stay in sync
   with the 144-byte one for no caller that needs it. */
#define L_SYS_statx 332
/* rseq(2): glibc 2.31 (the pinned runtime) predates it; newer glibc registers
   and disables itself on -ENOSYS.  There is no restartable-sequence state in
   this kernel, so -ENOSYS is the honest answer. */
#define L_SYS_rseq 334
#define L_SYS_clone3 435
#define L_SYS_close_range 436
#define L_SYS_openat2 437
#define L_SYS_faccessat2 439
#define L_SYS_process_madvise 440
#define L_SYS_mount_setattr 442

/* Highest number in this table.  Numbers above it are definitionally unknown to
 * this layer and must be refused with -ENOSYS (never "assumed".) */
#define L_SYS_MAX_KNOWN 440

#endif /* LINUX_ABI_ARM64 */

/* --- arch_prctl op codes (probe-measured: ARCH_SET_FS = 0x1002) ----------- */
#define L_ARCH_SET_GS 0x1001
#define L_ARCH_SET_FS 0x1002
#define L_ARCH_GET_FS 0x1003
#define L_ARCH_GET_GS 0x1004
#define L_ARCH_GET_CPUID 0x1011

/* --- misc constants the shims need (probe-measured) ----------------------- */
#define L_AT_FDCWD (-100)
#define L_O_RDONLY 0
#define L_O_WRONLY 1
#define L_O_RDWR 2
#define L_O_CREAT 0100
#define L_O_EXCL 0200
#define L_O_TRUNC 01000
#define L_O_APPEND 02000
#define L_O_NONBLOCK 04000
#ifdef LINUX_ABI_ARM64
/* AArch64 fcntl.h diverges from x86_64 on O_DIRECTORY/O_NOFOLLOW/O_DIRECT! */
#define L_O_DIRECTORY 040000
#define L_O_NOFOLLOW  0100000
#define L_O_DIRECT    0200000
#else
#define L_O_DIRECTORY 0200000
#define L_O_NOFOLLOW  0400000
#define L_O_DIRECT    040000
#endif
#define L_O_CLOEXEC 02000000
#define L_O_PATH    010000000

/* AArch64 seccomp/signal magic constants (measured from linux/audit.h & asm/sigcontext.h) */
#ifndef L_AUDIT_ARCH_AARCH64
#define L_AUDIT_ARCH_AARCH64 0xc00000b7U
#endif
#define L_FPSIMD_MAGIC       0x46508001U
#define L_ESR_MAGIC          0x45535201U
#define L_EXTRA_MAGIC        0x45585401U

#define L_PROT_READ 0x1
#define L_PROT_WRITE 0x2
#define L_PROT_EXEC 0x4
#define L_MAP_SHARED 0x01
#define L_MAP_PRIVATE 0x02
#define L_MAP_FIXED 0x10
#define L_MAP_ANONYMOUS 0x20
/* mmap flag bits the memory lane needs and the measured set above lacks.
   Values are Linux x86_64's (sys/mman.h); MAP_NORESERVE is a no-op on
   HobbyOS (every page is demand-zero) but is recorded on the region. */
#define L_MAP_NORESERVE 0x4000
#define L_MAP_FIXED_NOREPLACE 0x100000
/* mremap(2) flags (linux/mman.h). */
#define L_MREMAP_MAYMOVE 0x01
#define L_MREMAP_FIXED 0x02

#define L_SEEK_SET 0
#define L_SEEK_CUR 1
#define L_SEEK_END 2

#define L_CLOCK_REALTIME 0
#define L_CLOCK_MONOTONIC 1

#define L_POLLIN 0x001
#define L_POLLOUT 0x004
#define L_POLLERR 0x008
#define L_POLLHUP 0x010

#define L_WNOHANG 1
#define L_WUNTRACED 2

#define L_SIG_BLOCK 0
#define L_SIG_UNBLOCK 1
#define L_SIG_SETMASK 2

#define L_TCGETS 0x5401
#define L_TCSETS 0x5402
#define L_TIOCGWINSZ 0x5413
#define L_FIONREAD 0x541B
#define L_FIONBIO 0x5421

/* --- stat mode bits (docs §3) ---------------------------------------- */
#define L_S_IFMT  0170000
#define L_S_IFREG 0100000
#define L_S_IFDIR 0040000
#define L_S_IFCHR 0020000
#define L_S_IFBLK 0060000
#define L_S_IFLNK 0120000
#define L_S_IFIFO 0010000
#define L_S_ISUID 0004000
#define L_S_ISGID 0002000

/* --- fcntl (docs §3) -------------------------------------------------- */
#define L_F_DUPFD 0
#define L_F_GETFL 3
#define L_F_SETFL 4
#define L_F_GETLK 5
#define L_F_SETLK 6
#define L_F_SETLKW 7

/* --- signal numbers + SA flags (docs §3) ------------------------------- */
#define L_SIGCHLD 17
#define L_SIGSEGV 11
#define L_SIGINT  2
#define L_SIGWINCH 28
#define L_SIGKILL 9
#define L_SIGSTOP 19
#define L_SIGSYS  31
#define L_SYS_SECCOMP 1
#define L_SA_SIGINFO 0x4
#define L_SA_RESTORER 0x04000000
#define L_SA_ONSTACK 0x08000000
#define L_SA_RESTART 0x10000000
#define L_SA_NODEFER 0x40000000
#define L_SA_RESETHAND 0x80000000U

/* --- epoll (docs §3) --------------------------------------------------- */
#ifndef L_EPOLLIN
#define L_EPOLLIN  0x1
#endif
#ifndef L_EPOLLOUT
#define L_EPOLLOUT 0x4
#endif
#ifndef L_EPOLLET
#define L_EPOLLET  0x80000000
#endif

/* --- dirent d_type (docs §3) ------------------------------------------- */
#define L_DT_REG 8
#define L_DT_DIR 4
#define L_DT_CHR 2

/* --- rlimit (docs §3) --------------------------------------------------- */
/* getrlimit/setrlimit/prlimit64 resource ids (Linux numbers).  NOFILE is the
   fd table (MAX_OPEN_FDS); STACK is the demand-paged 8 MiB main stack. */
#define L_RLIMIT_STACK 3
#define L_RLIMIT_NOFILE 7
/* RLIM_INFINITY: the "no limit" value the kernel reports for a resource it
   does not model.  0xFFFFFFFFFFFFFFFF, i.e. (rlim_t)-1. */
#define L_RLIM_INFINITY (~0ULL)

/* --- rusage who (getrusage) --------------------------------------------- */
#define L_RUSAGE_SELF 0
#define L_RUSAGE_CHILDREN (-1)

/* --- times(2): the kernel clock tick (USER_HZ on Linux x86_64) ---------- */
#define L_CLK_TCK 100

/* --- *at() flags (newfstatat / faccessat / readlinkat) ------------------ */
#define L_AT_SYMLINK_NOFOLLOW 0x100
#define L_AT_EACCESS 0x200
#define L_AT_EMPTY_PATH 0x1000
#define L_AT_RECURSIVE  0x8000

/* --- prctl(2) options and shapes (linux/prctl.h) ------------------------- */
/* Only these are answered; any other option is -EINVAL (Linux returns that for
   an unknown option rather than ENOSYS). */
#define L_PR_SET_PDEATHSIG 1
#define L_PR_GET_PDEATHSIG 2
#define L_PR_GET_DUMPABLE 3
#define L_PR_SET_DUMPABLE 4
#define L_PR_GET_KEEPCAPS 7
#define L_PR_SET_KEEPCAPS 8
#define L_PR_SET_NAME 15
#define L_PR_GET_NAME 16
#define L_PR_GET_SECCOMP 21
#define L_PR_SET_SECCOMP 22
#define L_PR_CAPBSET_READ 23
#define L_PR_CAPBSET_DROP 24
#define L_PR_SET_NO_NEW_PRIVS 38
#define L_PR_GET_NO_NEW_PRIVS 39
/* The kernel's `comm` is 16 bytes INCLUDING the NUL: PR_SET_NAME truncates to
  15 characters and PR_GET_NAME always writes all 16 bytes. */
#define L_PR_NAME_LEN 16

/* --- getpriority/setpriority `which` + nice range (sys/resource.h) ------- */
#define L_PRIO_PROCESS 0
#define L_PRIO_PGRP 1
#define L_PRIO_USER 2
#define L_NICE_MIN (-20)
#define L_NICE_MAX 19
/* Raw getpriority returns 20 - nice (range 1..40) so that -1 is unambiguous;
   the libc wrapper subtracts 20 again.  nice 0 is therefore 20 at this layer. */
#define L_PRIO_BASE 20

/* --- sched_get/setaffinity: the cpumask the kernel writes ----------------
 * Linux x86_64 caps nr_cpu_ids at 64 for the compat surface, so the kernel
 * mask is 8 bytes (one unsigned long).  A caller passes a 128-byte cpu_set_t
 * (CPU_SETSIZE 1024 bits) and the 128-byte shape is what the compat handler
 * documents/validates; see linux_compat_proc.c for why it also ZEROES the
 * guest's whole buffer instead of only the 8 bytes Linux writes. */
#define L_CPUMASK_BYTES 128
#define L_CPUMASK_KERNEL_BYTES 8
#define L_CPUMASK_MAX_CPUS 64

#define L_ELFMAG_0 0x7F

#endif /* LINUX_SYSCALL_H */
