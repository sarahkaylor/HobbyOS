#ifndef LINUX_COMPAT_H
#define LINUX_COMPAT_H

/*
 * Linux x86_64 ABI compat layer — dispatch contract (docs/linux-abi.md).
 *
 * WHY THIS FILE EXISTS
 * --------------------
 * The compat layer began as a number-translation switch inside
 * src/kernel/arch/x64/trap.c (GB-014): Linux numbers are rewritten to the
 * HobbyOS numbers and the native handlers do the work.  That shape cannot scale
 * to a real Linux program (an X11 client, an SDL game) because most of the
 * surface has no native equivalent with the same semantics, and because every
 * addition would edit the same hot function.  It also cannot be developed by
 * parallel lanes: one shared switch is a guaranteed merge conflict.
 *
 * So: a syscall-number -> handler TABLE, split across one file per subsystem.
 * Each subsystem file defines its own array and nothing else, which means a
 * lane that adds "sockets" or "mmap" never edits a file another lane owns:
 *
 *   src/kernel/linux_compat.c      dispatcher + tracer + user-copy helpers
 *   src/kernel/linux_compat_fd.c   l_tab_fd[]    descriptors, sockets, poll
 *   src/kernel/linux_compat_mem.c  l_tab_mem[]   mmap/brk/mprotect
 *   src/kernel/linux_compat_proc.c l_tab_proc[]  signals, identity, stat, time
 *   src/kernel/linux_compat_misc.c l_tab_misc[]  (spare; first-come)
 *
 * The tables are WEAK symbols, so a missing subsystem file is simply an absent
 * table (NULL), not a link error: the tree stays buildable while lanes land in
 * any order, and the dispatcher skips what is not there yet.
 *
 * CONTRACT
 * --------
 *  - A handler returns 1 after writing tf->regs[0] (the Linux return value:
 *    >= 0 success, -errno in [-4095,-1] on failure).  It returns 0 to say
 *    "I do not handle this number", and the dispatcher falls through to the
 *    next table and finally to the legacy switch in trap.c.
 *  - A handler that BLOCKS must block through the scheduler (the native
 *    syscalls do); it must never spin.  The 30-second deadlock law applies.
 *  - Numbers come from src/include/linux_syscall.h, never from memory.  An
 *    unhandled number is -ENOSYS (38) and prints one [LCOMPAT] record so the
 *    next run names the wall instead of hiding it.
 *  - Arguments are Linux's: (rdi, rsi, rdx, r10, r8, r9) == regs[5,4,3,9,7,8].
 *    Use l_arg(), never a hand-written index.
 */

#include <stdint.h>

#include "arch/trap.h"

struct process;

#ifdef __x86_64__
/* x86_64 Linux argument register order as the x64 trap frame stores it:
   rax=[0], and (rdi,rsi,rdx,r10,r8,r9) = regs[5],regs[4],regs[3],regs[9],
   regs[7],regs[8] -- the same scatter sys_mmap6 and compat_clone already use.
   For IA-32 int $0x80 (tf->vector == 0x85u), Linux passes zero-extended
   32-bit (ebx,ecx,edx,esi,edi,ebp) = regs[1,2,3,4,5,6]. */
static inline uint64_t l_arg(struct trap_frame *tf, int i) {
  if (!tf || i < 0 || i >= 6) return 0;
  if (tf->vector == 0x85u) {
    static const unsigned char idx32[6] = {1, 2, 3, 4, 5, 6};
    return (uint64_t)(uint32_t)tf->regs[idx32[i]];
  }
  static const unsigned char idx[6] = {5, 4, 3, 9, 7, 8};
  return tf->regs[idx[i]];
}

static inline uint64_t l_user_sp(struct trap_frame *tf) {
  return tf->lr;
}

/* Open-flag translation between Linux ABI and HobbyOS native VFS (fs.c /
 * ext2_vfs.c / tmpfs.c expect O_DIRECTORY=0x10000, O_NOFOLLOW=0x20000).
 * x86_64 already matches native bit positions; identity. */
static inline int l_open_flags_to_kernel(int flags) {
  if (flags & 010000000 /* L_O_PATH */)
    return flags & (010000000 | 02000000 | 0x10000 | 0x20000);
  return flags;
}
static inline int l_open_flags_from_kernel(int flags) { return flags; }
#else
/* AArch64 Linux argument register order: x8 = nr, x0..x5 = args 0..5, x0 = ret. */
static inline uint64_t l_arg(struct trap_frame *tf, int i) {
  return (i >= 0 && i < 6) ? tf->regs[i] : 0;
}

extern uint64_t arch_get_user_sp(void);
static inline uint64_t l_user_sp(struct trap_frame *tf) {
  (void)tf;
  return arch_get_user_sp();
}

/* AArch64 Linux open(2) flags diverge from x86_64/HobbyOS native VFS:
 *   AArch64: O_DIRECTORY=0x4000, O_NOFOLLOW=0x8000, O_DIRECT=0x10000, O_LARGEFILE=0x20000
 *   Native:  O_DIRECTORY=0x10000, O_NOFOLLOW=0x20000
 * Translate at the Linux-compat boundary so fs.c / ext2_vfs.c / tmpfs.c remain
 * OS-neutral and O_DIRECT never aliases O_DIRECTORY. */
static inline int l_open_flags_to_kernel(int flags) {
  if (flags & 010000000 /* L_O_PATH */)
    flags &= (010000000 | 02000000 | 0x4000 | 0x8000);
  int out = flags & ~(0x4000 | 0x8000 | 0x10000 | 0x20000);
  if (flags & 0x4000) out |= 0x10000; /* AArch64 O_DIRECTORY -> kernel O_DIRECTORY */
  if (flags & 0x8000) out |= 0x20000; /* AArch64 O_NOFOLLOW  -> kernel O_NOFOLLOW  */
  return out;
}

static inline int l_open_flags_from_kernel(int flags) {
  int out = flags & ~(0x4000 | 0x8000 | 0x10000 | 0x20000);
  if (flags & 0x10000) out |= 0x4000; /* kernel O_DIRECTORY -> AArch64 O_DIRECTORY */
  if (flags & 0x20000) out |= 0x8000; /* kernel O_NOFOLLOW  -> AArch64 O_NOFOLLOW  */
  return out;
}
#endif

/* int64 view of an argument (a pointer or a signed value). */
static inline int64_t l_argi(struct trap_frame *tf, int i) {
  return (int64_t)l_arg(tf, i);
}

/* 1 = handled (tf->regs[0] written), 0 = not handled by this entry. */
typedef int (*l_sys_fn)(struct process *p, struct trap_frame *tf);

struct l_sysent {
  int nr;            /* Linux x86_64 syscall number (linux_syscall.h) */
  l_sys_fn fn;
  const char *name;  /* short name for the [LCOMPAT] tracer */
};

/* Every table ends with this; fn == 0 is the only sentinel (nr 0 is `read`). */
#define L_SYSENT_END { -1, 0, 0 }

int linux_compat_dispatch(struct process *p, struct trap_frame *tf, uint64_t nr);

/* One console record per (process, number) when nothing handles a number, plus
   a global cap so a spinning guest cannot flood the serial log.  Called from
   trap.c's compat default arm; safe on any CPU (single uart_puts record). */
void linux_compat_unhandled(struct process *p, uint64_t nr, uint64_t rip,
                            uint64_t rdi);

#ifdef RW_TRACE_MEM
/* Diagnostic (make RW_TRACE_MEM=1): one compact row per memory syscall with the
   six raw arguments and the return value.  Called from the dispatcher, so no
   handler needs a second exit path.  Cap is inside the implementation. */
void l_mem_trace(const char *name, struct process *p, uint64_t a0, uint64_t a1,
                 uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                 int64_t ret);
#endif

/* --- user-memory helpers -------------------------------------------------
 * All return 0 on success, -EFAULT on a bad or unmapped user range.  They are
 * the ONLY sanctioned way for a compat handler to touch guest memory: the
 * addresses arrive from an untrusted process and the v2 address space can have
 * holes (vm_range_ok walks it). */
int l_user_ok(struct process *p, uint64_t ptr, uint64_t len, int write);
int l_copy_from_user(struct process *p, void *kdst, uint64_t usrc, uint64_t len);
int l_copy_to_user(struct process *p, uint64_t udst, const void *ksrc,
                   uint64_t len);
/* NUL-terminated string, at most cap-1 bytes copied; -ENAMETOOLONG if the
   guest string does not terminate inside cap. */
int l_copy_cstr(struct process *p, char *kdst, uint64_t usrc, uint64_t cap);

/* Resolve a (dirfd, user_path) pair into a canonical absolute VFS path in
   `abs` (up to `cap` bytes).  Supports AT_FDCWD, absolute paths, and real
   directory fds via file_path_of().  Returns 0 on success, or -errno
   (-EFAULT, -ENOENT for "", -EBADF, -ENOTDIR, -ENAMETOOLONG). */
int l_resolve_at_path(struct process *p, int dirfd, uint64_t upath,
                      char *abs, uint64_t cap);
int l_resolve_at_path_ex(struct process *p, int dirfd, uint64_t upath,
                         int follow_magic, char *abs, uint64_t cap);

/* struct timespec (16 B: tv_sec, tv_nsec) -> milliseconds, rounded up.
   Returns -EINVAL for a negative or absurd timespec. */
int l_timespec_to_ms(struct process *p, uint64_t uts, int64_t *out_ms);
/* C1-k6: the same in microseconds, rounded up; never clamps a relative wait. */
int l_timespec_to_us(struct process *p, uint64_t uts, int64_t *out_us);

/* Park the caller until `deadline_us` (timer_get_us base) with the syscall
 * rewound: it re-executes on wake, so a subsystem's bounded retry loop (SysV
 * semop) never spins.  A signal wake returns -EINTR through the entry check. */
void linux_compat_park_retry(struct trap_frame *tf, uint64_t deadline_us,
                             int nr);

/* --- M6/L33: pending-signal query for a blocking compat syscall ---------
 * Returns the first signal this thread would take right now: pending on the
 * thread or its group anchor, not blocked by the thread's mask, and not
 * SIG_IGN.  Returns 0 when none.  A blocking syscall uses it at entry
 * (Linux's "signal_pending" check) so a signal that arrived while the
 * program was still running never sleeps through the park. */
int linux_compat_sig_deliverable(struct process *p);

#endif /* LINUX_COMPAT_H */

/* GB-308: flush the pages this process has mapped from one FAT16 file. */
struct process;
struct trap_frame;
int l_mem_fsync_file(struct process *p, uint16_t cl, uint32_t sz,
                     struct trap_frame *tf);
