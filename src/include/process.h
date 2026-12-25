#ifndef PROCESS_H
#define PROCESS_H

#include "lock.h"
#include "trap.h"
#include "pidmask.h"
#include "sysstat.h"
#include <stdint.h>

/* L12 (M2/M7): 64 slots could not hold the measured RimWorld process
 * (106 threads at the menu, 145 peak, docs/rimworld-evidence.md §3.4), so
 * thread_create() returned EAGAIN under real load.  192 gives 191 usable
 * slots (slot 0 is reserved) -- 46 headroom over the measured peak -- and
 * still fits the kernel BSS budget: the extra slots and the widened pid
 * masks cost 1,834,496 B (~1.75 MiB) in total BSS, itemised in
 * docs/rimworld-m2-thread-ceiling.md.  Keep this a multiple of 64: pid
 * bitmaps are word arrays (src/include/pidmask.h) and slot allocation is a
 * linear scan, so 192 keeps both cheap. */
/* Gate C2 (docs/chrome-plan.md §3 Gap 2): 2048 on both x86_64 and ARM64.
 * Chrome with 15-30 tabs + multi-process architecture + desktop daemons
 * reaches 350-700+ concurrent threads, and every thread occupies a slot.
 * proc_table, open_fds, spawn_ex_pool, and spawn_args_pool are backed by whole
 * 32 MiB frame-pool blocks in process_init() so static kernel .bss stays well
 * beneath linker_x64.ld's CP_KHOLE_HI and ARM linker.ld's 0x45600000 window.
 * ARM64 uses 16-bit hardware ASIDs (TCR_EL1.AS=1 on HVF) and generation+root
 * tracked modulo-255 8-bit ASIDs on Cortex-A53 TCG. */
#define MAX_PROCESSES 2048 // Maximum number of concurrent processes
#ifdef __x86_64__
#define MAX_CPUS 16      // Maximum number of CPU cores supported
#else
#define MAX_CPUS 8       // Maximum number of CPU cores supported (ARM BSS budget)
#endif

_Static_assert(MAX_PROCESSES <= PID_MASK_BITS,
               "MAX_PROCESSES outgrew struct pid_mask; widen PID_MASK_BITS");

#ifdef __x86_64__
/* GB-152: ONE declaration of the per-CPU GS block.  It used to be copied in
 * trap.c (full), process.c (partial, only current_proc) and test_smp.c (a
 * third copy in the test).  Three declarations mean a field-order change can
 * silently desync the asm's fixed gs: offsets or make the test measure its own
 * copy; the compiler cannot catch it.  The field order is load-bearing for the
 * asm's fixed gs: offsets (kernel_stack 0 … current_proc 40, initialized 48). */
struct process;
struct cpu_local {
  uint64_t kernel_stack;
  uint64_t user_rsp;
  uint64_t temp_rax;
  uint64_t user_sp_temp;
  uint64_t cpu_id;
  struct process *current_proc;
  uint64_t initialized;  /* 48: set by trap_init_core_with_id on each core */
  /* 56 (C6-p7b): slot + 1 of the KERNEL TASK whose stack this CPU is still
     executing on after schedule() gave that task up (saved it, made it
     READY or parked it, and claimed the next slot); 0 = none.  enter_user_space
     clears it (`mov qword ptr gs:[56], 0`) once it has finished with the old
     stack.  See kstack_pin_set() in process.c. */
  uint64_t kstack_pin;
} __attribute__((packed));

extern struct cpu_local cpu_locals[];

/* x86_64: how much of each CPU's 64 KiB stack slice is reserved for the BOOT /
 * SCHEDULER stack.  `kernel_stack` (= RSP0 for user->kernel traps, and the
 * stack every syscall entry switches to) is placed this far below
 * __stack_top, so the region ABOVE it belongs to the persistent boot chain
 * (boot.s -> main() -> start_scheduler(), which never returns) and the region
 * below it is the transient trap/syscall stack.
 *
 * This is a correctness boundary, not a tuning knob: the idle loop's frame
 * lives in the reserve and stays live across every task the CPU runs
 * (`scheduler_return_ctx` + longjmp restores RSP, never the stack contents),
 * so a trap stack that grows past RSP0 writes through the dormant idle frame.
 * Measured before this reserve existed (4 KiB, which the boot chain had
 * outgrown): a [PFL] page-fault row emitted inside a #PF on CPU 0 put its
 * 260-byte kline buffer at RSP0-0x274, i.e. exactly on start_scheduler's
 * spilled `cpu` local, and the next return to idle took a #GP in
 * `lw_disp_arm_slot[cpu]` (docs/pkg-gate-gp-x64.md).
 *
 * 16 KiB leaves the boot chain (measured ~5.3 KiB on CPU 0) a 3x margin and
 * still leaves 48 KiB of trap stack, above SEC-10's 8 KiB exhaustion margin. */
#define KERNEL_TRAP_RESERVE_BYTES (16u * 1024u)

/* Number of cores that have actually run trap_init_core_with_id.  AP bring-up
 * is sequential, so ids 0..n-1 are exactly the initialized ones. */
uint32_t smp_init_count(void);
#endif

/* C1-k7 (docs/cp-k7.md §3): per-CPU scheduler words touched on every trap
   (the sync-wake nesting and deferral, process.c / trap.c), one cache line
   per CPU. */
struct sched_trap_pc {
  volatile int trap_depth;     /* trap nesting depth on this CPU */
  volatile int trap_sys;       /* the outermost trap is a user syscall */
  volatile int defer_slot;     /* sync wake: woken slot + 1; 0 = none */
  volatile uint8_t kick_pending;
  volatile uint64_t defer_until;
} __attribute__((aligned(64)));
extern struct sched_trap_pc sched_tpc[];

/* GB-021: the Linux clone(2) flag bits the x64 compat bridge accepts.  musl's
 * pthread_create passes exactly this set; anything else (namespaces, a new
 * file table) is refused rather than silently ignored. */
#define CLONE_VM 0x00000100ULL
#define CLONE_FS 0x00000200ULL
#define CLONE_FILES 0x00000400ULL
#define CLONE_SIGHAND 0x00000800ULL
#define CLONE_THREAD 0x00010000ULL
#define CLONE_SYSVSEM 0x00040000ULL
#define CLONE_SETTLS 0x00080000ULL
#define CLONE_PARENT_SETTID 0x00100000ULL
#define CLONE_CHILD_CLEARTID 0x00200000ULL
#define CLONE_DETACHED 0x00400000ULL
#define CLONE_CHILD_SETTID 0x01000000ULL

// Process states for lifecycle management
#define PROC_STATE_FREE 0      // Slot is available for a new process
#define PROC_STATE_ALLOCATED 1 // Process is being initialized
#define PROC_STATE_READY 2     // Process is ready to be scheduled
#define PROC_STATE_RUNNING 3   // Process is currently executing on a CPU
#define PROC_STATE_EXITED 4    // Process has finished execution
#define PROC_STATE_BLOCKED 5   // Process is waiting for an event
#define PROC_STATE_WAIT_SPAWN 6 // Process is waiting for a spawn to complete
#define PROC_STATE_WAIT_CHILD 7 // Process is blocked in waitpid() until a child exits
/* P1 (docs/browser/p1-threads-design.md D5): separate states so the
   existing wake/sleep/reap paths stay precise. */
#define PROC_STATE_FUTEX 8      // P1.2: parked in FUTEX WAIT (schedule() save-set member)
#define PROC_STATE_THREAD_DONE 9 // P1.1: exited thread; reclaimable once off every CPU

// Kernel memory region (0GB to 1GB)
#define KERNEL_START 0x00000000
#define KERNEL_END 0x3FFFFFFF

// User memory region (1GB to 2GB)
#define USER_START 0x40000000
#define USER_END 0x7FFFFFFF

// Standard 4KB page size
#define PAGE_SIZE 0x1000

// Size of the user memory region allocated per process (32MB)
#define USER_REGION_SIZE 0x2000000

// Size of the initial portion of memory to clear/copy (1MB; raised from
// 256KB in Phase 0 so user binaries can exceed 256KB — MAX_PROGRAM_SIZE
// == USER_INITIAL_CLEAR_SIZE)
#define USER_INITIAL_CLEAR_SIZE 0x100000

// Size of the stack portion of memory to clear/copy (256KB)
#define USER_STACK_CLEAR_SIZE 0x40000

// Number of 4KB pages in a 2MB user region
#define PAGES_PER_REGION ((USER_REGION_SIZE) / (PAGE_SIZE))

// Virtual address base where every user process starts its execution
#define USER_VIRT_BASE 0x44000000

// L2 page table index corresponding to USER_VIRT_BASE
#define USER_VIRT_L2_INDEX ((USER_VIRT_BASE - USER_START) / 0x200000)

// Virtual address base where the framebuffer is mapped for user processes
#define USER_FB_VIRT_BASE 0x60000000

// L2 page table index corresponding to the framebuffer
#define USER_FB_L2_INDEX ((USER_FB_VIRT_BASE - USER_START) / 0x200000)

// Initial stack pointer for user processes, located at the top of the virtual
// region
#define USER_VIRT_STACK ((USER_VIRT_BASE) + (USER_REGION_SIZE))

/* Phase 4 memory layout inside the pre-mapped 32MB user region:
     [ base, base+1MB )   loaded image (loader caps new images at 1MB)
     [ base+1MB, base+24MB )  heap  (brk grows toward USER_HEAP_TOP)
     [ base+24MB, base+28MB )  anonymous mmap area (first-fit carving)
     [ base+28MB, base+32MB )   stack reserve
   The whole region is pre-mapped, so brk/mmap are bookkeeping only. */
#define USER_HEAP_BASE     (USER_VIRT_BASE + 0x00100000)
#define USER_HEAP_TOP      (USER_VIRT_BASE + 0x01800000)
#define USER_MMAP_BASE     (USER_VIRT_BASE + 0x01800000)
#define USER_MMAP_LIMIT    (USER_VIRT_BASE + USER_REGION_SIZE - 0x00400000)
#define USER_ANON_MAX_REGS 8

// Physical address pool base for dynamically allocated process memory
// This ensures user memory does not overlap with kernel code.
// P2.2 (docs/browser/p2-vm-design.md section 2.1): the pool extents and
// the 32 MiB block layer now live in frame.h/frame.c (the frame bitmap
// is the single source of truth).  See frame.h for the x64 growth
// extent [0x80000000, 0x180000000) added with the frame allocator.
#ifdef __x86_64__
#define PROC_PHYS_POOL_BASE 0x20000000
/* x86_64: the low pool ends just below the kernel's 0x70000000 load
   address (fixed by the linker / Limine entry). */
#define PROC_PHYS_POOL_TOP 0x70000000
#else
/* AArch64: RAM runs [0x40000000, RAM_top) with RAM_top = 0x40000000 + RAM
   (9 GiB at -m 8192M, 17 GiB at -m 16384M).  Limine's linux-protocol
   loader places the kernel image near RAM top (load base ~93.6 MiB below
   top), and the static identity map covers 0..18 GiB (mmu.c L1[0..17]).
   The frame POOL is deliberately capped at 9 GiB (frame.c FRAME_EXT0_TOP):
   every allocated frame stays inside the map, and handouts above 9 GiB
   would put user pages in image/BSS territory of large-RAM guests. */
#define PROC_PHYS_POOL_BASE 0x70000000
#define PROC_PHYS_POOL_TOP 0x240000000ULL
#endif
// QEMU Virt machine GIC memory-mapped register addresses (v2 + v3)
#define GICD_BASE 0x08000000 // Distributor base address
#define GICC_BASE 0x08010000 // CPU Interface base address (v2)
#define GICR_BASE 0x080A0000 // Redistributor base address (v3)

/* L55: 256, not 64.  RimWorld's def loader opens ~1,209 XML files through
 * parallel `DirectXmlLoader` threads while the main thread holds Player.log,
 * the config tree and the managed-assembly mappings; the old ceiling turned a
 * handful of those opens into `IOException: Could not open file` and the
 * affected defs were silently missing from the game.  The CLOEXEC mask used to
 * be one uint64_t, which is what actually pinned this at 64; it is now a word
 * array (fd_cloexec[FD_CLOEXEC_WORDS]) addressed only through the helpers
 * below, so widening the table cannot silently lose a CLOEXEC bit past fd 63.
 * Native processes are unaffected: they use the same table, and every access
 * goes through the same helpers. */
/* C1-k5 (docs/cp-k5.md §1): 4096 on x86_64.  Wine keeps three pipes per
 * thread (request/reply/wait) and the game runs 173-190 threads, and Wine
 * raises RLIMIT_NOFILE's soft limit to the hard one at startup -- 4096 is
 * Linux's own default hard limit.  The table is no longer inline in struct
 * process: 4096 ints x 512 slots would add 8 MiB of BSS to an image that has
 * ~25 MiB left below CP_KHOLE_HI.  Each slot's open_fds points into one
 * frame-pool region process_init() allocates (process.c).  ARM keeps 256:
 * the compat class is x86_64-only. */
/* Per-process FD table capacity (4096 on both x86_64 and ARM64; backed by a
 * frame-pool block in process_fdt_alloc() so BSS stays flat). */
#define MAX_OPEN_FDS 4096
/* RLIMIT_NOFILE defaults (Linux: soft 1024, hard 4096).  The hard limit is
 * the table; the soft limit is what fd allocation honours. */
#define FD_RLIM_HARD_DEFAULT MAX_OPEN_FDS
#define FD_RLIM_SOFT_DEFAULT (MAX_OPEN_FDS < 1024 ? MAX_OPEN_FDS : 1024)
#define FD_CLOEXEC_WORDS ((MAX_OPEN_FDS + 63) / 64)

static inline int fd_cloexec_test(const uint64_t *m, int fd) {
  if (fd < 0 || fd >= MAX_OPEN_FDS) return 0;
  return (int)((m[fd >> 6] >> (fd & 63)) & 1ull);
}
static inline void fd_cloexec_set(uint64_t *m, int fd) {
  if (fd < 0 || fd >= MAX_OPEN_FDS) return;
  m[fd >> 6] |= 1ull << (fd & 63);
}
static inline void fd_cloexec_clear(uint64_t *m, int fd) {
  if (fd < 0 || fd >= MAX_OPEN_FDS) return;
  m[fd >> 6] &= ~(1ull << (fd & 63));
}
static inline void fd_cloexec_reset(uint64_t *m) {
  for (int i = 0; i < FD_CLOEXEC_WORDS; i++) m[i] = 0;
}
static inline void fd_cloexec_copy(uint64_t *dst, const uint64_t *src) {
  for (int i = 0; i < FD_CLOEXEC_WORDS; i++) dst[i] = src[i];
}

/* P2.2: the address-space object (src/include/vm.h) — only ever a pointer
   here, so the kernel headers don't grow a hard include chain. */
struct addr_space;

/* SYS_GETARGV blob limits (see struct process.eargv).
 * W2-10 (selfhost, docs/selfhost/os-gap-audit.md): the 256 B / 32-arg
 * envelope blocked every out-of-process toolchain job (ld/llvm-ar/
 * objcopy argv ~>256 B with @resp + a half-dozen flags).  Raised to
 * 4096 B / 128 args -- still two small per-PCB arrays (64 slots x
 * ~3.8 KiB extra BSS each for proc_table.eargv and spawn_ex_pool), and
 * a 4 KiB kernel-stack marshalling buffer is cheap inside the 64 KiB
 * per-CPU kernel stacks.  _SC_ARG_MAX (src/libc/src/stat.c) reports the
 * same honest number. */
#define HO_EXEC_MAX_ARGS 128
#define HO_EXEC_ARGV_LEN 4096

/* w5 (vi): the flat args-string cap for spawn/exec (struct process.args,
 * the sys_spawn_args pool, and the exec-copy loops).  Raised from 256 to
 * 1024: w4-clang's S0/S1 driver lines (~200-260 chars for a clang
 * compile) and real make recipe lines exceed 255, and the old cap
 * silently truncated them.  The positional-parameter blob (eargv,
 * HO_EXEC_ARGV_LEN) is the richer path; this only widens the legacy
 * flat-args fallback that `get_args()`/crt0 consume for spawned
 * programs.  Costs ~768 B per PCB + per spawn_worker slot; the kernel
 * already carries HO_EXEC_ARGV_LEN (4096) per PCB. */
#define HO_FLAT_ARGS_LEN 1024

/* P5 (docs/browser/p5-exec-signals-design.md D7): env blob + signal
 * table sizes.  Numbers 1..HO_SIG_MAX-1 are the valid disposition range;
 * the signal set itself is frozen by the note's D6.
 *
 * HO_SIG_MAX is 64 because the Linux ABI's real-time signals start at 32:
 * glibc's NPTL installs SIGCANCEL(32)/SIGSETXID(33) at pthread init and Mono
 * installs its GC suspension handler on SIGRTMIN(35).  With a 32-entry range
 * every one of those rt_sigaction calls answered -EINVAL (measured: Mono 6.12
 * printed `[LCOMPAT] sigaction refused sig=32/33/35` and never reached managed
 * code).  The pending set therefore had to widen from uint32_t to uint64_t. */
/* C1-k5 (C8-game stop 1): 2048, was 512.  The P8 launcher's env (Wine + DXVK
 * + vkd3d + cache paths) is 626 bytes; past the blob spawn_ex/execve now fail
 * with E2BIG instead of truncating.  Cost: struct process and spawn_ex_pool
 * each grow 1.5 KiB per slot (x86_64: 2 x 768 KiB of BSS).  The native
 * execve keeps its copy in a frame, not on the kernel stack (trap.c).  ARM
 * keeps 512 (and the old truncating behaviour, process_read_envp). */
/* Both x86_64 and ARM64 carry 2048-byte environment blobs for desktop/Chrome
 * sessions (DBUS/PULSE/DISPLAY/XDG_RUNTIME_DIR/HOME/PATH). */
#define HO_ENV_LEN 2048

/* cp/exec: the cwd and the /proc/self/exe path hold a full VFS path
 * (VFS_PATH_MAX in vfs.h; equality asserted where both headers meet). */
#define PROC_PATH_MAX 1024
#define HO_SIG_MAX 64

/* P5 (D6): the frozen signal numbers (the Linux set the sysroot shares).
 * Kernel shorthand so process.c/pipe.c never leak magic numbers. */
#define HO_SIGHUP  1
#define HO_SIGINT  2
#define HO_SIGILL  4
#define HO_SIGABRT 6
#define HO_SIGBUS  7
#define HO_SIGFPE  8
#define HO_SIGKILL 9
#define HO_SIGUSR1 10
#define HO_SIGSEGV 11
#define HO_SIGUSR2 12
#define HO_SIGPIPE 13
#define HO_SIGTERM 15
#define HO_SIGCHLD 17
#define HO_SIGSTOP 19

/* cp P1: signals whose LINUX default action is "ignore" for a process that is
 * not stopped (signal(7): SIGCHLD 17, SIGCONT 18 -- "continue", and compat
 * processes have no job-control stop -- SIGURG 23, SIGWINCH 28).  A Linux-ABI
 * target with SIG_DFL for one of these must not be killed, neither when the
 * signal is sent (process_signal_directed) nor when it is delivered
 * (linux_compat_signal_deliver).  Measured: a fork()ed child's SIGCHLD killed
 * its parent, and `wineserver -k`'s SIGCONT killed wineserver. */
static inline int ho_linux_sig_dfl_ignored(int sig) {
  return sig == 17 || sig == 18 || sig == 23 || sig == 28;
}

/* Disposition sentinels stored in sig_handler[]: everything else is a user
 * handler address. */
#define HO_SIG_DFL 0
#define HO_SIG_IGN 1

// Process control block (PCB) structure
/**
 * Process Control Block (PCB) structure.
 * Maintains all per-process state including CPU context, memory mappings, and
 * open files.
 */
struct process {
  int pid;        /**< Unique Process ID */
  int state;      /**< Current execution state (PROC_STATE_*) */
  int parent_pid; /**< PID of the process that created this one */
  int is_kernel_process; /**< Flag indicating if this is a kernel-only thread */
  char name[32];  /**< Name of the binary running in this process */
  char args[HO_FLAT_ARGS_LEN]; /**< Command line args (w5 vi: flat cap 1024) */
  /** Current working directory.  cp/exec: VFS_PATH_MAX (vfs.h, 1024) bytes,
   *  checked in program_loader.c -- a cwd that does not fit is refused by the
   *  chdir rows, never truncated (a truncated cwd names another directory). */
  char cwd[PROC_PATH_MAX];

  /**
   * The path the loader was asked to execute, resolved to an absolute path
   * (relative names use the spawning cwd).  Distinct from `name`: name is the
   * 32-byte display/LFN name that `ps`-style listings print, while this is
   * what /proc/self/exe must answer.  M6 launch plumbing: for a Linux-ABI
   * process the kernel maps an interpreter and enters IT, so "the process
   * name" is ambiguous — Unity's SDL derives its data directory from
   * readlink("/proc/self/exe"), and answering the interpreter (or a truncated
   * display name) makes it report "There is no data folder".  Empty for a
   * kernel process / before the first exec.
   */
  char exe_path[PROC_PATH_MAX]; /* cp/exec: VFS_PATH_MAX, was 160 */

  /**
   * Positional-parameter blob (SYS_GETARGV).  eargv holds argv[0..eargc-1]
   * NUL-separated, copied at spawn (from the flat args string) or exec
   * (from the caller's argv[] array).  Unlike the space-joined `args`
   * string, this preserves arguments that contain spaces, which the shell
   * needs to pass quoted words faithfully.  eargc == 0 means "no argv
   * stored; crt0 should fall back to name + args".
   */
  int eargc;
  char eargv[HO_EXEC_ARGV_LEN];

  /**
   * Saved CPU context used during context switching.
   * Format: x0–x29, lr (x30), elr_el1 (pc), spsr_el1, sp_el0.
   */
  uint64_t context[36];

  /**
   * Pointer to the process's Level 2 page table.
   * Maps user virtual addresses to physical memory blocks.
   */
  uint64_t *user_l2_table;

  /**
   * Physical base address of the memory region allocated for this process.
   */
  uint64_t user_phys_base;

  /**
   * The index of the allocated physical block in the memory allocator pool.
   */
  int phys_block_idx;

  /**
   * Local file descriptor table.
   * Maps local FDs to indices in the global file table.
   */
  int *open_fds; /* C1-k5: MAX_OPEN_FDS entries in the frame pool (process_init) */

  int num_open_fds; /**< Number of currently open file descriptors */

  /** GB-173: keys the desktop forwarded to this process because it owns
   *  /dev/input/event0.  A 64-slot single-producer ring; /dev/input/event0's
   *  read() drains it before the global virtio-input ring (which the desktop
   *  has usually already emptied for its own hotkeys). */
  struct { unsigned short code; int value; } evdev_q[64];
  int evdev_qhead; /**< next slot to write (producer: the desktop's syscall) */
  int evdev_qtail; /**< next slot to read (consumer: the owner's read()) */
  int evdev_read_once; /**< the owner has polled the node at least once — keys
                            pressed before that (the launch ENTER) are dropped
                            so an engine cannot receive input mid-init */

  uint64_t wake_ms; /**< Timestamp in ms when this process should wake up */

  /** Phase 4 (memory): current heap break (USER_VIRT_BASE + 0x100000 at
   *  exec, grows toward heap_top; the region is pre-mapped, so this is
   *  pure bookkeeping). */
  uint64_t heap_brk;
  /* GB-068 probe: last syscall and its return.  -1 means "never entered the
     dispatcher" -- 0 was ambiguous with syscall number 0 and made 58 of 68
     fault records unreadable. */
  int64_t last_syscall;
  int64_t last_ret;
  /* L42: the last 32 Linux syscall numbers this thread entered, oldest at
     sys_ring_at.  A park row says where a thread stopped; this says what it
     was doing on the way there (e.g. "pread, pread, futex" vs "write, futex"). */
  uint16_t sys_ring[32];
  uint8_t sys_ring_at;
  /* L73: the entry state of the syscall this thread is INSIDE right now.
     `last_syscall` says which one; these say with what.  A kernel-mode #PF on
     a user address is named by the pair (nr, args) plus sc_rip -- the user PC
     just past the `syscall` instruction, i.e. the wrapper that issued it. */
  uint64_t sc_arg[6];
  uint64_t sc_rip;
#ifdef RW_SC_RING
  /* L85: the last SC_HIST_N COMPLETE syscalls of this thread, with arguments
     and the return value.  `sys_ring` above keeps only numbers, which names a
     shape ("pread, pread, futex") but cannot prove what a call was handed or
     what it answered -- and a bogus pointer the game got from a syscall
     return is exactly what a fault row needs to convict.  Written at dispatch
     entry and completed when the handler returns; a slot with done==0 is the
     call that was in flight at the fault.  Diagnostic only
     (make RW_SC_RING=1); the field costs 64 bytes per thread. */
#define SC_HIST_N 24
  struct sc_hist_ent {
    uint16_t nr;
    uint8_t done;
    uint8_t pad;
    uint64_t arg[4];
    int64_t ret;
    uint64_t rip;
  } sc_hist[SC_HIST_N];
  uint8_t sc_hist_at;
#endif
  /** Phase 4 (memory): anonymous mmap regions (first-fit carving from the
   *  pre-mapped region; entries are VAs into the anon area). */
  struct anon_region { uint64_t addr; uint64_t len; } anon_maps[8];
  int anon_map_count;

  /**
   * Exit status in waitpid() layout: (exit_code & 0xff) << 8 for a normal
   * exit(), or the terminating signal number in the low byte for a
   * killed process. Set by process_exit/process_kill; read and cleared
   * by process_waitpid().
   */
  int exit_status;

  /**
   * Return value for a caller parked in SYS_SPAWN: the child pid the spawn
   * worker produced (or -1 when no worker could be created).  sys_spawn
   * reads this back after schedule() resumes the caller, so the return
   * value survives regardless of how the caller got rescheduled.
   */
  int spawn_retval;

  /**
   * GB-063: deadline (ms) for a caller parked in PROC_STATE_WAIT_SPAWN.
   *
   * The caller parks before its worker exists and is resumed by that worker on
   * completion -- so a worker that dies before unparking (measured: the loader
   * #GP, GB-013) leaves the caller parked forever, and `any_alive` then keeps the
   * whole wave from halting (probe20: 30,179 lines, no strand, no halt).
   *
   * The bound is owner-side on purpose: resuming the caller's own wait touches no
   * other context's state, whereas the scheduler forcing a slot's state is what I
   * tried and withdrew (the live spawn path re-parks it underneath you -- the same
   * slot "reaped" 11 times in a row).  SPAWN_WAIT_BUDGET_MS must stay comfortably
   * above the loader's own retry budget (LOAD_RETRY_CHILD_MS = 20 s) or a slow but
   * legitimate load would be preempted; 0 means "not parked".
   */
  uint64_t spawn_deadline_ms;

  /**
   * F1.5 (FPU): per-process floating-point register image, saved on every
   * context switch (save_context/restore_context) so live FP state follows
   * the process across preemption and cross-CPU migration.  Appended at the
   * END of the struct so parallel lanes merge additively; 16-byte aligned
   * for the ARM stp/ldp q accesses and the x86_64 FXSAVE64/FXRSTOR64 memory
   * operand (both fault on misalignment).
   *
   * ARM64 (src/kernel/arch/arm/fpu.s):
   *   [   0, 512 )  q0-q31 as 32 x 128-bit registers (64 x uint64_t)
   *   [ 512, 520 )  FPCR
   *   [ 520, 528 )  FPSR
   * A zeroed entry (fresh process) restores as all-zero registers plus
   * default control/status words.
   *
   * x86_64 (src/kernel/arch/x64/fpu.c): an XSAVE standard-format image
   * (cp P1 / AD-4) when the CPU has XSAVE -- [0,512) legacy FXSAVE region,
   * [512,576) XSAVE header, [576,832) the AVX upper halves for XCR0 =
   * x87|SSE|AVX -- or, without XSAVE, a plain FXSAVE64 image in the first
   * 512 bytes.  1024 bytes, 64-byte aligned: XSAVE/XRSTOR #GP on a memory
   * operand that is not 64-byte aligned (FXSAVE needs only 16).
   * arch_fpu_reset() writes one image that is valid for BOTH instructions.
   * FPU_PCB_IMAGE_BYTES is the capacity; the XSAVE area actually used is
   * arch_fpu_xsave_size(), checked against it at boot.
   */
#ifdef __x86_64__
  uint64_t fpu_state[128] __attribute__((aligned(64)));
#else
  uint64_t fpu_state[66] __attribute__((aligned(16)));
#endif

  /* --- P1 (p1-threads-design.md section 1): thread / group / futex ------
   * Appended at the END of the struct so parallel lanes merge additively.
   * A "thread" is just another PCB slot sharing its leader's address space;
   * process_group(p) maps any member to the group ANCHOR (the leader PCB),
   * where all shared state lives.  live_threads counts members not yet dead
   * (incl. self) on leaders and is 0 elsewhere. */
  int tgid;              /**< leader pid; == own pid for a leader (always valid) */
  int is_thread;         /**< 1 = secondary thread */
  int live_threads;      /**< leaders: members not yet dead incl. self; 0 elsewhere */
  uint64_t tls_base;     /**< opaque TLS register value (TPIDR_EL0 / IA32_FS_BASE) */
  uint64_t futex_uaddr;  /**< P1.2: non-zero while parked in FUTEX WAIT */
  uint64_t clear_child_tid; /**< GB-021: Linux clone CLONE_CHILD_CLEARTID word,
                                 zeroed and futex-woken at thread exit */
  uint32_t teardown_done; /**< GB-159: exactly-once token for group_teardown;
                               the AS is freed later, off-CPU, by slot reuse */
  uint64_t thread_ret;   /**< SYS_THREAD_EXIT argument (diagnostics only) */

  /* --- P2 (docs/browser/p2-vm-design.md section 1.3): address space ---- *
   * NULL for AS_V1 processes (kernel tasks, every program through S4's
   * loader default): user_phys_base/phys_block_idx remain the truth for
   * those.  v2 processes (loader v2 opt-in from S2, MMTEST) point at
   * their group-charged addr_space; the mmap/mprotect/fault paths are
   * v2-only.  Appended at the END so parallel lanes merge additively. */
  struct addr_space *as; /**< P2.2: AS_V2 address space, else NULL */

  /* --- P5 S3 (D8.2): SIGCHLD siginfo payload -------------------------- *
   * Captured by reap_deliver_locked when the parent anchor's SIGCHLD bit
   * is set, consumed by the frame engine when the handler frame is built
   * (minimal siginfo: si_pid = the dead child, si_status = its waitpid
   * status word).  Appended at the END so parallel lanes merge additively. */
  int sig_child_pid;
  int sig_child_status;

  /* --- P4/P5 (integrator consent 2026-09-30): FD_CLOEXEC storage -------- *
   * One canonical bitmask (the P4 review amendment: replaces the note's
   * fd_flags[] byte array with the P5 note's mask shape): bit i = fd i is
   * closed at exec.  fcntl F_GETFD/F_SETFD read/write bit 0; dup2/dup and
   * spawn2's 0/1/2 grants clear the bit on the new fd; P5's execve runs
   * the sweep.  Appended at the END so parallel lanes merge additively. */
  uint64_t fd_cloexec[FD_CLOEXEC_WORDS]; /* L55: one bit per fd, word array (MAX_OPEN_FDS) */

  /* --- P5 (docs/browser/p5-exec-signals-design.md D7): exec + signals --- *
   * Appended at the END so parallel lanes merge additively.  All of this
   * is group ANCHOR state (threads read the anchor via process_group()).
   *  env: NUL-separated "NAME=VALUE" entries, "" = empty set (execve /
   *  spawn_ex populate it; envp == NULL means empty, D3.1).
   *  sig_handler[signum]: 0 = SIG_DFL, 1 = SIG_IGN, else a user VA.
   *  sig_pending: bit (signum - 1); delivery state is the leader's (D8). */
  char env[HO_ENV_LEN];
  int envc;
  uint64_t sig_pending;
  /* M6/L46: THREAD-DIRECTED pending set.  Linux queues a signal sent with
     tgkill(tid)/tkill(tid) on THAT task, and no other thread of the group can
     take it.  sig_pending above is process-directed state (kill(2), faults,
     SIGCHLD): it lives on the anchor and any member may consume it.  The two
     cannot share one word, because the anchor is also a task: a SIGPWR that
     Boehm sends to the main thread (pthread_kill(main_tid)) used to land in
     sig_pending, and the first thread to trap -- including a thread created a
     moment earlier that had not registered with the GC yet -- consumed it.
     Measured: the thief entered GC_suspend_handler_inner with
     GC_lookup_thread()==NULL and died on VA=0x20, while the main thread never
     acked and the collector waited for ever (docs/rimworld-launch-log.md 33).
     Only the addressed PCB may consume a bit from this word. */
  uint64_t sig_pending_dir;
  uint64_t sig_handler[HO_SIG_MAX];
  uint64_t sig_restorer;
  int sig_in_handler;
  uint64_t sig_frame;

  /* --- M6/L33: parks a signal must interrupt ---------------------------- *
   * A compat syscall that blocks tells the signal path how to end its park:
   *   sig_park_kind 0 = not a signal-aware park (default)
   *                 1 = the syscall is NOT rewound; on wake it must return
   *                     -EINTR (nanosleep, clock_nanosleep, rt_sigsuspend)
   *                 2 = the syscall WAS rewound by l_park() and re-executes,
   *                     so its own entry check answers -EINTR (poll/read).
   * sig_suspended/sig_saved_mask: rt_sigsuspend is parked with the argument
   * mask installed; the pre-suspend mask is restored when the wait ends
   * (Linux restores it before running the handler). */
  int sig_park_kind;
  int sig_suspended;
  uint64_t sig_saved_mask;
  /* ppoll/pselect6 temporary signal-mask swap (Linux semantics): while the
   * syscall is parked, the argument mask is installed so a signal it unblocks
   * (e.g. OpenSSH serverloop's SIGCHLD between sigprocmask(SIG_BLOCK) and
   * ppoll) interrupts the wait; the pre-call mask is saved here and restored
   * before the handler frame runs / when the wait returns normally. */
  int sig_poll_mask_active;
  uint64_t sig_poll_saved_mask;
  /* The syscall number of the current park, used to restart it when the
     interrupting handler carries SA_RESTART (Linux's -ERESTARTSYS). */
  int sig_park_nr;

  /* --- W2-5 (selfhost, os-gap-audit.md §4): wait4 rusage ------------- *\
   * Set ONLY by the blocking path of process_wait4 (the caller's
   * validated rusage out-ptr); 0 for plain waitpid() blocking waits.
   * The unified reap_deliver_locked() re-validates and fills it
   * cross-context before waking the parked parent, then clears it.
   * Appended at the END so parallel lanes merge additively. */
  uint64_t wait4_rusage;
  /* Blocking waitpid/wait4 status out-pointer (0 = none).  Kept out of
   * context[1] because on x64 that slot is the caller's rbx. */
  uint64_t wait_status_va;

  /* --- GB-013 (linux-abi.md §2): compat-process flag ----------------- *
   * Set by the ELF loader for a Linux-ABI image so the trap path routes
   * this process's x86_64 `syscall` traps to the Linux translation table
   * (GB-014) instead of the native chain.  Group anchor state (the leader
   * marks it; threads inherit from the anchor).  PROC_FLAG_LINUX_ABI = 1. */
  uint32_t abi_flags;
  /* ia32 futex(2): 0 = 32-bit timespec (8 B, futex 240), 1 = 64-bit
     timespec (16 B, futex_time64 422).  Set per call by the ia32 dispatch
     so the shared futex path reads the right timeout layout. */
  uint8_t l_futex_ts64;
  /* GB-014: the last user PC observed on a trap into the kernel. A PCB's saved
   * context is only written on a preemption/resume, so at exit it can still
   * read as the entry point even when the program ran thousands of
   * instructions. Latching the PC here makes the exit report name where the
   * program actually got to, which is the first question asked of any program
   * that stops silently. */
  uint64_t last_user_pc;

  /* --- ECHILD diagnostic rate limit (CI, 2026-10-26) ------------------ *
   * 1 once process_wait_common has printed this PCB's [WAITPID] ECHILD
   * diagnostic.  ECHILD with children=0 is POSIX-correct for a long-lived
   * parent that polls waitpid() in its main loop (desktop_reap_children()
   * runs every iteration), so the line is a diagnostic, not a defect --
   * and one line per CALL is a console firehose: measured 811k lines in a
   * 12-minute ARM T3 run, 99.97% of the serial, which saturated the UART,
   * starved every other console writer, and surfaced as
   * "SHELLTEST WATCHDOG: protocol stalled 25 s" (a stall the shell never
   * caused).  One line per process keeps the diagnostic and drops the
   * storm.  Appended at the END so parallel lanes merge additively. */
  uint32_t echild_logged;

  /* Virtual display (icewm.md §9, src/kernel/vdisplay.c).  Appended at the END.  Group-anchor
   * state: the display this group is attached to (inherited by spawned /
   * forked children) and the one it OWNS (created by VDISP_OP_ATTACH).
   * 0 = none; *_gen guards against slot reuse. */
  int vdisp_id;
  uint32_t vdisp_gen;
  int vdisp_own;
  uint32_t vdisp_own_gen;

  /* --- M6/L45: park + signal-frame bookkeeping for the starvation probe -- *
   * park_since_ms: when this thread committed to BLOCKED/FUTEX.  The idle
   *   lost-wake scanner uses it to name a thread that sits in a park while a
   *   signal it would take is pending -- the exact shape of a lost
   *   suspend/restart wakeup (Boehm's GC sigsuspend never returns and the
   *   world stop is never released).
   * sig_frame_sig: which signal the thread's active compat frame belongs to,
   *   so [SIGY] rows and the stall dump can pair plant/return per signal.
   * Both appended at the END so parallel lanes merge additively. */
  uint64_t park_since_ms;
  int sig_frame_sig;

  /* --- cp P1 (docs/cyberpunk.md AD-4 / P1): user GS base -------------- *
   * The thread's IA32_GS_BASE while it runs in ring 3 (arch_prctl
   * ARCH_SET_GS; Windows x64 code reaches its TEB through %gs).  The x86_64
   * entry/exit paths keep the kernel's per-CPU block in GS_BASE while in
   * ring 0 and the user's value in IA32_KERNEL_GS_BASE (swapgs), so this
   * word is what restore_context() installs into KERNEL_GS_BASE and what the
   * return-to-user swapgs then makes live.  Authoritative per PCB, exactly
   * like tls_base: never re-read from the MSR.  fork/clone copy it (Linux
   * semantics), exec zeroes it.  0 on ARM and for native processes.
   * Appended at the END so parallel lanes merge additively. */
  uint64_t gs_base;

  /* --- C1-thr (docs/cp-thr.md): CLONE_VM|CLONE_VFORK ----------------- *
   * glibc 2.31's posix_spawn is clone(CLONE_VM|CLONE_VFORK|SIGCHLD, stack)
   * and vfork(2) is the same with the caller's stack.  The child is its own
   * process (fd table, dispositions, mask copied as fork copies them) but
   * runs in the PARENT's memory: `as` points at the parent group's AS while
   * the child's own, empty AS waits in vfork_own_as.  exec (before it
   * replaces the AS) and the exit/kill paths call process_vfork_release(),
   * which hands the child its own AS back and wakes the parent.
   *   vfork_own_as : child: its own AS while it borrows the parent's
   *   vfork_parent : child: the suspended calling thread (pid), else 0
   *   vfork_child  : parent thread: the child it waits for, 0 = released
   *   vfork_ret    : parent thread: the child's pid, clone's return value
   * Appended at the END so parallel lanes merge additively. */
  struct addr_space *vfork_own_as;
  int vfork_parent;
  int vfork_child;
  int vfork_ret;
  /* C1-thr: the user PC after the `syscall` of the compat syscall this
     thread entered last (linux_compat_dispatch).  A BLOCKED park whose saved
     PC is two bytes before it was rewound for restart; the signal path uses
     that to pick Linux's restart rule (docs/cp-thr.md §3). */
  uint64_t sys_entry_pc;
  /* C1-k4: this thread is parked in poll/select/epoll_wait and registered
     with poll_notify() (process.c).  Cleared on every compat syscall entry
     and whenever the park is re-evaluated, so a stale registration can
     never wake an unrelated park. */
  int poll_waiting;
  /* C1-k4: a blocking pipe write(v) that parked after writing part of its
     buffer (Linux writes a blocking pipe write in full).  The restarted
     syscall resumes at pw_done when (pipe, buffer, length) match. */
  void *pw_pipe;
  uint64_t pw_key;
  uint32_t pw_total;
  uint32_t pw_done;
  /* C1-k4: the siginfo a CPU fault delivers, decided where the fault is
     understood (trap.c / vm_handle_fault) and consumed by the compat signal
     frame (linux_compat_fault): Linux si_code and si_addr. */
  int fault_si_set;
  int fault_si_code;
  uint64_t fault_si_addr;
  /* C1-k4: the pid of the thread that owns this group's exit_group (group
     anchor only; 0 = none yet). */
  int exit_owner;
  /* C1-k5 (docs/cp-k5.md §2): RLIMIT_NOFILE, group anchor only.  fd
     allocation honours the soft limit (process_fd_limit); fork copies both,
     exec keeps them, a fresh process gets FD_RLIM_*_DEFAULT. */
  uint32_t rlim_nofile_cur;
  uint32_t rlim_nofile_max;
  /* C1-k5 (docs/cp-k5.md §4): CPU accounting for getrusage/wait4, kept by
     schedule() at the switch points (timer_get_us).  ru_* is this thread;
     ru_grp_* the whole group including exited threads (anchor only);
     ru_ch_* the reaped children's totals (anchor only).  nvcsw counts
     switches away from a thread that blocked, nivcsw from one that was still
     runnable (preempted or sched_yield) -- Wine's NtYieldExecution compares
     both around sched_yield(). */
  uint64_t ru_run_us, ru_nvcsw, ru_nivcsw;
  uint64_t ru_grp_us, ru_grp_nvcsw, ru_grp_nivcsw;
  uint64_t ru_ch_us, ru_ch_nvcsw, ru_ch_nivcsw;
  /* C1-k6 (docs/cp-k6.md §1): a sub-millisecond deadline.  wake_ms stays the
     one field every park site and every waker reads and clears; wake_us is
     the precise deadline behind it, honoured only while wake_ms is exactly
     its ceiling in ms (proc_deadline_us).  A site that writes wake_ms alone
     (or clears it) therefore never sees a stale wake_us. */
  uint64_t wake_us;
  /* C1-k6: a relative clock_nanosleep on the group's CPU clock parks in
     slices and re-runs; its absolute target is anchored once per call
     (keyed by the call site and the req pointer). */
  uint64_t cns_cpu_pc, cns_cpu_req, cns_cpu_target;
  /* C1-k6 (docs/cp-k6.md §5): system time.  ru_kin_us is when this thread
     last entered the kernel from user mode (0 = in user mode); ru_ksl_us
     the kernel time of the current slice not yet charged; ru_sys_us /
     ru_grp_sys_us / ru_ch_sys_us the system-time parts of ru_run_us /
     ru_grp_us / ru_ch_us.  ru_utime is the rest. */
  uint64_t ru_kin_us, ru_ksl_us, ru_sys_us, ru_grp_sys_us, ru_ch_sys_us;
  /* C1-k7 (docs/cp-k7.md §4): 1 from a syscall's entry (x86_64 sync_lower)
     until it returns to user mode, by the trap exit or by a resume after a
     park (ru_resume_user).  [THRW] tells a thread's kernel time in a syscall
     from a fault or an interrupt by it. */
  volatile int in_sys;
  /* C1-k6 round 2 (docs/cp-k6.md §12): the 64-bit key filter of a parked
     poller -- the objects (pipes, eventfds) its scan found, one bit each
     (poll_key_bit).  A keyed poll_notify_obj() wakes only pollers whose
     filter has that bit; ~0 is "wake me for anything". */
  uint64_t poll_bloom;
  /* C1-k6 round 2: nanosleep/clock_nanosleep's `rem` (relative sleeps):
     the user pointer and the deadline of the current sleep, and "a signal
     ended it" -- the remaining time is written at the resume, in the
     thread's own address space (process_signal_resume_deliver). */
  uint64_t ns_rem_uptr, ns_rem_deadline;
  int ns_rem_pending;
  /* C1-k6 round 2: who sent each pending signal (the sender's tgid), for
     signalfd's ssi_pid. */
  int16_t sig_sender[HO_SIG_MAX];
  /* Per-CPU runqueue, priority & CPU affinity fields (appended at END). */
  uint64_t cpu_affinity;
  int8_t nice;
  uint8_t sched_prio;
  int8_t rq_cpu;
  int8_t last_cpu;
  int16_t rq_prev;
  int16_t rq_next;
  uint32_t enqueued_epoch;
  uint32_t sig_gen; /* Gate C2: monotonic counter bumped on signal enqueue (EPOLLET) */
  uint64_t futex_phys; /* Gate C2/C7: physical key for shared (MAP_SHARED) futex */
  /* OOM killer policy & state (group anchor; appended at END). */
  int16_t oom_score_adj; /* [-1000, +1000]; -1000 = OOM-immune, 0 = default */
  uint8_t oom_killed;    /* 1 once selected by OOM killer for termination */
  uint8_t is_subreaper;  /* prctl(PR_SET_CHILD_SUBREAPER): adopt orphaned descendants */
  uint8_t pdeathsig;     /* prctl(PR_SET_PDEATHSIG): signal on parent exit */
  uint32_t pdeathsig_uid;/* euid when pdeathsig armed (SUID execve check) */
  uint32_t pdeathsig_gid;/* egid when pdeathsig armed (SGID execve check) */
  /* Wave 2 IA-32e (i386) compat per-thread TLS/segment & brk state. */
  uint64_t ia32_tls_desc[3];
  uint32_t ia32_tls_base[3];
  uint16_t ia32_gs;
  uint16_t ia32_fs;
  uint64_t ia32_gs_base;
  uint64_t ia32_brk_base;
};

#define SCHED_PRIO_LEVELS 8
#define SCHED_AGING_THRESHOLD 32

/**
 * Per-CPU scheduler runqueue.
 * Protected by its own IRQ-safe spinlock (LOCK_RANK_RQ = 15, LOCK_CLASS_IRQ).
 * Never hold two rq.locks at once and never acquire proc_lock while holding
 * an rq.lock.
 */
struct sched_rq {
  spinlock_t lock;
  int16_t head[SCHED_PRIO_LEVELS];
  int16_t tail[SCHED_PRIO_LEVELS];
  uint8_t non_empty_mask;
  volatile uint32_t nr_running;
  uint32_t pick_epoch;
  volatile uint32_t enq_seq;
} __attribute__((aligned(64)));

extern struct sched_rq rq[MAX_CPUS];
extern volatile uint32_t sched_total_ready;

static inline uint8_t sched_nice_to_prio(int8_t nice) {
  int v = (int)nice;
  if (v < -20) v = -20;
  if (v > 19) v = 19;
  return (uint8_t)((v + 20) / 5);
}

void sched_enqueue_ready(struct process *p);
void sched_dequeue(struct process *p);
int sched_pick_next(uint32_t cpu, int hrt_boost);
void sched_set_nice(struct process *p, int8_t nice);
int sched_set_affinity(struct process *p, uint64_t new_mask);
uint64_t sched_online_mask(void);

/* C1-k6 round 2 (docs/cp-k6.md §12): a 512-bit "maybe READY" hint, one bit
 * per slot (pid == slot).  Every transition to READY goes through
 * proc_mark_ready(), which enqueues on the target CPU's runqueue and sets the
 * hint bit; sched_ready_hint remains as a fallback for callers/tests that
 * flip state directly without calling proc_mark_ready(). */
#define PROC_HINT_WORDS ((MAX_PROCESSES + 63) / 64)
extern uint64_t sched_ready_hint[PROC_HINT_WORDS];
extern uint64_t sched_sleep_hint[PROC_HINT_WORDS];
extern uint64_t proc_live_mask[PROC_HINT_WORDS];
static inline void proc_hint_ready(int pid) {
  if (pid >= 0 && pid < MAX_PROCESSES) {
    uint64_t bit = 1ull << (pid & 63);
    int w = pid >> 6;
    __atomic_fetch_or(&sched_ready_hint[w], bit, __ATOMIC_SEQ_CST);
    if (!(__atomic_load_n(&proc_live_mask[w], __ATOMIC_RELAXED) & bit))
      __atomic_fetch_or(&proc_live_mask[w], bit, __ATOMIC_RELEASE);
  }
}
#define proc_mark_ready(p) sched_enqueue_ready(p)

/* C1-k6: set / read a park deadline in microseconds (timer_get_us base). */
static inline void proc_set_deadline_us(struct process *p, uint64_t us) {
  if (!us) {
    p->wake_ms = 0;
    p->wake_us = 0;
    return;
  }
  p->wake_us = us;
  p->wake_ms = (us + 999) / 1000;
  if (!p->wake_ms) p->wake_ms = 1;
  if (p->pid >= 0 && p->pid < MAX_PROCESSES) {
    uint64_t bit = 1ull << (p->pid & 63);
    int w = p->pid >> 6;
    if (!(__atomic_load_n(&sched_sleep_hint[w], __ATOMIC_RELAXED) & bit))
      __atomic_fetch_or(&sched_sleep_hint[w], bit, __ATOMIC_RELEASE);
  }
}
static inline uint64_t proc_deadline_us(const struct process *p) {
  uint64_t ms = p->wake_ms;
  if (!ms) return 0;
  uint64_t us = p->wake_us;
  if (us && (us + 999) / 1000 == ms) return us;
  return ms * 1000;
}

/* C1-k5: the group's soft RLIMIT_NOFILE, clamped to [FD_STDIO_FIRST+1 ..
 * MAX_OPEN_FDS]; every fd-allocating path scans [3, limit). */
static inline int process_fd_limit(const struct process *pg) {
  int lim = pg ? (int)pg->rlim_nofile_cur : MAX_OPEN_FDS;
  if (lim <= 0 || lim > MAX_OPEN_FDS) lim = MAX_OPEN_FDS;
  return lim;
}
/* C1-k5: reset a slot's rlimit/rusage state (fresh process or thread). */
static inline void process_k5_reset(struct process *p) {
  p->rlim_nofile_cur = FD_RLIM_SOFT_DEFAULT;
  p->rlim_nofile_max = FD_RLIM_HARD_DEFAULT;
  p->ru_run_us = p->ru_nvcsw = p->ru_nivcsw = 0;
  p->ru_grp_us = p->ru_grp_nvcsw = p->ru_grp_nivcsw = 0;
  p->ru_ch_us = p->ru_ch_nvcsw = p->ru_ch_nivcsw = 0;
  p->ru_kin_us = p->ru_ksl_us = p->ru_sys_us = 0;
  p->ru_grp_sys_us = p->ru_ch_sys_us = 0;
}

/* Linux-compat process flag (GB-013): route syscalls through the Linux
 * translation table (GB-014).  See linux-abi.md §2. */
#define PROC_FLAG_LINUX_ABI  0x1u
/* Wave 2 IA-32e (i386) 32-bit Linux compatibility flag & x64 GDT selectors. */
#define PROC_FLAG_LINUX_IA32 0x2u
#define X64_USER32_CS        0x12Bu
#define X64_USER_DS          0x23u
#define X64_TLS_GDT_BASE_IDX 38
#define X64_GDT_ENTRIES      48

#ifdef __x86_64__
extern uint64_t cpu_gdt[MAX_CPUS][X64_GDT_ENTRIES];
#endif

// Initialize the process subsystem and zero out the process table.
void process_init(void);

// Create a new process, allocate memory, and initialize its PCB.
// Returns the new PID or -1 on failure.
int process_create(void);
int process_create_nowait(void);

/* P2.2 (S2): create an AS_V2 process slot (no 32 MiB block, no eager
 * zeroing; the caller populates the AS through the v2 loader).  Returns
 * the pid or -1 when no slot / no address space is available. */
int process_create_v2(void);

/* P2.2 (S2): which slot currently claims `cpu` (-1 = none); the x64
 * shootdown send path scans it (design section 7.2). */
int current_pid_of_cpu(uint32_t cpu);

/* L52: poke one idle CPU with the reschedule IPI (0x81) after a wake has
 * flipped a thread READY, so it is not left waiting for the 100 Hz tick.
 * Safe to call without proc_lock; no-op when every other CPU is busy. */
void sched_wake_idle_cpu(void);
int sched_kick_idle_cpus(int n);
/* C1-thr: reschedule-IPI the CPU running `pid` in user mode, if any (Linux's
 * kick_process: a signal for a running thread is noticed now, not at its
 * next tick). */
void sched_kick_pid_cpu(int pid);

// Number of free physical blocks (advisory; see program_loader.c's
// boot-wave headroom reserve).
int phys_block_free_count(void);

// Number of free process slots (1..MAX_PROCESSES-1).  Exported for the
// loader's retry loop (program_loader.c): distinguishes a draining
// transient from a stuck full table so the famine wait stays bounded.
int process_free_slots(void);

/* GB-217: ownership query for a pid-indexed AS-pool entry.  1 = no PCB
   points at an AS with this tgid and no CPU still claims the pid, so an
   AS_V2 entry for it is an orphan left by a deferred release; 0 = live. */
int proc_as_pool_reclaimable(uint64_t tgid);
/* GB-217: one record naming the slot behind a pid-reuse AS collision. */
void proc_as_collision_note(uint64_t pid, uint64_t epoch);

// Free a previously created process.
void process_free(int pid);

// Blocking waitpid: reaps an exited child (returns its pid + status),
// returns 0 with WNOHANG when children are running, -ECHILD when none.
int process_waitpid(struct trap_frame *tf);
/* Same core with explicit args; does not rewrite tf (x64 trap handler). */
int process_wait_args(struct trap_frame *tf, int want_pid, int *status,
                      int options, uint64_t rusage_va);

/* W2-5 (selfhost, os-gap-audit.md §§4/12): kernel-side rusage blob.
 * Byte layout mirrors the sysroot's Linux-shaped `struct rusage`
 * (src/user/toolchain/sysroot-headers/sys/resource.h -- the header the
 * LLVM toolchain compiles against): two 16-byte timevals (sec, usec)
 * then fourteen 8-byte longs; 144 bytes, no padding.  The kernel fills
 * it FIELD-BY-FIELD into the caller's user buffer (never a whole-struct
 * cast, house rule) and validates the range first (OQ5). */
#define HO_RUSAGE_SIZE 144
struct ho_rusage {
  int64_t ru_utime_sec, ru_utime_usec; /* ru_utime (user CPU) */
  int64_t ru_stime_sec, ru_stime_usec; /* ru_stime (system CPU) */
  int64_t ru_maxrss;                   /* peak RSS, KiB */
  int64_t ru_ixrss, ru_idrss, ru_isrss;
  int64_t ru_minflt, ru_majflt, ru_nswap;
  int64_t ru_inblock, ru_oublock, ru_msgsnd, ru_msgrcv;
  int64_t ru_nsignals, ru_nvcsw, ru_nivcsw;
};

/* C1-k5: getrusage(2) totals (who: 0 SELF, -1 CHILDREN, 1 THREAD); CPU time
 * in ru_utime (docs/cp-k5.md §4).  O(1), no lock. */
void process_rusage(struct process *p, int who, struct ho_rusage *ru);
/* Gate C1/C2: waitid child probe/reap helper (which: 0=P_ALL, 1=P_PID, 2=P_PGID;
 * options: WNOHANG=1, WEXITED=4, WNOWAIT=0x01000000). Returns 1 if a child matched
 * and exited, 0 if matching children are still alive, -ECHILD if none exist. */
int process_waitid_try(struct process *caller, int which, int upid,
                       uint32_t pid_seq, int options, int *out_pid,
                       int *out_status, struct ho_rusage *out_ru);

/* W2-5: waitpid(2) + a rusage out-param.  Same pid/status/options
 * semantics as process_waitpid -- the rusage pointer rides tf->regs[3]
 * (canonical ARM positions; the x64 trap handler remaps onto them). */
int process_wait4(struct trap_frame *tf);
/* Phase 4 (memory): per-process brk + anonymous mmap/munmap (region
 * carving over the pre-mapped 32MB user region; see process.h layout).
 * Return a VA or a negative errno (munmap: 0 or negative errno). */
int64_t sys_brk(uint64_t addr);
int64_t sys_mmap(int64_t addr, uint64_t len, int prot, int flags);
int sys_munmap(uint64_t addr, uint64_t len);

/* P2.3 (S3, design section 4.2): the 6-arg Linux-shaped extensions.
 * v2 processes go through the AS region machinery (src/kernel/vm.c);
 * v1 processes keep the legacy anon_maps behavior (fd/offset rejected). */
int64_t sys_mmap6(uint64_t addr, uint64_t len, int64_t prot, int64_t flags,
                  int64_t fd, uint64_t offset);
int64_t sys_mprotect(uint64_t addr, uint64_t len, int64_t prot);
int64_t sys_madvise(uint64_t addr, uint64_t len, int64_t advice);
/* P2.4 (S4): memfd create + ftruncate (design section 4.3). */
int64_t sys_memfd_create(uint64_t name, int64_t flags);

/* P2.3 (design section 5.4): terminate the CURRENT (faulting) process
 * with a signal-shaped waitpid status (low byte = signo).  SIGSEGV = 11.
 * Everything else is the ordinary exit machinery; only this process dies. */
#define PROCESS_STATUS_SIGNAL 0x40000000 /* int-safe marker, group_teardown */

/* w5 (ii): the fault-kill status encoder.  A fault-killed child must NEVER
 * reap as success: the trap fault paths stamp this marker (| the signal
 * number) into regs[0] and group_teardown maps it to the waitpid SIGNAL
 * byte, which is non-zero for every signal.  Split out of
 * process_fault_exit so a unit test can verify the contract without
 * going through schedule(). */
void process_fault_set_status(struct trap_frame *tf, int signo);
void process_fault_exit(struct trap_frame *tf, int signo);

// In-place exec (SYS_EXEC): replace the current image, keep pid/fds/cwd.
// P5 (D3): extended to 3-arg execve -- `env` is the kernel-marshalled env
// blob (NUL-separated, `envc` entries; NULL/"" = empty per D3.1), applied
// together with the disposition reset and the FD_CLOEXEC sweep on success.
// P5 (D3-order): `argvblob`/`argc` arrive pre-marshalled (proc_marshal_argv)
// because the caller's argv[] lives in the OLD image; installed on success.
int process_exec_current(struct trap_frame *tf, const char *path,
                         const char *args, const char *new_name,
                         const char *env, int envc,
                         const char *argvblob, int argc);

/* --- P5 S4 (D3): execve marshalling + apply --------------------------- */

/* D3.1/D3.5: marshal a user envp array into the kernel env blob (cap bytes,
 * count_out entries, silently truncated past the cap/count like argv).
 * envp == NULL -> empty.  All reads go through process_user_ok (OQ5);
 * returns 0, or -1 when a pointer is invalid (caller -> -EFAULT). */
int process_read_envp(struct process *p, const char *const *envp, char *dst,
                      int cap, int *count_out);

/* D3.3/D3.2: the success-path apply -- store env, reset signal state
 * (caught -> DFL, ignored stay ignored, pending/delivery cleared) and run
 * the FD_CLOEXEC sweep over the group's mask. */
void process_exec_apply(struct process *grp, const char *env, int envc);

/* D3.4: POSIX exec-from-thread -- terminate every other group member
 * (P1 exit_group pattern: THREAD_DONE + bounded claim drain) so the
 * calling thread survives as the new single-threaded image. */
void process_exec_terminate_siblings(struct process *grp,
                                     struct process *caller);

// SYS_GETARGV plumbing: split a flat space-separated args string into the
// process's argv blob (spawn path), or copy a caller argv[] array into it.
// P5 (D3-order): the exec path reads the caller argv[] into a kernel blob
// BEFORE the image load (proc_marshal_argv -- the elements live in the old
// image) and installs it only on success (proc_set_argv_array).
void proc_split_argv(struct process *p, const char *args);
int proc_marshal_argv(struct process *p, char *const *argv, char *dst,
                      int cap, int *count_out);
int proc_set_argv_array(struct process *p, const char *blob, int count);
// idx == -1: return eargc; else copy the idx-th argument into buf (size
// bytes) and return its length, or -1 when out of range.
int sys_readargv(struct process *p, int idx, char *buf, int size);

// Create a kernel thread running in EL1t.
int process_create_kernel(void (*entry)(void*), void *arg);
int process_create_kernel_nowait(void (*entry)(void*), void *arg);
int process_create_kernel_named(void (*entry)(void*), void *arg,
                                const char *name);
int process_create_kernel_nowait_named(void (*entry)(void*), void *arg,
                                       const char *name);

/* --- P1 (p1-threads-design.md): threads, futex-lite, TLS register ------ */

/* Group routing (D7): shared state (fd table, cwd, heap/mmap bookkeeping,
 * argv blob, address space) lives on the group ANCHOR -- the leader PCB.
 * Maps any member to its anchor; leaders/plain processes map to themselves;
 * NULL passes through. */
struct process *process_group(struct process *p);

/* SYS_THREAD_CREATE (72): allocate a PCB-slot thread sharing `caller`'s
 * address space (no physical block, no page table, no zeroing).  entry and
 * [stack-16, stack) must be inside the caller's own region, stack
 * 16-aligned; flags must be 0.  Returns the tid (>= 1), -EINVAL or
 * -EAGAIN. */
int process_thread_create(struct process *caller, uint64_t entry, uint64_t arg,
                          uint64_t stack, uint64_t flags);

/* SYS_FUTEX (73): futex-lite WAIT (op 0) / WAKE (op 1); other ops -ENOSYS.
 * On the WAIT park, tf is the caller's trap frame; the resume value rides
 * the parked context (waitpid context[0] pattern): wake -> 0, timeout ->
 * -ETIMEDOUT.  Bounds (p1-threads-design.md section 5, kept verbatim):
 * **Process-private**: match includes `tgid`; two processes futexing the
 * same VA never interact (shared futexes arrive with P2, memfd/MAP_SHARED).
 * **No lost wakeups** for "release-store the word, then WAKE": compare+
 * enqueue and scan+deliver both sit under `proc_lock`; a WAKE scan that
 * precedes the enqueue means the WAIT compare runs after the lock chain,
 * sees the store, and returns `-EAGAIN` (never parks); WAKE-before-store,
 * timeout-vs-WAKE races and a dying thread's wake are no-wakeup outcomes,
 * not losses. **No spurious success**: only `futex_wake` (and group
 * teardown, which kills) changes FUTEX waiters; `process_wake_all()` skips
 * the state. **Timeout granularity**: 10 ms tick, overshoot < 1 tick, never
 * early (`process_check_sleeping` gains: FUTEX + expired -> `-ETIMEDOUT`,
 * clear, READY; a wake/timeout race goes to whoever holds `proc_lock`
 * first). Fixed per-PCB state, O(64) scans; no allocation, no new lock. */
int process_futex(struct process *caller, struct trap_frame *tf, uint64_t uaddr,
                  int op, int64_t val, int64_t timeout_ms);
/* GB-021: Linux clone(2) bridge (thread model, both x86_64 and ARM64). */
int process_clone(struct process *caller, struct trap_frame *tf, uint64_t flags,
                  uint64_t stack, uint64_t ptid, uint64_t ctid, uint64_t tls);

/* SYS_THREAD_EXIT (74): exit only the calling thread; retval recorded in
 * the PCB for diagnostics (the authoritative value travels via the user
 * TCB).  Last member leaving -> full group exit (section 1).  Never returns. */
void process_thread_exit(struct trap_frame *tf, uint64_t retval);

/* SYS_SET_TLS (75): validate `tls` inside the caller's region, store it in
 * the calling PCB AND the live register (a save before the next switch sees
 * it).  Returns 0 or -EINVAL. */
int process_set_tls(struct process *caller, uint64_t tls);

// Fork the current process to create a child process.
// Returns child PID to parent, 0 to child.
// tf: The trap frame containing the parent's CPU state.
int process_fork(struct trap_frame *tf);

/* C1-thr: CLONE_VM|CLONE_VFORK.  Like process_fork(), but the child borrows
 * the caller's address space instead of a copy, and the calling thread's
 * vfork_child is set before the child can run.  Returns the child pid or
 * -1.  The caller (the compat clone) parks the calling thread until
 * process_vfork_release() runs for the child. */
int process_fork_vm(struct trap_frame *tf);

/* C1-thr: end a CLONE_VFORK borrow.  Called with `child` = the group anchor
 * that is about to exec (before its AS is torn down or replaced) or exit;
 * a no-op for any process that is not a borrowing vfork child.  Gives the
 * child its own AS back (`as` = vfork_own_as) and makes the suspended
 * parent thread READY.  Takes proc_lock; the _locked form expects it held. */
void process_vfork_release(struct process *child);
void process_vfork_release_locked(struct process *child);

// Perform a round-robin context switch.
// tf: The trap frame of the interrupted process to be saved.
void schedule(struct trap_frame *tf, int is_yield);

// Save CPU context into a process PCB.
void save_context(struct process *p, struct trap_frame *tf);

// Lost-owner (class-B) reaper decision: may RUNNING slot `k`, whose every
// claimer has a stale heartbeat (>= LOSTWAKE_DEAD_OWNER_MS at `now_ms`), be
// reclaimed as a lost wake?  Requires the rest of the table to be drained
// (no READY slot, no RUNNING slot with a live claimer) so the requeue cannot
// double-run a live process.  `now_ms` is injected for deterministic unit
// tests.  Caller holds proc_lock.  Unit-tested in process_test.c.
int lostwake_stale_claim_reclaimable_at(int k, uint64_t now_ms);
/* L85: the same decision with the address-space ground truth passed in
   (`as_on_live_cpu` = some non-halted CPU still translates through the slot's
   group AS, i.e. the slot is executing NOW whatever the heartbeat says, or the
   slot is already torn down).  Both answers block the reclaim; the parameter
   exists so the unit test drives them deterministically. */
int lostwake_stale_claim_decide_at(int k, uint64_t now_ms, int as_on_live_cpu);
/* GB-057 (2026-10-26): RUNNING slot `k` whose only claimers are CPUs that
   recorded their own halt -- dead by construction, not live work. */
int slot_claimed_only_by_halted_cpus(int k);
int lostwake_stale_claim_reclaimable(int k);

// Owner-liveness grace, ms: the per-CPU heartbeat bumps on every timer IRQ
// and every idle pass, so this long without a bump means the claiming CPU is
// wedged/vanished (the wake was consumed but the body never ran) — its
// RUNNING claim becomes stale and reclaimable (when the table is otherwise
// drained).  Also used by the unit test to fabricate a stale claimer.
#define LOSTWAKE_DEAD_OWNER_MS 2000

/* GB-063: how long a spawn caller may sit parked in WAIT_SPAWN before the
   scheduler resumes it with -EAGAIN.  Deliberately above the loader's own child
   retry budget (LOAD_RETRY_CHILD_MS = 20 s in program_loader.c) so only a caller
   whose worker will never report is released. */
#define SPAWN_WAIT_BUDGET_MS 45000u

// Mark the current process as EXITED and cleanup resources.
// tf: The trap frame of the process calling exit.
void process_exit(struct trap_frame *tf);

// Start the scheduler on the current core.
// Picks the first READY process and enters user mode via eret.
void start_scheduler(void);

// Retrieve the PCB of the process currently running on the local CPU.
struct process *current_process(void);

// Get the physical base address of the memory region for a specific PID.
uint64_t process_get_phys_base(int pid);

// Initialize the entry point (ELR) and stack pointer (SP) for a process.
void process_set_entry(int pid, uint64_t elr, uint64_t sp);

// Put the current process to sleep (blocked).
void process_sleep(void);

// Wake up a specific process.
void process_wakeup(int pid);
void process_wakeup_mask(const struct pid_mask *m);

/* C1-k4: readiness notification for poll/select/epoll_wait.  Every state
 * change of a pipe, AF_UNIX socket or eventfd calls poll_notify() with no
 * spinlock held; a poller takes poll_seq_snapshot() BEFORE its readiness
 * scan and, under proc_lock, poll_park_locked() refuses the park (returns 1:
 * scan again) when any event happened since.  Dekker-ordered: either the
 * notifier sees the registration or the poller sees the event. */
void poll_notify(void);
/* C1-k6 round 2: a readiness change of ONE object (a pipe, an eventfd).
   poll_notify() is the keyless form (every poller, every epoll set). */
void poll_notify_obj(const void *obj);
static inline int poll_key_bit(const void *obj) {
  return (int)(((((uint64_t)(uintptr_t)obj >> 4) * 0x9E3779B97F4A7C15ULL) >> 58) % 63);
}
/* Bit 63 of a key filter: "an fd here notifies without a key" (AF_UNIX,
   signalfd).  Keyless notifications carry every bit, so they reach it; a
   keyed one (0..62) reaches only its own bit. */
#define POLL_KEYLESS_BIT (1ull << 63)
uint64_t poll_seq_snapshot(void);
int poll_park_locked(struct process *p, uint64_t seen);
int poll_park_bloom_locked(struct process *p, uint64_t seen, uint64_t bloom);
void poll_unpark(struct process *p);
void process_cancel_park(struct process *p);
/* C1-k4: may a blocking syscall commit its park?  Not when a kill
 * (process_kill_group_sig / exit_group / exec) already made the task EXITED
 * or THREAD_DONE while it was inside the syscall on its CPU: parking would
 * resurrect it (C1-thr2 fixed futex/nanosleep/sigsuspend; this covers pipe,
 * AF_UNIX, poll/select/epoll, eventfd, timerfd, pause, flock).  The park site
 * then returns its "parked" code without parking; the trap exit's
 * schedule() drops the dead task.  Caller holds proc_lock. */
static inline int process_park_ok_locked(const struct process *p) {
  return p->state != PROC_STATE_EXITED && p->state != PROC_STATE_THREAD_DONE &&
         p->state != PROC_STATE_FREE;
}
/* C1-k4: execve from a secondary thread moves the caller onto the leader's
 * pid (Linux de_thread); returns the PCB that is now current. */
struct process *process_exec_become_leader(struct process *grp,
                                           struct process *cur);

// Wake up all kernel threads that are in the BLOCKED state.
void process_wake_all(void);

/* SEC-OBS-B (security-plan.md observation B): deferred variant of the
 * lost-wakeup catch-all for callers that hold finer locks — specifically
 * the virtio-blk completion path, which runs under fat_lock (and through
 * it f->lock) when FAT metadata I/O completes.  process_wake_all() takes
 * proc_lock; acquiring it there would invert the documented order
 * (proc -> ... -> fat) and close a deadlock cycle against any proc_lock
 * holder that does disk I/O.  The deferred call just marks the wake
 * pending; the timer tick drains it at IRQ dispatch entry, where rank
 * rules do not apply (see lock.h).  One-tick latency is acceptable for a
 * recovery path whose normal counterpart (explicit wakes) stays immediate. */
void process_wake_all_deferred(void);
void process_wake_all_drain(void); /* tick only */

// Get the PCB for a specific PID.
struct process *process_get_pcb(int pid);
/* M6/L32: the allocation generation of a pid slot (0 = never allocated).
 * A signal instrument compares it against the sender's view to prove or
 * disprove PCB reuse between the sender's list entry and the signal. */
uint32_t process_slot_seq(int pid);

extern spinlock_t proc_lock;
extern int cpu_current_pids[];

/* Scheduler-state access for lock wait queues (src/kernel/lockscale.c).
 * Caller MUST hold proc_lock.  These are plain table reads/writes on purpose:
 * a lock's wait queue is exactly the place where a nested acquisition would
 * create the proc_lock <-> filesystem inversion this kernel forbids. */
int process_state_locked(int pid);
int process_try_wake_locked(int pid); /* 1 = was BLOCKED, now READY */
void set_current_process_pid(uint32_t cpu, int pid);
/* cp/ext2w: 1 when any slot other than `self` is live or being created
 * (not FREE/EXITED/THREAD_DONE).  The ext2 flusher's exit test. */
int process_others_alive(int self);

struct sys_procinfo {
  int pid;
  int parent_pid;
  int state;
  char name[32];
};

int process_get_used_blocks(void);
int process_get_total_blocks(void);
int process_get_info_list(struct sys_procinfo* list, int max_procs);
int process_get_live_count(void);
int process_get_num_cpus(void);
uint64_t process_get_total_idle_ms(void);
int process_pid_alive(int pid);

/* SMP last-full-1-second telemetry accounting + SYS_SYSSTAT (113). */
void sched_acct_tick(void);
int process_get_sysstat(struct sys_stat *out);
int process_sysstat_to_user(struct process *caller, uint64_t user_dst,
                            uint64_t size);
void process_get_mem_summary(uint64_t *total_bytes_out,
                             uint64_t *used_bytes_out,
                             uint64_t *free_bytes_out,
                             uint64_t *cached_bytes_out,
                             uint64_t *blk_cache_bytes_out);
void process_set_kernel_name(int pid, const char *name);
void process_set_protected_init(int pid);
int process_get_protected_init(void);

/* OOM killer policy, scoring, victim selection & synchronous AS reap. */
#define OOM_SCORE_ADJ_MIN (-1000)
#define OOM_SCORE_ADJ_MAX 1000
int process_set_oom_score_adj(int pid, int adj);
int process_get_oom_score_adj(int pid);
int process_get_oom_score(int pid);
int process_oom_select_victim(int *out_pid, char *out_name, int name_cap,
                              int64_t *out_score, int *out_adj,
                              uint64_t *out_rss_kb, uint64_t *out_swap_kb);
void process_oom_wait_and_reap(int victim_pid, uint32_t max_wait_ms);
int process_reap_parked_now(void);
int process_as_swap_eligible(int tgid, int pass);
#ifdef KERNEL_MODE_UNIT_TEST
void sched_acct_test_reset(uint64_t start_us);
void sched_acct_test_switch_in(uint32_t cpu, int pid, int tgid, uint64_t now_us);
void sched_acct_test_switch_out(uint32_t cpu, uint64_t now_us);
void sched_acct_test_rollover(uint64_t now_us);
#endif

/* F1.5 (FPU, ARM64): per-process FPSIMD context (src/kernel/arch/arm/fpu.s).
 * fpu_save captures q0-q31 + FPCR + FPSR into a 528-byte area;
 * fpu_restore loads it back.  Called by save_context/restore_context
 * (process.c) with &process->fpu_state.  x86_64 builds use their own SSE
 * state (owned by the x64 lane), so the symbols exist on ARM only. */
#ifndef __x86_64__
void fpu_save(uint64_t *area);
void fpu_restore(const uint64_t *area);
#endif

/* P5 S3 (D8.7): destination-pointer FP/FPSIMD variants — the same image
 * formats as fpu_state (ARM 528 bytes: q0-q31 + FPCR + FPSR; x64 512 bytes:
 * the FXSAVE64 image), saved/restored to/from the signal frame on the user
 * stack.  The area must be 16-byte aligned on both arches.
 *
 * M6/L63: shared code must NOT pass a user address to these.  FXSAVE/FXRSTOR
 * #GP on a misaligned operand and, worse, a fault on the instruction while it
 * targets user memory is not recoverable under KVM (the whole vCPU stops:
 * "KVM internal error, suberror 1").  Use the staged, -EFAULT-returning
 * helpers below for anything user-resident; these two stay for kernel
 * addresses only (the PCB image, the signal frame's kernel-side staging
 * buffer). */
void arch_fpu_save_to(void *dst);
void arch_fpu_restore_from(const void *src);

/* Size of the signal-frame FP image (FXSAVE64 image / FPSIMD image). */
#ifdef __x86_64__
#define FPU_SIG_IMAGE_BYTES 512
#else
#define FPU_SIG_IMAGE_BYTES 528
#endif

#ifdef __x86_64__
/* cp P1 (AD-4): XSAVE support, src/kernel/arch/x64/fpu.c.
 *
 * FPU_PCB_IMAGE_BYTES is the capacity of struct process.fpu_state; XSAVE is
 * only switched on when CPUID.(EAX=0xD,ECX=0).EBX (the standard-format size
 * for the XCR0 this kernel programs) fits it.  XCR0 is x87|SSE|AVX at most,
 * whatever else the CPU offers (no AVX-512/AMX/PKRU state is ever enabled),
 * so the real size is 832 and the capacity is never the limit in practice. */
#define FPU_PCB_IMAGE_BYTES 1024

int arch_fpu_xsave_enabled(void);   /* 1 = CR4.OSXSAVE set, XSAVE in use  */
uint64_t arch_fpu_xcr0(void);        /* the XCR0 programmed (0 when off)   */
uint32_t arch_fpu_xsave_size(void);  /* XSAVE area bytes (512 when off)    */
uint32_t arch_fpu_mxcsr_mask(void);  /* FXSAVE MXCSR_MASK (0xFFBF default) */
/* XSAVE/XRSTOR (RFBM = XCR0) against a 64-byte-aligned KERNEL buffer of at
 * least arch_fpu_xsave_size() bytes.  Only valid when XSAVE is enabled. */
void arch_fpu_xsave_to(void *dst64);
void arch_fpu_xrstor_from(const void *src64);
/* CPUID.1:EDX, what Linux reports as AT_HWCAP on x86_64. */
uint64_t arch_linux_hwcap(void);

/* cp P1 / F2: the Linux-shaped signal-frame FP image for a COMPAT thread.
 * With XSAVE: an XSAVE standard-format image whose _fpstate sw_reserved bytes
 * carry FP_XSTATE_MAGIC1/extended_size/xfeatures/xstate_size and with
 * FP_XSTATE_MAGIC2 at +xstate_size (docs: src/include/linux_sigframe.h).
 * Without: the 512-byte FXSAVE image, no magic.  arch_fpu_sig_image_bytes()
 * is the number of bytes the image occupies at the fpstate pointer.  Both
 * calls stage through a kernel buffer (never XSAVE/XRSTOR a user VA, M6/L63)
 * and return 0 or -EFAULT.  The restore validates the magic words exactly as
 * Linux's check_xstate_in_sigframe does and falls back to the legacy 512-byte
 * image (AVX state re-initialised) when they do not validate.
 * *xstate_used (optional) reports 1 when the restore took the XSAVE path. */
uint32_t arch_fpu_sig_image_bytes(void);
int arch_fpu_save_user_sig(struct process *p, uint64_t user_dst);
int arch_fpu_restore_user_sig(struct process *p, uint64_t user_src,
                              int *xstate_used);

/* cp P1: user GS base (arch_prctl ARCH_SET_GS / ARCH_GET_GS).  set validates
 * (canonical user half, never the kernel's per-CPU block) and updates both
 * the PCB and the live IA32_KERNEL_GS_BASE; returns 0 or -EPERM. */
int process_set_user_gs(struct process *caller, uint64_t base);
#endif

/* M6/L63: save/restore a signal frame's FP image WITHOUT ever executing an
 * FXSAVE/FXRSTOR against a user address.  The image is staged through a
 * 16-byte-aligned kernel buffer and moved with vm_kwrite/vm_user_read
 * (vm_touch + direct-map copy), so a misaligned, unbacked or unmapped user
 * destination is a plain -EFAULT the caller can turn into the signal's
 * default action — never a kernel #GP, and never a VM stop.  Returns 0 or
 * -EFAULT. */
int arch_fpu_save_user(struct process *p, void *user_dst);
int arch_fpu_restore_user(struct process *p, const void *user_src);

/* The alignment/range rule those two enforce, exposed for the unit suite:
 * 0 when `va` may hold a signal-frame FP image, -EFAULT otherwise. */
int arch_fpu_user_image_ok(uint64_t va);

/* --- P5 (docs/browser/p5-exec-signals-design.md): signals/kill/env ----
 * Rows: 16 kill (semantics completed, D9), 83 sigaction (D7), 84 sigreturn
 * (D8.6), 85 getenv (D2), 86 spawn_ex (D4).  40/39 are extended in place.
 * All user-pointer traffic routes through P2's frozen helpers (OQ5). */

/* Kernel mirror of the sysroot's struct sigaction (P5 OQ4 layout: handler
 * union at 0, sigset_t sa_mask at 8, sa_flags at 24, sa_restorer at 32;
 * size 40).  The trap layer marshals it field-wise; process.c never reads
 * the user struct directly. */
#if defined(__APPLE__)
/* Darwin's <sys/signal.h> defines these as member accessors; without this the
 * struct below parses as "uint64_t __sigaction_u.__sa_handler;" and a host TU
 * stops with "expected ';' at end of declaration list". */
# undef sa_handler
# undef sa_sigaction
#endif
struct ho_sigaction {
  uint64_t sa_handler; /* union { sa_handler; sa_sigaction; } */
  uint64_t sa_mask[2];
  int sa_flags;
  uint64_t sa_restorer;
};

/* OQ5 shared user-range check: v2 processes go through vm_touch (demand +
 * prot), v1 through the legacy 32 MiB range.  `write` nonzero checks write
 * access.  Returns 0 or -1. */
int process_user_ok(struct process *p, uint64_t va, uint64_t len, int write);

/* Row 16 completion (D9): process-directed signal.  pid > 0 names any
 * group member (leader or thread; the signal targets that member's
 * group), pid == 0 the caller's group, pid < 0 the group leader -pid.
 * SIG_IGN = no-op; a real handler sets the pending bit; SIG_DFL (and
 * uncatchable SIGKILL) kills the target group immediately with the signal
 * byte in the waitpid status.  Returns 0 or -errno (-ESRCH, -EINVAL). */
int process_signal(int pid, int sig);
/* M6/L46: `directed` != 0 for tgkill/tkill (the caller named a tid), 0 for
 * kill(2).  A directed signal is queued on that task alone. */
int process_signal_directed(int pid, int sig, int directed);

/* Row 83 (D7): validate + store dispositions on the caller's group anchor.
 * act/oldact are kernel mirrors marshalled by the trap layer (NULL =
 * query/absent).  -EINVAL for bad signum, SIGKILL/SIGSTOP, or a real
 * handler without a valid in-region sa_restorer. */
int process_sigaction(int signum, const struct ho_sigaction *act,
                      struct ho_sigaction *oldact);

/* Row 84 (D8.6): restore the interrupted context from the active signal
 * frame, clear sig_in_handler, and re-check pending delivery (the
 * re-check rides the caller's trap exit; see the engine section in
 * process.c).  A stale/no-frame call writes -EINVAL to the syscall
 * return slot and the process continues (defensive). */
int process_sigreturn(struct trap_frame *tf);

/* P5 S3 (D8) delivery engine.  process_signal_deliver() returns 1 when a
 * handler frame was planted into tf (the trap enters the handler instead
 * of returning to the interrupted PC).  process_signal_trap_exit() is the
 * arch dispatchers' return-to-user hook; process_signal_resume_deliver()
 * is the scheduler's resume-boundary hook (D8.4a/b). */
int process_signal_deliver(struct process *grp, struct trap_frame *tf);
void process_signal_trap_exit(struct trap_frame *tf);
void process_signal_resume_deliver(struct process *p, struct trap_frame *tf);

/* Row 85 (D2): read the process's environment blob.  idx == -1 returns
 * the entry count; idx >= 0 copies the idx-th "NAME=VALUE" entry into buf
 * (size bytes) and returns its length, or -EINVAL out of range.  The trap
 * layer validates buf; this helper does no user-memory checks (kernel unit
 * tests call it with kernel buffers). */
int sys_readenv(struct process *p, int idx, char *buf, int size);

/* --- P5 S5 (D4, row 86): SYS_SPAWN_EX --------------------------------- *
 * spawn_ex(path, argv, envp, fdmap, n).  The trap layer marshals the
 * caller's pointers into the caller's pool slot (kernel memory) while
 * still in the caller's context, parks the caller in WAIT_SPAWN and runs
 * the existing spawn2 worker machinery; the worker calls
 * load_and_run_spawn_ex() which returns the child pid or -errno
 * (-ENOENT, -ENOEXEC, -EFAULT, -EBADF, -EAGAIN, -ENOMEM). */
#define HO_SPAWN_EX_MAX_MAP 8
struct ho_spawn_ex {
  char filename[SYSSTAT_PATH_MAX];
  int caller_pid;
  char argvblob[HO_EXEC_ARGV_LEN]; /* proc_marshal_argv layout */
  int argc;
  char env[HO_ENV_LEN]; /* process_read_envp layout */
  int envc;
  int fdmap_src[HO_SPAWN_EX_MAX_MAP]; /* {src, dst} pairs as {src[k], dst[k]} */
  int fdmap_dst[HO_SPAWN_EX_MAX_MAP];
  int fdmap_n;
};
/* One slot per caller pid (frame-backed via process_tables_alloc on both arches). */
extern struct ho_spawn_ex *spawn_ex_pool;
void *process_spawn_args_region(uint64_t bytes);
int load_and_run_spawn_ex(const struct ho_spawn_ex *ex);

/* D10: the SIGPIPE helper for a write to a closed peer.  Applies the
 * writer group's SIGPIPE disposition: SIG_IGN -> 0 (writer survives, the
 * caller returns -EPIPE); handler -> pending set + 0; default -> the group
 * is killed NOW with WTERMSIG = SIGPIPE and 1 is returned (the caller must
 * not return to user space). */
int signal_epipe(struct process *grp);

/* The immediate group-kill body (kill's default action / SIGKILL): anchor
 * EXITED with the signal byte, memory released, sibling threads ended, fds
 * closed, unified reap delivery run (D5.3/D9.4).  Never blocks on claims. */
void process_kill_group_sig(struct process *grp, int sig);

#endif // PROCESS_H
