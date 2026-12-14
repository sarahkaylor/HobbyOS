/*
 * Host unit test: verify Linux IA-32 UAPI struct sizes/offsets, syscall
 * numbers, and x86 GDT descriptor encoding in src/include/linux_ia32.h.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

#include "linux_ia32.h"

#define CHECK(cond) do {                                                     \
  if (!(cond)) {                                                             \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
    return 1;                                                                \
  }                                                                          \
} while (0)

#define CHECK_SZ(T, N) CHECK(sizeof(T) == (size_t)(N))
#define CHECK_OFF(T, F, N) CHECK(offsetof(T, F) == (size_t)(N))

int main(void) {
  /* Struct sizes verified against clang -m32 on Debian 13 (i386-linux-gnu) */
  CHECK_SZ(struct l_ia32_stat, 64);
  CHECK_SZ(struct l_ia32_stat64, 96);
  CHECK_OFF(struct l_ia32_stat64, st_dev, 0);
  CHECK_OFF(struct l_ia32_stat64, __st_ino, 12);
  CHECK_OFF(struct l_ia32_stat64, st_mode, 16);
  CHECK_OFF(struct l_ia32_stat64, st_uid, 24);
  CHECK_OFF(struct l_ia32_stat64, st_rdev, 32);
  CHECK_OFF(struct l_ia32_stat64, st_size, 44);
  CHECK_OFF(struct l_ia32_stat64, st_blksize, 52);
  CHECK_OFF(struct l_ia32_stat64, st_blocks, 56);
  CHECK_OFF(struct l_ia32_stat64, l_st_atime, 64);
  CHECK_OFF(struct l_ia32_stat64, l_st_mtime, 72);
  CHECK_OFF(struct l_ia32_stat64, l_st_ctime, 80);
  CHECK_OFF(struct l_ia32_stat64, st_ino, 88);

  CHECK_SZ(struct l_ia32_statfs, 64);
  CHECK_SZ(struct l_ia32_statfs64, 84);
  CHECK_OFF(struct l_ia32_statfs64, f_blocks, 8);
  CHECK_OFF(struct l_ia32_statfs64, f_fsid, 48);
  CHECK_OFF(struct l_ia32_statfs64, f_spare, 68);

  CHECK_SZ(struct l_ia32_user_desc, 16);
  CHECK_SZ(struct l_ia32_mmap_arg_struct, 24);
  CHECK_SZ(struct l_ia32_iovec, 8);
  CHECK_SZ(struct l_ia32_msghdr, 28);
  CHECK_SZ(struct l_ia32_cmsghdr, 12);
  CHECK_SZ(struct l_ia32_timespec32, 8);
  CHECK_SZ(struct l_ia32_timespec64, 16);
  CHECK_SZ(struct l_ia32_timeval32, 8);
  CHECK_SZ(struct l_ia32_rlimit32, 8);
  CHECK_SZ(struct l_ia32_rusage32, 72);
  CHECK_SZ(struct l_ia32_flock, 16);
  CHECK_SZ(struct l_ia32_flock64, 24);
  CHECK_OFF(struct l_ia32_flock64, l_start, 4);
  CHECK_OFF(struct l_ia32_flock64, l_len, 12);
  CHECK_OFF(struct l_ia32_flock64, l_pid, 20);
  CHECK_SZ(struct l_ia32_epoll_event, 12);
  CHECK_OFF(struct l_ia32_epoll_event, data, 4);
  CHECK_SZ(struct l_ia32_sysinfo, 64);
  CHECK_OFF(struct l_ia32_sysinfo, totalram, 16);
  CHECK_OFF(struct l_ia32_sysinfo, mem_unit, 52);
  CHECK_SZ(struct l_ia32_ipc_kludge, 8);

  CHECK_SZ(struct l_ia32_sigaction, 16);
  CHECK_SZ(struct l_ia32_rt_sigaction, 20);
  CHECK_SZ(struct l_ia32_stack32, 12);
  CHECK_SZ(struct l_ia32_siginfo, 128);
  CHECK_SZ(struct l_ia32_sigcontext, 88);
  CHECK_OFF(struct l_ia32_sigcontext, gs, 0);
  CHECK_OFF(struct l_ia32_sigcontext, fs, 4);
  CHECK_OFF(struct l_ia32_sigcontext, es, 8);
  CHECK_OFF(struct l_ia32_sigcontext, ds, 12);
  CHECK_OFF(struct l_ia32_sigcontext, ip, 56);
  CHECK_OFF(struct l_ia32_sigcontext, cs, 60);
  CHECK_OFF(struct l_ia32_sigcontext, flags, 64);
  CHECK_OFF(struct l_ia32_sigcontext, sp_at_signal, 68);
  CHECK_OFF(struct l_ia32_sigcontext, ss, 72);
  CHECK_OFF(struct l_ia32_sigcontext, fpstate, 76);
  CHECK_OFF(struct l_ia32_sigcontext, oldmask, 80);
  CHECK_OFF(struct l_ia32_sigcontext, cr2, 84);
  CHECK_SZ(struct l_ia32_fpstate, 624);
  CHECK_SZ(struct l_ia32_ucontext, 116);
  CHECK_OFF(struct l_ia32_ucontext, uc_mcontext, 20);
  CHECK_OFF(struct l_ia32_ucontext, uc_sigmask, 108);

  /* Key Gate S0 §5.2 + glibc 2.41 IA-32 syscall numbers */
  CHECK(L_IA32_SYS_exit == 1);
  CHECK(L_IA32_SYS_read == 3);
  CHECK(L_IA32_SYS_write == 4);
  CHECK(L_IA32_SYS_open == 5);
  CHECK(L_IA32_SYS_waitpid == 7);
  CHECK(L_IA32_SYS_execve == 11);
  CHECK(L_IA32_SYS_brk == 45);
  CHECK(L_IA32_SYS_mmap == 90);
  CHECK(L_IA32_SYS_socketcall == 102);
  CHECK(L_IA32_SYS_wait4 == 114);
  CHECK(L_IA32_SYS_ipc == 117);
  CHECK(L_IA32_SYS_sigreturn == 119);
  CHECK(L_IA32_SYS_clone == 120);
  CHECK(L_IA32_SYS__llseek == 140);
  CHECK(L_IA32_SYS_readv == 145);
  CHECK(L_IA32_SYS_writev == 146);
  CHECK(L_IA32_SYS_rt_sigreturn == 173);
  CHECK(L_IA32_SYS_rt_sigaction == 174);
  CHECK(L_IA32_SYS_ugetrlimit == 191);
  CHECK(L_IA32_SYS_mmap2 == 192);
  CHECK(L_IA32_SYS_stat64 == 195);
  CHECK(L_IA32_SYS_lstat64 == 196);
  CHECK(L_IA32_SYS_fstat64 == 197);
  CHECK(L_IA32_SYS_getuid32 == 199);
  CHECK(L_IA32_SYS_getgid32 == 200);
  CHECK(L_IA32_SYS_geteuid32 == 201);
  CHECK(L_IA32_SYS_getegid32 == 202);
  CHECK(L_IA32_SYS_getresuid32 == 209);
  CHECK(L_IA32_SYS_getresgid32 == 211);
  CHECK(L_IA32_SYS_getdents64 == 220);
  CHECK(L_IA32_SYS_fcntl64 == 221);
  CHECK(L_IA32_SYS_futex == 240);
  CHECK(L_IA32_SYS_set_thread_area == 243);
  CHECK(L_IA32_SYS_get_thread_area == 244);
  CHECK(L_IA32_SYS_exit_group == 252);
  CHECK(L_IA32_SYS_clock_gettime == 265);
  CHECK(L_IA32_SYS_statfs64 == 268);
  CHECK(L_IA32_SYS_fstatfs64 == 269);
  CHECK(L_IA32_SYS_openat == 295);
  CHECK(L_IA32_SYS_fstatat64 == 300);
  CHECK(L_IA32_SYS_utimensat == 320);
  CHECK(L_IA32_SYS_pipe2 == 331);
  CHECK(L_IA32_SYS_prlimit64 == 340);
  CHECK(L_IA32_SYS_statx == 383);
  CHECK(L_IA32_SYS_clock_gettime64 == 403);
  CHECK(L_IA32_SYS_clock_getres_time64 == 406);
  CHECK(L_IA32_SYS_utimensat_time64 == 412);
  CHECK(L_IA32_SYS_futex_time64 == 422);
  CHECK(L_IA32_SYS_clone3 == 435);
  CHECK(L_IA32_UTIME_NOW == 0x3FFFFFFFLL);
  CHECK(L_IA32_UTIME_OMIT == 0x3FFFFFFELL);

  /* GDT user_desc encoding: flat 4 GiB 32-bit RW data at base 0xF7800123 */
  struct l_ia32_user_desc ud = {
    .entry_number = 38,
    .base_addr = 0xF7800123u,
    .limit = 0x000FFFFFu,
    .flags = L_UD_SEG_32BIT | L_UD_LIMIT_IN_PAGES | L_UD_USEABLE,
  };
  uint64_t gdt = l_ia32_encode_user_desc(&ud);
  CHECK((gdt & 0xFFFFu) == 0xFFFFu);                 /* limit[15:0] */
  CHECK(((gdt >> 16) & 0xFFFFFFu) == 0x800123u);    /* base[23:0] */
  CHECK(((gdt >> 40) & 0xFFu) == 0xF3u);            /* P=1, DPL=3, S=1, RW+A */
  CHECK(((gdt >> 48) & 0xFFu) == 0xDFu);            /* G=1, D=1, AVL=1, limit[19:16]=F */
  CHECK(((gdt >> 56) & 0xFFu) == 0xF7u);            /* base[31:24] */

  struct l_ia32_user_desc empty_ud = { .entry_number = 38, .base_addr = 0, .limit = 0, .flags = L_UD_SEG_NOT_PRESENT };
  CHECK(l_ia32_user_desc_empty(&empty_ud) == 1);
  CHECK(l_ia32_encode_user_desc(&empty_ud) == 0);

  printf("linux_ia32_abi_test: ALL CHECKS PASSED\n");
  return 0;
}
