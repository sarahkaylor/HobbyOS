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
#include "linux_compat_cred.h"
#include "linux_compat_ns.h"
#include "linux_compat_seccomp.h"
#include "linux_layout.h"
#include "linux_syscall.h"
#include "linux_uname.h"
#include "net.h"
#include "process.h"
#include "timer.h"
#include "vm.h"

extern uint64_t hb_clock_realtime_us(void);
extern void __clear_cache(void *begin, void *end);
extern void arch_fpu_save_to(void *area);
extern void arch_fpu_restore_from(const void *area);
extern uint64_t arch_get_user_sp(void);
extern void arch_set_user_sp(uint64_t sp);
extern uint64_t linux_compat_sigmask_get(struct process *p);
extern void linux_compat_sigmask_set(struct process *p, uint64_t mask);
extern int linux_compat_altstack_get(struct process *p, uint64_t *sp,
                                     uint64_t *size, int *flags);
extern uint64_t linux_compat_samask_get(struct process *p, int sig);
extern int linux_compat_sigflags_get(struct process *p, int sig);
extern void linux_compat_sig_fork(struct process *parent, struct process *child);
extern int process_fork_vfork_copy(struct trap_frame *tf);
extern spinlock_t proc_lock;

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

/* uname(struct utsname *buf) — reports HobbyOS + "aarch64" via linux_fill_utsname() */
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
  if ((flags & ~7u) || (flags & 6u) == 6u) return l_a64_ret(tf, -EINVAL);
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

/* exit(status) — ends calling thread (or whole group if leader) */
static int l_a64_exit(struct process *p, struct trap_frame *tf) {
  uint64_t code = l_arg(tf, 0);
  if (p) {
    struct process *grp = process_group(p);
    if (!p->is_thread || (grp && grp->live_threads <= 1)) {
      linux_ns_on_exit(grp ? grp : p);
      linux_seccomp_on_exit(grp ? grp : p);
    } else {
      linux_seccomp_on_exit(p);
    }
  }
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
  if (p) {
    struct process *grp = process_group(p);
    linux_ns_on_exit(grp ? grp : p);
    linux_seccomp_on_exit(grp ? grp : p);
  }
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

/* Phase 2 futex(uaddr, op, val, timeout, uaddr2, val3) -> native process_futex */
static int l_a64_futex(struct process *p, struct trap_frame *tf) {
  uint64_t uaddr = l_arg(tf, 0);
  int raw_op = (int)l_argi(tf, 1);
  int64_t val = (int64_t)(uint32_t)l_arg(tf, 2);
  uint64_t uto = l_arg(tf, 3);
  uint64_t uaddr2 = l_arg(tf, 4);
  uint32_t val3 = (uint32_t)l_arg(tf, 5);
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
  if (cmd == 3 /* FUTEX_REQUEUE */ || cmd == 4 /* FUTEX_CMP_REQUEUE */) {
    if (cmd == 4) {
      uint32_t cur = 0;
      if (l_copy_from_user(p, &cur, uaddr, 4) != 0)
        return l_a64_ret(tf, -EFAULT);
      if (cur != val3)
        return l_a64_ret(tf, -EAGAIN);
    }
    /* Wake all waiters on uaddr (glibc pthread_cond_broadcast tolerates
       spurious wakes and re-checks the condvar predicate cleanly). */
    int64_t total_wake = val + (int64_t)(uint32_t)uto;
    if (total_wake <= 0 || total_wake > 0x7FFFFFFFLL) total_wake = 0x7FFFFFFFLL;
    int r = process_futex(p, tf, uaddr, 1 /* WAKE */, total_wake, 0);
    if (uaddr2)
      (void)process_futex(p, tf, uaddr2, 1 /* WAKE */, 1, 0);
    return l_a64_ret(tf, r < 0 ? r : r);
  }
  if (cmd == 5 /* FUTEX_WAKE_OP */) {
    /* Minimal FUTEX_WAKE_OP used by glibc pthread_cond_signal: wake both. */
    int r1 = process_futex(p, tf, uaddr, 1 /* WAKE */, val, 0);
    int r2 = uaddr2 ? process_futex(p, tf, uaddr2, 1 /* WAKE */, (int64_t)(uint32_t)uto, 0) : 0;
    return l_a64_ret(tf, (r1 < 0) ? r1 : (r1 + (r2 > 0 ? r2 : 0)));
  }
  return l_a64_ret(tf, -ENOSYS);
}

/* =========================================================================
 * ARM64 vDSO (__kernel_rt_sigreturn) — mapped at CP_VDSO_VA (0x7fffffffe000)
 * ========================================================================= */
#define ARM64_VDSO_SIGRETURN_OFF 0x400ULL

static uint8_t g_a64_vdso_page[4096] __attribute__((aligned(4096)));
static int g_a64_vdso_built;

struct a64_vdso_ehdr {
  uint8_t e_ident[16];
  uint16_t e_type, e_machine;
  uint32_t e_version;
  uint64_t e_entry, e_phoff, e_shoff;
  uint32_t e_flags;
  uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
};
struct a64_vdso_phdr {
  uint32_t p_type, p_flags;
  uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
};
struct a64_vdso_dyn {
  int64_t d_tag;
  uint64_t d_val;
};
struct a64_vdso_sym {
  uint32_t st_name;
  uint8_t st_info, st_other;
  uint16_t st_shndx;
  uint64_t st_value, st_size;
};
struct a64_vdso_verdef {
  uint16_t vd_version, vd_flags, vd_ndx, vd_cnt;
  uint32_t vd_hash, vd_aux, vd_next;
};
struct a64_vdso_verdaux {
  uint32_t vda_name, vda_next;
};

static uint32_t a64_elf_hash(const char *s) {
  uint32_t h = 0;
  for (; *s; s++) {
    h = (h << 4) + (uint8_t)*s;
    uint32_t g = h & 0xF0000000u;
    if (g) h ^= g >> 24;
    h &= ~g;
  }
  return h;
}

static uint32_t a64_str_put(uint8_t *base, uint32_t *pos, const char *s) {
  uint32_t off = *pos;
  while (*s) base[(*pos)++] = (uint8_t)*s++;
  base[(*pos)++] = 0;
  return off;
}

static void arm64_vdso_build(void) {
  if (__atomic_load_n(&g_a64_vdso_built, __ATOMIC_ACQUIRE) == 2)
    return;
  int expected = 0;
  if (!__atomic_compare_exchange_n(&g_a64_vdso_built, &expected, 1, 0,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    while (__atomic_load_n(&g_a64_vdso_built, __ATOMIC_ACQUIRE) != 2)
      __asm__ volatile("yield" ::: "memory");
    return;
  }
  for (uint32_t i = 0; i < 4096u; i++)
    g_a64_vdso_page[i] = 0;

  const uint32_t OFF_DYN    = 0x100u;
  const uint32_t OFF_SYMTAB = 0x200u;
  const uint32_t OFF_HASH   = 0x280u;
  const uint32_t OFF_VERSYM = 0x2C0u;
  const uint32_t OFF_VERDEF = 0x2E0u;
  const uint32_t OFF_STRTAB = 0x340u;
  const uint32_t OFF_CODE   = (uint32_t)ARM64_VDSO_SIGRETURN_OFF;

  /* __kernel_rt_sigreturn: mov x8, #139 (__NR_rt_sigreturn); svc #0 */
  *(uint32_t *)(g_a64_vdso_page + OFF_CODE + 0u) = 0xD2801168u;
  *(uint32_t *)(g_a64_vdso_page + OFF_CODE + 4u) = 0xD4000001u;

  uint32_t spos = 1u; /* index 0 is "" */
  uint32_t off_soname = a64_str_put(g_a64_vdso_page + OFF_STRTAB, &spos, "linux-vdso.so.1");
  uint32_t off_ver    = a64_str_put(g_a64_vdso_page + OFF_STRTAB, &spos, "LINUX_2.6.39");
  uint32_t off_sigret = a64_str_put(g_a64_vdso_page + OFF_STRTAB, &spos, "__kernel_rt_sigreturn");

  const uint32_t NSYMS = 3u;
  struct a64_vdso_sym *syms = (struct a64_vdso_sym *)(g_a64_vdso_page + OFF_SYMTAB);
  syms[1] = (struct a64_vdso_sym){ off_ver, 0x11u, 0, 0xFFF1u, 0, 0 };
  syms[2] = (struct a64_vdso_sym){ off_sigret, 0x12u, 0, 1u, OFF_CODE, 8u };

  /* SysV DT_HASH (4 buckets, 3 chains) */
  const uint32_t NBUCKETS = 4u;
  uint32_t *ht = (uint32_t *)(g_a64_vdso_page + OFF_HASH);
  ht[0] = NBUCKETS;
  ht[1] = NSYMS;
  uint32_t *buckets = ht + 2;
  uint32_t *chains  = buckets + NBUCKETS;
  uint32_t b1 = a64_elf_hash("LINUX_2.6.39") % NBUCKETS;
  chains[1] = buckets[b1]; buckets[b1] = 1u;
  uint32_t b2 = a64_elf_hash("__kernel_rt_sigreturn") % NBUCKETS;
  chains[2] = buckets[b2]; buckets[b2] = 2u;

  uint16_t *vsym = (uint16_t *)(g_a64_vdso_page + OFF_VERSYM);
  vsym[0] = 0u; vsym[1] = 2u; vsym[2] = 2u;

  struct a64_vdso_verdef *vd1 = (struct a64_vdso_verdef *)(g_a64_vdso_page + OFF_VERDEF);
  struct a64_vdso_verdaux *va1 = (struct a64_vdso_verdaux *)(g_a64_vdso_page + OFF_VERDEF + 20u);
  *vd1 = (struct a64_vdso_verdef){ 1u, 1u, 1u, 1u, a64_elf_hash("linux-vdso.so.1"), 20u, 32u };
  *va1 = (struct a64_vdso_verdaux){ off_soname, 0u };

  struct a64_vdso_verdef *vd2 = (struct a64_vdso_verdef *)(g_a64_vdso_page + OFF_VERDEF + 32u);
  struct a64_vdso_verdaux *va2 = (struct a64_vdso_verdaux *)(g_a64_vdso_page + OFF_VERDEF + 52u);
  *vd2 = (struct a64_vdso_verdef){ 1u, 0u, 2u, 1u, a64_elf_hash("LINUX_2.6.39"), 20u, 0u };
  *va2 = (struct a64_vdso_verdaux){ off_ver, 0u };

  struct a64_vdso_dyn *dyn = (struct a64_vdso_dyn *)(g_a64_vdso_page + OFF_DYN);
  dyn[0] = (struct a64_vdso_dyn){ 14,          off_soname };
  dyn[1] = (struct a64_vdso_dyn){ 4,           OFF_HASH   };
  dyn[2] = (struct a64_vdso_dyn){ 5,           OFF_STRTAB };
  dyn[3] = (struct a64_vdso_dyn){ 6,           OFF_SYMTAB };
  dyn[4] = (struct a64_vdso_dyn){ 10,          spos       };
  dyn[5] = (struct a64_vdso_dyn){ 11,          24u        };
  dyn[6] = (struct a64_vdso_dyn){ 0x6ffffff0L, OFF_VERSYM };
  dyn[7] = (struct a64_vdso_dyn){ 0x6ffffffcL, OFF_VERDEF };
  dyn[8] = (struct a64_vdso_dyn){ 0x6ffffffdL, 2u         };
  dyn[9] = (struct a64_vdso_dyn){ 0,           0u         };

  struct a64_vdso_ehdr *eh = (struct a64_vdso_ehdr *)g_a64_vdso_page;
  eh->e_ident[0] = 0x7Fu; eh->e_ident[1] = 'E'; eh->e_ident[2] = 'L'; eh->e_ident[3] = 'F';
  eh->e_ident[4] = 2u;   /* ELFCLASS64 */
  eh->e_ident[5] = 1u;   /* ELFDATA2LSB */
  eh->e_ident[6] = 1u;   /* EV_CURRENT */
  eh->e_type      = 3u;   /* ET_DYN */
  eh->e_machine   = 183u; /* EM_AARCH64 */
  eh->e_version   = 1u;
  eh->e_phoff     = 64u;
  eh->e_ehsize    = 64u;
  eh->e_phentsize = 56u;
  eh->e_phnum     = 2u;

  struct a64_vdso_phdr *ph = (struct a64_vdso_phdr *)(g_a64_vdso_page + 64u);
  ph[0] = (struct a64_vdso_phdr){ 1u /* PT_LOAD */,    5u /* R|X */, 0u,      0u,      0u,      4096u, 4096u, 4096u };
  ph[1] = (struct a64_vdso_phdr){ 2u /* PT_DYNAMIC */, 4u /* R */,   OFF_DYN, OFF_DYN, OFF_DYN, 160u,  160u,  8u    };

  __clear_cache(g_a64_vdso_page, g_a64_vdso_page + 4096u);
  __atomic_store_n(&g_a64_vdso_built, 2, __ATOMIC_RELEASE);
}

int arm64_vdso_get_page(uint64_t *vdso_pa) {
  arm64_vdso_build();
  if (__atomic_load_n(&g_a64_vdso_built, __ATOMIC_ACQUIRE) != 2)
    return 0;
  if (vdso_pa) *vdso_pa = (uint64_t)(uintptr_t)g_a64_vdso_page;
  return 1;
}

uint64_t arm64_vdso_sigreturn_va(void) {
  arm64_vdso_build();
  return CP_VDSO_VA + ARM64_VDSO_SIGRETURN_OFF;
}

/* =========================================================================
 * ARM64 Linux rt_sigframe delivery & rt_sigreturn (4688 B frame, 16B aligned)
 * ========================================================================= */
#define A64_SIGINFO_BYTES  128ULL
#define A64_SIGFRAME_BYTES (A64_SIGINFO_BYTES + (uint64_t)sizeof(linux_ucontext_t))
_Static_assert(A64_SIGFRAME_BYTES == 4688ULL, "AArch64 rt_sigframe must be 4688 bytes");
_Static_assert((A64_SIGFRAME_BYTES & 15ULL) == 0, "AArch64 rt_sigframe must be 16B aligned");

static int a64_sig_dfl_ignore(int sig) {
  return sig == 17 /* SIGCHLD */ || sig == 18 /* SIGCONT */ ||
         sig == 23 /* SIGURG  */ || sig == 28 /* SIGWINCH */;
}

int linux_compat_sig_deliverable(struct process *p) {
  if (!p || p->is_kernel_process) return 0;
  struct process *grp = process_group(p);
  uint64_t pend = p->sig_pending | p->sig_pending_dir;
  if (grp && grp != p) pend |= grp->sig_pending;
  uint64_t mask = linux_compat_sigmask_get(p);
  return (pend & ~mask) != 0;
}

int linux_compat_signal_deliver(struct process *grp, struct trap_frame *tf) {
  struct process *cur = current_process();
  if (!cur || !grp || cur->is_kernel_process || !tf)
    return 0;
  /* Only deliver when returning to EL0t (never corrupt an EL1 trap frame). */
  if ((tf->spsr & 0xFULL) != 0)
    return 0;

  for (;;) {
    uint64_t old_mask = linux_compat_sigmask_get(cur);
    uint64_t fl = spinlock_acquire_irqsave(&proc_lock);
    uint64_t dir = cur->sig_pending_dir & ~old_mask;
    uint64_t gp  = grp->sig_pending & ~old_mask;
    int sig = 0;
    int from_dir = 0;
    for (int s = 1; s < HO_SIG_MAX; s++) {
      uint64_t bit = 1ULL << (s - 1);
      if (dir & bit) {
        sig = s;
        from_dir = 1;
        cur->sig_pending_dir &= ~bit;
        break;
      }
      if (gp & bit) {
        sig = s;
        grp->sig_pending &= ~bit;
        break;
      }
    }
    uint64_t handler = sig ? grp->sig_handler[sig] : 0;
    uint64_t restorer = grp->sig_restorer;
    int16_t sender = sig ? grp->sig_sender[sig] : 0;
    uint32_t sa_flags = sig ? (uint32_t)linux_compat_sigflags_get(grp, sig) : 0;
    uint64_t sa_mask = sig ? linux_compat_samask_get(grp, sig) : 0;
    if (sig && handler > 1 && (sa_flags & L_SA_RESETHAND))
      grp->sig_handler[sig] = 0;
    spinlock_release_irqrestore(&proc_lock, fl);

    if (!sig)
      return 0;
    if (handler == 1 /* SIG_IGN */)
      continue;
    if (handler == 0 /* SIG_DFL */) {
      if (a64_sig_dfl_ignore(sig))
        continue;
      linux_ns_on_exit(grp);
      linux_seccomp_on_exit(grp);
      process_kill_group_sig(grp, sig);
      schedule(tf, 0);
      return 1;
    }

    /* ppoll/pselect6 temporary mask: restore the pre-call mask before the
     * handler frame/sigmask are built (Linux restores it before running). */
    if (cur->sig_poll_mask_active) {
      cur->sig_poll_mask_active = 0;
      old_mask = cur->sig_poll_saved_mask;
      linux_compat_sigmask_set(cur, cur->sig_poll_saved_mask);
      cur->sig_poll_saved_mask = 0;
    }

    /* Choose target stack (altstack if SA_ONSTACK and not already on it). */
    uint64_t orig_sp = arch_get_user_sp();
    uint64_t stack_top = orig_sp;
    uint64_t alt_sp = 0, alt_sz = 0;
    int alt_fl = 2 /* SS_DISABLE */;
    int have_alt = (linux_compat_altstack_get(cur, &alt_sp, &alt_sz, &alt_fl) == 0);
    int on_alt = (have_alt && !(alt_fl & 2) &&
                  orig_sp >= alt_sp && orig_sp <= alt_sp + alt_sz);
    if ((sa_flags & L_SA_ONSTACK) && have_alt && !(alt_fl & 2) &&
        !on_alt && alt_sz >= A64_SIGFRAME_BYTES) {
      stack_top = alt_sp + alt_sz;
    }
    if (stack_top < A64_SIGFRAME_BYTES + 32ULL) {
      linux_ns_on_exit(grp);
      linux_seccomp_on_exit(grp);
      process_kill_group_sig(grp, HO_SIGSEGV);
      schedule(tf, 0);
      return 1;
    }
    uint64_t frame_va = (stack_top - A64_SIGFRAME_BYTES) & ~15ULL;

    /* 1. Build 128-byte siginfo_t */
    uint8_t si[128];
    for (unsigned i = 0; i < sizeof(si); i++) si[i] = 0;
    *(int32_t *)(si + 0) = sig;
    *(int32_t *)(si + 4) = 0;
    *(int32_t *)(si + 8) = from_dir ? -6 /* SI_TKILL */ : 0 /* SI_USER */;
    *(int32_t *)(si + 16) = (int32_t)sender;

    /* 2. Build ucontext_t prefix (offsets 0..175: flags, link, stack, sigmask) */
    uint8_t uc_head[176];
    for (unsigned i = 0; i < sizeof(uc_head); i++) uc_head[i] = 0;
    uint64_t saved_mask = cur->sig_suspended ? cur->sig_saved_mask : old_mask;
    if (have_alt) {
      *(uint64_t *)(uc_head + 16) = alt_sp;
      *(int32_t  *)(uc_head + 24) = on_alt ? 1 /* SS_ONSTACK */ : alt_fl;
      *(uint64_t *)(uc_head + 32) = alt_sz;
    } else {
      *(int32_t  *)(uc_head + 24) = 2 /* SS_DISABLE */;
    }
    *(uint64_t *)(uc_head + 40) = saved_mask; /* uc_sigmask[0] */

    /* 3. Build mcontext_t GPR/SP/PC/PSTATE block (288 B at uc+176) */
    uint8_t mc_gpr[288];
    for (unsigned i = 0; i < sizeof(mc_gpr); i++) mc_gpr[i] = 0;
    *(uint64_t *)(mc_gpr + 0) = 0; /* fault_address */
    for (int i = 0; i < 30; i++)
      *(uint64_t *)(mc_gpr + 8 + i * 8) = tf->regs[i];
    *(uint64_t *)(mc_gpr + 248) = tf->lr;      /* regs[30] = x30 */
    *(uint64_t *)(mc_gpr + 256) = orig_sp;     /* sp */
    *(uint64_t *)(mc_gpr + 264) = tf->elr;     /* pc */
    *(uint64_t *)(mc_gpr + 272) = tf->spsr;    /* pstate */

    /* 4. Save live FPSIMD (q0-q31, fpcr, fpsr) into 528-byte fpsimd_context */
    uint64_t fpu_tmp[66] __attribute__((aligned(16)));
    arch_fpu_save_to(fpu_tmp);
    linux_fpsimd_context_t fpsimd;
    fpsimd.head.magic = L_FPSIMD_MAGIC;
    fpsimd.head.size = (uint32_t)sizeof(linux_fpsimd_context_t);
    fpsimd.fpsr = (uint32_t)fpu_tmp[65]; /* fpu.s: [520] = FPSR */
    fpsimd.fpcr = (uint32_t)fpu_tmp[64]; /* fpu.s: [512] = FPCR */
    for (int i = 0; i < 32; i++) {
      fpsimd.vregs[i].lo = fpu_tmp[i * 2 + 0];
      fpsimd.vregs[i].hi = fpu_tmp[i * 2 + 1];
    }
    linux_aarch64_ctx_t end_ctx = { 0u, 0u };

    /* Write the frame to the user stack via safe l_copy_to_user (materializes
       demand-zero stack pages cleanly; never faults at EL1). */
    uint64_t uc_va = frame_va + A64_SIGINFO_BYTES;
    uint64_t mc_va = uc_va + (uint64_t)__builtin_offsetof(linux_ucontext_t, uc_mcontext);
    uint64_t res_va = mc_va + (uint64_t)__builtin_offsetof(linux_mcontext_t, __reserved);
    if (l_copy_to_user(cur, frame_va, si, sizeof(si)) != 0 ||
        l_copy_to_user(cur, uc_va, uc_head, sizeof(uc_head)) != 0 ||
        l_copy_to_user(cur, mc_va, mc_gpr, sizeof(mc_gpr)) != 0 ||
        l_copy_to_user(cur, res_va, &fpsimd, sizeof(fpsimd)) != 0 ||
        l_copy_to_user(cur, res_va + sizeof(fpsimd), &end_ctx, sizeof(end_ctx)) != 0) {
      linux_ns_on_exit(grp);
      linux_seccomp_on_exit(grp);
      process_kill_group_sig(grp, HO_SIGSEGV);
      schedule(tf, 0);
      return 1;
    }

    /* Update blocked signal mask for handler execution */
    if (cur->sig_suspended) {
      cur->sig_suspended = 0;
      cur->sig_saved_mask = 0;
    }
    uint64_t new_mask = old_mask | sa_mask;
    if (!(sa_flags & L_SA_NODEFER))
      new_mask |= (1ULL << (sig - 1));
    linux_compat_sigmask_set(cur, new_mask);

    /* Ensure vDSO is mapped if we need __kernel_rt_sigreturn */
    uint64_t ret_lr = ((sa_flags & L_SA_RESTORER) && restorer)
                          ? restorer
                          : arm64_vdso_sigreturn_va();
    if (ret_lr == arm64_vdso_sigreturn_va() && grp->as)
      (void)vm_map_vdso(grp->as);

    /* Plant handler entry registers */
    tf->regs[0] = (uint64_t)sig;
    tf->regs[1] = frame_va; /* &siginfo_t */
    tf->regs[2] = uc_va;    /* &ucontext_t */
    tf->regs[29] = 0;
    tf->lr = ret_lr;        /* x30 -> __kernel_rt_sigreturn */
    tf->elr = handler;
    tf->spsr = 0;           /* EL0t, IRQs unmasked */
    arch_set_user_sp(frame_va);
    return 1;
  }
}

int linux_compat_sigreturn(struct process *p, struct trap_frame *tf) {
  if (!p || !tf) return 0;
  uint64_t frame_va = arch_get_user_sp();
  uint64_t uc_va = frame_va + A64_SIGINFO_BYTES;
  uint64_t mc_va = uc_va + (uint64_t)__builtin_offsetof(linux_ucontext_t, uc_mcontext);
  uint64_t res_va = mc_va + (uint64_t)__builtin_offsetof(linux_mcontext_t, __reserved);

  uint64_t saved_mask = 0;
  uint8_t mc_gpr[288];
  linux_fpsimd_context_t fpsimd;
  if (l_copy_from_user(p, &saved_mask, uc_va + 40ULL, sizeof(saved_mask)) != 0 ||
      l_copy_from_user(p, mc_gpr, mc_va, sizeof(mc_gpr)) != 0 ||
      l_copy_from_user(p, &fpsimd, res_va, sizeof(fpsimd)) != 0) {
    struct process *grp = process_group(p);
    linux_ns_on_exit(grp);
    linux_seccomp_on_exit(grp);
    process_kill_group_sig(grp, HO_SIGSEGV);
    schedule(tf, 0);
    return 1;
  }

  uint64_t r_sp = *(uint64_t *)(mc_gpr + 256);
  uint64_t r_pc = *(uint64_t *)(mc_gpr + 264);
  uint64_t r_pstate = *(uint64_t *)(mc_gpr + 272);
  if (r_pc >= (1ULL << 48) || r_sp >= (1ULL << 48)) {
    struct process *grp = process_group(p);
    linux_ns_on_exit(grp);
    linux_seccomp_on_exit(grp);
    process_kill_group_sig(grp, HO_SIGSEGV);
    schedule(tf, 0);
    return 1;
  }

  for (int i = 0; i < 30; i++)
    tf->regs[i] = *(uint64_t *)(mc_gpr + 8 + i * 8);
  tf->lr = *(uint64_t *)(mc_gpr + 248);
  tf->elr = r_pc;
  /* Only restore NZCV condition flags [31:28]; force EL0t [3:0]=0 & DAIF=0. */
  tf->spsr = r_pstate & 0xF0000000ULL;
  arch_set_user_sp(r_sp);

  if (fpsimd.head.magic == L_FPSIMD_MAGIC &&
      fpsimd.head.size == (uint32_t)sizeof(linux_fpsimd_context_t)) {
    uint64_t fpu_tmp[66] __attribute__((aligned(16)));
    for (int i = 0; i < 32; i++) {
      fpu_tmp[i * 2 + 0] = fpsimd.vregs[i].lo;
      fpu_tmp[i * 2 + 1] = fpsimd.vregs[i].hi;
    }
    fpu_tmp[64] = (uint64_t)fpsimd.fpcr;
    fpu_tmp[65] = (uint64_t)fpsimd.fpsr;
    for (int i = 0; i < 66; i++) p->fpu_state[i] = fpu_tmp[i];
    arch_fpu_restore_from(fpu_tmp);
  }

  linux_compat_sigmask_set(p, saved_mask);
  return 1;
}

/* Gate C6c: synchronous SECCOMP_RET_TRAP -> SIGSYS delivery on AArch64.
 * Plants a standard 4688-byte AArch64 rt_sigframe with siginfo_t._sifields._sigsys
 * populated at the verified Debian 13 AArch64 UAPI offsets (+0 si_signo, +4 si_errno,
 * +8 si_code=SYS_SECCOMP(1), +16 si_call_addr, +24 si_syscall, +28 si_arch).
 * Returning via vDSO __kernel_rt_sigreturn restores any handler rewrites to
 * uc_mcontext.regs[0] (Chrome TrapRegistry return value injection). */
int linux_compat_deliver_sigsys(struct process *cur, struct trap_frame *tf,
                                uint64_t call_addr, int32_t syscall_nr,
                                uint32_t arch, uint32_t trap_errno) {
  if (!cur || !tf) return 1;
  struct process *grp = process_group(cur);
  if (!grp) grp = cur;

  uint64_t old_mask = linux_compat_sigmask_get(cur);
  int blocked = (old_mask & (1ULL << (L_SIGSYS - 1))) != 0;
  uint64_t fl = spinlock_acquire_irqsave(&proc_lock);
  uint64_t handler = grp->sig_handler[L_SIGSYS];
  int sa_flags = linux_compat_sigflags_get(grp, L_SIGSYS);
  uint64_t sa_mask = linux_compat_samask_get(grp, L_SIGSYS);
  uint64_t restorer = grp->sig_restorer;
  if (!blocked && handler > 1 && (tf->spsr & 0xFULL) == 0 &&
      (sa_flags & L_SA_RESETHAND))
    grp->sig_handler[L_SIGSYS] = HO_SIG_DFL;
  spinlock_release_irqrestore(&proc_lock, fl);

  if (blocked || handler == HO_SIG_IGN || handler == HO_SIG_DFL ||
      (tf->spsr & 0xFULL) != 0) {
    linux_ns_on_exit(grp);
    linux_seccomp_on_exit(grp);
    process_kill_group_sig(grp, L_SIGSYS);
    schedule(tf, 0);
    return 1;
  }

  uint64_t orig_sp = arch_get_user_sp();
  uint64_t stack_top = orig_sp;
  uint64_t alt_sp = 0, alt_sz = 0;
  int alt_fl = 2 /* SS_DISABLE */;
  int have_alt = (linux_compat_altstack_get(cur, &alt_sp, &alt_sz, &alt_fl) == 0);
  int on_alt = (have_alt && !(alt_fl & 2) &&
                orig_sp >= alt_sp && orig_sp <= alt_sp + alt_sz);
  if ((sa_flags & L_SA_ONSTACK) && have_alt && !(alt_fl & 2) &&
      !on_alt && alt_sz >= A64_SIGFRAME_BYTES) {
    stack_top = alt_sp + alt_sz;
  }
  if (stack_top < A64_SIGFRAME_BYTES + 32ULL) {
    linux_ns_on_exit(grp);
    linux_seccomp_on_exit(grp);
    process_kill_group_sig(grp, L_SIGSYS);
    schedule(tf, 0);
    return 1;
  }
  uint64_t frame_va = (stack_top - A64_SIGFRAME_BYTES) & ~15ULL;

  /* 1. siginfo_t._sifields._sigsys (AArch64 UAPI verified) */
  uint8_t si[128];
  for (unsigned i = 0; i < sizeof(si); i++) si[i] = 0;
  *(int32_t  *)(si + 0)  = L_SIGSYS;
  *(int32_t  *)(si + 4)  = (int32_t)trap_errno;
  *(int32_t  *)(si + 8)  = L_SYS_SECCOMP;
  *(int32_t  *)(si + 12) = 0;
  *(uint64_t *)(si + 16) = call_addr;
  *(int32_t  *)(si + 24) = syscall_nr;
  *(uint32_t *)(si + 28) = arch;

  /* 2. ucontext_t prefix */
  uint8_t uc_head[176];
  for (unsigned i = 0; i < sizeof(uc_head); i++) uc_head[i] = 0;
  if (have_alt) {
    *(uint64_t *)(uc_head + 16) = alt_sp;
    *(int32_t  *)(uc_head + 24) = on_alt ? 1 : alt_fl;
    *(uint64_t *)(uc_head + 32) = alt_sz;
  } else {
    *(int32_t  *)(uc_head + 24) = 2 /* SS_DISABLE */;
  }
  *(uint64_t *)(uc_head + 40) = old_mask;

  /* 3. mcontext_t GPR/SP/PC/PSTATE block (regs[8] holds syscall_nr) */
  uint8_t mc_gpr[288];
  for (unsigned i = 0; i < sizeof(mc_gpr); i++) mc_gpr[i] = 0;
  for (int i = 0; i < 30; i++)
    *(uint64_t *)(mc_gpr + 8 + i * 8) = tf->regs[i];
  *(uint64_t *)(mc_gpr + 8 + 8 * 8) = (uint64_t)(int64_t)syscall_nr;
  *(uint64_t *)(mc_gpr + 248) = tf->lr;
  *(uint64_t *)(mc_gpr + 256) = orig_sp;
  *(uint64_t *)(mc_gpr + 264) = tf->elr;
  *(uint64_t *)(mc_gpr + 272) = tf->spsr;

  /* 4. Live FPSIMD context */
  uint64_t fpu_tmp[66] __attribute__((aligned(16)));
  arch_fpu_save_to(fpu_tmp);
  linux_fpsimd_context_t fpsimd;
  fpsimd.head.magic = L_FPSIMD_MAGIC;
  fpsimd.head.size = (uint32_t)sizeof(linux_fpsimd_context_t);
  fpsimd.fpsr = (uint32_t)fpu_tmp[65];
  fpsimd.fpcr = (uint32_t)fpu_tmp[64];
  for (int i = 0; i < 32; i++) {
    fpsimd.vregs[i].lo = fpu_tmp[i * 2 + 0];
    fpsimd.vregs[i].hi = fpu_tmp[i * 2 + 1];
  }
  linux_aarch64_ctx_t end_ctx = { 0u, 0u };

  uint64_t uc_va = frame_va + A64_SIGINFO_BYTES;
  uint64_t mc_va = uc_va + (uint64_t)__builtin_offsetof(linux_ucontext_t, uc_mcontext);
  uint64_t res_va = mc_va + (uint64_t)__builtin_offsetof(linux_mcontext_t, __reserved);
  if (l_copy_to_user(cur, frame_va, si, sizeof(si)) != 0 ||
      l_copy_to_user(cur, uc_va, uc_head, sizeof(uc_head)) != 0 ||
      l_copy_to_user(cur, mc_va, mc_gpr, sizeof(mc_gpr)) != 0 ||
      l_copy_to_user(cur, res_va, &fpsimd, sizeof(fpsimd)) != 0 ||
      l_copy_to_user(cur, res_va + sizeof(fpsimd), &end_ctx, sizeof(end_ctx)) != 0) {
    linux_ns_on_exit(grp);
    linux_seccomp_on_exit(grp);
    process_kill_group_sig(grp, L_SIGSYS);
    schedule(tf, 0);
    return 1;
  }

  uint64_t new_mask = old_mask | sa_mask;
  if (!(sa_flags & L_SA_NODEFER))
    new_mask |= (1ULL << (L_SIGSYS - 1));
  linux_compat_sigmask_set(cur, new_mask);

  uint64_t ret_lr = ((sa_flags & L_SA_RESTORER) && restorer)
                        ? restorer
                        : arm64_vdso_sigreturn_va();
  if (ret_lr == arm64_vdso_sigreturn_va() && grp->as)
    (void)vm_map_vdso(grp->as);

  tf->regs[0] = (uint64_t)L_SIGSYS;
  tf->regs[1] = frame_va;
  tf->regs[2] = uc_va;
  tf->regs[29] = 0;
  tf->lr = ret_lr;
  tf->elr = handler;
  tf->spsr = 0;
  arch_set_user_sp(frame_va);
  return 1;
}

/* =========================================================================
 * ARM64 clone(220) [CONFIG_CLONE_BACKWARDS], clone3(435), fork & vfork
 * ========================================================================= */
#define L_CLONE_VFORK          0x00004000ULL
#define L_CLONE_PIDFD          0x00001000ULL
#define L_CLONE_NEWNS          0x00020000ULL
#define L_CLONE_NEWCGROUP      0x02000000ULL
#define L_CLONE_NEWUTS         0x04000000ULL
#define L_CLONE_NEWIPC         0x08000000ULL
#define L_CLONE_NEWUSER        0x10000000ULL
#define L_CLONE_NEWPID         0x20000000ULL
#define L_CLONE_NEWNET         0x40000000ULL
#define L_CLONE_CLEAR_SIGHAND  0x100000000ULL
#define L_CLONE_INTO_CGROUP    0x200000000ULL
#define L_SYS_HOS_VFORK_WAIT   0x7F00

static struct {
  uint64_t flags;
  uint64_t ctid;
  uint64_t stack;
  uint64_t tls;
  struct linux_ns_prealloc ns_pre;
} l_a64_fork_args[MAX_PROCESSES];

void linux_compat_fork_child(struct process *parent, struct process *child);
void linux_compat_fork_child(struct process *parent, struct process *child) {
  if (!parent || !child) return;
  struct process *grp = process_group(parent);
  for (int i = 0; i < HO_SIG_MAX; i++)
    child->sig_handler[i] = grp->sig_handler[i];
  child->sig_restorer = grp->sig_restorer;
  linux_compat_sig_fork(parent, child);
  uint64_t fl = 0, ctid = 0, stack = 0, tls = 0;
  int has_pre = 0;
  if (parent->pid > 0 && parent->pid < MAX_PROCESSES) {
    fl = l_a64_fork_args[parent->pid].flags;
    ctid = l_a64_fork_args[parent->pid].ctid;
    stack = l_a64_fork_args[parent->pid].stack;
    tls = l_a64_fork_args[parent->pid].tls;
    has_pre = l_a64_fork_args[parent->pid].ns_pre.valid &&
              !l_a64_fork_args[parent->pid].ns_pre.consumed;
  }
  if (fl & L_CLONE_CLEAR_SIGHAND) {
    for (int i = 1; i < HO_SIG_MAX; i++) {
      if (child->sig_handler[i] != HO_SIG_IGN)
        child->sig_handler[i] = HO_SIG_DFL;
    }
  }
  /* Gate C6b: commit pre-allocated user/PID/net namespaces BEFORE writing
     CLONE_CHILD_SETTID so the child sees its namespace-local virtual PID. */
  if (has_pre) {
    (void)linux_ns_on_fork_commit(parent, child,
                                  &l_a64_fork_args[parent->pid].ns_pre);
  } else {
    (void)linux_ns_on_fork_flags(parent, child, 0);
  }
  /* Gate C6c: inherit parent's seccomp filter chain across fork/clone. */
  linux_seccomp_on_fork(parent, child);
  if (stack)
    child->context[33] = stack;
  if ((fl & CLONE_CHILD_SETTID) && ctid) {
    uint32_t tid = (uint32_t)linux_ns_gettid(child);
    (void)vm_kwrite(child, ctid, &tid, 4);
  }
  if (fl & CLONE_CHILD_CLEARTID)
    child->clear_child_tid = ctid;
  if (fl & CLONE_SETTLS)
    child->tls_base = tls;
}

static int l_a64_vfork_wait(struct process *p, struct trap_frame *tf) {
  uint64_t f = spinlock_acquire_irqsave(&proc_lock);
  if (p->vfork_ret <= 0) {
    spinlock_release_irqrestore(&proc_lock, f);
    return l_a64_ret(tf, -ENOSYS);
  }
  if (p->vfork_child == 0 || p->state == PROC_STATE_EXITED ||
      p->state == PROC_STATE_THREAD_DONE) {
    int r = p->vfork_ret;
    p->vfork_ret = 0;
    spinlock_release_irqrestore(&proc_lock, f);
    return l_a64_ret(tf, r);
  }
  /* On AArch64, syscall number lives in x8 (tf->regs[8]) and svc #0 is 4 B. */
  tf->regs[8] = L_SYS_HOS_VFORK_WAIT;
  tf->elr -= 4;
  p->sig_park_kind = 2; /* rewound: signal wake re-executes, never EINTR */
  p->sig_park_nr = 0;
  p->wake_ms = 0;
  p->park_since_ms = timer_get_ms();
  p->state = PROC_STATE_BLOCKED;
  spinlock_release_irqrestore(&proc_lock, f);
  save_context(p, tf);
  schedule(tf, 0);
  return 1;
}

static int l_a64_clone_common(struct process *p, struct trap_frame *tf,
                              uint64_t flags, uint64_t stack, uint64_t ptid,
                              uint64_t ctid, uint64_t tls,
                              uint64_t pidfd_uptr, int is_clone3) {
  extern int file_pidfd_create(struct process *cur, int target_pid, int fl);
  const uint64_t ns_supported =
      L_CLONE_NEWUSER | L_CLONE_NEWPID | L_CLONE_NEWNET;
  const uint64_t ns_unsupported =
      L_CLONE_NEWNS | L_CLONE_NEWCGROUP | L_CLONE_NEWUTS | L_CLONE_NEWIPC;
  if (flags & ns_unsupported)
    return l_a64_ret(tf, -EINVAL);
  if ((flags & L_CLONE_CLEAR_SIGHAND) && (flags & CLONE_SIGHAND))
    return l_a64_ret(tf, -EINVAL);
  if (flags & L_CLONE_PIDFD) {
    if (flags & (CLONE_DETACHED | CLONE_THREAD))
      return l_a64_ret(tf, -EINVAL);
    if (!is_clone3 && (flags & CLONE_PARENT_SETTID))
      return l_a64_ret(tf, -EINVAL);
    if (!pidfd_uptr || !l_user_ok(p, pidfd_uptr, 4, 1))
      return l_a64_ret(tf, -EFAULT);
    struct process *pg = process_group(p);
    if (!pg || pg->num_open_fds >= MAX_OPEN_FDS)
      return l_a64_ret(tf, -EMFILE);
  }

  /* Route 1: Thread creation (CLONE_VM | CLONE_THREAD) */
  if ((flags & (CLONE_VM | CLONE_THREAD)) == (CLONE_VM | CLONE_THREAD)) {
    if (flags & ns_supported)
      return l_a64_ret(tf, -EINVAL);
    int tid = process_clone(p, tf, (flags & 0xffffffffULL) & ~0xFFULL,
                            stack, ptid, ctid, tls);
    if (tid > 0) {
      struct process *thr = process_get_pcb(tid);
      int vtid = thr ? linux_ns_vpid_in_caller(p, thr) : tid;
      if (vtid > 0 && vtid != tid) {
        tid = vtid;
        if ((flags & CLONE_PARENT_SETTID) && ptid) {
          uint32_t v = (uint32_t)vtid;
          (void)l_copy_to_user(p, ptid, &v, 4);
        }
        if ((flags & CLONE_CHILD_SETTID) && ctid) {
          uint32_t v = (uint32_t)vtid;
          (void)l_copy_to_user(p, ctid, &v, 4);
        }
      }
    }
    return l_a64_ret(tf, tid);
  }

  /* Route 2: vfork / posix_spawn (CLONE_VFORK) */
  if (flags & L_CLONE_VFORK) {
    int slot = (p && p->pid > 0 && p->pid < MAX_PROCESSES) ? p->pid : -1;
    if (slot >= 0) {
      int npre = linux_ns_clone_prepare(p, flags, &l_a64_fork_args[slot].ns_pre);
      if (npre != 0) return l_a64_ret(tf, npre);
      l_a64_fork_args[slot].flags = flags;
      l_a64_fork_args[slot].ctid = ctid;
      l_a64_fork_args[slot].stack = stack;
      l_a64_fork_args[slot].tls = tls;
    }
    int pid = (flags & CLONE_VM) ? process_fork_vm(tf) : process_fork_vfork_copy(tf);
    if (slot >= 0) {
      l_a64_fork_args[slot].flags = 0;
      l_a64_fork_args[slot].ctid = 0;
      l_a64_fork_args[slot].stack = 0;
      l_a64_fork_args[slot].tls = 0;
      linux_ns_clone_abort(&l_a64_fork_args[slot].ns_pre);
    }
    if (pid < 0)
      return l_a64_ret(tf, -EAGAIN);
    if (flags & L_CLONE_PIDFD) {
      int pfd = file_pidfd_create(p, pid, 0);
      if (pfd >= 0) {
        int32_t fd32 = (int32_t)pfd;
        (void)l_copy_to_user(p, pidfd_uptr, &fd32, 4);
      }
    }
    struct process *ch = process_get_pcb(pid);
    int vpid = ch ? linux_ns_vpid_in_caller(p, ch) : pid;
    if (vpid <= 0) vpid = pid;
    if (p && vpid != pid) {
      uint64_t vf = spinlock_acquire_irqsave(&proc_lock);
      if (p->vfork_ret == pid) p->vfork_ret = vpid;
      spinlock_release_irqrestore(&proc_lock, vf);
    }
    if ((flags & CLONE_PARENT_SETTID) && ptid) {
      uint32_t v = (uint32_t)vpid;
      (void)l_copy_to_user(p, ptid, &v, 4);
    }
    return l_a64_vfork_wait(p, tf);
  }

  /* Route 3: fork / namespace clone (neither CLONE_VM nor CLONE_THREAD) */
  if (!(flags & (CLONE_VM | CLONE_THREAD))) {
    int slot = (p && p->pid > 0 && p->pid < MAX_PROCESSES) ? p->pid : -1;
    if (slot >= 0) {
      int npre = linux_ns_clone_prepare(p, flags, &l_a64_fork_args[slot].ns_pre);
      if (npre != 0) return l_a64_ret(tf, npre);
      l_a64_fork_args[slot].flags = flags;
      l_a64_fork_args[slot].ctid = ctid;
      l_a64_fork_args[slot].stack = stack;
      l_a64_fork_args[slot].tls = tls;
    }
    int pid = process_fork(tf);
    if (slot >= 0) {
      l_a64_fork_args[slot].flags = 0;
      l_a64_fork_args[slot].ctid = 0;
      l_a64_fork_args[slot].stack = 0;
      l_a64_fork_args[slot].tls = 0;
      linux_ns_clone_abort(&l_a64_fork_args[slot].ns_pre);
    }
    if (pid < 0)
      return l_a64_ret(tf, -EAGAIN);
    if (flags & L_CLONE_PIDFD) {
      int pfd = file_pidfd_create(p, pid, 0);
      if (pfd >= 0) {
        int32_t fd32 = (int32_t)pfd;
        (void)l_copy_to_user(p, pidfd_uptr, &fd32, 4);
      }
    }
    struct process *ch = process_get_pcb(pid);
    int vpid = ch ? linux_ns_vpid_in_caller(p, ch) : pid;
    if (vpid <= 0) vpid = pid;
    if ((flags & CLONE_PARENT_SETTID) && ptid) {
      uint32_t v = (uint32_t)vpid;
      (void)l_copy_to_user(p, ptid, &v, 4);
    }
    return l_a64_ret(tf, vpid);
  }

  return l_a64_ret(tf, -EINVAL);
}

/* clone(220) on AArch64 uses CONFIG_CLONE_BACKWARDS:
 *   x0=flags, x1=stack, x2=ptid, x3=tls, x4=ctid  (tls & ctid SWAPPED vs x86_64!) */
static int l_a64_clone(struct process *p, struct trap_frame *tf) {
  uint64_t flags = l_arg(tf, 0) & 0xffffffffULL;
  uint64_t stack = l_arg(tf, 1);
  uint64_t ptid  = l_arg(tf, 2);
  uint64_t tls   = l_arg(tf, 3);
  uint64_t ctid  = l_arg(tf, 4);
  uint64_t pidfd_uptr = (flags & L_CLONE_PIDFD) ? ptid : 0;
  return l_a64_clone_common(p, tf, flags, stack, ptid, ctid, tls, pidfd_uptr, 0);
}

struct a64_clone_args {
  uint64_t flags;
  uint64_t pidfd;
  uint64_t child_tid;
  uint64_t parent_tid;
  uint64_t exit_signal;
  uint64_t stack;
  uint64_t stack_size;
  uint64_t tls;
  uint64_t set_tid;
  uint64_t set_tid_size;
  uint64_t cgroup;
};

/* clone3(435): struct clone_args *uargs, size_t size */
static int l_a64_clone3(struct process *p, struct trap_frame *tf) {
  uint64_t uargs = l_arg(tf, 0);
  uint64_t size = l_arg(tf, 1);
  if (!uargs) return l_a64_ret(tf, -EFAULT);
  if (size < 64ULL || size > 4096ULL) return l_a64_ret(tf, -EINVAL);
  struct a64_clone_args a;
  uint8_t *ab = (uint8_t *)&a;
  for (unsigned i = 0; i < sizeof(a); i++) ab[i] = 0;
  uint64_t copy_sz = (size < sizeof(a)) ? size : sizeof(a);
  if (l_copy_from_user(p, &a, uargs, copy_sz) != 0)
    return l_a64_ret(tf, -EFAULT);
  /* Per Linux copy_struct_from_user: non-zero trailing bytes -> -E2BIG. */
  if (size > sizeof(a)) {
    uint8_t extra[64];
    uint64_t off = sizeof(a);
    while (off < size) {
      uint64_t take = (size - off) < sizeof(extra) ? (size - off) : sizeof(extra);
      if (l_copy_from_user(p, extra, uargs + off, take) != 0)
        return l_a64_ret(tf, -EFAULT);
      for (uint64_t i = 0; i < take; i++) {
        if (extra[i] != 0)
          return l_a64_ret(tf, -E2BIG);
      }
      off += take;
    }
  }
  if ((a.flags & 0xFFULL) != 0 || a.exit_signal > 64ULL || a.set_tid_size != 0 ||
      (a.flags & L_CLONE_INTO_CGROUP) || a.cgroup != 0)
    return l_a64_ret(tf, -EINVAL);
  if ((a.flags & ~(0xffffffffULL | L_CLONE_CLEAR_SIGHAND)) != 0)
    return l_a64_ret(tf, -EINVAL);
  if ((a.stack == 0) != (a.stack_size == 0))
    return l_a64_ret(tf, -EINVAL);
  if (a.stack && a.stack + a.stack_size < a.stack)
    return l_a64_ret(tf, -EINVAL);
  uint64_t child_sp = a.stack ? (a.stack + a.stack_size) : 0;
  uint64_t full_flags = a.flags | (a.exit_signal & 0xFFULL);
  return l_a64_clone_common(p, tf, full_flags, child_sp,
                            a.parent_tid, a.child_tid, a.tls, a.pidfd, 1);
}

const struct l_sysent l_tab_arm64[] = {
  {L_SYS_read, l_a64_read, "read"},
  {L_SYS_write, l_a64_write, "write"},
  {L_SYS_close, l_a64_close, "close"},
  {L_SYS_writev, l_a64_writev, "writev"},
  {L_SYS_uname, l_a64_uname, "uname"},
  {L_SYS_clock_gettime, l_a64_clock_gettime, "clock_gettime"},
  {L_SYS_getrandom, l_a64_getrandom, "getrandom"},
  {L_SYS_getdents64, l_a64_getdents64, "getdents64"},
  {L_SYS_exit, l_a64_exit, "exit"},
  {L_SYS_exit_group, l_a64_exit_group, "exit_group"},
  {L_SYS_set_robust_list, l_a64_set_robust_list, "set_robust_list"},
  {L_SYS_get_robust_list, l_a64_get_robust_list, "get_robust_list"},
  {L_SYS_futex, l_a64_futex, "futex"},
  {L_SYS_clone, l_a64_clone, "clone"},
  {L_SYS_clone3, l_a64_clone3, "clone3"},
  {L_SYS_HOS_VFORK_WAIT, l_a64_vfork_wait, "vfork_wait"},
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
  EXPECT_EQ(MAX_PROCESSES, 2048);
  EXPECT_EQ(MAX_SOCKETS, 2048);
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

  /* getrandom rejects GRND_RANDOM | GRND_INSECURE (2 | 4) and unknown bits */
  tests_run++;
  tf.regs[0] = 0; tf.regs[1] = 16; tf.regs[2] = 6;
  EXPECT_EQ(linux_compat_dispatch(p0, &tf, L_SYS_getrandom), 1);
  EXPECT_EQ((int)(int64_t)tf.regs[0], -EINVAL);
  tf.regs[0] = 0; tf.regs[1] = 16; tf.regs[2] = 8;
  EXPECT_EQ(linux_compat_dispatch(p0, &tf, L_SYS_getrandom), 1);
  EXPECT_EQ((int)(int64_t)tf.regs[0], -EINVAL);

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

  /* 4. uname reports aarch64 + the HobbyOS OS name */
  tests_run++;
  linux_utsname_t u;
  EXPECT_EQ(linux_fill_utsname(&u), 0);
  EXPECT_EQ(u.machine[0] == 'a' && u.machine[1] == 'a' && u.machine[2] == 'r' &&
            u.machine[3] == 'c' && u.machine[4] == 'h' && u.machine[5] == '6' &&
            u.machine[6] == '4' && u.machine[7] == '\0', 1);
  EXPECT_EQ(u.sysname[0] == 'H' && u.sysname[1] == 'o' &&
            u.sysname[2] == 'b' && u.sysname[3] == 'b' &&
            u.sysname[4] == 'y' && u.sysname[5] == 'O' &&
            u.sysname[6] == 'S' && u.sysname[7] == '\0', 1);

  /* 5. 48-bit VA compat AS: high L0 mapping, vm_arch_skip_absent, zero frame leak */
  tests_run++;
  int free_before = frame_free_count();
  struct addr_space *as = vm_as_create(300); /* exercises pid > 255 ASID path too! */
  EXPECT_EQ(as != 0, 1);
  if (as) {
    EXPECT_EQ(vm_as_set_layout(as, VM_LAYOUT_COMPAT), 0);
    EXPECT_EQ(as->layout, VM_LAYOUT_COMPAT);
    EXPECT_EQ(as->va_lo == CP_COMPAT_FLOOR && as->va_hi == CP_VA_HI, 1);
    /* Low-VA ET_EXEC band [0x10000, 0x08000000) is allowed (python3.13 @ 0x400000),
       while kernel identity-map hole [0x08000000, 18 GiB) is strictly rejected. */
    EXPECT_EQ(vm_va_is_user(as, 0x00400000ULL), 1);
    EXPECT_EQ(vm_va_is_user(as, ARM_COMPAT_KHOLE_LO), 0);
    EXPECT_EQ(vm_va_is_user(as, 0x40080000ULL), 0);
    EXPECT_EQ(vm_va_is_user(as, ARM_COMPAT_VA_LO - 0x1000ULL), 0);
    EXPECT_EQ(vm_va_is_user(as, ARM_COMPAT_VA_LO), 1);
    EXPECT_EQ(vm_range_hits_hole(as, 0x07FF0000ULL, 0x20000ULL), 1);
    /* Map + walk a low-VA ET_EXEC page (triggers on-demand private L2[0..63]) */
    uint64_t skip_low0 = vm_arch_skip_absent(as, 0x00400000ULL);
    EXPECT_EQ(skip_low0 == ARM_COMPAT_LOW_HI, 1);
    uint64_t f_low = frame_alloc_zeroed();
    EXPECT_EQ(f_low != 0, 1);
    EXPECT_EQ(vm_arch_map(as, 0x00400000ULL, f_low, VM_PROT_READ | VM_PROT_EXEC, VMK_IMG), 0);
    uint64_t leaf = 0;
    EXPECT_EQ(vm_arch_walk(as, 0x00400000ULL, &leaf), 0);
    EXPECT_EQ(vm_arch_leaf_phys(leaf) == f_low, 1);
    /* High 48-bit VA (L0[1] = 512 GiB and L0[255] ~ 128 TiB) */
    uint64_t hi_va = 0x7ffff0000000ULL;
    uint64_t skip_l0 = vm_arch_skip_absent(as, 0x008000000000ULL);
    EXPECT_EQ(skip_l0 == 0x010000000000ULL, 1); /* skipped whole 512 GiB L0 slot */
    uint64_t f1 = frame_alloc_zeroed();
    EXPECT_EQ(f1 != 0, 1);
    EXPECT_EQ(vm_arch_map(as, hi_va, f1, VM_PROT_READ | VM_PROT_WRITE, VMK_ANON), 0);
    EXPECT_EQ(vm_arch_walk(as, hi_va, &leaf), 0);
    EXPECT_EQ(vm_arch_leaf_phys(leaf) == f1, 1);
    /* Adjacent 2 MiB slot in same L1/L2 is absent -> skip_absent jumps +2 MiB */
    uint64_t skip_l2 = vm_arch_skip_absent(as, hi_va + 0x200000ULL);
    EXPECT_EQ(skip_l2 == hi_va + 0x400000ULL, 1);
    /* ARM64 vDSO maps at CP_VDSO_VA with valid EM_AARCH64 ELF + rt_sigreturn */
    uint64_t vdso_pa = 0;
    EXPECT_EQ(arm64_vdso_get_page(&vdso_pa), 1);
    EXPECT_EQ(vdso_pa != 0, 1);
    const uint8_t *vp = (const uint8_t *)(uintptr_t)vdso_pa;
    EXPECT_EQ(vp[0] == 0x7Fu && vp[1] == 'E' && vp[2] == 'L' && vp[3] == 'F', 1);
    EXPECT_EQ(*(const uint16_t *)(vp + 18), 183u); /* EM_AARCH64 */
    EXPECT_EQ(*(const uint32_t *)(vp + ARM64_VDSO_SIGRETURN_OFF + 0), 0xD2801168u);
    EXPECT_EQ(*(const uint32_t *)(vp + ARM64_VDSO_SIGRETURN_OFF + 4), 0xD4000001u);
    EXPECT_EQ(vm_map_vdso(as) == CP_VDSO_VA, 1);
    EXPECT_EQ(vm_arch_walk(as, CP_VDSO_VA, &leaf), 0);
    EXPECT_EQ(vm_arch_leaf_phys(leaf) == vdso_pa, 1);
    vm_as_teardown(as);
    EXPECT_EQ(frame_free_count(), free_before); /* 0 leaked L0/L1/L2/L3/leaf frames */
  }
}
#endif

#endif /* !__x86_64__ */
