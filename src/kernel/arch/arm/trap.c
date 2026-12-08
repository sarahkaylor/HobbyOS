#include "trap.h"
#include "kline.h"

#include "fs.h"
#include "net.h"
#include "process.h"
#include "vdisplay.h"
#include "display_mode.h"
#include "setjmp.h"
#include "timer.h"
#include "lock.h"
#include "arch/cpu.h"
#include "arch/timer.h"
#include "syscall.h"
#include "errno.h"
#include "vfs.h"
#include "vm.h"
#include "blk_cache.h"

/* GB-027: /dev/input/event* ioctl + Linux-ABI event read (see x64 trap.c
 * for the ABI contract; register convention is regs[0]=a0, regs[1]=a1). */
#include "input_node.h"
#include "virtio_input.h"
#include "fb_mmap.h"
#include "frame.h" /* C1-k5: the exec env blob lives in a frame */
#include "kmem.h"
#include "linux_exec.h"
#include <stdint.h>

extern jmp_buf user_exit_context;

// External functions we need
extern void uart_puts(const char *s);
extern void uart_putc(char c);
extern void uart_print_hex(uint64_t val);
extern void print_int(int val);
// L8 ABI ext (row 87): boot-anchored REALTIME clock (src/kernel/time.c).
extern uint64_t hb_clock_realtime_ms(void);
/* L9 liveness: per-CPU ownership heartbeat bank owned by process.c.  The
   trap handlers below REFRESH it on every EL0->EL1 entry (IRQ, syscall,
   fault) so a core genuinely executing a process never looks 'dead' to the
   lost-owner reaper; refresh sites only ever WRITE.  Decision logic (the
   only reader) stays in process.c. */
extern volatile uint64_t cpu_heartbeat_ms[];

/* Defined below (line ~330); declared here for the early syscall helpers
   that are v2-aware since P2.2 S2.  P4: non-static — fs.c range-checks
   msghdr/iovec/cmsg blocks through the same arch helper. */
static int sys_user_range(uint64_t ptr, uint64_t len, int write);
int sys_user_range_ok(uint64_t ptr, uint64_t len);

/* GB-099 (from GB-057's instrumentation, 25f8512): process.c — shared by both
   arches — calls resume_mark(pid, sp) unconditionally immediately before
   enter_user_space, so the watchdog can compare "what this core is resuming"
   against the trap frame it last recorded.  x64 defined it; ARM did not, so
   `make ARCH=arm hobbyos.elf` failed to link (undefined symbol) and every ARM
   gate went dark.  This is the arch-appropriate ARM definition (not a silent
   stub): it emits the SAME record shape as x64 (per-CPU pid/sp), so GB-057's
   ARM resume diagnosis is not blinded.  Observation only. */
volatile int64_t resume_mark_pid[MAX_CPUS];
/* Shared schedule() polls this x64 watchdog hook; the ARM port has no watchdog
   dump yet, so the flag exists and stays 0 (it must still link). */
volatile int wd_dump_request = 0;
volatile uint64_t resume_mark_sp[MAX_CPUS];

void resume_mark(int pid, uint64_t target_sp) {
  uint32_t c = get_cpuid();
  if (c < MAX_CPUS) {
    resume_mark_pid[c] = pid;
    resume_mark_sp[c] = target_sp;
  }
}

/**
 * Prints the state of a trap frame for debugging purposes.
 * Triggers specifically when a certain syscall (like SYS_FORK) is invoked to
 * inspect register states before returning to user space.
 *
 * @param tf Pointer to the trap frame to inspect and print.
 */
void debug_print_tf(struct trap_frame *tf) {
  struct process *p = current_process();
  if (p && (p->abi_flags & PROC_FLAG_LINUX_ABI)) return;
  if (tf->regs[8] == 3) { // SYS_FORK is 3
    /* GB-082: whole-line atomicity.  The old four calls each took uart_lock,
       so on SMP other cores' bytes interleaved between "regs[0] = " and the
       value.  Build the record with kline and emit as ONE uart_puts. */
    struct kline k; kl_init(&k);
    kl_s(&k, "[DEBUG] Before eret, tf->regs[0] = ");
    kl_i(&k, (long)tf->regs[0]);
    kl_s(&k, " ELR = ");
    kl_hex(&k, (unsigned long)tf->elr);
    kl_c(&k, '\n');
    kl_emit(&k);
  }
}

extern void gic_enable_interrupt(uint32_t intid);
extern uint32_t gic_acknowledge_interrupt(void);
extern void gic_end_interrupt(uint32_t intid);
extern void virtio_blk_handle_irq(void);
extern uint32_t virtio_blk_irq;

#define TIMER_PPI_INTID 27

static void sys_write_console(struct trap_frame *tf) {
  uint64_t ptr = tf->regs[0];
  int len = (int)tf->regs[1]; /* WK-1 M3: honor the length */
  struct process *p = current_process();
  /* SEC-2 (security-plan.md #2): the legacy no-context branch range-checked
     the raw user pointer and then read it byte-by-byte in kernel mode,
     assuming everything inside the window was a valid mapped buffer.  With
     an address space present, console_write_user now validates AND copies
     atomically per page (vm_user_read); without one there is nothing to
     validate against, so reject instead of guessing. */
  tf->regs[0] =
      (uint64_t)(p ? console_write_user(p, (const void *)ptr, len) : -EFAULT);
}

static void sys_exit(struct trap_frame *tf) { process_exit(tf); }

static void sys_fork(struct trap_frame *tf) {
  int pid = process_fork(tf);
  tf->regs[0] = pid < 0 ? (uint64_t)-EAGAIN : (uint64_t)pid;
  /* GB-082: ONE uart_puts for the whole record (same fix as x64/trap.c).  Three
     calls let a peer CPU's uart_puts land between them and fuse two records on
     one line — measured as the last two-record lines in the ARM tier:
       [KERNEL] sys_fork: tf->regs[0] is now [WAVE-TRY] TAC.BIN */
  {
    char b[64];
    int li = 0;
    const char *pre = "[KERNEL] sys_fork: tf->regs[0] is now ";
    while (*pre && li < 40) b[li++] = *pre++;
    int v = (int)tf->regs[0];
    if (v < 0) { b[li++] = '-'; v = -v; }
    char t[12];
    int ti = 0;
    if (v == 0) t[ti++] = '0';
    while (v > 0 && ti < 11) { t[ti++] = (char)('0' + (v % 10)); v /= 10; }
    while (ti > 0 && li < 62) b[li++] = t[--ti];
    b[li++] = '\n';
    b[li] = 0;
    uart_puts(b);
  }
}

static void sys_open(struct trap_frame *tf) {
  const char *filename = (const char *)tf->regs[0];
  int flags = (int)tf->regs[1];
  struct process *caller = current_process();
  if (sys_user_range_ok((uint64_t)filename, 1)) {
    /* file_open returns >= 0 (fd) or a negative errno it picked itself
       (ENOENT/EEXIST/EMFILE), which errno_ret decodes in libc. */
    tf->regs[0] = file_open(caller, filename, flags);
  } else {
    tf->regs[0] = -EFAULT;
  }
}

static void sys_close(struct trap_frame *tf) {
  int fd = (int)tf->regs[0];
  struct process *caller = current_process();
  int r = file_close(caller, fd);
  tf->regs[0] = r < 0 ? -EBADF : r;
}

static void sys_dup(struct trap_frame *tf) {
  struct process *caller = current_process();
  tf->regs[0] = (uint64_t)file_dup(caller, (int)tf->regs[0]);
}

static void sys_dup2(struct trap_frame *tf) {
  struct process *caller = current_process();
  int r = file_dup2(caller, (int)tf->regs[0], (int)tf->regs[1]);
  tf->regs[0] = (uint64_t)(r < 0 ? -EBADF : r);
}

static void sys_read(struct trap_frame *tf) {
  int fd = (int)tf->regs[0];
  void *buf = (void *)tf->regs[1];
  int size = (int)tf->regs[2];
  struct process *caller = current_process();
  if (sys_user_range((uint64_t)buf, size > 0 ? (uint64_t)size : 0, 1)) {
    /* GB-308: read into the CALLER's range through the bounce helper —
       file_read() writes straight into `buf`, and an unbacked page there
       faults with the kernel's CS (see file_read_user in fs.c). */
    int ret = file_read_user(caller, fd, (uint64_t)buf, size, tf);

    if (ret == -2) {
      tf->elr -= 4; // Restart syscall
      schedule(tf, 0);
    } else if (ret < 0) {
      /* P4 (docs/browser/p4-ipc-design.md §6.5): new fd types return
       * -errno (< -1); -1 keeps the historical EBADF mapping for the
       * legacy backends (fat16_read, pipe_read, …).  -2 is the restart
       * marker handled above. */
      tf->regs[0] = (ret == -1) ? (uint64_t)-EBADF : (uint64_t)ret;
    } else {
      tf->regs[0] = ret;
    }
  } else {
    tf->regs[0] = -EFAULT;
  }
}

static void sys_get_args(struct trap_frame *tf) {
  char *buf = (char *)tf->regs[0];
  int size = (int)tf->regs[1];
  struct process *cur = process_group(current_process()); /* P1 (D7) */
  if (cur && buf && sys_user_range((uint64_t)buf, (uint64_t)size, 1)) {
    int i = 0;
    while (cur->args[i] && i < size - 1) {
      buf[i] = cur->args[i];
      i++;
    }
    buf[i] = '\0';
    tf->regs[0] = 0;
  } else {
    tf->regs[0] = -1;
  }
}

struct sys_meminfo {
  uint64_t total_bytes;
  uint64_t free_bytes;
};

struct sys_netinfo {
  uint32_t ip;
  uint32_t subnet_mask;
  uint32_t gateway;
  uint8_t mac[6];
  /* F1.7 (DHCP → DNS hand-off): appended; only written when the caller's
   * buffer covers the extended size, so pre-extension callers still work. */
  uint32_t dns;
};

struct sys_cpuinfo {
  uint64_t uptime_ms;
  uint64_t total_idle_ms;
  int num_cpus;
};

struct sys_time {
  uint64_t epoch;
  int year;
  int month;
  int day;
  int hour;
  int minute;
  int second;
  int weekday;
};

struct sys_fsinfo {
  uint64_t total_bytes;
  uint64_t free_bytes;
};

/* cmd 10 (L35): NFS READ traffic counters.  Mirrors struct sys_nfsio in
 * src/user_include/libc.h. */
struct sys_nfsio {
  uint64_t bytes;
  uint64_t ops;
};

static void sys_sysinfo(struct trap_frame *tf) {
  int cmd = (int)tf->regs[0];
  void *buf = (void *)tf->regs[1];
  int size = (int)tf->regs[2];

  if (cmd == 1) { // Uptime
    extern uint64_t timer_get_ms(void);
    tf->regs[0] = timer_get_ms();
    return;
  }

  if (sys_user_range((uint64_t)buf, size > 0 ? (uint64_t)size : 0, 1)) {
    if (cmd == 2) { // Memory usage
      if (size >= (int)sizeof(struct sys_meminfo)) {
        struct sys_meminfo *info = (struct sys_meminfo *)buf;
        int total_blocks = process_get_total_blocks();
        int used_blocks = process_get_used_blocks();
        info->total_bytes = (uint64_t)total_blocks * USER_REGION_SIZE;
        info->free_bytes = (uint64_t)(total_blocks - used_blocks) * USER_REGION_SIZE;
        tf->regs[0] = 0;
      } else {
        tf->regs[0] = -1;
      }
    } else if (cmd == 3) { // Process list
      int count = size / sizeof(struct sys_procinfo);
      tf->regs[0] = process_get_info_list((struct sys_procinfo *)buf, count);
    } else if (cmd == 4) { // Network interface config
      /* The dns field (F1.7) extends the F0 layout: a caller whose buffer
         covers only the old size still gets ip/mask/gw/mac and succeeds. */
      int base_size = (int)(sizeof(struct sys_netinfo) - sizeof(uint32_t));
      if (size >= base_size) {
        struct sys_netinfo *info = (struct sys_netinfo *)buf;
        extern uint32_t net_get_ip(void);
        extern uint32_t net_get_netmask(void);
        extern uint32_t net_get_gateway(void);
        extern void net_get_mac(uint8_t mac[6]);
        info->ip = net_get_ip();
        info->subnet_mask = net_get_netmask();
        info->gateway = net_get_gateway();
        net_get_mac(info->mac);
        if (size >= (int)sizeof(struct sys_netinfo)) {
          extern uint32_t net_get_dns(void);
          info->dns = net_get_dns();
        }
        tf->regs[0] = 0;
      } else {
        tf->regs[0] = -1;
      }
    } else if (cmd == 5) { // CPU usage info
      if (size >= (int)sizeof(struct sys_cpuinfo)) {
        struct sys_cpuinfo *info = (struct sys_cpuinfo *)buf;
        info->uptime_ms = timer_get_ms();
        info->total_idle_ms = process_get_total_idle_ms();
        info->num_cpus = process_get_num_cpus();
        tf->regs[0] = 0;
      } else {
        tf->regs[0] = -1;
      }
    } else if (cmd == 6) { // Wall-clock time (PL031 RTC)
      if (size >= (int)sizeof(struct sys_time)) {
        extern uint64_t rtc_read_epoch(void);
        extern void rtc_epoch_to_time(uint64_t epoch, int *year, int *month,
                                      int *day, int *hour, int *minute,
                                      int *second, int *weekday);
        struct sys_time *info = (struct sys_time *)buf;
        uint64_t epoch = rtc_read_epoch();
        if (epoch == 0) {
          tf->regs[0] = -1; // no RTC / not yet set
        } else {
          rtc_epoch_to_time(epoch, &info->year, &info->month, &info->day,
                            &info->hour, &info->minute, &info->second,
                            &info->weekday);
          info->epoch = epoch;
          tf->regs[0] = 0;
        }
      } else {
        tf->regs[0] = -1;
      }
    } else if (cmd == 7) { // Filesystem statistics for the cwd's filesystem
      if (size >= (int)sizeof(struct sys_fsinfo)) {
        struct sys_fsinfo *info = (struct sys_fsinfo *)buf;
        extern int vfs_stats(uint64_t *total, uint64_t *free_bytes);
        tf->regs[0] = vfs_stats(&info->total_bytes, &info->free_bytes);
      } else {
        tf->regs[0] = -1;
      }
    } else if (cmd == 8) { // Mount table snapshot (NFS mounts)
      int max = size / (int)sizeof(struct vfs_mountinfo);
      if (max < 0) max = 0;
      int count = vfs_mount_count();
      int n = count < max ? count : max;
      struct vfs_mountinfo *out = (struct vfs_mountinfo *)buf;
      int written = 0;
      for (int i = 0; i < count && written < n; i++) {
        if (vfs_mount_info(i, &out[written]) == 0) written++;
      }
      tf->regs[0] = written;
    } else if (cmd == 9) { // Block cache stats (docs/blk-cache.md)
      if (size >= (int)sizeof(struct blk_cache_stats)) {
        blk_cache_get_stats((struct blk_cache_stats *)buf);
        tf->regs[0] = 0;
      } else {
        tf->regs[0] = -1;
      }
    } else if (cmd == 10) { // NFS READ traffic counters (L35 bench)
      if (size >= (int)sizeof(struct sys_nfsio)) {
        extern volatile uint64_t nfs_io_bytes, nfs_io_ops;
        struct sys_nfsio *io = (struct sys_nfsio *)buf;
        io->bytes = nfs_io_bytes;
        io->ops = nfs_io_ops;
        tf->regs[0] = 0;
      } else {
        tf->regs[0] = -1;
      }
    } else {
      tf->regs[0] = -1;
    }
  } else {
    tf->regs[0] = -1;
  }
}

static void sys_unlink(struct trap_frame *tf) {
  const char *filename = (const char *)tf->regs[0];
  if (sys_user_range_ok((uint64_t)filename, 1)) {
    extern int vfs_unlink(const char *path);
    int r = vfs_unlink(filename);
    tf->regs[0] = r < 0 ? -ENOENT : r;
  } else {
    tf->regs[0] = -EFAULT;
  }
}

static void sys_rename(struct trap_frame *tf) {
  const char *oldname = (const char *)tf->regs[0];
  const char *newname = (const char *)tf->regs[1];
  if (sys_user_range_ok((uint64_t)oldname, 1) &&
      sys_user_range_ok((uint64_t)newname, 1)) {
    extern int vfs_rename(const char *oldp, const char *newp);
    int r = vfs_rename(oldname, newname);
    tf->regs[0] = r < 0 ? -ENOENT : r;
  } else {
    tf->regs[0] = -EFAULT;
  }
}

static void sys_connect(struct trap_frame *tf) {
  uint32_t ip = (uint32_t)tf->regs[0];
  uint16_t port = (uint16_t)tf->regs[1];
  int protocol = (int)tf->regs[2];
  struct process *caller = current_process();

  extern int file_connect(struct process *caller, uint32_t ip, uint16_t port, int protocol);
  int r = file_connect(caller, ip, port, protocol);
  tf->regs[0] = r < 0 ? -EIO : r;
}

/* ---- Phase F1 (browser.md A.1a, frozen): sockets + select (65-71) ------
 * Thin argument/pointer layers over the fs.c engine; the select restart
 * follows the pipe_read -2 convention (rewind ELR over the svc, schedule
 * away; the syscall re-executes on wake). */

/* True when [ptr, ptr+len) lies inside the caller's user region: the v2
 * address-space walk for a v2 process (vm_touch demand-commits the pages),
 * the legacy 32 MiB block window for v1/kernel tasks.  `write` selects the
 * access mode: out-buffers must pass write=1 so a not-yet-touched user
 * page is materialized writable before the kernel stores into it (an EL1
 * store to an absent v2 page is a fatal kernel fault; the trap keeps
 * TTBR0 = the process AS, so once resident the store itself is legal). */
static int sys_user_range(uint64_t ptr, uint64_t len, int write) {
  struct process *p = current_process();
  if (p && p->as) {
    /* P2.2 (S2): a v2 process answers to the address-space walk instead
       of the legacy 32 MiB range. */
    if (len == 0) len = 1;
    return vm_range_ok(p, ptr, len, write) == 0;
  }
  if (ptr < USER_VIRT_BASE) return 0;
  if (len > USER_REGION_SIZE) return 0;
  return ptr - USER_VIRT_BASE <= USER_REGION_SIZE - len;
}

/* Read-side sugar (in-buffers, strings, structures the kernel only reads).
 * P4: non-static — fs.c range-checks msghdr/iovec/cmsg blocks through this
 * same arch helper (extern in fs.c). */
int sys_user_range_ok(uint64_t ptr, uint64_t len) {
  return sys_user_range(ptr, len, 0);
}

static void sys_socket(struct trap_frame *tf) {
  struct process *caller = current_process();
  tf->regs[0] = (uint64_t)file_socket(caller, (int)tf->regs[0],
                                      (int)tf->regs[1], (int)tf->regs[2]);
}

static void sys_connect_fd(struct trap_frame *tf) {
  struct process *caller = current_process();
  tf->regs[0] = (uint64_t)file_socket_connect(caller, (int)tf->regs[0],
                                              (uint32_t)tf->regs[1],
                                              (uint16_t)tf->regs[2]);
}

/* P6.1: the record-lock commands (F_GETLK/F_SETLK/F_SETLKW) carry a user
 * pointer to the LP64 struct flock in regs[2]; validate its range and its
 * 8-byte natural alignment here (the fs layer then parses it byte-wise).
 * Other commands keep the int-flag meaning, now passed full-width so a
 * pointer is never truncated. */
static void sys_fcntl(struct trap_frame *tf) {
  struct process *caller = current_process();
  int cmd = (int)tf->regs[1];
  uint64_t arg = tf->regs[2];
  if ((cmd == K_F_GETLK || cmd == K_F_SETLK || cmd == K_F_SETLKW) &&
      ((arg & 7) || !sys_user_range_ok(arg, K_FLOCK_SIZE))) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return;
  }
  tf->regs[0] = (uint64_t)file_fcntl(caller, (int)tf->regs[0], cmd, arg);
}

static void sys_select(struct trap_frame *tf) {
  int nfds = (int)tf->regs[0];
  struct fd_set_k *rd = (struct fd_set_k *)tf->regs[1];
  struct fd_set_k *wr = (struct fd_set_k *)tf->regs[2];
  struct fd_set_k *ex = (struct fd_set_k *)tf->regs[3];
  int timeout_ms = (int)tf->regs[4];
  struct process *caller = current_process();

  if ((rd && !sys_user_range_ok((uint64_t)rd, sizeof(struct fd_set_k))) ||
      (wr && !sys_user_range_ok((uint64_t)wr, sizeof(struct fd_set_k))) ||
      (ex && !sys_user_range_ok((uint64_t)ex, sizeof(struct fd_set_k)))) {
    tf->regs[0] = -EFAULT;
    return;
  }

  int r = file_select(caller, nfds, rd, wr, ex, timeout_ms);
  if (r == -2) {
    tf->elr -= 4; // Restart the syscall when the slice expires
    schedule(tf, 0);
  } else {
    tf->regs[0] = (uint64_t)r;
  }
}

/* --- P4 (docs/browser/p4-ipc-design.md §6): poll/socketpair/sendmsg/
 * recvmsg (76-79).  Same house shape: validate pointers up front, then a
 * thin layer over the fs.c engine; -2 parks ride the pipe restart. ------ */

/* SYS_POLL (76): (struct pollfd *fds, int nfds, int timeout_ms) -> count. */
static void sys_poll(struct trap_frame *tf) {
  struct k_pollfd *fds = (struct k_pollfd *)tf->regs[0];
  int nfds = (int)tf->regs[1];
  int timeout_ms = (int)tf->regs[2];
  struct process *caller = current_process();

  if (nfds < 0 || nfds > K_FD_SETSIZE) {
    tf->regs[0] = -EINVAL;
    return;
  }
  if (nfds > 0 &&
      (!fds || ((uint64_t)fds & 3) != 0 ||
       !sys_user_range_ok((uint64_t)fds, (uint64_t)nfds * sizeof(struct k_pollfd)))) {
    tf->regs[0] = -EFAULT; /* range + natural (4-byte) alignment, §6.5 */
    return;
  }

  int r = file_poll(caller, fds, nfds, timeout_ms);
  if (r == -2) {
    tf->elr -= 4; // Restart the syscall when the slice expires
    schedule(tf, 0);
    /* GB-057 diagnostic: reaching here means schedule() returned WITHOUT a
       switch -- the same counter as x64/trap.c; see poll_park_returns in
       process.c for why that is the wedge's signature. */
    { extern int poll_park_returns; poll_park_returns++; }
  } else {
    tf->regs[0] = (uint64_t)r;
  }
}

/* SYS_SOCKETPAIR (77): (domain, type, proto, int fds[2]) -> 0 | -errno. */
static void sys_socketpair(struct trap_frame *tf) {
  int domain = (int)tf->regs[0];
  int type = (int)tf->regs[1];
  int proto = (int)tf->regs[2];
  int *ufds = (int *)tf->regs[3];
  struct process *caller = current_process();

  if (!ufds || ((uint64_t)ufds & 3) != 0 ||
      !sys_user_range_ok((uint64_t)ufds, 2 * sizeof(int))) {
    tf->regs[0] = -EFAULT; /* validated before any allocation (§3) */
    return;
  }

  int out[2] = {-1, -1};
  int r = file_socketpair(caller, domain, type, proto, out);
  if (r == 0) {
    ufds[0] = out[0];
    ufds[1] = out[1];
  }
  tf->regs[0] = (uint64_t)r;
}

/* SYS_SENDMSG (78): (fd, struct msghdr *msg, flags) -> bytes | -errno. */
static void sys_sendmsg(struct trap_frame *tf) {
  int fd = (int)tf->regs[0];
  uint64_t umsg = tf->regs[1];
  int flags = (int)tf->regs[2];
  struct process *caller = current_process();

  if (!sys_user_range_ok(umsg, sizeof(struct k_msghdr))) {
    tf->regs[0] = -EFAULT;
    return;
  }
  int r = file_sendmsg(caller, fd, umsg, flags);
  if (r == -2) {
    tf->elr -= 4; // blocked on a full queue / deadlock-free park
    schedule(tf, 0);
  } else {
    tf->regs[0] = (uint64_t)r;
  }
}

/* SYS_RECVMSG (79): (fd, struct msghdr *msg, flags) -> bytes | -errno. */
static void sys_recvmsg(struct trap_frame *tf) {
  int fd = (int)tf->regs[0];
  uint64_t umsg = tf->regs[1];
  int flags = (int)tf->regs[2];
  struct process *caller = current_process();

  if (!sys_user_range_ok(umsg, sizeof(struct k_msghdr))) {
    tf->regs[0] = -EFAULT;
    return;
  }
  int r = file_recvmsg(caller, fd, umsg, flags);
  if (r == -2) {
    tf->elr -= 4; // blocked on an empty queue
    schedule(tf, 0);
  } else {
    tf->regs[0] = (uint64_t)r;
  }
}

/* --- P1 (browser.md A.1b): threads, futex-lite, TLS (72-75) -------------
 * One else-if per syscall in the dispatch chain above (never a table).
 * Args: x0..x3 = regs[0..3]. */

/* SYS_THREAD_CREATE (72): (entry, arg, stack, flags) -> tid | -errno. */
static void sys_thread_create(struct trap_frame *tf) {
  struct process *caller = current_process();
  tf->regs[0] = (uint64_t)(int64_t)process_thread_create(
      caller, tf->regs[0], tf->regs[1], tf->regs[2], tf->regs[3]);
}

/* SYS_FUTEX (73): (uaddr, op, val, timeout_ms) -> 0/count | -errno.  A WAIT
 * park never returns here: the resume re-enters user space with
 * context[0]. */
static void sys_futex(struct trap_frame *tf) {
  struct process *caller = current_process();
  tf->regs[0] = (uint64_t)(int64_t)process_futex(
      caller, tf, tf->regs[0], (int)tf->regs[1], (int64_t)tf->regs[2],
      (int64_t)tf->regs[3]);
}

/* SYS_THREAD_EXIT (74): noreturn -- exits only the calling thread. */
static void sys_thread_exit(struct trap_frame *tf) {
  process_thread_exit(tf, tf->regs[0]);
}

/* SYS_SET_TLS (75): (tls) -> 0 | -EINVAL. */
static void sys_set_tls(struct trap_frame *tf) {
  struct process *caller = current_process();
  uint64_t tls = tf->regs[0];
  int r = process_set_tls(caller, tls);
  tf->regs[0] = (uint64_t)(int64_t)r;
}

/* --- IceWM M1 (icewm.md section 4.1): named AF_UNIX (96-102).  Thin
 * layer over fs.c, which validates every user range before changing any
 * state; -2 parks (blocking accept/connect) ride the pipe restart. ---- */

static void sys_bind(struct trap_frame *tf) {
  tf->regs[0] = (uint64_t)(int64_t)file_bind_user(
      current_process(), (int)tf->regs[0], tf->regs[1], (int)tf->regs[2]);
}

static void sys_listen(struct trap_frame *tf) {
  tf->regs[0] = (uint64_t)(int64_t)file_listen(current_process(),
                                               (int)tf->regs[0], (int)tf->regs[1]);
}

static void sys_accept4(struct trap_frame *tf) {
  struct process *caller = current_process();
  int r = file_accept_user(caller, (int)tf->regs[0], tf->regs[1], tf->regs[2],
                           (int)tf->regs[3]);
  if (r == -2) {
    tf->elr -= 4; /* restart when woken (pipe park model) */
    schedule(tf, 0);
  } else {
    tf->regs[0] = (uint64_t)(int64_t)r;
  }
}

static void sys_connect_addr(struct trap_frame *tf) {
  struct process *caller = current_process();
  int r = file_connect_user(caller, (int)tf->regs[0], tf->regs[1], tf->regs[2]);
  if (r == -2) {
    /* GB-181: -ENOENT is 2, so a connect() to a missing path name returns
       exactly the park/restart sentinel.  usock_name_park() sets the caller
       BLOCKED before returning -2, and a waker may already have flipped it
       to READY; a caller in any other state got -ENOENT from
       usock_name_lookup().  Treat that as the errno it is -- otherwise the
       trap rewinds elr and re-executes the same connect() forever. */
    if (!caller || (caller->state != PROC_STATE_BLOCKED &&
                    caller->state != PROC_STATE_READY)) {
      tf->regs[0] = (uint64_t)(int64_t)-ENOENT;
      return;
    }
    tf->elr -= 4; /* restart when woken (pipe park model) */
    schedule(tf, 0);
  } else {
    tf->regs[0] = (uint64_t)(int64_t)r;
  }
}

static void sys_getsockname(struct trap_frame *tf) {
  tf->regs[0] = (uint64_t)(int64_t)file_sockname_user(
      current_process(), (int)tf->regs[0], 0, tf->regs[1], tf->regs[2]);
}

static void sys_getpeername(struct trap_frame *tf) {
  tf->regs[0] = (uint64_t)(int64_t)file_sockname_user(
      current_process(), (int)tf->regs[0], 1, tf->regs[1], tf->regs[2]);
}

static void sys_shutdown(struct trap_frame *tf) {
  tf->regs[0] = (uint64_t)(int64_t)file_shutdown(current_process(),
                                                 (int)tf->regs[0], (int)tf->regs[1]);
}

static void sys_getsockopt(struct trap_frame *tf) {
  void *val = (void *)tf->regs[3];
  int *len = (int *)tf->regs[4];
  struct process *caller = current_process();

  if (!val || !len || !sys_user_range((uint64_t)val, sizeof(int), 1) ||
      !sys_user_range((uint64_t)len, sizeof(int), 1)) {
    tf->regs[0] = -EFAULT;
    return;
  }
  /* IceWM M1: SO_PEERCRED writes a 12-byte struct ucred; validate what
   * the caller's *len offers beyond one int (capped). */
  if (*len > (int)sizeof(int) &&
      !sys_user_range((uint64_t)val, (uint64_t)(*len > 64 ? 64 : *len), 1)) {
    tf->regs[0] = -EFAULT;
    return;
  }
  tf->regs[0] = (uint64_t)file_socket_getopt(caller, (int)tf->regs[0],
                                             (int)tf->regs[1],
                                             (int)tf->regs[2], val, len);
}

static void sys_setsockopt(struct trap_frame *tf) {
  const void *val = (const void *)tf->regs[3];
  int len = (int)tf->regs[4];
  struct process *caller = current_process();

  if (len < 0) {
    tf->regs[0] = -EINVAL;
    return;
  }
  if (val && len > 0 && !sys_user_range_ok((uint64_t)val, (uint64_t)len)) {
    tf->regs[0] = -EFAULT;
    return;
  }
  tf->regs[0] = (uint64_t)file_socket_setopt(caller, (int)tf->regs[0],
                                             (int)tf->regs[1],
                                             (int)tf->regs[2], val, len);
}

/* SYS_GETRANDOM (F1.4): mixed kernel entropy, see net.c's entropy pool. */
static void sys_getrandom(struct trap_frame *tf) {
  void *buf = (void *)tf->regs[0];
  uint32_t len = (uint32_t)tf->regs[1];
  unsigned int flags = (unsigned int)tf->regs[2];

  if ((flags & ~7u) || len > (1u << 20)) { /* allow GRND_NONBLOCK|RANDOM|INSECURE */
    tf->regs[0] = -EINVAL;
    return;
  }
  if (len == 0) {
    tf->regs[0] = 0;
    return;
  }
  if (!sys_user_range((uint64_t)buf, len, 1)) {
    tf->regs[0] = -EFAULT;
    return;
  }
  tf->regs[0] = (uint64_t)net_get_random_bytes(buf, len);
}

/* L8 ABI extension (row 87): (clk_id, struct timespec*) -> 0 | -EINVAL |
 * -EFAULT.  CLOCK_REALTIME (0) is the boot-anchored wall clock (RTC epoch
 * at boot + monotonic uptime); CLOCK_MONOTONIC (1) is timer_get_ms(). */
static void sys_gettime(struct trap_frame *tf) {
  int clk = (int)tf->regs[0];
  void *tp = (void *)tf->regs[1];
  int64_t *sec = (int64_t *)tp;
  int64_t *nsec = sec + 1;
  uint64_t ms;

  if (!tp || !sys_user_range((uint64_t)tp, 16, 1)) {
    tf->regs[0] = -EFAULT;
    return;
  }
  if (clk == 0) {               /* CLOCK_REALTIME */
    ms = hb_clock_realtime_ms();
  } else if (clk == 1) {        /* CLOCK_MONOTONIC */
    extern uint64_t timer_get_ms(void);
    ms = timer_get_ms();
  } else {
    tf->regs[0] = -EINVAL;
    return;
  }
  *sec = (int64_t)(ms / 1000);
  *nsec = (int64_t)((ms % 1000) * 1000000);
  tf->regs[0] = 0;
}

/* L8 ABI extension (row 88): (struct hb_stackinfo*) -> 0 | -EFAULT.
 * Returns the calling process's MAIN-THREAD kernel-created stack region:
 * v2 = [USER_MAIN_STK_LIMIT_V2, +USER_MAIN_STK_SIZE); v1 = the cleared top
 * USER_STACK_CLEAR_SIZE bytes of the 32 MiB user region.  WebKit's
 * StackBounds (UNIX branch) gets the same numbers via pthread_getattr_np. */
static void sys_getstack(struct trap_frame *tf) {
  struct process *p = current_process();
  void *out = (void *)tf->regs[0];
  uint64_t *base = (uint64_t *)out;
  uint64_t *size = base + 1;

  if (!out || !sys_user_range((uint64_t)out, 16, 1)) {
    tf->regs[0] = -EFAULT;
    return;
  }
  if (p && p->as) {             /* v2 */
    *base = USER_MAIN_STK_LIMIT_V2;
    *size = USER_MAIN_STK_SIZE;
  } else {                      /* v1 */
    *base = USER_VIRT_BASE + USER_REGION_SIZE - USER_STACK_CLEAR_SIZE;
    *size = USER_STACK_CLEAR_SIZE;
  }
  tf->regs[0] = 0;
}

static void sys_sleep(struct trap_frame *tf) {
  int ms = (int)tf->regs[0];
  struct process *cur = current_process();
  if (cur && ms > 0) {
    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    cur->wake_ms = timer_get_ms() + ms;
    cur->state = PROC_STATE_BLOCKED;
    spinlock_release_irqrestore(&proc_lock, flags);
    schedule(tf, 0);
  } else {
    tf->regs[0] = 0;
  }
}

static void sys_write(struct trap_frame *tf) {
  int fd = (int)tf->regs[0];
  const void *buf = (const void *)tf->regs[1];
  int size = (int)tf->regs[2];
  struct process *caller = current_process();
  if (sys_user_range((uint64_t)buf, size > 0 ? (uint64_t)size : 0, 0)) {
    int ret = file_write(caller, fd, buf, size, tf);

    if (ret == -2) {
      tf->elr -= 4; // Restart syscall
      schedule(tf, 0);
    } else if (ret < 0) {
      /* P4/P5 carve-out (docs/browser/p4-ipc-design.md §6.5): a backend's
         rich negative errno (e.g. -EPIPE from a closed pipe peer) passes
         through; only the legacy -1 keeps the historical EBADF mapping
         for the older backends.  -2 is the restart marker handled above. */
      tf->regs[0] = (ret == -1) ? (uint64_t)-EBADF : (uint64_t)(int64_t)ret;
    } else {
      tf->regs[0] = ret;
    }
  } else {
    tf->regs[0] = -EFAULT;
  }
}

extern int load_and_run_program_in_scheduler(const char *filename, int stdin_fd, int stdout_fd, int stderr_fd, int caller_pid);
extern int load_and_run_program_in_scheduler_args(const char *filename, int stdin_fd, int stdout_fd, int stderr_fd, int caller_pid, const char *args);
extern struct process *process_get_pcb(int pid);

extern int u_strcpy(const char *src, char *dst, int cap);

struct sys_spawn_args {
  char filename[SYSSTAT_PATH_MAX];
  int stdin_fd;
  int stdout_fd;
  int stderr_fd;
  int caller_pid;
  char args[HO_FLAT_ARGS_LEN]; /* w5 (vi): flat args cap 1024 */
};

/* SEC-OBS-A + Gate C2: indexed by caller->pid across MAX_PROCESSES, backed by
 * process.c's spawn_block frame pool so 2048 slots stay out of static .bss. */
static struct sys_spawn_args *spawn_args_slot(int pid) {
  static struct sys_spawn_args *pool;
  if (!pool) {
    pool = (struct sys_spawn_args *)process_spawn_args_region(
        (uint64_t)sizeof(struct sys_spawn_args) * MAX_PROCESSES);
  }
  if (!pool || pid < 0 || pid >= MAX_PROCESSES)
    return 0;
  return &pool[pid];
}

extern void kernel_exit(void);

static void sys_spawn_worker(void *arg) {
  struct sys_spawn_args *args = (struct sys_spawn_args *)arg;

  int child_pid = load_and_run_program_in_scheduler_args(args->filename, args->stdin_fd, args->stdout_fd, args->stderr_fd, args->caller_pid, args->args);

  struct process *caller = process_get_pcb(args->caller_pid);
  if (caller) {
    extern spinlock_t proc_lock;
    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    if (caller->state == PROC_STATE_WAIT_SPAWN) {
      caller->spawn_retval = child_pid;
      caller->context[0] = child_pid; // return value in x0
      proc_mark_ready(caller);
    }
    spinlock_release_irqrestore(&proc_lock, flags);
  }

  kernel_exit();
}

static void sys_spawn(struct trap_frame *tf) {
  const char *filename = (const char *)tf->regs[0];
  int stdin_fd = (int)tf->regs[1];
  int stdout_fd = (int)tf->regs[2];
  int stderr_fd = (int)tf->regs[3];
  const char *args_ptr = (const char *)tf->regs[4];

  struct process *caller = current_process();
  if (!caller) {
    tf->regs[0] = -1;
    return;
  }

  if (sys_user_range_ok((uint64_t)filename, 1)) {

    /* SEC-OBS-A: pid indexes spawn_args_pool; refuse a corrupt/out-of-range
     * pid before writing through it. */
    struct sys_spawn_args *args = spawn_args_slot(caller->pid);
    if (!args) {
      tf->regs[0] = -1;
      return;
    }

    if (!u_strcpy(filename, args->filename, (int)sizeof args->filename)) {
      tf->regs[0] = -1;
      return;
    }

    args->stdin_fd = stdin_fd;
    args->stdout_fd = stdout_fd;
    args->stderr_fd = stderr_fd;
    args->caller_pid = caller->pid;

    if (args_ptr && sys_user_range_ok((uint64_t)args_ptr, 1)) {
      int k = 0;
      while (args_ptr[k] && k < HO_FLAT_ARGS_LEN - 1) {
        args->args[k] = args_ptr[k];
        k++;
      }
      args->args[k] = '\0';
    } else {
      args->args[0] = '\0';
    }

    extern spinlock_t proc_lock;
    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    save_context(caller, tf);
    caller->spawn_retval = -1;  /* failure default until the worker reports */
    {
      extern uint64_t timer_get_ms(void);
      /* GB-063: bound the parked wait -- see SPAWN_WAIT_BUDGET_MS. */
      caller->spawn_deadline_ms = timer_get_ms() + SPAWN_WAIT_BUDGET_MS;
    }
    caller->state = PROC_STATE_WAIT_SPAWN;
    spinlock_release_irqrestore(&proc_lock, flags);

    extern uint64_t timer_get_ms(void);
    int wpid = process_create_kernel_nowait_named(sys_spawn_worker, args,
                                                  "[kspawn]");
    /* GB-057: this used to retry the worker slot for up to ~30 minutes
       (18000 x 100 ms) of HOT SPIN on the calling CPU.  Under the boot
       test wave the process table is legitimately full, and every spawn
       caller parks in WAIT_SPAWN holding a PCB slot while its worker
       needs a free slot from that same table: waiting longer can never
       fix that — it is a circular wait, and several cores burning it at
       once wedges the guest (watchdog: "console silent for more than
       20 s", 7 CPUs at age 350 s inside this syscall, loader starved).
       Wait while the free-slot count is MOVING (other processes exiting
       and freeing rows — the transient case), then take the failure path
       below: its -1 is the documented retryable class, and spawn2 callers
       retry it with usleep(), i.e. they yield the CPU instead of stealing
       it. */
    uint64_t t_start = timer_get_ms();
    uint64_t last_progress = t_start;
    int free_before = -1;
    for (int attempt = 0; attempt < 500 && wpid < 0; attempt++) {
      uint64_t t0 = timer_get_ms();
      for (volatile int spin = 0; spin < 400000; spin++) {
        if (timer_get_ms() - t0 >= 10u) break;
      }
      wpid = process_create_kernel_nowait_named(sys_spawn_worker, args,
                                                "[kspawn]");
      if (wpid >= 0) break;
      int free_now = process_free_slots();
      uint64_t now = timer_get_ms();
      if (free_now != free_before) {
        free_before = free_now;
        last_progress = now;
      } else if (now - last_progress >= 2000u) {
        break; /* table stalled: waiting further cannot succeed */
      }
      if (now - t_start >= 5000u)
        break;
    }
    if (wpid < 0) {
      /* no free process slot for the spawn worker: the caller must not
         sit in WAIT_SPAWN forever waiting for a worker that can never
         run — release it with a failure return instead.  The resume path
         restores x0 from context[0], so the failure value must be stored
         there (the saved context still holds the spawn arguments, not a
         return value). */
      flags = spinlock_acquire_irqsave(&proc_lock);
      caller->spawn_retval = -1;
      caller->context[0] = (uint64_t)-1;
      proc_mark_ready(caller);
      spinlock_release_irqrestore(&proc_lock, flags);
      tf->regs[0] = (uint64_t)-1;
    }

    schedule(tf, 0);

    /* Deliver the child pid (or -1) once the caller is running again —
       possibly on another core.  The worker may have finished before this
       core even reached schedule(), so read the value from its dedicated
       field and write it into both the live trap frame and the saved
       context: either resume path then returns the right value. */
    caller->context[0] = (uint64_t)caller->spawn_retval;
    tf->regs[0] = (uint64_t)caller->spawn_retval;
  } else {
    tf->regs[0] = -1;
  }
}

/* --- P5 S5 (D4, row 86): SYS_SPAWN_EX ------------------------------- */

static void sys_spawn_ex_worker(void *arg) {
  struct ho_spawn_ex *ex = (struct ho_spawn_ex *)arg;
  int r = load_and_run_spawn_ex(ex);

  struct process *caller = process_get_pcb(ex->caller_pid);
  if (caller) {
    extern spinlock_t proc_lock;
    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    if (caller->state == PROC_STATE_WAIT_SPAWN) {
      caller->spawn_retval = r;
      caller->context[0] = (uint64_t)(int64_t)r; /* return value in x0 */
      proc_mark_ready(caller);
    }
    spinlock_release_irqrestore(&proc_lock, flags);
  }

  kernel_exit();
}

/* spawn_ex(path, argv, envp, fdmap, n): marshal the caller's pointers into
 * the caller's pool slot (still in the caller's context), park in
 * WAIT_SPAWN, run the spawn2 worker machinery, return pid | -errno. */
static void sys_spawn_ex(struct trap_frame *tf) {
  const char *path = (const char *)tf->regs[0];
  char *const *argv = (char *const *)tf->regs[1];
  const char *envp = (const char *)tf->regs[2];
  const int *fdmap = (const int *)tf->regs[3];
  int n = (int)tf->regs[4];

  struct process *caller = current_process();
  if (!caller) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return;
  }
  if (!path || !sys_user_range_ok((uint64_t)path, 1)) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return;
  }
  if (n < 0 || n > HO_SPAWN_EX_MAX_MAP) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL; /* D4.4: bad fdmap */
    return;
  }
  uint64_t fdm_addr = (uint64_t)fdmap;
  if (n > 0 &&
      (!fdmap || (fdm_addr & 3) || !sys_user_range(fdm_addr, (uint64_t)n * 8, 0))) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return;
  }

  /* SEC-OBS-A: pid indexes spawn_ex_pool; refuse a corrupt/out-of-range
   * pid before writing through it. */
  if (!spawn_ex_pool || caller->pid < 0 || caller->pid >= MAX_PROCESSES) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return;
  }

  struct ho_spawn_ex *ex = &spawn_ex_pool[caller->pid];
  if (!u_strcpy(path, ex->filename, (int)sizeof ex->filename)) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return;
  }
  ex->caller_pid = caller->pid;
  if (proc_marshal_argv(caller, argv, ex->argvblob, (int)sizeof ex->argvblob,
                        &ex->argc) != 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return;
  }
  {
    /* C1-k5: an env larger than the 2048-byte blob is -E2BIG, not a silent
       truncation (C8-game stop 1). */
    int er = process_read_envp(caller, (const char *const *)envp, ex->env,
                               (int)sizeof ex->env, &ex->envc);
    if (er != 0) {
      tf->regs[0] = (uint64_t)(int64_t)(er == -2 ? -E2BIG : -EFAULT);
      return;
    }
  }
  for (int k = 0; k < n; k++) {
    ex->fdmap_src[k] = fdmap[2 * k];
    ex->fdmap_dst[k] = fdmap[2 * k + 1];
  }
  ex->fdmap_n = n;

  extern spinlock_t proc_lock;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  save_context(caller, tf);
  caller->spawn_retval = -EAGAIN; /* failure default until the worker reports */
  {
    extern uint64_t timer_get_ms(void);
    /* GB-063: bound the parked wait -- see SPAWN_WAIT_BUDGET_MS. */
    caller->spawn_deadline_ms = timer_get_ms() + SPAWN_WAIT_BUDGET_MS;
  }
  caller->state = PROC_STATE_WAIT_SPAWN;
  spinlock_release_irqrestore(&proc_lock, flags);

  extern uint64_t timer_get_ms(void);
  int wpid = process_create_kernel_nowait_named(sys_spawn_ex_worker, ex,
                                                "[kspawn]");
  /* GB-057: same circular wait as sys_spawn — see the comment there.
     Wait while the free-slot count moves, give up on a stall or budget. */
  uint64_t t_start = timer_get_ms();
  uint64_t last_progress = t_start;
  int free_before = -1;
  for (int attempt = 0; attempt < 500 && wpid < 0; attempt++) {
    uint64_t t0 = timer_get_ms();
    for (volatile int spin = 0; spin < 400000; spin++) {
      if (timer_get_ms() - t0 >= 10u) break;
    }
    wpid = process_create_kernel_nowait_named(sys_spawn_ex_worker, ex,
                                              "[kspawn]");
    if (wpid >= 0) break;
    int free_now = process_free_slots();
    uint64_t now = timer_get_ms();
    if (free_now != free_before) {
      free_before = free_now;
      last_progress = now;
    } else if (now - last_progress >= 2000u) {
      break;
    }
    if (now - t_start >= 5000u)
      break;
  }
  if (wpid < 0) {
    /* Release-on-worker-failure (D4.4): -EAGAIN, never a hang. */
    flags = spinlock_acquire_irqsave(&proc_lock);
    caller->spawn_retval = -EAGAIN;
    caller->context[0] = (uint64_t)(int64_t)-EAGAIN;
    proc_mark_ready(caller);
    spinlock_release_irqrestore(&proc_lock, flags);
    tf->regs[0] = (uint64_t)(int64_t)-EAGAIN;
  }

  schedule(tf, 0);

  /* Deliver the result once the caller runs again (same race handling as
     sys_spawn): read the worker's word into both the live frame and the
     saved context so either resume path returns it. */
  caller->context[0] = (uint64_t)caller->spawn_retval;
  tf->regs[0] = (uint64_t)caller->spawn_retval;
}

static void sys_pipe(struct trap_frame *tf) {
  int *fds = (int *)tf->regs[0];
  struct process *caller = current_process();
  uint64_t fds_addr = (uint64_t)fds;
  if (sys_user_range(fds_addr, 8, 1)) {
    int kernel_fds[2];
    int res = file_pipe(caller, kernel_fds);
    if (res == 0) {
      fds[0] = kernel_fds[0];
      fds[1] = kernel_fds[1];
      tf->regs[0] = 0;
    } else {
      tf->regs[0] = -EMFILE;
    }
  } else {
    tf->regs[0] = -1;
  }
}

extern uint32_t *virtio_gpu_get_framebuffer(void);
extern void virtio_gpu_flush(void);
/* GX (docs/graphics-accel.md): damage-rect present (SYS_FLUSH_FB_RECTS).
 * Local mirror of the user ABI rect; the kernel copy is validated then
 * handed to the driver. */
struct virtio_gpu_xrect { int32_t x, y, w, h; };
extern void virtio_gpu_flush_rects(const struct virtio_gpu_xrect *rects, int count);
extern int virtio_gpu_flush_args_ok(const struct virtio_gpu_xrect *rects,
                                    int count); /* SEC-7 */
extern void mmu_map_user_framebuffer(uint64_t phys_addr);

static void sys_map_fb(struct trap_frame *tf) {
  uint64_t phys_addr = (uint64_t)virtio_gpu_get_framebuffer();
  {
    /* icewm.md §9: an attached process maps its private surface. */
    int vd = vdisp_attached(current_process());
    if (vd) {
      tf->regs[0] = (uint64_t)vdisp_map_fb(current_process(), vd);
      return;
    }
  }
  struct process *cur = current_process();
  if (cur)
    cur = process_group(cur);
  if (cur && cur->as) {
    /* P2.4 (S4, design 7.3): a v2 process maps the fb into its own AS at
       the reserved USER_FB_OFF slot (same physical frames, VMK_FB);
       idempotent per process. */
    tf->regs[0] = (uint64_t)vm_map_fb(cur, phys_addr);
    return;
  }
  mmu_map_user_framebuffer(phys_addr);
  tf->regs[0] = USER_FB_VIRT_BASE; // Return user virtual address
}

/* GB-025: /dev/fb0 ioctl (SYS_FB_IOCTL).  Registers: x0=req, x1=arg.
 * FBIOGET_VSCREENINFO/FSCREENINFO copy a Linux-layout struct OUT to arg
 * (validated first); FBIOBLANK takes a plain value.  0 | -1 | -EFAULT. */
static void sys_fb_ioctl(struct trap_frame *tf) {
  unsigned long req = (unsigned long)tf->regs[0];
  void *arg = (void *)tf->regs[1];
  uint64_t smem_start = (uint64_t)virtio_gpu_get_framebuffer();

  size_t sz = hb_fb_ioctl_arg_size(req);
  if (sz == (size_t)-1) {
    tf->regs[0] = (uint64_t)(int64_t)-1;   /* unknown request */
    return;
  }
  if (sz == 0 && vdisp_attached(current_process())) {
    tf->regs[0] = 0; /* icewm.md §9: FBIOBLANK never reaches the real display */
    return;
  }
  if (sz != 0 && !sys_user_range((uint64_t)arg, sz, 1)) { /* 1 = ok */
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return;
  }
  tf->regs[0] = (uint64_t)(int64_t)hb_fb_ioctl_route(req, arg, smem_start);
}

/* icewm.md §9: an attached process's present sleeps until its frame slot
 * (vdisp_flush_pace); same park as SYS_SLEEP, returning 0. */
static void vdisp_present_pace(struct trap_frame *tf, int vd) {
  int ms = vdisp_flush_pace(vd);
  tf->regs[0] = 0;
  struct process *cur = current_process();
  if (cur && ms > 0) {
    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    cur->wake_ms = timer_get_ms() + ms;
    cur->state = PROC_STATE_BLOCKED;
    spinlock_release_irqrestore(&proc_lock, flags);
    schedule(tf, 0);
  }
}

static void sys_flush_fb(struct trap_frame *tf) {
  {
    int vd = vdisp_attached(current_process());
    if (vd) { /* icewm.md §9: record damage for the host, not the display */
      vdisp_flush(vd, 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT);
      vdisp_present_pace(tf, vd);
      return;
    }
  }
  virtio_gpu_flush();
  tf->regs[0] = 0;
}

/* GX (docs/graphics-accel.md): damage-rect present.  Validates the user
 * rect array, copies it into a kernel buffer, and hands it to the driver
 * (which clamps/merges as it may -- covered pixels must end identical to a
 * full flush).  count 0 is a no-op; out-of-range counts are EINVAL. */
static void sys_flush_fb_rects(struct trap_frame *tf) {
  const struct virtio_gpu_xrect *urects = (const struct virtio_gpu_xrect *)tf->regs[0];
  int count = (int)tf->regs[1];
  if (count < 0 || count > 32) {
    tf->regs[0] = (uint64_t)-EINVAL;
    return;
  }
  if (count == 0) {
    tf->regs[0] = 0;
    return;
  }
  if (!urects || ((uint64_t)urects & 3) != 0 ||
      !sys_user_range_ok((uint64_t)urects, (uint64_t)count * sizeof(struct virtio_gpu_xrect))) {
    tf->regs[0] = (uint64_t)-EFAULT;
    return;
  }
  struct virtio_gpu_xrect krects[32];
  /* SEC-7: atomic validate+copy.  The old loop read user pages after a
     separate range check (validate-then-use TOCTOU) and handed raw
     attacker-shaped rects straight to the driver; vm_user_read validates
     each page under vm_lock as it copies, and nothing reaches
     virtio_gpu_flush_rects until it has passed boundary validation. */
  if (vm_user_read(current_process(), (uint64_t)urects, krects,
                   count * (int)sizeof(struct virtio_gpu_xrect)) != 0) {
    tf->regs[0] = (uint64_t)-EFAULT;
    return;
  }
  if (!virtio_gpu_flush_args_ok(krects, count)) {
    tf->regs[0] = (uint64_t)-EINVAL;
    return;
  }
  {
    int vd = vdisp_attached(current_process());
    if (vd) { /* icewm.md §9 */
      for (int i = 0; i < count; i++)
        vdisp_flush(vd, krects[i].x, krects[i].y, krects[i].w, krects[i].h);
      vdisp_present_pace(tf, vd);
      return;
    }
  }
  virtio_gpu_flush_rects(krects, count);
  tf->regs[0] = 0;
}

/* GB-027: /dev/input/event* ioctl (SYS_INPUT_IOCTL).  a0=req, a1=arg.
 * EVIOCGVERSION/NAME/GBIT/GABS copy their Linux-ABI reply OUT to arg. */
static void sys_input_ioctl(struct trap_frame *tf) {
  unsigned long req = (unsigned long)tf->regs[0];
  void *arg = (void *)tf->regs[1];
  size_t sz = hb_input_ioctl_arg_size(req);
  if (sz == (size_t)-1) {
    tf->regs[0] = (uint64_t)(int64_t)-1;   /* unknown request */
    return;
  }
  if (sz != 0 && !sys_user_range((uint64_t)arg, sz, 1)) { /* 1 = ok */
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return;
  }
  tf->regs[0] = (uint64_t)(int64_t)hb_input_ioctl_route(req, arg);
}

/* GB-027: non-blocking /dev/input/event* read (SYS_INPUT_READ).  a0=buf,
 * a1=max.  Drains the virtio_input ring into up to max Linux-ABI (24 B)
 * input_event records.  Returns count read (0 = none pending). */
static void sys_input_read(struct trap_frame *tf) {
  struct hb_input_event *ubuf = (struct hb_input_event *)tf->regs[0];
  int max = (int)tf->regs[1];
  if (max < 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return;
  }
  if (max == 0) {
    tf->regs[0] = 0;
    return;
  }
  if (!sys_user_range((uint64_t)ubuf, /* returns 1 when the range is OK */
                     (uint64_t)max * sizeof(struct hb_input_event), 1)) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return;
  }
  extern uint64_t timer_get_ms(void);
  struct virtio_input_event raw[32];
  int want = max > 32 ? 32 : max;         /* bounded scratch: non-blocking */
  int vdr = vdisp_attached(current_process()); /* icewm.md §9 */
  int got = vdr ? vdisp_get_events(vdr, (struct vdisp_event *)raw, want)
                : virtio_input_get_events(raw, want);
  uint64_t t = timer_get_ms();
  uint64_t sec = t / 1000u, usec = (t % 1000u) * 1000u;
  for (int i = 0; i < got; i++)
    hb_input_fill_event(&ubuf[i], raw[i].type, raw[i].code, raw[i].value,
                        sec, usec);
  tf->regs[0] = (uint64_t)got;
}

static void sys_get_events(struct trap_frame *tf) {
  void *buf = (void *)tf->regs[0];
  int max_events = (int)tf->regs[1];
  if (sys_user_range((uint64_t)buf,
                     max_events > 0 ? (uint64_t)max_events * 8 : 8, 1)) {
    int vd = vdisp_attached(current_process()); /* icewm.md §9 */
    if (vd)
      tf->regs[0] = max_events > 0
          ? (uint64_t)(int64_t)vdisp_get_events(vd, (struct vdisp_event *)buf, max_events)
          : 0;
    else
      tf->regs[0] = virtio_input_get_events(buf, max_events);
  } else {
    tf->regs[0] = -1;
  }
}

/* icewm.md §9: SYS_VDISPLAY (op, a1, a2) -- see src/include/vdisplay.h. */
static void sys_vdisplay(struct trap_frame *tf) {
  int op = (int)tf->regs[0];
  uint64_t a1 = tf->regs[1];
  uint64_t a2 = tf->regs[2];
  struct process *cur = current_process();
  int64_t r;
  if (op == VDISP_OP_ATTACH) {
    r = vdisp_sys_attach(cur, (int)a1);
  } else if (op == VDISP_OP_DETACH) {
    r = vdisp_sys_detach(cur);
  } else if (op == VDISP_OP_INJECT) {
    int n = (int)a2;
    struct vdisp_event k[64];
    if (n < 0 || n > 64) {
      r = -EINVAL;
    } else if (n == 0) {
      r = 0;
    } else if (!a1 || (a1 & 3) ||
               vm_user_read(cur, a1, k, n * (int)sizeof(struct vdisp_event)) != 0) {
      r = -EFAULT;
    } else {
      r = vdisp_sys_inject(cur, k, n);
    }
  } else if (op == VDISP_OP_STATUS) {
    if (!a1 || (a1 & 3) || !sys_user_range(a1, sizeof(struct vdisp_status), 1)) {
      r = -EFAULT;
    } else {
      struct vdisp_status st;
      r = vdisp_sys_status(cur, &st);
      if (r == 0) {
        struct vdisp_status *u = (struct vdisp_status *)a1;
        u->flush_seq = st.flush_seq;
        u->dx = st.dx; u->dy = st.dy; u->dw = st.dw; u->dh = st.dh;
        u->mapped = st.mapped;
        u->reads = st.reads;
        u->read_age_ms = st.read_age_ms;
        u->queued = st.queued;
      }
    }
  } else {
    r = -EINVAL;
  }
  tf->regs[0] = (uint64_t)r;
}

static void sys_get_cpuid(struct trap_frame *tf) {
  tf->regs[0] = (uint64_t)get_cpuid();
}

extern int file_available(struct process *caller, int fd);
static void sys_available(struct trap_frame *tf) {
  int fd = (int)tf->regs[0];
  struct process *caller = current_process();
  tf->regs[0] = file_available(caller, fd);
}

extern int vfs_read_dir(const char *path, int index, char *name, int ncap, uint8_t *attr, uint32_t *size);
static void sys_read_dir(struct trap_frame *tf) {
  const char *path = (const char *)tf->regs[0];
  int index = (int)tf->regs[1];

  struct local_dirent {
    char name[32];
    uint8_t attr;
    uint32_t size;
  } __attribute__((packed));

  struct local_dirent *ud = (struct local_dirent *)tf->regs[2];

  if (sys_user_range_ok((uint64_t)path, 1) &&
      sys_user_range((uint64_t)ud, sizeof(struct local_dirent), 1)) {

    char name_buf[32];
    uint8_t attr_val = 0;
    uint32_t size_val = 0;

    int ret = vfs_read_dir(path, index, name_buf, sizeof name_buf, &attr_val, &size_val);
    if (ret == 0) {
      int k = 0;
      while (name_buf[k] && k < 31) {
        ud->name[k] = name_buf[k];
        k++;
      }
      ud->name[k] = '\0';
      ud->attr = attr_val;
      ud->size = size_val;
      tf->regs[0] = 0;
    } else {
      tf->regs[0] = -1;
    }
  } else {
    tf->regs[0] = -1;
  }
}

static void sys_mkdir(struct trap_frame *tf) {
  const char *path = (const char *)tf->regs[0];
  struct process *caller = current_process();
  if (sys_user_range_ok((uint64_t)path, 1)) {
    extern int file_mkdir(struct process *cur, const char *path);
    int r = file_mkdir(caller, path);
    tf->regs[0] = r < 0 ? -EEXIST : r;
  } else {
    tf->regs[0] = -EFAULT;
  }
}

/* W2-14 (selfhost): SYS_RMDIR -- remove an EMPTY directory.  The kernel
 * layer returns precise negative errnos (fat16_rmdir: -ENOENT/-ENOTDIR/
 * -ENOTEMPTY/-EBUSY; vfs_rmdir maps a routed read-only mount to -EROFS),
 * passed through verbatim -- no coarse -ENOENT folding here. */
static void sys_rmdir(struct trap_frame *tf) {
  const char *path = (const char *)tf->regs[0];
  if (sys_user_range_ok((uint64_t)path, 1)) {
    extern int vfs_rmdir(const char *path);
    int r = vfs_rmdir(path);
    tf->regs[0] = r < 0 ? (uint64_t)r : r;
  } else {
    tf->regs[0] = -EFAULT;
  }
}

/* mount(source, target): mount an NFS export ("A.B.C.D:/export") at a
 * directory of the FAT volume.  The mount point is created when missing. */

/* Copy a NUL-terminated user string into kernel memory with full bounds
 * checking. Returns 1 on success (dst NUL-terminated), 0 on bad ptr.
 * P2.5 (S5 flip): v2-aware via sys_user_range_ok (the old window test
 * rejected every v2 string pointer).
 * w8-torture: validate PER PAGE, not the whole cap up front — a short
 * string near the TOP of a mapped region was dropped wholesale once the
 * w6-run cap bump made the full-range check reach past the region end
 * (mirror of pl_strcpy in program_loader.c).
 * SEC-3 (security-plan.md #3): the per-page validate-then-read split was a
 * TOCTOU — between validating page N and reading src[i] a peer could unmap
 * it, faulting the kernel-mode read.  vm_user_read now validates AND reads
 * each byte atomically under vm_lock; only the current byte's page is ever
 * touched, so the w8-torture property (short strings near a region top)
 * still holds. */
int u_strcpy(const char *src, char *dst, int cap) {
  if (!src || cap <= 1)
    return 0;
  struct process *p = current_process();
  for (int i = 0; i < cap - 1; i++) {
    char c;
    if (vm_user_read(p, ((uint64_t)&src[i]), &c, 1) != 0)
      return 0;
    dst[i] = c;
    if (c == 0)
      return 1;
  }
  dst[cap - 1] = '\0';
  return 1;
}

static void sys_getpid(struct trap_frame *tf) {
  struct process *cur = current_process();
  tf->regs[0] = cur ? (uint64_t)cur->pid : (uint64_t)-1;
}

static void sys_getppid(struct trap_frame *tf) {
  struct process *cur = current_process();
  tf->regs[0] = cur ? (uint64_t)cur->parent_pid : (uint64_t)-1;
}

static void sys_waitpid(struct trap_frame *tf) {
  tf->regs[0] = process_waitpid(tf);
}

/* W2-5 (selfhost): SYS_WAIT4 -- ARM canonical positions (regs[0]=pid,
 * regs[1]=status, regs[2]=options, regs[3]=rusage) match the shared
 * core's expectations directly; x64 remaps in its own handler. */
static void sys_wait4(struct trap_frame *tf) {
  tf->regs[0] = process_wait4(tf);
}

static void sys_exec(struct trap_frame *tf) {
  const char *path = (const char *)tf->regs[0];
  char *const *argv = (char *const *)tf->regs[1];
  struct process *cur = current_process();
  if (!cur) {
    tf->regs[0] = -EINVAL;
    return;
  }

  /* Native launchers (e.g. ICEWM.BIN Start menu) exec #! scripts and
   * Linux-ABI ELFs via SYS_EXEC; hand those to linux_execve() cleanly while
   * keeping flat .BIN and /LDHOBBY.SO native ELFs on process_exec_current(). */
  {
    int lrc = linux_execve_try_compat(cur, tf, tf->regs[0], tf->regs[1],
                                      tf->regs[2]);
    if (lrc != LX_EXEC_NATIVE) {
      if (lrc < 0)
        tf->regs[0] = (uint64_t)(int64_t)lrc;
      return;
    }
  }

  /* Parity with x64 GB-308: 32 bytes silently truncated paths like
   * "/usr/local/bin/hobbyos-launch-chrome" (36 B) into ENOENT. */
  char pathbuf[256];
  if (!u_strcpy(path, pathbuf, sizeof pathbuf)) {
    tf->regs[0] = -EFAULT;
    return;
  }
  {
    int plen = 0;
    while (plen < (int)sizeof pathbuf && pathbuf[plen]) plen++;
    if (plen >= (int)sizeof pathbuf - 1) {
      tf->regs[0] = -ENAMETOOLONG;
      return;
    }
  }

  /* P2.5 (S5): every argv access below is validated (v2 AS walk
     demand-commits / v1 window test) so a bogus array degrades instead
     of faulting the kernel.  The eargv blob MUST be captured before
     process_exec_current: the v2 exec tears the caller's AS down and the
     old array pages are dead afterwards (raw reads aborted in EL1 and
     parked the CPU). */

  /* argv[0] names the new program (POSIX: may differ from the path). */
  char namebuf[32];
  int named = 0;
  if (argv && sys_user_range_ok((uint64_t)argv, sizeof(char *)) &&
      u_strcpy((const char *)argv[0], namebuf, sizeof namebuf)
      && namebuf[0])
    named = 1;
  if (!named) {
    /* fall back to the basename of the path */
    const char *b = pathbuf;
    for (int i = 0; pathbuf[i]; i++)
      if (pathbuf[i] == '/')
        b = &pathbuf[i + 1];
    int i = 0;
    for (; b[i] && i < 31; i++)
      namebuf[i] = b[i];
    namebuf[i] = '\0';
  }

  /* argv[1..] become the args string (space-joined, like spawn). */
  /* w6-run: 4096-wide buffers — one argv element can be a whole `sh -c`
   * command line (make recipe lines; the S2 kernel link line is ~1.3 KB)
   * and the old 64-per-arg/256-total caps truncated it mid-token.  Matches
   * HO_EXEC_ARGV_LEN; the eargv blob path is primary, this flat string the
   * fallback. */
  char argbuf[HO_EXEC_ARGV_LEN];
  int alen = 0;
  argbuf[0] = '\0';
  if (argv) {
    for (int ai = 1; alen < HO_EXEC_ARGV_LEN - 1 &&
                     sys_user_range_ok((uint64_t)(argv + ai), sizeof(char *)) &&
                     argv[ai] != 0; ai++) {
      char one[HO_EXEC_ARGV_LEN];
      if (!u_strcpy((const char *)argv[ai], one, sizeof one))
        break;
      if (alen)
        argbuf[alen++] = ' ';
      for (int k = 0; one[k] && alen < HO_EXEC_ARGV_LEN - 1; k++)
        argbuf[alen++] = one[k];
    }
  }
  argbuf[alen] = '\0';

  /* P5 (D3-order): argv[] elements live in the OLD image -- marshal them
     into kernel memory before the load clobbers it. */
  char argvblob[HO_EXEC_ARGV_LEN];
  int argvc = 0;
  proc_marshal_argv(cur, (char *const *)argv, argvblob, HO_EXEC_ARGV_LEN,
                    &argvc);

  /* P5 (D3.1/D3.5): marshal envp (regs[2]) into the kernel env blob; a bad
     pointer anywhere is -EFAULT (argv keeps its truncating behavior). */
  /* C1-k5: HO_ENV_LEN is 2048 now, and this frame already holds three
     HO_EXEC_ARGV_LEN (4 KiB) buffers, so the env blob lives in one frame
     instead of the 64 KiB kernel stack (process_exec_current copies it into
     the PCB before returning).  An env larger than the blob is -E2BIG
     (process_read_envp -2), not a silent truncation. */
  uint64_t env_pa = frame_alloc_zeroed();
  if (!env_pa) {
    tf->regs[0] = (uint64_t)(int64_t)-ENOMEM;
    return;
  }
  char *envbuf = (char *)phys_to_virt(env_pa);
  int envc = 0;
  int er = process_read_envp(cur, (const char *const *)tf->regs[2], envbuf,
                             HO_ENV_LEN, &envc);
  if (er != 0) {
    frame_free(env_pa);
    tf->regs[0] = (uint64_t)(int64_t)(er == -2 ? -E2BIG : -EFAULT);
    return;
  }

  /* Success redirects elr + sets regs[0]=0 (the new program never reads
     the exec return); the argv/env blobs were installed kernel-side. */
  int r = process_exec_current(tf, pathbuf, argbuf, namebuf, envbuf, envc,
                               argvblob, argvc);
  frame_free(env_pa);
  if (r < 0)
    tf->regs[0] = (uint64_t)r;  /* success redirects elr + sets regs[0]=0 */
}

/* --- P5 (docs/browser/p5-exec-signals-design.md): rows 83-85 ---------- */

/* Byte-wise marshal helpers for the sysroot's struct sigaction (P5 OQ4
 * layout).  Never a whole-struct cast: the kernel parses binary layouts
 * byte-by-byte (house rule), so a misaligned user pointer can never fault
 * the kernel with a wide load. */
static uint32_t p5_ld32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}
static uint64_t p5_ld64(const uint8_t *p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; i++)
    v |= ((uint64_t)p[i]) << (8 * i);
  return v;
}
static void p5_st32(uint8_t *p, uint32_t v) {
  for (int i = 0; i < 4; i++)
    p[i] = (uint8_t)(v >> (8 * i));
}
static void p5_st64(uint8_t *p, uint64_t v) {
  for (int i = 0; i < 8; i++)
    p[i] = (uint8_t)(v >> (8 * i));
}

/* SYS_SIGACTION (83): marshal the user struct field-wise; process.c
 * validates + stores (D7). */
#define P5_SIGACTION_SIZE 40
static void sys_sigaction(struct trap_frame *tf) {
  int signum = (int)tf->regs[0];
  const uint8_t *uact = (const uint8_t *)tf->regs[1];
  uint8_t *uold = (uint8_t *)tf->regs[2];
  struct process *cur = current_process();
  if (!cur) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return;
  }
  struct ho_sigaction actk, oldk;
  const struct ho_sigaction *actp = 0;
  struct ho_sigaction *oldp = 0;
  if (uact) {
    if (process_user_ok(cur, (uint64_t)uact, P5_SIGACTION_SIZE, 0) != 0) {
      tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
      return;
    }
    actk.sa_handler = p5_ld64(uact + 0);
    actk.sa_mask[0] = p5_ld64(uact + 8);
    actk.sa_mask[1] = p5_ld64(uact + 16);
    actk.sa_flags = (int)p5_ld32(uact + 24);
    actk.sa_restorer = p5_ld64(uact + 32);
    actp = &actk;
  }
  if (uold) {
    if (process_user_ok(cur, (uint64_t)uold, P5_SIGACTION_SIZE, 1) != 0) {
      tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
      return;
    }
    oldp = &oldk;
  }
  int r = process_sigaction(signum, actp, oldp);
  if (r == 0 && oldp) {
    p5_st64(uold + 0, oldk.sa_handler);
    p5_st64(uold + 8, oldk.sa_mask[0]);
    p5_st64(uold + 16, oldk.sa_mask[1]);
    p5_st32(uold + 24, (uint32_t)oldk.sa_flags);
    p5_st64(uold + 32, oldk.sa_restorer);
  }
  tf->regs[0] = (uint64_t)(int64_t)r;
}

/* SYS_GETENV (85): mirror of SYS_GETARGV's marshalling; buf validated for
 * write when the call will copy into it. */
static void sys_getenv(struct trap_frame *tf) {
  struct process *cur = current_process();
  int idx = (int)tf->regs[0];
  char *buf = (char *)tf->regs[1];
  int size = (int)tf->regs[2];
  if (idx >= 0 && size > 0) {
    if (!cur || process_user_ok(cur, (uint64_t)buf, (uint64_t)size, 1) != 0) {
      tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
      return;
    }
  }
  tf->regs[0] = (uint64_t)(int64_t)sys_readenv(cur, idx, buf, size);
}

static void sys_mount(struct trap_frame *tf) {
  const char *source = (const char *)tf->regs[0];
  const char *target = (const char *)tf->regs[1];
  if (sys_user_range_ok((uint64_t)source, 1) &&
      sys_user_range_ok((uint64_t)target, 1)) {
    extern int vfs_mount(const char *source, const char *target);
    int r = vfs_mount(source, target);
    tf->regs[0] = r < 0 ? -EINVAL : r;
  } else {
    tf->regs[0] = -EFAULT;
  }
}

/* vfs_bind(from, to): alias the subtree at `from` onto the path `to` (M5c).
 * Same row/behaviour as x64; see src/include/vfs_bind.h. */
static void sys_vfs_bind(struct trap_frame *tf) {
  const char *from = (const char *)tf->regs[0];
  const char *to = (const char *)tf->regs[1];
  if (sys_user_range_ok((uint64_t)from, 1) &&
      sys_user_range_ok((uint64_t)to, 1)) {
    extern int vfs_bind_add(const char *from, const char *to);
    int r = vfs_bind_add(from, to);
    tf->regs[0] = r < 0 ? -EINVAL : r;
  } else {
    tf->regs[0] = -EFAULT;
  }
}

/* umount(target): unmount the NFS export mounted exactly at `target`. */
static void sys_umount(struct trap_frame *tf) {
  const char *target = (const char *)tf->regs[0];
  if (sys_user_range_ok((uint64_t)target, 1)) {
    extern int vfs_umount(const char *target);
    int r = vfs_umount(target);
    tf->regs[0] = r < 0 ? -EINVAL : r;
  } else {
    tf->regs[0] = -EFAULT;
  }
}

static void sys_getcwd(struct trap_frame *tf) {
  char *buf = (char *)tf->regs[0];
  int size = (int)tf->regs[1];
  struct process *caller = process_group(current_process()); /* P1 (D7) */
  if (caller && sys_user_range((uint64_t)buf, size > 0 ? (uint64_t)size : 0, 1)) {
    int len = 0;
    while (caller->cwd[len]) len++;
    if (len + 1 > size) {
      tf->regs[0] = -ERANGE;   /* buffer too small */
      return;
    }
    for (int i = 0; i <= len; i++) {
      buf[i] = caller->cwd[i];
    }
    tf->regs[0] = (long)buf;
  } else {
    tf->regs[0] = -EFAULT;
  }
}

static void sys_lseek(struct trap_frame *tf) {
  struct process *caller = current_process();
  int fd = (int)tf->regs[0];
  int64_t offset = (int64_t)tf->regs[1];
  int whence = (int)tf->regs[2];
  int err = 0;
  extern int64_t file_seek(struct process *p, int fd, int64_t offset,
                           int whence, int *errp);
  int64_t r = file_seek(caller, fd, offset, whence, &err);
  tf->regs[0] = r < 0 ? (uint64_t)(-err) : (uint64_t)r;
}

/* P6.1: SYS_FTRUNCATE (row 33) -- plain (fd, length) pair. */
static void sys_ftruncate(struct trap_frame *tf) {
  struct process *caller = current_process();
  tf->regs[0] = (uint64_t)file_ftruncate(caller, (int)tf->regs[0],
                                         (int64_t)tf->regs[1]);
}

static void sys_stat(struct trap_frame *tf) {
  const char *path = (const char *)tf->regs[0];
  struct k_stat *st = (struct k_stat *)tf->regs[1];
  if (sys_user_range_ok((uint64_t)path, 1) &&
      sys_user_range((uint64_t)st, sizeof(struct k_stat), 1)) {
    struct process *caller = current_process();
    int err = 0;
    extern int file_stat_path(struct process *p, const char *path,
                              struct k_stat *st, int *errp);
    if (file_stat_path(caller, path, st, &err) == 0)
      tf->regs[0] = 0;
    else
      tf->regs[0] = (uint64_t)(-err);
  } else {
    tf->regs[0] = -EFAULT;
  }
}

static int arm_copy_user_str(const char *user, char *kbuf, int cap) {
  if (!user || !kbuf || cap <= 0) return -EINVAL;
  struct process *p = current_process();
  for (int i = 0; i < cap; i++) {
    char c;
    if (vm_user_read(p, (uint64_t)(uintptr_t)(user + i), &c, 1) != 0)
      return -EFAULT;
    kbuf[i] = c;
    if (c == '\0') return i;
  }
  return -ENAMETOOLONG;
}

static void sys_lstat(struct trap_frame *tf) {
  const char *path = (const char *)tf->regs[0];
  struct k_stat *st = (struct k_stat *)tf->regs[1];
  char kpath[VFS_PATH_MAX];
  int plen = arm_copy_user_str(path, kpath, sizeof kpath);
  if (plen < 0 || !sys_user_range((uint64_t)st, sizeof(struct k_stat), 1)) {
    tf->regs[0] = (uint64_t)(int64_t)(plen < 0 ? plen : -EFAULT);
    return;
  }
  int rc = vfs_stat(kpath, 0, st);
  if (rc == 0) {
    tf->regs[0] = 0;
  } else {
    struct process *caller = current_process();
    int err = 0;
    extern int file_stat_path(struct process *p, const char *p2,
                              struct k_stat *st2, int *errp);
    if (file_stat_path(caller, kpath, st, &err) == 0)
      tf->regs[0] = 0;
    else
      tf->regs[0] = (uint64_t)(int64_t)rc;
  }
}

static void sys_link(struct trap_frame *tf) {
  char kold[VFS_PATH_MAX], knew[VFS_PATH_MAX];
  int r1 = arm_copy_user_str((const char *)tf->regs[0], kold, sizeof kold);
  int r2 = arm_copy_user_str((const char *)tf->regs[1], knew, sizeof knew);
  if (r1 < 0 || r2 < 0) {
    tf->regs[0] = (uint64_t)(int64_t)(r1 < 0 ? r1 : r2);
    return;
  }
  tf->regs[0] = (uint64_t)(int64_t)vfs_link(kold, knew);
}

static void sys_symlink(struct trap_frame *tf) {
  char ktgt[VFS_PATH_MAX], klnk[VFS_PATH_MAX];
  int r1 = arm_copy_user_str((const char *)tf->regs[0], ktgt, sizeof ktgt);
  int r2 = arm_copy_user_str((const char *)tf->regs[1], klnk, sizeof klnk);
  if (r1 < 0 || r2 < 0) {
    tf->regs[0] = (uint64_t)(int64_t)(r1 < 0 ? r1 : r2);
    return;
  }
  tf->regs[0] = (uint64_t)(int64_t)vfs_symlink(ktgt, klnk);
}

static void sys_readlink(struct trap_frame *tf) {
  const char *path = (const char *)tf->regs[0];
  char *ubuf = (char *)tf->regs[1];
  uint64_t bufsiz = tf->regs[2];
  char kpath[VFS_PATH_MAX], kbuf[VFS_PATH_MAX];
  int r1 = arm_copy_user_str(path, kpath, sizeof kpath);
  if (r1 < 0) {
    tf->regs[0] = (uint64_t)(int64_t)r1;
    return;
  }
  if (!ubuf || bufsiz == 0) {
    tf->regs[0] = (uint64_t)(int64_t)(-EINVAL);
    return;
  }
  int cap = bufsiz > (uint64_t)sizeof(kbuf) ? (int)sizeof(kbuf) : (int)bufsiz;
  int n = vfs_readlink(kpath, kbuf, cap);
  if (n < 0) {
    tf->regs[0] = (uint64_t)(int64_t)n;
    return;
  }
  if (n > 0 && !sys_user_range((uint64_t)ubuf, (uint64_t)n, 1)) {
    tf->regs[0] = (uint64_t)(int64_t)(-EFAULT);
    return;
  }
  for (int i = 0; i < n; i++) ubuf[i] = kbuf[i];
  tf->regs[0] = (uint64_t)(int64_t)n;
}

static void sys_chmod(struct trap_frame *tf) {
  const char *path = (const char *)tf->regs[0];
  uint32_t mode = (uint32_t)tf->regs[1] & 07777u;
  char kpath[VFS_PATH_MAX];
  int r1 = arm_copy_user_str(path, kpath, sizeof kpath);
  if (r1 < 0) {
    tf->regs[0] = (uint64_t)(int64_t)r1;
    return;
  }
  struct vfs_setattr sa;
  for (unsigned i = 0; i < sizeof sa; i++) ((uint8_t *)&sa)[i] = 0;
  sa.valid = VFS_SA_MODE;
  sa.mode = mode;
  tf->regs[0] = (uint64_t)(int64_t)vfs_setattr_path(kpath, 1, &sa);
}

static void sys_fstat(struct trap_frame *tf) {
  int fd = (int)tf->regs[0];
  struct k_stat *st = (struct k_stat *)tf->regs[1];
  if (sys_user_range((uint64_t)st, sizeof(struct k_stat), 1)) {
    struct process *caller = current_process();
    int err = 0;
    extern int file_stat_fd(struct process *p, int fd, struct k_stat *st,
                            int *errp);
    if (file_stat_fd(caller, fd, st, &err) == 0)
      tf->regs[0] = 0;
    else
      tf->regs[0] = (uint64_t)(-err);
  } else {
    tf->regs[0] = -EFAULT;
  }
}

static void sys_chdir(struct trap_frame *tf) {
  const char *path = (const char *)tf->regs[0];
  struct process *caller = process_group(current_process()); /* P1 (D7) */
  if (caller && sys_user_range_ok((uint64_t)path, 1)) {
    extern int vfs_chdir(const char *path, char *out_new_cwd, int cap);
    char new_cwd[128];
    if (vfs_chdir(path, new_cwd, sizeof new_cwd) == 0) {
      int k = 0;
      while (new_cwd[k] && k < 127) {
        caller->cwd[k] = new_cwd[k];
        k++;
      }
      caller->cwd[k] = '\0';
      tf->regs[0] = 0;
    } else {
      tf->regs[0] = -ENOENT;
    }
  } else {
    tf->regs[0] = -EFAULT;
  }
}

extern int process_kill(int pid);
extern struct process *process_get_pcb(int pid);
static void sys_kill(struct trap_frame *tf) {
  int pid = (int)tf->regs[0];
  int sig = (int)tf->regs[1];
  if (sig == 0) {
    if (process_pid_alive(pid)) {
      tf->regs[0] = 0;
    } else {
      tf->regs[0] = -ESRCH;
    }
  } else {
    /* P5 (D9): signal semantics — dispositions decide; default kills. */
    int r = process_signal(pid, sig);
    tf->regs[0] = (uint64_t)(int64_t)r;
    /* If the default action just killed the CALLER's own group, do not
       return to a released image: schedule away now (never returns). */
    struct process *cur = current_process();
    if (cur && process_group(cur)->state == PROC_STATE_EXITED)
      schedule(tf, 0);
  }
}

/* SYS_GETPROGNAME: copy the process's binary name into the user buffer.
 * Used by crt0 to build a correct argv[0] for main() programs. Native
 * extension: 0 on success, -EFAULT on a bad pointer, -1 if no process. */
static void sys_get_progname(struct trap_frame *tf) {
  char *buf = (char *)tf->regs[0];
  int size = (int)tf->regs[1];
  struct process *caller = current_process();
  if (!caller) {
    tf->regs[0] = -1;
  } else if (buf && sys_user_range((uint64_t)buf, (uint64_t)size, 1)) {
    int i = 0;
    while (caller->name[i] && i < size - 1) {
      buf[i] = caller->name[i];
      i++;
    }
    buf[i] = '\0';
    tf->regs[0] = 0;
  } else {
    tf->regs[0] = -EFAULT;
  }
}

/**
 * High-level handler for synchronous exceptions occurring in the kernel (EL1).
 * Typically handles fatal errors like alignment faults or kernel-level page
 * faults. If the exception is a specific yield SVC from EL1, it triggers a
 * scheduler context switch.
 *
 * @param tf Pointer to the trap frame representing the kernel state when the
 * exception occurred.
 */
void sync_handler_c(struct trap_frame *tf) {
  uint64_t esr;
  __asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
  uint32_t ec = (esr >> 26) & 0x3F;
  uint32_t iss = esr & 0xFFFFFF;

  if (ec == 0x15 && iss == 0xFF) {
    /* Yield SVC from EL1 (mirrors x64 vector 0x81 guard):
       Never preempt a USER process while it is executing in EL1 inside a
       syscall or page-fault handler (e.g. page_cache.c pc_busy_pause): its
       live EL1 stack frames sit on THIS CPU's kernel stack, and resuming it
       from schedule() resets SP_EL1 to the top of the per-CPU stack, causing
       an immediate EL1 instruction abort at ELR=0 on return. */
    struct process *ycur = current_process();
    if (ycur && !ycur->is_kernel_process) {
      return;
    }
    if (kernel_preempt_count() != 0) {
      return;
    }
    if (ycur && ycur->is_kernel_process) {
      extern int blk_token_is_held_by(int pid);
      extern int lock_audit_held_depth(void);
      if (blk_token_is_held_by(ycur->pid) || lock_audit_held_depth() > 0) {
        return;
      }
    }
    schedule(tf, 1);
    return;
  }

  /* L9 (pagein): the v2 IMAGE region is demand-paged, so a kernel path
     (a syscall marshalling a user buffer) can touch a not-yet-faulted
     LEGAL user page through the process AS before userspace faulted it.
     Materialize the page here with the same demand fill a user fault
     would run and retry the EL1 instruction SILENTLY — this restores
     exactly the residency the eager loader used to provide.  Genuinely
     illegal accesses (holes / guards / protection violations / present-
     but-aborting pages) fall through to the fatal dump + kill below. */
  if (ec == 0x21 || ec == 0x25) {
    uint64_t far;
    __asm__ volatile("mrs %0, far_el1" : "=r"(far));
    struct process *pfp = current_process();
    struct process *pgrp = pfp ? process_group(pfp) : 0;
    if (pgrp && pgrp->as && vm_va_is_user(pgrp->as, far)) {
      extern int arm_mmu_handle_fast_fault(struct addr_space *as, uint64_t va,
                                           uint32_t dfsc, int write);
      uint32_t dfsc = iss & 0x3F;
      int wnr = (ec == 0x25) ? (int)((iss >> 6) & 1) : 0;
      if (arm_mmu_handle_fast_fault(pgrp->as, far, dfsc, wnr)) {
        return; /* AF / SW-dirty promoted atomically; eret retries EL1 access */
      }
      /* A genuine write to a read-only page (wnr=1) must NOT fall back to
         a read-only materialization (the retried store would fault again
         forever), so the read-only retry is gated on wnr==0. */
      const char *why = "PROT";
      int frc = vm_handle_fault(pgrp, far, 1, 0, &why);
      if (frc == 0) {
        return; /* page is live; eret retries the EL1 instruction */
      }
      if (frc == VM_FAULT_NOMEM) {
        process_fault_exit(tf, 9);
        return;
      }
      if (wnr == 0) {
        frc = vm_handle_fault(pgrp, far, 0, 0, &why);
        if (frc == 0) {
          return; /* page is live; eret retries the EL1 instruction */
        }
        if (frc == VM_FAULT_NOMEM) {
          process_fault_exit(tf, 9);
          return;
        }
      }
    }
  }

  // Serialize multi-core fault dumps so one CPU at a time prints a clean
  // line (otherwise 4 CPUs interleave the FATAL text char-by-char).
  static spinlock_t fatal_lock = {0};
  uint64_t flags = spinlock_acquire_irqsave(&fatal_lock);
  uart_puts("\n[KERNEL] FATAL: CPU ");
  uart_print_hex(get_cpuid());
  uart_puts(" Synchronous Exception in EL1! ESR: ");
  uart_print_hex(esr);
  uart_puts(" EC: ");
  uart_print_hex(ec);
  uart_puts(" ISS: ");
  uart_print_hex(iss);
  uint64_t far;
  __asm__ volatile("mrs %0, far_el1" : "=r"(far));
  uart_puts(", FAR: ");
  uart_print_hex(far);
  uart_puts(", ELR: ");
  uart_print_hex(tf->elr);
  {
    struct process *fp = current_process();
    if (fp) {
      uart_puts(", PROC pid=");
      print_int(fp->pid);
      uart_puts(" name=");
      uart_puts(fp->name);
    } else {
      uart_puts(", PROC= (none)");
    }
    /* EL1 SP from the trap frame's saved SP */
    uart_puts(", SPSR: ");
    __asm__ volatile("mrs %0, spsr_el1" : "=r"(esr) : :); // reuse esr as scratch
    uart_print_hex(esr);
    uart_puts(", LR: ");
    uart_print_hex(tf ? tf->lr : 0);
    uart_puts(", TFP: ");
    uart_print_hex((uint64_t)tf);
    /* Dump 4 words at ELR to see whether the fetched bytes match the ELF */
    uart_puts("\n[KERNEL] bytes@ELR:");
    if ((uint64_t)tf->elr >= 0x40000000ULL) {
      volatile uint32_t *wp = (volatile uint32_t *)tf->elr;
      for (int i = 0; i < 16; i++) {
        uart_puts(" ");
        uart_print_hex(wp[i]);
      }
      /* Dump the live L2 descriptors around the fault address + the user block */
      extern uint64_t l2_table_1[][512];
      uint32_t l2idx = ((uint64_t)tf->elr >> 21) & 0x1FF;
      uint32_t cp = (uint32_t)get_cpuid();
      uart_puts("\n[KERNEL] L2[");
      print_int(cp);
      uart_puts("][0x200] (kernel text block)=");
      uart_print_hex(l2_table_1[cp][0x200]);
      uart_puts("  L2[0x220]=");
      uart_print_hex(l2_table_1[cp][0x220]);
      uart_puts("\n[KERNEL] &sys_write=");
      uart_print_hex((uint64_t)&sys_write);
      uart_puts(" &sys_write_console=");
      uart_print_hex((uint64_t)&sys_write_console);
      uart_puts(" &uart_puts=");
      uart_print_hex((uint64_t)&uart_puts);
      /* Compare bytes at uart_puts (known-good, very early) vs ELR */
      uint32_t *up = (uint32_t *)&uart_puts;
      uart_puts("\n[KERNEL] bytes@uart_puts:");
      for (int i = 0; i < 4; i++) {
        uart_puts(" ");
        uart_print_hex(up[i]);
      }
      /* elr really in kernel text? dump L2 block phys of fault addr properly */
      uint64_t fa = (uint64_t)tf->elr;
      uint32_t fal2 = (uint32_t)(fa >> 21);
      uart_puts("\n[KERNEL] L2[");
      print_int((int)fal2);
      uart_puts("]=");
      uart_print_hex(l2_table_1[cp][fal2]);
    }
    uart_puts("\n");
  }

  /* WK-3 (draft 0007): an EL1 data/instruction abort that references USER
     address space while a process context is current is normally the
     process's bug, not the OS's: the WK-3 fork's unclamped exit-diag stack
     walk read one VA past the 8 MiB main-stack region (window top) during
     teardown -> EC=0x25 data abort, translation-level-1.  The L9 (pagein)
     materialize attempt at the top of this handler already ran and did not
     resolve it (hole / guard / protection violation / present-but-aborting):
     print the diagnostic above, then kill the offending process cleanly
     instead of halting the whole OS.  Faults at kernel addresses (below
     USER_VA_BASE), or with no current process, stay FATAL and spin below. */
  {
    uint64_t ffar;
    __asm__ volatile("mrs %0, far_el1" : "=r"(ffar));
    struct process *pfp = current_process();
    struct process *pgrp = pfp ? process_group(pfp) : 0;
    if ((ec == 0x21 || ec == 0x25) && pfp &&
        (ffar >= USER_VA_BASE ||
         (pgrp && pgrp->as && vm_va_is_user(pgrp->as, ffar)))) {
      uart_puts("[KERNEL] EL1 fault in user address space -> killing pid=");
      print_int(pfp->pid);
      uart_puts(" ");
      uart_puts(pfp->name);
      uart_puts("\n");
      spinlock_release_irqrestore(&fatal_lock, flags);
      process_fault_exit(tf, 11); /* SIGSEGV status byte */
      /* process_fault_exit -> process_exit -> schedule() never returns
         (it either resumes another process or idles forever), so this is
         unreachable; keep a spin as a guard. */
      while (1)
        ;
    }
  }
  spinlock_release_irqrestore(&fatal_lock, flags);
  /* GB-060: record the halt before stopping -- a CPU waiting on any lock this one
     still holds can then free it and carry on, instead of spinning forever behind
     a core that will never run again.  Same rule as the x64 fatal path. */
  {
    extern void cpu_halt_record(uint32_t cpu);
    cpu_halt_record(get_cpuid());
  }
  while (1)
    ;
}

/**
 * High-level handler for synchronous exceptions occurring in user space (EL0).
 * This function dispatches system calls based on the SVC instruction's
 * immediate value and the syscall number in x8. It also catches memory
 * protection violations (Data/Instruction Aborts) and safely terminates the
 * offending process.
 *
 * @param tf Pointer to the trap frame representing the user state when the
 * exception occurred.
 */

/* --- Syscall dispatch ------------------------------------------------
 * Keyed off the shared SYS_* constants from syscall.h (single source of
 * truth — the numbers can never drift between libc.c and the trap
 * handlers).  Deliberately an if/else chain, NOT a table of function
 * pointers: the UEFI bootloader loads the kernel at a base that differs
 * from the link-time 0x4008.... address (AArch64 code is naturally
 * position-independent, so this normally doesn't matter), but a table
 * stores ABSOLUTE link-time addresses and calling them jumps to physical
 * RAM that was never loaded — executing zeroes (ESR EC=0) on the first
 * syscall.  Any added arm/x64 syscall must append an else-if here. */

void sync_lower_handler_c(struct trap_frame *tf) {
  /* SEC-10 (security-plan.md #10): the kernel stacks are contiguous static
     64 KiB per-CPU slices — an overflow faults nowhere, it corrupts the
     adjacent core's stack or kernel data.  Refuse to run a handler when the
     slice is already below the deepest-path margin; halt loudly instead of
     continuing on a doomed stack. */
  if (kernel_stack_low(8u * 1024u)) {
    uart_puts("KERNEL PANIC: syscall entry with exhausted kernel stack (SEC-10)\n");
    for (;;)
      ;
  }

  /* L9 liveness: any EL0->EL1 sync entry proves this core is executing,
     not wedged (syscall, page fault, or unknown-class trap alike).  A core
     running a long-lived user process spends huge stretches between
     context switches — the 86 MB WebProcess load alone can hold a core in
     user mode for seconds while other cores idle — and only refreshing the
     heartbeat here keeps the owner from aging past LOSTWAKE_DEAD_OWNER_MS
     on the reaper's clock.  Refresh at the TOP so even a faulting path
     proves life; writes only, process.c owns the array. */
  extern uint64_t timer_get_ms(void);
  cpu_heartbeat_ms[get_cpuid()] = timer_get_ms();

  uint64_t esr;
  __asm__ volatile("mrs %0, esr_el1" : "=r"(esr));

  uint64_t ec = (esr >> 26) & 0x3F;
  uint32_t iss = esr & 0xFFFFFF;

  // EC == 0x15 indicates SVC instruction generated the exception in AArch64
  // state
  if (ec == 0x15) {
    struct process *cp = current_process();
    if (iss == 0xFF && (!cp || !(cp->abi_flags & PROC_FLAG_LINUX_ABI))) {
      // Yield SVC (native HobbyOS only; never bypass Linux-ABI/seccomp)
      int prev_pid = cp ? cp->pid : -1;
      schedule(tf, 0);
      int next_pid = current_process() ? current_process()->pid : -1;
      if (prev_pid == next_pid && prev_pid != -1) {
        safe_wfi();
      }
      return;
    }

    uint64_t syscall_num = tf->regs[8]; // x8 standard

    /* Linux AArch64 ABI routing (docs/chrome-arm64-abi.md §3.1):
       A PROC_FLAG_LINUX_ABI process's svc traps route EXCLUSIVELY through
       linux_compat_dispatch() by x8 (asm-generic numbers).  An unhandled
       number returns -ENOSYS and logs one [LCOMPAT] record; NEVER fall
       through to native HobbyOS SYS_* numbers. */
    if (cp && (cp->abi_flags & PROC_FLAG_LINUX_ABI)) {
      extern int linux_compat_dispatch(struct process *, struct trap_frame *,
                                       uint64_t);
      extern void linux_compat_unhandled(struct process *, uint64_t, uint64_t,
                                         uint64_t);
      if (!linux_compat_dispatch(cp, tf, syscall_num)) {
        linux_compat_unhandled(cp, syscall_num, tf->elr, tf->regs[0]);
        tf->regs[0] = (uint64_t)(int64_t)-ENOSYS;
      }
      process_signal_trap_exit(tf);
      return;
    }

    if (syscall_num == 0xFF) {
      schedule(tf, 1);
      /* P5 S3 (D8.4a): a yield that did not switch still returns through
         here; deliver pending signals at this return-to-user boundary. */
      process_signal_trap_exit(tf);
      return;
    }
    if (syscall_num == SYS_WRITE_CONSOLE) {
      sys_write_console(tf);
    } else if (syscall_num == SYS_EXIT) {
      sys_exit(tf);
    } else if (syscall_num == SYS_FORK) {
      sys_fork(tf);
    } else if (syscall_num == SYS_OPEN) {
      sys_open(tf);
    } else if (syscall_num == SYS_CLOSE) {
      sys_close(tf);
    } else if (syscall_num == SYS_DUP) {
      sys_dup(tf);
    } else if (syscall_num == SYS_DUP2) {
      sys_dup2(tf);
    } else if (syscall_num == SYS_READ) {
      sys_read(tf);
    } else if (syscall_num == SYS_WRITE) {
      sys_write(tf);
    } else if (syscall_num == SYS_SPAWN) {
      sys_spawn(tf);
    } else if (syscall_num == SYS_SPAWN_EX) {
      sys_spawn_ex(tf);
    } else if (syscall_num == SYS_MAP_FB) {
      sys_map_fb(tf);
    } else if (syscall_num == SYS_FLUSH_FB) {
      sys_flush_fb(tf);
    } else if (syscall_num == SYS_FLUSH_FB_RECTS) {
      sys_flush_fb_rects(tf);
    } else if (syscall_num == SYS_FB_IOCTL) {
      sys_fb_ioctl(tf);
    } else if (syscall_num == SYS_GET_CPUID) {
      sys_get_cpuid(tf);
    } else if (syscall_num == SYS_PIPE) {
      sys_pipe(tf);
    } else if (syscall_num == SYS_GET_EVENTS) {
      sys_get_events(tf);
    } else if (syscall_num == SYS_INPUT_IOCTL) {
      sys_input_ioctl(tf);
    } else if (syscall_num == SYS_INPUT_READ) {
      sys_input_read(tf);
    } else if (syscall_num == SYS_AVAILABLE) {
      sys_available(tf);
    } else if (syscall_num == SYS_READ_DIR) {
      sys_read_dir(tf);
    } else if (syscall_num == SYS_KILL) {
      sys_kill(tf);
    } else if (syscall_num == SYS_YIELD) {
      schedule(tf, 1);
    } else if (syscall_num == SYS_CONNECT) {
      sys_connect(tf);
    } else if (syscall_num == SYS_SLEEP) {
      sys_sleep(tf);
    } else if (syscall_num == SYS_GET_ARGS) {
      sys_get_args(tf);
    } else if (syscall_num == SYS_SYSINFO) {
      sys_sysinfo(tf);
    } else if (syscall_num == SYS_UNLINK) {
      sys_unlink(tf);
    } else if (syscall_num == SYS_RENAME) {
      sys_rename(tf);
    } else if (syscall_num == SYS_MKDIR) {
      sys_mkdir(tf);
    } else if (syscall_num == SYS_RMDIR) {   /* W2-14 (selfhost) */
      sys_rmdir(tf);
    } else if (syscall_num == SYS_GETCWD) {
      sys_getcwd(tf);
    } else if (syscall_num == SYS_CHDIR) {
      sys_chdir(tf);
    } else if (syscall_num == SYS_LSEEK) {
      sys_lseek(tf);
    } else if (syscall_num == SYS_STAT) {
      sys_stat(tf);
    } else if (syscall_num == SYS_FSTAT) {
      sys_fstat(tf);
    } else if (syscall_num == SYS_FTRUNCATE) {
      sys_ftruncate(tf);
    } else if (syscall_num == SYS_MOUNT) {
      sys_mount(tf);
    } else if (syscall_num == SYS_VFS_BIND) {
      sys_vfs_bind(tf);
    } else if (syscall_num == SYS_UMOUNT) {
      sys_umount(tf);
    } else if (syscall_num == SYS_GETPID) {
      sys_getpid(tf);
    } else if (syscall_num == SYS_GETPPID) {
      sys_getppid(tf);
    } else if (syscall_num == SYS_WAITPID) {
      sys_waitpid(tf);
    } else if (syscall_num == SYS_WAIT4) {    /* W2-5 (selfhost) */
      sys_wait4(tf);
    } else if (syscall_num == SYS_EXEC) {
      sys_exec(tf);
    } else if (syscall_num == SYS_GETPROGNAME) {
      sys_get_progname(tf);
    } else if (syscall_num == SYS_GETARGV) {
      /* WX: pre-commit the user argv buffer (parity with the x64 fix and
         with SYS_GETENV's write-validate guard).  The argv destination
         can sit in the not-yet-resident tail of a lazily demand-loaded
         image, and a kernel-mode store there #PFs/aborts without the
         materialize-first commit. */
      struct process *av = current_process();
      char *avbuf = (char *)tf->regs[1];
      int avsz = (int)tf->regs[2];
      if ((int)tf->regs[0] >= 0 && avsz > 0 &&
          (!av || process_user_ok(av, (uint64_t)avbuf, (uint64_t)avsz, 1) != 0)) {
        tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
      } else {
        tf->regs[0] = sys_readargv(av, (int)tf->regs[0], avbuf, avsz);
      }
    } else if (syscall_num == SYS_BRK) {
      tf->regs[0] = sys_brk(tf->regs[0]);
    } else if (syscall_num == SYS_MMAP) {
      /* P2.3 (S3): 6-arg Linux shape, ARM x0..x5 = regs[0..5]. */
      tf->regs[0] = sys_mmap6(tf->regs[0], tf->regs[1], (int64_t)tf->regs[2],
                              (int64_t)tf->regs[3], (int64_t)tf->regs[4],
                              tf->regs[5]);
    } else if (syscall_num == SYS_MUNMAP) {
      tf->regs[0] = sys_munmap(tf->regs[0], tf->regs[1]);
    } else if (syscall_num == SYS_MPROTECT) {
      tf->regs[0] = sys_mprotect(tf->regs[0], tf->regs[1], (int64_t)tf->regs[2]);
    } else if (syscall_num == SYS_MADVISE) {
      tf->regs[0] = sys_madvise(tf->regs[0], tf->regs[1], (int64_t)tf->regs[2]);
    } else if (syscall_num == SYS_MEMFD_CREATE) {
      /* P2.4 (S4, design 4.3): (name*, flags) -> fd. */
      tf->regs[0] =
        (uint64_t)sys_memfd_create(tf->regs[0], (int64_t)tf->regs[1]);
    } else if (syscall_num == SYS_SOCKET) {
      sys_socket(tf);
    } else if (syscall_num == SYS_CONNECT_FD) {
      sys_connect_fd(tf);
    } else if (syscall_num == SYS_SELECT) {
      sys_select(tf);
    } else if (syscall_num == SYS_FCNTL) {
      sys_fcntl(tf);
    } else if (syscall_num == SYS_GETSOCKOPT) {
      sys_getsockopt(tf);
    } else if (syscall_num == SYS_SETSOCKOPT) {
      sys_setsockopt(tf);
    } else if (syscall_num == SYS_GETRANDOM) {
      sys_getrandom(tf);
    } else if (syscall_num == SYS_GETTIME) {   /* L8 ABI ext (87) */
      sys_gettime(tf);
    } else if (syscall_num == SYS_GETSTACK) {  /* L8 ABI ext (88) */
      sys_getstack(tf);
    } else if (syscall_num == SYS_THREAD_CREATE) {
      sys_thread_create(tf);
    } else if (syscall_num == SYS_FUTEX) {
      sys_futex(tf);
    } else if (syscall_num == SYS_THREAD_EXIT) {
      sys_thread_exit(tf);
    } else if (syscall_num == SYS_SET_TLS) {
      sys_set_tls(tf);
    } else if (syscall_num == SYS_SIGACTION) {
      sys_sigaction(tf);
    } else if (syscall_num == SYS_SIGRETURN) {
      process_sigreturn(tf);
    } else if (syscall_num == SYS_GETENV) {
      sys_getenv(tf);
    } else if (syscall_num == SYS_POLL) {
      sys_poll(tf);
    } else if (syscall_num == SYS_SOCKETPAIR) {
      sys_socketpair(tf);
    } else if (syscall_num == SYS_SENDMSG) {
      sys_sendmsg(tf);
    } else if (syscall_num == SYS_RECVMSG) {
      sys_recvmsg(tf);
    } else if (syscall_num == SYS_BIND) {         /* IceWM M1 (96-102) */
      sys_bind(tf);
    } else if (syscall_num == SYS_LISTEN) {
      sys_listen(tf);
    } else if (syscall_num == SYS_ACCEPT4) {
      sys_accept4(tf);
    } else if (syscall_num == SYS_CONNECT_ADDR) {
      sys_connect_addr(tf);
    } else if (syscall_num == SYS_GETSOCKNAME) {
      sys_getsockname(tf);
    } else if (syscall_num == SYS_GETPEERNAME) {
      sys_getpeername(tf);
    } else if (syscall_num == SYS_SHUTDOWN) {
      sys_shutdown(tf);
    } else if (syscall_num == SYS_VDISPLAY) {
      sys_vdisplay(tf);
    } else if (syscall_num == SYS_SHM) { /* cp/x3: linux_compat_shm.c */
      extern int64_t hb_shm_native(struct process *, int, uint64_t, uint64_t, uint64_t);
      tf->regs[0] = (uint64_t)hb_shm_native(current_process(), (int)tf->regs[0],
                                            tf->regs[1], tf->regs[2], tf->regs[3]);
    } else if (syscall_num == SYS_LINK) {
      sys_link(tf);
    } else if (syscall_num == SYS_SYMLINK) {
      sys_symlink(tf);
    } else if (syscall_num == SYS_READLINK) {
      sys_readlink(tf);
    } else if (syscall_num == SYS_CHMOD) {
      sys_chmod(tf);
    } else if (syscall_num == SYS_LSTAT) {
      sys_lstat(tf);
    } else if (syscall_num == SYS_SYSSTAT) {
      tf->regs[0] = (uint64_t)(int64_t)process_sysstat_to_user(
          current_process(), tf->regs[0], tf->regs[1]);
    } else if (syscall_num == SYS_IOCTL) {
      struct process *cur_io = current_process();
      int io_fd = (int)tf->regs[0];
      unsigned long io_req = (unsigned long)tf->regs[1];
      uint64_t io_arg = tf->regs[2];
      tf->regs[0] = (uint64_t)(int64_t)file_blkdev_ioctl(cur_io, io_fd, io_req, io_arg);
    } else if (syscall_num == SYS_POWEROFF) {
      extern void halt(void);
      uint64_t op = tf->regs[0]; /* x0: 0=poweroff, 1=GPU unload no-op on ARM */
      if (op == 1ULL) {
        tf->regs[0] = 0;
      } else if (op == 0ULL) {
        extern void ext2v_shutdown_all(void);
        ext2v_shutdown_all();
        uart_puts("[SYS] SYS_POWEROFF -> halting VM\n");
        halt();
        tf->regs[0] = 0;
      } else {
        tf->regs[0] = (uint64_t)(int64_t)(-EINVAL);
      }
    } else {
      uart_puts("Unknown System Call Invoked!\n");
      tf->regs[0] = -ENOSYS;
    }
  } else if (ec == 0x20 || ec == 0x24) {
    // EC = 0x20: Instruction Abort from a lower Exception Level
    // EC = 0x24: Data Abort from a lower Exception Level
    struct process *gcur = current_process();
    uint64_t far = 0;
    __asm__ volatile("mrs %0, far_el1" : "=r"(far));
    int wnr = (int)((iss >> 6) & 1);   // WnR (data aborts)
    uint32_t dfsc = iss & 0x3F;        // fault status
    int is_exec = (ec == 0x20);

    /* P2.3 (design section 5.1): v2 processes get demand-paging
       classification: translation faults (DFSC 0b0001xx) demand a
       zero-fill page; everything else is a kill with the exact reason. */
    if (gcur && gcur->as) {
      struct process *pgrp = process_group(gcur);
      if (pgrp && pgrp->as) {
        extern int arm_mmu_handle_fast_fault(struct addr_space *as, uint64_t va,
                                             uint32_t dfsc, int write);
        if (arm_mmu_handle_fast_fault(pgrp->as, far, dfsc, wnr)) {
          return; /* AF / SW-dirty promoted atomically; eret retries */
        }
      }
      const char *why = "PROT";
      /* Not only translation faults are legal: a MAP_PRIVATE file page is
       * installed read-only so the first write copies it (so-vm lane A), and
       * that arrives here as a PERMISSION fault.  vm_handle_fault answers
       * "PROT" for a genuine violation, so both classes go through it — the
       * old demand-only gate killed every COW write.  (x64's #PF dispatch
       * had the same gate; both were measured on the dynamic-link pilot.) */
      int frc = vm_handle_fault(pgrp, far, wnr, is_exec, &why);
      if (frc == 0) {
        return; /* mapping is live; eret re-executes the instruction */
      }
      /* M6/L69: a refused file-backed page is an I/O error on a MAPPING
         (vm_handle_fault returns 2), not a protection violation.  Deliver
         SIGBUS, Linux's answer, so a compat program can abort the failed file
         load instead of looping in its SIGSEGV handler. */
      if (frc == 2) {
        uart_puts("[EIO] pid=");
        print_int(gcur->pid);
        uart_puts(" (");
        uart_puts(gcur->name);
        uart_puts(") page-in failed VA=");
        uart_print_hex(far);
        uart_puts(" PC=");
        uart_print_hex(tf->elr);
        uart_puts(" -> SIGBUS (EIO, not a protection fault)\n");
        process_fault_exit(tf, 7); /* SIGBUS */
        return;
      }
      /* cp-pagein (H9-12): no frame for a file-backed page, even after the
         reclaim: out of memory, not an I/O error (see the x64 #PF path). */
      if (frc == VM_FAULT_NOMEM) {
        struct kline k;
        kl_init(&k);
        kl_s(&k, "[PAGEIN-NOMEM] pid=");
        kl_i(&k, gcur->pid);
        kl_s(&k, " (");
        kl_s(&k, gcur->name);
        kl_s(&k, ") page-in found no free frame VA=");
        kl_hex(&k, far);
        kl_s(&k, " PC=");
        kl_hex(&k, tf->elr);
        kl_s(&k, " -> SIGKILL (out of memory, not an I/O error)\n");
        kl_emit(&k);
        process_fault_exit(tf, 9); /* SIGKILL: the OOM kill */
        return;
      }
      /* GB-082: one record, one lock hold.  This fault line was a sequence of
         uart_puts/print_int calls, so a peer CPU's record could land inside it
         (measured: `[KERNEL] pid=[WAVE-TRY] STAGE4K_T.BIN`).  kline emits the
         whole line in a single uart_puts; the x64 path has used fl_buf for the
         same reason. */
      {
        struct kline k;
        kl_init(&k);
        kl_s(&k, "[KERNEL] pid=");
        kl_i(&k, gcur->pid);
        kl_s(&k, " (");
        kl_s(&k, gcur->name);
        kl_s(&k, ") memory fault VA=");
        kl_hex(&k, far);
        kl_s(&k, " PC=");
        kl_hex(&k, tf->elr);
        kl_s(&k, " LR=");
        kl_hex(&k, tf->lr);
        kl_s(&k, " FP=");
        kl_hex(&k, tf->regs[29]);
        kl_s(&k, " rw=");
        kl_c(&k, wnr ? 'w' : 'r');
        kl_c(&k, is_exec ? 'x' : ' ');
        kl_s(&k, " in=");
        kl_s(&k, why);
        kl_s(&k, " -> killed\n");
        kl_emit(&k);
      }
      process_fault_exit(tf, 11); /* SIGSEGV status byte */
      return;
    }

    // v1 (or no process): the pre-P2 fatal path, verbatim shape, one record.
    if (gcur) {
      struct kline k;
      kl_init(&k);
      kl_s(&k, "[KERNEL] User process ");
      kl_i(&k, gcur->pid);
      if (gcur->name[0] != '\0') {
        kl_s(&k, " (");
        kl_s(&k, gcur->name);
        kl_s(&k, ")");
      }
      kl_s(&k, " fault! EC: ");
      kl_hex(&k, ec);
      kl_s(&k, " ELR: ");
      kl_hex(&k, tf->elr);
      kl_s(&k, "\n");
      kl_emit(&k);
      process_fault_exit(tf, 11); /* SIGSEGV status byte (w5 ii) */
    } else {
      struct kline k;
      kl_init(&k);
      kl_s(&k, "\n[KERNEL] FATAL: EL0 Synchronous Exception with no running process!\nEC: ");
      kl_hex(&k, ec);
      kl_s(&k, "\nELR: ");
      kl_hex(&k, tf->elr);
      kl_s(&k, "\n");
      kl_emit(&k);
      while (1) {
        safe_wfi();
      }
    }
  } else if (ec == 0x00) {
    // EC = 0x00: Unknown Reason (e.g. executing zeroes) -- no FAR/ISS
    // classification; keep the pre-P2 fatal path.
    struct process *cur = current_process();
    if (cur) {
      uart_puts("[KERNEL] User process ");
      print_int(cur->pid);
      if (cur->name[0] != '\0') {
        uart_puts(" (");
        uart_puts(cur->name);
        uart_puts(")");
      }
      uart_puts(" fault! EC: ");
      uart_print_hex(ec);
      uart_puts(" ELR: ");
      uart_print_hex(tf->elr);
      uart_puts("\n");
      /* w5 (ii): SIGILL (executing an invalid/zero instruction); a
         process killed this way must report a non-zero waitpid status
         (the old process_exit left stale x0 -> rc=0 false pass). */
      process_fault_exit(tf, 4); /* SIGILL status byte */
    } else {
      uart_puts("\n[KERNEL] FATAL: EL0 Synchronous Exception with no running process!\n");
      uart_puts("EC: ");
      uart_print_hex(ec);
      uart_puts("\nELR: ");
      uart_print_hex(tf->elr);
      uart_puts("\n");
      while (1) {
        safe_wfi();
      }
    }
  } else {
    // Unhandled Synchronous exception from EL0
    uart_puts("\n[KERNEL] FATAL: Unhandled EL0 Synchronous Exception!\n");
    uart_puts("EC: ");
    uart_print_hex(ec);
    uart_puts("\nELR: ");
    uart_print_hex(tf->elr);
    uart_puts("\n");

    struct process *cur = current_process();
    if (cur) {
      /* EC=0x3C is AArch64 BRK (e.g. __builtin_trap / abort trap -> SIGTRAP=5);
         other unhandled EL0 synchronous exceptions report SIGILL=4. */
      process_fault_exit(tf, ec == 0x3C ? 5 : 4);
    } else {
      while (1) {
        safe_wfi();
      }
    }
  }

  /* P5 S3 (D8.4a): the syscall dispatch above falls through to here on
     every return to EL0t — the leader's return-to-user boundary.  A
     no-op unless a deliverable handler signal is pending (D8.5: never
     while sig_in_handler). */
  process_signal_trap_exit(tf);
}

/**
 * High-level handler for hardware interrupts (IRQs) occurring in user space
 * (EL0). Handles timer interrupts for preemption (yielding to the scheduler)
 * and routes hardware device interrupts (like VirtIO block and input devices)
 * to their respective handlers.
 *
 * @param tf Pointer to the trap frame representing the user state when the
 * interrupt occurred.
 */
/* SEC-OBS-B debug hook: rank checks do not apply inside IRQ dispatch (see
 * lock.h).  Wrapper keeps the asm-visible symbol; inner is the original
 * handler body unchanged. */
static void irq_dispatch_inner(struct trap_frame *tf);

void irq_lower_handler_c(struct trap_frame *tf) {
  /* Always-on lock audit: an IRQ handler must never try to park on a ylock_t,
   * and rank rules do not govern acquisitions from exception context (see
   * lock.h).  Both instruments are told, in every build. */
  lock_audit_irq_enter();
#ifdef KERNEL_MODE_UNIT_TEST
  lockdbg_irq_enter();
#endif
  irq_dispatch_inner(tf);
#ifdef KERNEL_MODE_UNIT_TEST
  lockdbg_irq_exit();
#endif
  lock_audit_irq_exit();
}

static void irq_dispatch_inner(struct trap_frame *tf) {
  /* L9 liveness (mirrors x64 general_interrupt_handler -> watchdog_tick's
     refresh): EVERY IRQ entry — timer tick, virtio blk/net/input — proves
     this core is alive and dispatching.  Refresh the ownership heartbeat
     at the TOP so a core genuinely running a process keeps a live
     heartbeat even in long user-mode stretches between syscalls; a stale
     owner is what made the idle reaper DISPOSE a live WebProcess at 4-8
     cores.  Writes only; process.c owns the array. */
  extern uint64_t timer_get_ms(void);
  cpu_heartbeat_ms[get_cpuid()] = timer_get_ms();

  /* SEC-OBS-B: drain deferred lost-wakeup requests here rather than at
   * the virtio-blk completion that raised them (see process.h). */
  process_wake_all_drain();

  uint32_t intid = gic_acknowledge_interrupt();
  if (intid >= 1020) return;

  if (intid == TIMER_PPI_INTID) {
    // Timer tick — perform a context switch if the scheduler is active
    sched_acct_tick();
    struct process *cur = current_process();
    if (cur) {
      timer_reload();
      gic_end_interrupt(intid);
      /* Preemption deferral (see lock.h): a short kernel critical section
       * holds a preempt reference.  The tick is still taken, the device
       * interrupt is still reported, and signals are still delivered -- only
       * the CONTEXT SWITCH waits for the section to end, because switching a
       * thread out while it holds a spinlock strands the lock.  Interrupts
       * stay enabled throughout, which is the whole point. */
      /* Safety net for the blocking locks: see ylock_watchdog().  Runs every
       * 64th tick, costs a pointer walk, and turns a lost wakeup into one tick
       * of latency instead of a dead machine. */
      if (kernel_preempt_count() != 0) {
        process_signal_trap_exit(tf);
        return;
      }
      schedule(tf, 0);
      /* P5 S3 (D8.4a): schedule() returns only when this process kept the
         CPU; a switch never returns (it resumes via enter_user_space's own
         boundary).  Deliver pending signals before the eret either way. */
      process_signal_trap_exit(tf);
      return;
    }
    // Not under scheduler — just reload and continue
    timer_reload();
  } else if (intid == virtio_blk_irq) {
    virtio_blk_handle_irq();
  } else {
    extern int virtio_net_irq;
    extern void virtio_net_handle_irq(void);
    extern int virtio_snd_irq_vector;
    extern void virtio_snd_handle_irq(void);
    if (intid == (uint32_t)virtio_net_irq) {
      virtio_net_handle_irq();
    } else if (virtio_snd_irq_vector != -1 &&
               intid == (uint32_t)virtio_snd_irq_vector) {
      virtio_snd_handle_irq();
    } else if (intid >= 48 && intid <= 79) {
      extern void virtio_input_handle_irq(int irq);
      virtio_input_handle_irq(intid);
    }
  }

  gic_end_interrupt(intid);
}

/* GB-229: the per-CPU watchdog record (last-seen rip/pid of the context each
   CPU was in) is x64-only state -- src/kernel/arch/x64/trap.c keeps it.  The
   shared [LOCKDIAG] / [PROCLOCK-HOLD] rows in process.c ask for it on both
   arches, so ARM answers "nothing sampled" (rip 0, pid -1) instead of leaving
   the two symbols undefined at link time.  Callers already treat 0/-1 as "no
   record": owner_wd_rip prints 0x0 and owner_in_user is suppressed. */
uint64_t watchdog_cpu_rip(uint32_t cpu) {
  (void)cpu;
  return 0;
}
int watchdog_cpu_pid(uint32_t cpu) {
  (void)cpu;
  return -1;
}
