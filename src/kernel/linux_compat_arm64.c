/*
 * src/kernel/linux_compat_arm64.c — AArch64-side Linux ABI compat table.
 *
 * Keeps all Linux-specific syscall shims OUT of src/kernel/arch/arm/trap.c.
 * On x86_64, a handful of early Linux syscalls (read, write, close, writev,
 * uname, clock_gettime, getrandom, getdents64, wait4, exit, exit_group) still
 * live in the historical fallback switch in arch/x64/trap.c, and thread/futex
 * handling lives in the x86-guarded linux_compat_thr.c.  This TU supplies the
 * clean AArch64 table (l_tab_arm64[]) for those syscalls so arch/arm/trap.c
 * stays OS-neutral (single call to linux_compat_dispatch()).
 *
 * Compiles to an empty TU on x86_64 so x86_64 behavior is byte-for-byte
 * unchanged.
 */

#include "linux_compat.h"

#ifndef __x86_64__

#include <stdint.h>

#include "arch/trap.h"
#include "errno.h"
#include "fs.h"
#include "linux_layout.h"
#include "linux_syscall.h"
#include "linux_uname.h"
#include "net.h"
#include "process.h"
#include "timer.h"
#include "vm.h"

extern uint64_t hb_clock_realtime_us(void);

static int l_a64_ret(struct trap_frame *tf, int64_t v) {
  tf->regs[0] = (uint64_t)v;
  return 1;
}

/* Rewind EL0 svc #0 PC, save context, and invoke the scheduler when a
 * blocking file op parked the caller (r == -2). */
static int l_a64_park(struct process *p, struct trap_frame *tf) {
  tf->elr -= 4;
  save_context(p, tf);
  schedule(tf, 0);
  return 1;
}

/* read(fd, buf, count) */
static int l_a64_read(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t ubuf = l_arg(tf, 1);
  int64_t n = l_argi(tf, 2);
  if (n < 0) return l_a64_ret(tf, -EINVAL);
  if (n == 0) return l_a64_ret(tf, 0);
  int r = file_read_user(p, fd, ubuf, n, tf);
  if (r == -2) return l_a64_park(p, tf);
  if (r == -1) return l_a64_ret(tf, -file_fail_errno(p, fd));
  return l_a64_ret(tf, r);
}

/* write(fd, buf, count) */
static int l_a64_write(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t ubuf = l_arg(tf, 1);
  int64_t n = l_argi(tf, 2);
  if (n < 0) return l_a64_ret(tf, -EINVAL);
  if (n == 0) return l_a64_ret(tf, 0);
  uint64_t take = (uint64_t)n;
  if (take > 0x100000ULL) take = 0x100000ULL;
  /* Materialize demand-zero/file pages before file_write() dereferences ubuf
     at EL1; a fault inside EL1 would crash instead of returning -EFAULT. */
  if (!l_user_ok(p, ubuf, take, 0) || vm_touch(p, ubuf, take, 0) != 0)
    return l_a64_ret(tf, -EFAULT);
  int r = file_write(p, fd, (const void *)(uintptr_t)ubuf, (int)take, tf);
  if (r == -2) return l_a64_park(p, tf);
  if (r == -1) return l_a64_ret(tf, -file_fail_errno(p, fd));
  return l_a64_ret(tf, r);
}

/* close(fd) */
static int l_a64_close(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  int r = file_close(p, fd);
  return l_a64_ret(tf, r < 0 ? -EBADF : r);
}

/* writev(fd, iov, iovcnt) — used by glibc/musl stdio for stdout/stderr & files */
static int l_a64_writev(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t uiov = l_arg(tf, 1);
  int cnt = (int)l_argi(tf, 2);
  if (cnt < 0 || cnt > 1024) return l_a64_ret(tf, -EINVAL);
  if (cnt == 0) return l_a64_ret(tf, 0);
  int64_t total = 0;
  for (int i = 0; i < cnt; i++) {
    linux_iovec_t iov;
    if (l_copy_from_user(p, &iov, uiov + (uint64_t)i * sizeof(iov), sizeof(iov)) != 0)
      return l_a64_ret(tf, total > 0 ? total : -EFAULT);
    if (iov.iov_len == 0) continue;
    uint64_t base = (uint64_t)(uintptr_t)iov.iov_base;
    uint64_t len = iov.iov_len;
    if (len > 0x100000ULL) len = 0x100000ULL;
    if (!l_user_ok(p, base, len, 0) || vm_touch(p, base, len, 0) != 0)
      return l_a64_ret(tf, total > 0 ? total : -EFAULT);
    int r = file_write(p, fd, (const void *)(uintptr_t)base, (int)len, tf);
    if (r == -2) {
      if (total > 0) {
        /* Already emitted earlier iovecs: cancel park and return short write
           so restart does not duplicate bytes already written. */
        process_cancel_park(p);
        return l_a64_ret(tf, total);
      }
      return l_a64_park(p, tf);
    }
    if (r < 0) {
      int err = (r == -1) ? -file_fail_errno(p, fd) : r;
      return l_a64_ret(tf, total > 0 ? total : err);
    }
    total += r;
    if ((uint64_t)r < len) break;
  }
  return l_a64_ret(tf, total);
}

/* uname(struct utsname *buf) — returns "aarch64" via linux_fill_utsname() */
static int l_a64_uname(struct process *p, struct trap_frame *tf) {
  uint64_t uptr = l_arg(tf, 0);
  if (!uptr) return l_a64_ret(tf, -EFAULT);
  linux_utsname_t u;
  linux_fill_utsname(&u);
  if (l_copy_to_user(p, uptr, &u, sizeof(u)) != 0)
    return l_a64_ret(tf, -EFAULT);
  return l_a64_ret(tf, 0);
}

/* clock_gettime(clockid_t clk, struct timespec *tp) */
static int l_a64_clock_gettime(struct process *p, struct trap_frame *tf) {
  int clk = (int)l_argi(tf, 0);
  uint64_t utp = l_arg(tf, 1);
  if (!utp) return l_a64_ret(tf, -EFAULT);
  linux_timespec_t ts;
  ts.tv_sec = 0;
  ts.tv_nsec = 0;
  if (clk == 0 /* REALTIME */ || clk == 5 /* REALTIME_COARSE */ ||
      clk == 8 /* REALTIME_ALARM */ || clk == 11 /* TAI */) {
    uint64_t us = hb_clock_realtime_us();
    ts.tv_sec = (int64_t)(us / 1000000ULL);
    ts.tv_nsec = (int64_t)((us % 1000000ULL) * 1000ULL);
  } else if (clk == 1 /* MONOTONIC */ || clk == 4 /* MONOTONIC_RAW */ ||
             clk == 6 /* MONOTONIC_COARSE */ || clk == 7 /* BOOTTIME */ ||
             clk == 9 /* BOOTTIME_ALARM */) {
    uint64_t us = timer_get_us();
    ts.tv_sec = (int64_t)(us / 1000000ULL);
    ts.tv_nsec = (int64_t)((us % 1000000ULL) * 1000ULL);
  } else if (clk == 2 /* PROCESS_CPUTIME */ || clk == 3 /* THREAD_CPUTIME */) {
    struct ho_rusage ru;
    process_rusage(p, clk == 3 ? 1 : 0, &ru);
    uint64_t us = (uint64_t)(ru.ru_utime_sec + ru.ru_stime_sec) * 1000000ULL +
                  (uint64_t)(ru.ru_utime_usec + ru.ru_stime_usec);
    ts.tv_sec = (int64_t)(us / 1000000ULL);
    ts.tv_nsec = (int64_t)((us % 1000000ULL) * 1000ULL);
  } else {
    return l_a64_ret(tf, -EINVAL);
  }
  if (l_copy_to_user(p, utp, &ts, sizeof(ts)) != 0)
    return l_a64_ret(tf, -EFAULT);
  return l_a64_ret(tf, 0);
}

/* getrandom(void *buf, size_t buflen, unsigned int flags) */
static int l_a64_getrandom(struct process *p, struct trap_frame *tf) {
  uint64_t ubuf = l_arg(tf, 0);
  uint64_t len = l_arg(tf, 1);
  uint32_t flags = (uint32_t)l_arg(tf, 2);
  if (flags & ~7u) return l_a64_ret(tf, -EINVAL);
  if (len == 0) return l_a64_ret(tf, 0);
  if (len > 65536ULL) len = 65536ULL;
  uint8_t chunk[256];
  uint64_t done = 0;
  while (done < len) {
    uint64_t take = len - done;
    if (take > sizeof(chunk)) take = sizeof(chunk);
    net_get_random_bytes(chunk, (int)take);
    if (l_copy_to_user(p, ubuf + done, chunk, take) != 0)
      return l_a64_ret(tf, done > 0 ? (int64_t)done : -EFAULT);
    done += take;
  }
  return l_a64_ret(tf, (int64_t)done);
}

/* getdents64(unsigned int fd, struct linux_dirent64 *dirp, unsigned int count) */
static int l_a64_getdents64(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t ubuf = l_arg(tf, 1);
  int64_t count = l_argi(tf, 2);
  if (count < 0) return l_a64_ret(tf, -EINVAL);
  if (count == 0) return l_a64_ret(tf, 0);
  if (count > 0x100000) count = 0x100000;
  /* Materialize demand-zero output pages writable before EL1 writes dirents. */
  if (!l_user_ok(p, ubuf, (uint64_t)count, 1) ||
      vm_touch(p, ubuf, (uint64_t)count, 1) != 0)
    return l_a64_ret(tf, -EFAULT);
  int r = file_getdents64(p, fd, (void *)(uintptr_t)ubuf, (int)count);
  return l_a64_ret(tf, r);
}

/* wait4(pid, int *wstatus, int options, struct rusage *rusage) */
static int l_a64_wait4(struct process *p, struct trap_frame *tf) {
  (void)p;
  int want_pid = (int)l_argi(tf, 0);
  uint64_t ustat = l_arg(tf, 1);
  int options = (int)l_argi(tf, 2);
  uint64_t uru = l_arg(tf, 3);
  int r = process_wait_args(tf, want_pid, (int *)(uintptr_t)ustat, options, uru);
  if (r == -2) return 1;
  return l_a64_ret(tf, r);
}

/* exit(status) — ends calling thread (or whole group if leader) */
static int l_a64_exit(struct process *p, struct trap_frame *tf) {
  uint64_t code = l_arg(tf, 0);
  if (p && p->is_thread) {
    process_thread_exit(tf, code);
  } else {
    tf->regs[0] = code;
    process_exit(tf);
  }
  return 1;
}

/* exit_group(status) — ends entire thread group */
static int l_a64_exit_group(struct process *p, struct trap_frame *tf) {
  (void)p;
  tf->regs[0] = l_arg(tf, 0);
  process_exit(tf);
  return 1;
}

/* set_robust_list(head, len) / get_robust_list(pid, head_ptr, len_ptr)
   Kept per-PID inside this Linux-compat TU (no Linux fields added to PCB). */
static uint64_t l_a64_robust_head[MAX_PROCESSES];
static uint64_t l_a64_robust_len[MAX_PROCESSES];

static int l_a64_set_robust_list(struct process *p, struct trap_frame *tf) {
  uint64_t head = l_arg(tf, 0);
  uint64_t len = l_arg(tf, 1);
  if (len != 24ULL) return l_a64_ret(tf, -EINVAL);
  if (p && p->pid >= 0 && p->pid < MAX_PROCESSES) {
    l_a64_robust_head[p->pid] = head;
    l_a64_robust_len[p->pid] = len;
  }
  return l_a64_ret(tf, 0);
}

static int l_a64_get_robust_list(struct process *p, struct trap_frame *tf) {
  int pid = (int)l_argi(tf, 0);
  uint64_t uhead = l_arg(tf, 1);
  uint64_t ulen = l_arg(tf, 2);
  struct process *t = (pid == 0) ? p : process_get_pcb(pid);
  if (!t || t->pid < 0 || t->pid >= MAX_PROCESSES) return l_a64_ret(tf, -ESRCH);
  uint64_t head = l_a64_robust_head[t->pid];
  uint64_t len = l_a64_robust_len[t->pid];
  if (l_copy_to_user(p, uhead, &head, sizeof(head)) != 0 ||
      l_copy_to_user(p, ulen, &len, sizeof(len)) != 0)
    return l_a64_ret(tf, -EFAULT);
  return l_a64_ret(tf, 0);
}

/* Phase 1 futex(uaddr, op, val, timeout, uaddr2, val3) -> native process_futex */
static int l_a64_futex(struct process *p, struct trap_frame *tf) {
  uint64_t uaddr = l_arg(tf, 0);
  int raw_op = (int)l_argi(tf, 1);
  int64_t val = (int64_t)(uint32_t)l_arg(tf, 2);
  uint64_t uto = l_arg(tf, 3);
  int cmd = raw_op & 0x7F; /* strip FUTEX_PRIVATE_FLAG (0x80) & CLOCK_REALTIME (0x100) */
  if (cmd == 0 /* FUTEX_WAIT */ || cmd == 9 /* FUTEX_WAIT_BITSET */) {
    int64_t timeout_ms = -1;
    if (uto) {
      int64_t ms = 0;
      int tr = l_timespec_to_ms(p, uto, &ms);
      if (tr != 0) return l_a64_ret(tf, tr);
      if (cmd == 9) {
        uint64_t now = (raw_op & 0x100) ? (hb_clock_realtime_us() / 1000ULL)
                                        : timer_get_ms();
        timeout_ms = ((uint64_t)ms > now) ? (int64_t)((uint64_t)ms - now) : 0;
      } else {
        timeout_ms = ms;
      }
    }
    int r = process_futex(p, tf, uaddr, 0 /* WAIT */, val, timeout_ms);
    if (r == -2) return 1;
    return l_a64_ret(tf, r);
  }
  if (cmd == 1 /* FUTEX_WAKE */ || cmd == 10 /* FUTEX_WAKE_BITSET */) {
    int r = process_futex(p, tf, uaddr, 1 /* WAKE */, val, 0);
    return l_a64_ret(tf, r);
  }
  return l_a64_ret(tf, -ENOSYS);
}

/* Basic Phase 1 signal return / rt_sigprocmask / rt_sigaction fallback handled
   by l_tab_proc; full ARM64 rt_sigframe + vDSO lands in Phase 2. */
const struct l_sysent l_tab_arm64[] = {
  {L_SYS_read, l_a64_read, "read"},
  {L_SYS_write, l_a64_write, "write"},
  {L_SYS_close, l_a64_close, "close"},
  {L_SYS_writev, l_a64_writev, "writev"},
  {L_SYS_uname, l_a64_uname, "uname"},
  {L_SYS_clock_gettime, l_a64_clock_gettime, "clock_gettime"},
  {L_SYS_getrandom, l_a64_getrandom, "getrandom"},
  {L_SYS_getdents64, l_a64_getdents64, "getdents64"},
  {L_SYS_wait4, l_a64_wait4, "wait4"},
  {L_SYS_exit, l_a64_exit, "exit"},
  {L_SYS_exit_group, l_a64_exit_group, "exit_group"},
  {L_SYS_set_robust_list, l_a64_set_robust_list, "set_robust_list"},
  {L_SYS_get_robust_list, l_a64_get_robust_list, "get_robust_list"},
  {L_SYS_futex, l_a64_futex, "futex"},
  L_SYSENT_END
};

#ifdef KERNEL_MODE_UNIT_TEST
#include "frame.h"
#include "unit_test.h"
extern int arm_mmu_asid_bits(void);

void linux_compat_arm64_test_suite(void) {
  uart_puts("\n--- ARM64 Linux-ABI compat dispatch, flags & 48-bit VA ---\n");

  /* 1. Struct layout, arch-divergent open flags & scaling constants */
  tests_run++;
  EXPECT_EQ((int)sizeof(linux_stat_t), 128);
  EXPECT_EQ((int)sizeof(linux_epoll_event_t), 16);
  EXPECT_EQ((int)__builtin_offsetof(linux_epoll_event_t, data), 8);
  EXPECT_EQ((int)sizeof(linux_ucontext_t), 4560);
  EXPECT_EQ((int)sizeof(linux_mcontext_t), 4384);
  EXPECT_EQ((int)sizeof(linux_fpsimd_context_t), 528);
  EXPECT_EQ(L_O_DIRECTORY, 0x4000);
  EXPECT_EQ(L_O_NOFOLLOW, 0x8000);
  EXPECT_EQ(L_O_DIRECT, 0x10000);
  EXPECT_EQ(MAX_PROCESSES, 512);
  EXPECT_EQ(MAX_OPEN_FDS, 4096);
  EXPECT_EQ(MAX_GLOBAL_FILES, 16384);
  EXPECT_EQ(arm_mmu_asid_bits() == 8 || arm_mmu_asid_bits() == 16, 1);

  /* 1b. ARM64 open(2) flag translation to/from HobbyOS kernel VFS bits */
  tests_run++;
  EXPECT_EQ(l_open_flags_to_kernel(L_O_DIRECTORY), 0x10000);
  EXPECT_EQ(l_open_flags_to_kernel(L_O_NOFOLLOW), 0x20000);
  EXPECT_EQ(l_open_flags_to_kernel(L_O_DIRECT), 0);
  EXPECT_EQ(l_open_flags_to_kernel(L_O_DIRECTORY | L_O_NOFOLLOW | L_O_CLOEXEC),
            0x10000 | 0x20000 | L_O_CLOEXEC);
  EXPECT_EQ(l_open_flags_from_kernel(0x10000), L_O_DIRECTORY);
  EXPECT_EQ(l_open_flags_from_kernel(0x20000), L_O_NOFOLLOW);

  /* 2. l_arg() maps x0..x5 linearly on AArch64 */
  tests_run++;
  struct trap_frame tf;
  for (unsigned i = 0; i < 30; i++) tf.regs[i] = 0;
  tf.elr = 0; tf.lr = 0; tf.spsr = 0;
  tf.regs[0] = 0x1111; tf.regs[1] = 0x2222; tf.regs[2] = 0x3333;
  tf.regs[3] = 0x4444; tf.regs[4] = 0x5555; tf.regs[5] = 0x6666;
  EXPECT_EQ((int)l_arg(&tf, 0), 0x1111);
  EXPECT_EQ((int)l_arg(&tf, 1), 0x2222);
  EXPECT_EQ((int)l_arg(&tf, 2), 0x3333);
  EXPECT_EQ((int)l_arg(&tf, 3), 0x4444);
  EXPECT_EQ((int)l_arg(&tf, 4), 0x5555);
  EXPECT_EQ((int)l_arg(&tf, 5), 0x6666);

  /* 3. Dispatcher routing (exercises runtime Limine slide + weak tables) */
  tests_run++;
  struct process *p0 = process_get_pcb(0);
  tf.regs[0] = 0xDEAD;
  EXPECT_EQ(linux_compat_dispatch(p0, &tf, L_SYS_getuid), 1);
  EXPECT_EQ((int)tf.regs[0], 0);
  tf.regs[0] = 0xDEAD;
  EXPECT_EQ(linux_compat_dispatch(p0, &tf, L_SYS_sched_yield), 1);
  EXPECT_EQ((int)tf.regs[0], 0);

  /* set_robust_list validates len == 24 */
  tests_run++;
  tf.regs[0] = 0x1000; tf.regs[1] = 16;
  EXPECT_EQ(linux_compat_dispatch(p0, &tf, L_SYS_set_robust_list), 1);
  EXPECT_EQ((int)(int64_t)tf.regs[0], -EINVAL);
  tf.regs[0] = 0x1000; tf.regs[1] = 24;
  EXPECT_EQ(linux_compat_dispatch(p0, &tf, L_SYS_set_robust_list), 1);
  EXPECT_EQ((int)(int64_t)tf.regs[0], 0);

  /* Deliberate -ENOSYS handlers (rseq/membarrier) and unknown/negative numbers */
  tests_run++;
  tf.regs[0] = 0;
  EXPECT_EQ(linux_compat_dispatch(p0, &tf, L_SYS_rseq), 1);
  EXPECT_EQ((int)(int64_t)tf.regs[0], -ENOSYS);
  tf.regs[0] = 0;
  EXPECT_EQ(linux_compat_dispatch(p0, &tf, L_SYS_membarrier), 1);
  EXPECT_EQ((int)(int64_t)tf.regs[0], -ENOSYS);
  /* Absent x86-only numbers (nr == -1 in table) MUST NOT match -1 or 0 or 999 */
  EXPECT_EQ(linux_compat_dispatch(p0, &tf, (uint64_t)(int64_t)-1), 0);
  EXPECT_EQ(linux_compat_dispatch(p0, &tf, 999), 0);
  EXPECT_EQ(linux_compat_dispatch(p0, &tf, 0), 0);

  /* 4. uname reports "aarch64" */
  tests_run++;
  linux_utsname_t u;
  EXPECT_EQ(linux_fill_utsname(&u), 0);
  EXPECT_EQ(u.machine[0] == 'a' && u.machine[1] == 'a' && u.machine[2] == 'r' &&
            u.machine[3] == 'c' && u.machine[4] == 'h' && u.machine[5] == '6' &&
            u.machine[6] == '4' && u.machine[7] == '\0', 1);

  /* 5. 48-bit VA compat AS: high L0 mapping, vm_arch_skip_absent, zero frame leak */
  tests_run++;
  int free_before = frame_free_count();
  struct addr_space *as = vm_as_create(300); /* exercises pid > 255 ASID path too! */
  EXPECT_EQ(as != 0, 1);
  if (as) {
    EXPECT_EQ(vm_as_set_layout(as, VM_LAYOUT_COMPAT), 0);
    EXPECT_EQ(as->layout, VM_LAYOUT_COMPAT);
    EXPECT_EQ(as->va_lo == ARM_COMPAT_VA_LO && as->va_hi == CP_VA_HI, 1);
    /* Kernel identity-map hole [0, 18 GiB) is strictly rejected */
    EXPECT_EQ(vm_va_is_user(as, 0x40080000ULL), 0);
    EXPECT_EQ(vm_va_is_user(as, ARM_COMPAT_VA_LO - 0x1000ULL), 0);
    EXPECT_EQ(vm_va_is_user(as, ARM_COMPAT_VA_LO), 1);
    /* High 48-bit VA (L0[1] = 512 GiB and L0[255] ~ 128 TiB) */
    uint64_t hi_va = 0x7ffff0000000ULL;
    uint64_t skip_l0 = vm_arch_skip_absent(as, 0x008000000000ULL);
    EXPECT_EQ(skip_l0 == 0x010000000000ULL, 1); /* skipped whole 512 GiB L0 slot */
    uint64_t f1 = frame_alloc_zeroed();
    EXPECT_EQ(f1 != 0, 1);
    EXPECT_EQ(vm_arch_map(as, hi_va, f1, VM_PROT_READ | VM_PROT_WRITE, VMK_ANON), 0);
    uint64_t leaf = 0;
    EXPECT_EQ(vm_arch_walk(as, hi_va, &leaf), 0);
    EXPECT_EQ(vm_arch_leaf_phys(leaf) == f1, 1);
    /* Adjacent 2 MiB slot in same L1/L2 is absent -> skip_absent jumps +2 MiB */
    uint64_t skip_l2 = vm_arch_skip_absent(as, hi_va + 0x200000ULL);
    EXPECT_EQ(skip_l2 == hi_va + 0x400000ULL, 1);
    vm_as_teardown(as);
    EXPECT_EQ(frame_free_count(), free_before); /* 0 leaked L0/L1/L2/L3/leaf frames */
  }
}
#endif

#endif /* !__x86_64__ */
