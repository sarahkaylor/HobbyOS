#include "program_loader.h"
#include "kline.h"
#include "fs.h"
#include "net.h"
#include "setjmp.h"
#include "process.h"
#include "vdisplay.h"
#include "arch/cpu.h"
#include "errno.h"
#include "timer.h"
#include "frame.h"
#include "vm.h"
#include "linux_sigframe.h"
#include "kmem.h"
#include "vfs.h" /* cp/exec: VFS_PATH_MAX */


extern struct process *process_get_pcb(int pid);
extern void uart_puts(const char* s);
extern void print_int(int val);
extern void uart_print_hex(uint64_t val);

jmp_buf user_exit_context;

/* M6 launch plumbing: /proc/self/exe must name the executable the loader was
 * asked to run, not the interpreter it enters (glibc ld.so is the entry point
 * for a compat image) and not the 32-byte display name in p->name (which is
 * truncated and may be a bare 8.3 name).  Relative names resolve against the
 * spawning/staying cwd, because Linux reports an absolute path here.  Called
 * after cwd is established on spawn, and with the already-resolved absolute
 * path on exec. */
_Static_assert(PROC_PATH_MAX == VFS_PATH_MAX,
               "struct process cwd/exe_path must hold a whole VFS path");

void set_exe_path(struct process *p, const char *path) {
  if (!p || !path || !path[0]) return;
  const int cap = (int)sizeof p->exe_path;
  char raw[PROC_PATH_MAX];
  int n = 0;
  if (path[0] != '/') {
    const char *cwd = p->cwd[0] ? p->cwd : "/";
    for (int i = 0; cwd[i] && n < cap - 2; i++) raw[n++] = cwd[i];
    if (n == 0 || raw[n - 1] != '/') raw[n++] = '/';
  }
  for (int i = 0; path[i] && n < cap - 1; i++) raw[n++] = path[i];
  raw[n] = '\0';

  /* Canonicalize: collapse "//", drop ".", resolve "..", always start with '/'. */
  char *out = p->exe_path;
  int oi = 0;
  out[oi++] = '/';
  int i = 0;
  while (raw[i]) {
    while (raw[i] == '/') i++;
    if (!raw[i]) break;
    int start = i;
    while (raw[i] && raw[i] != '/') i++;
    int len = i - start;
    if (len == 1 && raw[start] == '.')
      continue;
    if (len == 2 && raw[start] == '.' && raw[start + 1] == '.') {
      if (oi > 1) {
        while (oi > 1 && out[oi - 1] != '/') oi--;
        if (oi > 1) oi--;
      }
      continue;
    }
    if (oi > 1 && oi < cap - 1) out[oi++] = '/';
    for (int k = 0; k < len && oi < cap - 1; k++)
      out[oi++] = raw[start + k];
  }
  if (oi > 1 && out[oi - 1] == '/') oi--;
  out[oi] = '\0';
}

/* Cap on the program image the loader copies into user memory.  A process
 * region is 32MB with its first USER_INITIAL_CLEAR_SIZE (1MB) bytes zeroed
 * at creation, so sizing the cap to match keeps "zeroed" and "loadable" the
 * same 1MB.  This used to be 64KB and the loader silently truncated the
 * image: the tail of .text/.rodata never arrived and the process died with
 * a mystery data abort.  Oversized programs are now refused with an
 * explicit error instead. */
#define MAX_PROGRAM_SIZE  USER_INITIAL_CLEAR_SIZE

/* Blocks the boot-wave loader keeps free so child processes can spawn
 * while the wave is loaded.  Every test that spawns a tool (SHTEST's
 * shells, SEDTEST's per-case runs, TACTEST's tool runs, ...) needs a
 * block of its own; without headroom the fully-loaded wave pins the pool
 * and those tests wait forever.  Six covers the deepest concurrent
 * child demand seen in the suite. */
#define WAVE_LOAD_RESERVE  6

/* Famine-pacing budgets for the load retry loop (P8.2 soak class).  A
 * child spawn (caller_pid >= 0) that cannot get a process slot or AS
 * waits out the transient — the wave-start table is legitimately full
 * for ~tens of seconds while ~60 programs load and drain, and the
 * queue-idle spawns MUST succeed there (a 2 s fail-fast budget caused
 * a retry churn that starved fork-dependent wave suites: measured 8/8
 * prior waves green -> 9 FAIL tokens when it was introduced).  The
 * budget can be generous because the console-storm amplifier is gone
 * (the slot-full forensic is rate-limited): the drain completes at
 * normal speed, so a patient wait succeeds in seconds; a genuinely
 * starved spawn still gives up after LOAD_RETRY_CHILD_MS instead of
 * hammering for 30 minutes (the pre-fix 18 000 x 100 ms loop).  Boot
 * loads (caller_pid < 0) keep a longer budget: the boot loader has no
 * user-side retry to fall back on. */
#define LOAD_RETRY_CHILD_MS  20000u
#define LOAD_RETRY_BOOT_MS   30000u

/* If no process slot frees within this window, the table is STUCK (the
 * famine signature: zero exits for minutes), not draining — the loader
 * bails early instead of riding out a wait that can never succeed.  A
 * healthy wave-start transient frees slots continuously (hundreds of
 * exits over the first minute), so this only fires on a true jam. */
#define LOAD_RETRY_STALL_MS  2000u

/* Is the opened program too big for MAX_PROGRAM_SIZE?  (Call after
 * fat16_open, before reading.) */
static int program_too_large(const struct file *f) {
  return f->fat16.entry.file_size > (uint32_t)MAX_PROGRAM_SIZE;
}

/**
 * Loads a program from the FAT16 filesystem directly into user memory and executes it.
 * This function bypasses the scheduler and is used for early boot testing.
 *
 * Returns:
 *   0 on successful completion (via longjmp), or -1 on failure.
 */
int load_and_run_program(const char* filename) {
  uart_puts("Loading program: ");
  uart_puts(filename);
  uart_puts("\n");

  int bytes_read = 0;
  uint8_t *vfs_img = 0;
  uint32_t vfs_len = 0, vfs_pages = 0;
  int vfs_rc = fs_read_image(filename, &vfs_img, &vfs_len, &vfs_pages);
  if (vfs_rc < 0) {
    uart_puts("Failed to locate ");
    uart_puts(filename);
    uart_puts(" on disk image!\n");
    return -1;
  }
  if (vfs_rc == 1) {
    if (vfs_len == 0 || vfs_len > (uint32_t)MAX_PROGRAM_SIZE) {
      for (uint32_t i = 0; i < vfs_pages; i++)
        frame_free(virt_to_phys(vfs_img) + (uint64_t)i * FRAME_SIZE);
      uart_puts("Program too large: ");
      uart_puts(filename);
      uart_puts("\n");
      return -1;
    }
    volatile uint8_t *dst = (volatile uint8_t *)USER_VIRT_BASE;
    for (uint32_t i = 0; i < vfs_len; i++) dst[i] = vfs_img[i];
    for (uint32_t i = 0; i < vfs_pages; i++)
      frame_free(virt_to_phys(vfs_img) + (uint64_t)i * FRAME_SIZE);
    bytes_read = (int)vfs_len;
  } else {
    struct file f;
    if (fat16_open(filename, &f) != 0) {
      uart_puts("Failed to locate ");
      uart_puts(filename);
      uart_puts(" on disk image!\n");
      return -1;
    }

    if (program_too_large(&f)) {
      uart_puts("Program too large (");
      print_int((int)f.fat16.entry.file_size);
      uart_puts(" bytes > ");
      print_int((int)MAX_PROGRAM_SIZE);
      uart_puts("): ");
      uart_puts(filename);
      uart_puts("\n");
      fat16_close(&f);
      return -1;
    }

    bytes_read = fat16_read(&f, (void*)USER_VIRT_BASE, MAX_PROGRAM_SIZE);
    fat16_close(&f);
    if (bytes_read <= 0) {
      uart_puts("Failed to read ");
      uart_puts(filename);
      uart_puts(" from disk!\n");
      return -1;
    }
  }

  // Clean D-cache and invalidate I-cache so the loaded program executes correctly
  __builtin___clear_cache((char*)USER_VIRT_BASE, (char*)USER_VIRT_BASE + bytes_read);

  if (setjmp(user_exit_context) != 0) {
    interrupts_enable();
    return 0;
  }

  arch_enter_user_mode((uint64_t)USER_VIRT_BASE, (uint64_t)(USER_VIRT_BASE + USER_REGION_SIZE));

  return -1;
}

/* M2 stdio (docs/rimworld-plan.md §M2): give a freshly created child a real
 * file object behind every unassigned stdio fd.  A bare fd NUMBER is not an
 * fd: Mono's System.Console ctor wraps fd 0/1/2 in FileStream(IntPtr), whose
 * ctor fstat()s the handle, and an unassigned slot answers EBADF -- surfacing
 * as `ArgumentException: handle / Parameter name: Invalid` from
 * System.Console..cctor before the first managed statement (measured on mono
 * 6.12: OpenStandardOutput, fd 1).  /dev/console reads EOF (like `< /dev/null`)
 * and writes through console_write_user(), so batch programs behave the same
 * as before while the descriptor is now a real char device.
 *
 * MUST run with no `parent` in scope: boot-wave loads pass caller_pid = -1 and
 * therefore have no parent at all -- the fd 1/2 assignment used to live inside
 * `if (parent && child)` and the wave never got it. */
static void child_ensure_console_stdio(struct process *child, int compat) {
  if (!child) return;
  /* Linux-ABI processes only.  A native program keeps the historical
   * behaviour (fd 1/2 unassigned -> file_write's immediate console fallback)
   * because its libc mixes SYS_WRITE_CONSOLE with write(1): routing fd 1
   * through the /dev/console file object made those two paths reorder, and
   * the desktop's menu printed `0[MENU] =CONSOLE.BIN` — digits before their
   * own prefix — which broke the M4 gate's menu parse (measured on the
   * wave-3 merge).  Compat programs (Mono's Console, Unity's Player.log) are
   * the ones that fstat/dup their stdio and need real files. */
  if (!compat) return;
  for (int fd = 0; fd <= 2; fd++) {
    if (child->open_fds[fd] != -1) continue;
    int nf = file_open(child, "/dev/console", 2 /* O_RDWR */);
    if (nf < 0) return; /* out of fds: fd 1/2 still fall back to the console */
    /* file_open only allocates slots >= FD_STDIO_FIRST, so nf is never 0..2.
       Move the reference (do NOT bump num_open_fds again: file_open already
       counted it once for this slot). */
    child->open_fds[fd] = child->open_fds[nf];
    child->open_fds[nf] = -1;
  }
}

/**
 * Loads a program from the FAT16 filesystem into a new process's memory and
 * registers it with the scheduler.  Every unassigned stdio fd gets the
 * /dev/console node (see child_ensure_console_stdio), including boot-wave
 * loads, which have no parent.
 *
 * Returns:
 *   The PID of the new process, or -1 on failure.
 */
int load_and_run_program_in_scheduler_args(const char* filename, int stdin_fd, int stdout_fd, int stderr_fd, int caller_pid, const char *args) {
  /* P2.5 (S5 flip, design section 8/D4): the loader default is v2 -- every
     wave/spawn user program loads as an AS_V2 process at USER_IMG_BASE
     (kernel tasks never pass through here).  Rollback lever: this call is
     the AS_V2 selection line; returning to the 32 MiB v1 body below
     restores the pre-flip behavior. */
  if (1)
    return load_and_run_program_v2(filename, stdin_fd, stdout_fd, stderr_fd,
                                   caller_pid, args);
  if (!filename) return -1;
  uart_puts("Loading program for scheduler: ");
  uart_puts(filename);
  uart_puts("\n");

  /* Boot-wave loads (caller_pid < 0) must leave headroom: with ~40 wave
     programs and 40 physical blocks the wave itself can pin the whole
     pool, and every test that spawns a child (SHTEST's shells, SEDTEST's
     per-case spawns, TACTEST's 17 tool runs) then waits forever for a
     block.  Wave loads therefore only take a block while more than
     WAVE_LOAD_RESERVE blocks stay free; child spawns (called from the
     spawn worker with a real caller_pid) take any block.  The physical
     pool can also be momentarily exhausted by heavy tests; in both cases
     wait and retry instead of silently dropping the program.  This CPU is
     pre-scheduler and cannot sleep, so the wait is a bounded read of the
     free-running counter (~100 ms per attempt) also capped by an
     iteration count so it terminates even if the counter is
     uncalibrated. */
  /* Famine pacing (P8.2 soak): the old loop retried every 100 ms up to
     18 000 times (~30 min), and each failed attempt printed a flood
     line.  Under a full 63-slot table (the wave + TORTURE at once) that
     console storm saturated the UART and stalled the very exits that
     free slots — a self-sustaining wedge (observed: 138k flood lines
     at 1 soak round vs 800+ clean).  A transient drains in a tick or
     two: try immediately, park ~10 ms, and give up after a SHORT window
     so the caller's own bounded retry (the wave tests all respawn on -1)
     handles the rest.  Boot loads (caller_pid < 0) keep a longer budget:
     the boot loader has no user-side retry to fall back on and must ride
     out the frame-headroom wait. */
  extern int phys_block_free_count(void);
  int pid = -1;
  uint64_t t_start = timer_get_ms();
  uint32_t budget_ms = (caller_pid < 0) ? LOAD_RETRY_BOOT_MS
                                        : LOAD_RETRY_CHILD_MS;
  uint64_t last_progress = t_start;
  int free_before = -1;
  for (;;) {
    if (caller_pid < 0 && phys_block_free_count() <= WAVE_LOAD_RESERVE) {
      /* keep headroom for child spawns: wait, do not burn a reserve */
      /* blk-cache reclaim (docs/blk-cache.md section 6.4): cached units
         squat in the partially-used blocks the allocator otherwise counts
         as taken; evict until the headroom holds before re-waiting. */
      (void)frame_reclaim_to_blocks(WAVE_LOAD_RESERVE + 1);
    } else {
      pid = process_create();
      if (pid >= 0)
        break;
    }
    /* Bail on a STUCK table — child spawns ONLY.  A child (caller_pid
       >= 0) gives up after the stall window; the caller retries.  A
       BOOT load (caller_pid < 0) must NEVER bail early: it has no
       caller to retry, and silently skipping the load drops a wave
       program (observed: TORTURE's final-wave boot load bailed under a
       momentary full table and MODE=soak ran as a plain wave — a clean
       System halt with zero [SOAK] rounds).  Boot loads ride the full
       budget; the console-storm amplifier is gone, so the drain always
       completes within it. */
    uint64_t now = timer_get_ms();
    if (now - t_start >= budget_ms)
      break;
    int free_now = process_free_slots();
    if (free_now != free_before) {
      free_before = free_now;
      last_progress = now;
    } else if (caller_pid >= 0 &&
               now - last_progress >= LOAD_RETRY_STALL_MS) {
      break;
    }
    for (volatile int spin = 0; spin < 400000; spin++) { /* ~10 ms park */
      if (timer_get_ms() - t_start >= budget_ms)
        break;
    }
  }
  if (pid < 0) {
    uart_puts("Loader starved (slot pressure): ");
    uart_puts(filename);
    uart_puts(" never got a physical block.\n");
    uart_puts("Failed to create process for ");
    uart_puts(filename);
    uart_puts("!\n");
    return -1;
  }

  struct process *child = process_get_pcb(pid);
  if (child) {
    for (int i = 0; i < 31 && filename[i] != '\0'; i++) {
      child->name[i] = filename[i];
      child->name[i + 1] = '\0';
    }
    struct process *parent = process_get_pcb(caller_pid);
    /* P1 (D7): children are parented to the group ANCHOR, so a spawn from a
       thread stays reapable through the group's waitpid(). */
    if (parent)
      parent = process_group(parent);
    if (parent) {
      /* Record the parent so waitpid() can reap this child and so the
         zombie reclaimers never free it while the parent is alive. */
      child->parent_pid = parent->pid;
      for (int i = 0; i < 128; i++) {
        child->cwd[i] = parent->cwd[i];
      }
      vdisp_inherit(child, parent); /* icewm.md §9 */
      /* P6.3: a spawned child inherits the group's environment blob (set
         by execve(envp); execv() forwards `environ`, so an exec'd parent
         hands its environment down).  The spawn contract carries no envp
         -- execve() stays the explicit form. */
      for (int i = 0; i < HO_ENV_LEN; i++) {
        child->env[i] = parent->env[i];
      }
      child->envc = parent->envc;
    } else {
      child->cwd[0] = '/';
      child->cwd[1] = '\0';
    }
    set_exe_path(child, filename);
    /* Store the command line BEFORE process_set_entry() makes the child
       runnable: on multicore the child can start on another CPU the moment
       it is scheduled, and crt0 reads its args through its very first
       syscall, so a post-hoc copy from the spawn worker is too late. */
    int ai = 0;
    if (args) {
      while (args[ai] && ai < 255) {
        child->args[ai] = args[ai];
        ai++;
      }
    }
    child->args[ai] = '\0';
    /* Positional-parameter blob: argv[0] is the binary name (matching
       crt0's get_progname fallback), then the flat args, space-split. */
    {
      char flat[320];
      int fi = 0;
      for (int i = 0; child->name[i] && fi < 63; i++)
        flat[fi++] = child->name[i];
      if (fi)
        flat[fi++] = ' ';
      for (int i = 0; child->args[i] && fi < 315; i++)
        flat[fi++] = child->args[i];
      flat[fi] = '\0';
      proc_split_argv(child, flat);
    }
  }

  struct file f;
  uart_puts("Calling fat16_open...\n");
  if (fat16_open(filename, &f) != 0) {
    uart_puts("Failed to open file: ");
    uart_puts(filename);
    uart_puts("\n");
    process_free(pid);
    return -1;
  }

  if (program_too_large(&f)) {
    uart_puts("Program too large (");
    print_int((int)f.fat16.entry.file_size);
    uart_puts(" bytes > ");
    print_int((int)MAX_PROGRAM_SIZE);
    uart_puts("): ");
    uart_puts(filename);
    uart_puts("\n");
    fat16_close(&f);
    process_free(pid);
    return -1;
  }

  uint64_t phys_base = process_get_phys_base(pid);

  int bytes_read = fat16_read_direct(&f, phys_base, MAX_PROGRAM_SIZE);
  if (bytes_read <= 0) {
    uart_puts("Failed to read ");
    uart_puts(filename);
    uart_puts(" from disk!\n");
    fat16_close(&f);
    process_free(pid);
    return -1;
  }

  uart_puts("Read ");
  print_int(bytes_read);
  uart_puts(" bytes for PID=");
  print_int(pid);
  uart_puts("\n");

  // Clean D-cache and invalidate I-cache so the loaded program executes correctly
  __builtin___clear_cache((char*)phys_to_virt(phys_base), (char*)phys_to_virt(phys_base) + bytes_read);
  uart_puts("Cache cleared.\n");

  fat16_close(&f);
  uart_puts("fat16_close finished.\n");

  struct process *parent = process_get_pcb(caller_pid);
  if (parent)
    parent = process_group(parent); /* P1 (D7): fd table + cwd are group state */
  // child is already defined above
  if (parent && child) {
    if (stdin_fd >= 0 && stdin_fd < MAX_OPEN_FDS && parent->open_fds[stdin_fd] != -1) {
      child->open_fds[0] = parent->open_fds[stdin_fd];
      fs_reopen(child->open_fds[0]);
      child->num_open_fds++;
    }
    if (stdout_fd >= 0 && stdout_fd < MAX_OPEN_FDS && parent->open_fds[stdout_fd] != -1) {
      child->open_fds[1] = parent->open_fds[stdout_fd];
      fs_reopen(child->open_fds[1]);
      child->num_open_fds++;
    }
    if (stderr_fd >= 0 && stderr_fd < MAX_OPEN_FDS && parent->open_fds[stderr_fd] != -1) {
      child->open_fds[2] = parent->open_fds[stderr_fd];
      fs_reopen(child->open_fds[2]);
      child->num_open_fds++;
    } else {
      /* Default: inherit the parent's fd 2 only when it is NOT a pipe.
         Handing a child a duplicate pipe end here is how it used to go
         wrong: the duplicate keeps the end's reader/writer count alive
         forever (e.g. a leaked read end of the pipe the child itself
         writes to), so after the real drainer exits no writer ever sees
         EPIPE/EOF and a full pipe self-deadlocks (observed: SH.BIN
         wedged on a full stdout pipe whose only remaining reader was
         its own inherited fd 2). */
      int gf = parent->open_fds[2];
      if (gf != -1 && !file_gfd_is_pipe(gf)) {
        child->open_fds[2] = gf;
        fs_reopen(gf);
        child->num_open_fds++;
      }
    }
  }

  /* Every spawned program gets real stdio.  Without it, fd 0/1/2 stay
     unassigned (-1) and Mono's System.Console ctor dies before running a
     single managed statement: FileStream(IntPtr handle) calls fstat() on the
     bare fd number, gets EBADF and throws ArgumentException ("handle",
     "Invalid"), which surfaces as TypeInitializationException for
     System.Console (measured on mono 6.12).  The console node reads EOF and
     writes to the serial sink, so batch behavior is unchanged.  This v1 path
     loads flat native images only, hence compat = 0. */
  child_ensure_console_stdio(child, 0);

  /* SysV AMD64 ABI (browser.md F1.5): at the first instruction of a
     function RSP must be 16n+8 — the caller's return address occupies the
     8 bytes at 16n.  The user entry (_start) is compiled C whose prologue
     makes the standard `push %rbp` / 16-byte-aligned-local assumption, so
     hand the process the ABI-shaped stack: one phantom "return address"
     slot below the stack top.  With SSE enabled for user code, an entry
     RSP of exactly USER_VIRT_STACK (16-aligned, ≡0) makes every aligned
     spill of a -N(%rbp) slot take #GP — observed as the x64 wave's
     Vector:13 storm and FPU_T dying at its first movaps (0x440001c9,
     -0x90(%rbp)).  ARM64 has no such requirement. */
#ifdef __x86_64__
  process_set_entry(pid, USER_VIRT_BASE, USER_VIRT_BASE + USER_REGION_SIZE - 8);
#else
  process_set_entry(pid, USER_VIRT_BASE, USER_VIRT_BASE + USER_REGION_SIZE);
#endif
  return pid;
}

int load_and_run_program_in_scheduler(const char* filename, int stdin_fd, int stdout_fd, int stderr_fd, int caller_pid) {
  return load_and_run_program_in_scheduler_args(filename, stdin_fd, stdout_fd, stderr_fd, caller_pid, 0);
}

/* P2.5 (S5 flip): reserve the whole v2 HEAP slot as one RW demand-zero
 * region.  The user allocator (src/user/malloc.c) carves its arena from
 * this span, so its handed-out memory is always backed -- pages materialize
 * on first touch (VMK_HEAP is demand-zero).  It also makes SYS_BRK grows
 * bookkeeping within an already-backed span (sys_brk skips the redundant
 * region insert).  Costs no frames at load.  Returns 0 / -1. */
static int v2_insert_heap(struct addr_space *as) {
  if (vm_region_insert(as, USER_HEAP_BASE_V2, USER_HEAP_SIZE,
                       VM_PROT_READ | VM_PROT_WRITE, VMK_HEAP,
                       VM_MAP_PRIVATE, 0, 0) != 0) {
    uart_puts("v2 loader: heap region insert failed\n");
    return -1;
  }
  return 0;
}

/* P2.5 (S5 flip): read a flat .bin image into fresh zeroed frames mapped at
 * USER_IMG_BASE in `as` and register the IMAGE region (loader v2 and v2
 * exec share this).  The flat .bin now covers the full image span through
 * _end (.bss included; linker.ld's .tls_meta pads it), so every page the
 * program needs is backed.  Returns 0 (file cursor consumed) or -1 -- the
 * caller tears `as` down. */
static int v2_map_image(struct addr_space *as, struct file *f, uint32_t fsize) {
  if (fsize == 0 || fsize > USER_IMG_SIZE) {
    uart_puts("v2 loader: bad image size ");
    print_int((int)fsize);
    uart_puts("\n");
    return -1;
  }
  uint64_t img_len = ((uint64_t)fsize + 0xFFF) & ~0xFFFULL;

  /* WK-3 (draft 0006): reject an image whose span would overlap the heap
     slot.  USER_IMG_BASE is +0 in the v2 window and the HEAP slot starts
     at USER_HEAP_BASE_V2 (+1 GiB), so 128 MiB is fine -- but the old gate
     was ONLY `fsize <= USER_IMG_SIZE`, so a cap raise or oversized file
     could silently let the IMAGE region collide with the HEAP region.
     Keep the fsize gate above (bounds the real mapped size); this one
     bounds the span. */
  if (USER_IMG_BASE + img_len > USER_HEAP_BASE_V2) {
    uart_puts("v2 loader: image span overlaps heap\n");
    return -1;
  }

  /* IMAGE region.  L9 timing probe: report the load elapsed milliseconds
     in the image-mapped line so on-device runs can measure the load
     without host-side serial timestamps. */
  uint64_t t_load0 = timer_get_ms();
  if (vm_region_insert(as, USER_IMG_BASE, img_len,
                       VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC, VMK_IMG,
                       VM_MAP_PRIVATE, 0, 0) != 0) {
    uart_puts("v2 loader: image region insert failed\n");
    return -1;
  }

  /* L9 (pagein): the IMAGE region is mapped LAZILY.  Only the first
     executable page is pulled in here (vm_image_load_first_page) so the
     process starts on its entry without a fault; the remainder
     materializes through two cooperative paths — the background
     prefetch task for large images (vm_image_prefetch_autostart, called
     once the loaders have set the process up) and the EL0/kernel-mode
     demand fault (vm.c v2_image_materialize -> fat16_read_direct_pos)
     for anything the prefetcher has not reached yet.  Both use the same
     coalesced multi-sector device requests, and the map-if-absent
     protocol under vm_lock makes the two benign when they race: at
     worst one duplicate 4 KiB read, never corruption.  The identity
     recorded here (start cluster + size) is the whole file handle: the
     FAT entry is read-only state, so nothing needs closing at teardown. */
  as->img_active = 1;
  as->img_file_size = fsize;
  as->img_start_cluster = f->fat16.entry.start_cluster;
  /* M6/L63: ground truth for executable pages while the device is healthy
     (one sequential read of a few hundred KiB, before the process runs). */
  if (vm_image_sums_build(as) != 0)
    uart_puts("v2 loader: image sums unavailable (agreement gate only)\n");

  /* L9 (prefetch): page 0 is the entry page (process_set_entry uses
     USER_IMG_BASE), so pull it in eagerly.  Best-effort: a failure here
     leaves it lazy for the first fault to fill, exactly as before. */
  int pref = vm_image_load_first_page(as);
  if (pref != 0)
    uart_puts("v2 loader: first-page prefill failed (fault-fill path)\n");

  {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "v2 loader: image mapped (lazy), bytes=");
    kl_i(&kl, (long)fsize);
    kl_s(&kl, " pages=");
    kl_i(&kl, (long)(img_len / FRAME_SIZE));
    kl_s(&kl, " first=");
    kl_s(&kl, pref == 0 ? "in" : "lazy");
    kl_s(&kl, " elap=");
    kl_i(&kl, (long)(timer_get_ms() - t_load0));
    kl_s(&kl, "ms\n");
    kl_emit(&kl);
  }
  return 0;
}

/* Map a flat .bin image already read into contiguous VFS frames (`img`,
 * `img_pages`) at USER_IMG_BASE in `as`. Transfers frame ownership to `as` on
 * success (returns 0). Returns -1 before mapping any frames, or -2 after
 * partial map (unmapped tail freed; mapped head freed by vm_as_teardown). */
static int v2_map_image_buf(struct addr_space *as, uint8_t *img,
                            uint32_t fsize, uint32_t img_pages) {
  if (!img || fsize == 0 || fsize > USER_IMG_SIZE) {
    uart_puts("v2 loader: bad image size ");
    print_int((int)fsize);
    uart_puts("\n");
    return -1;
  }
  uint64_t img_len = ((uint64_t)fsize + 0xFFF) & ~0xFFFULL;
  uint32_t need_pages = (uint32_t)(img_len / FRAME_SIZE);
  if (need_pages > img_pages) return -1;
  if (USER_IMG_BASE + img_len > USER_HEAP_BASE_V2) {
    uart_puts("v2 loader: image span overlaps heap\n");
    return -1;
  }
  if (vm_region_insert(as, USER_IMG_BASE, img_len,
                       VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC, VMK_IMG,
                       VM_MAP_PRIVATE, 0, 0) != 0) {
    uart_puts("v2 loader: image region insert failed\n");
    return -1;
  }
  if (fsize < img_len) {
    volatile uint8_t *zp = (volatile uint8_t *)(img + fsize);
    uint64_t tail = img_len - fsize;
    for (uint64_t z = 0; z < tail; z++) zp[z] = 0;
  }
  uint64_t base_pa = virt_to_phys(img);
  for (uint32_t i = 0; i < need_pages; i++) {
    uint64_t va = USER_IMG_BASE + (uint64_t)i * FRAME_SIZE;
    uint64_t fr = base_pa + (uint64_t)i * FRAME_SIZE;
    __builtin___clear_cache((char *)phys_to_virt(fr),
                            (char *)phys_to_virt(fr) + FRAME_SIZE);
    if (vm_map_page(as, va, fr,
                    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC, VMK_IMG) != 0) {
      for (uint32_t j = i; j < img_pages; j++)
        frame_free(base_pa + (uint64_t)j * FRAME_SIZE);
      return -2;
    }
    vm_pub_note(as, va, (uint64_t)i * FRAME_SIZE,
                VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC, 1,
                VM_PUB_FILE, fr, 1, VM_PW_ELF);
  }
  for (uint32_t j = need_pages; j < img_pages; j++)
    frame_free(base_pa + (uint64_t)j * FRAME_SIZE);
  return 0;
}

/**
 * P2.2 (S2): loader v2 — the AS_V2 opt-in path (design section 8, S2).
 *
 * Reads the flat .bin image into FRESH ZEROED FRAMES (one per 4 KiB page,
 * through the ordinary read path) and maps them into the process's v2
 * IMAGE region at USER_IMG_BASE; commits the top 64 KiB of the main-stack
 * reserve; registers the IMAGE + MAIN-STACK regions in the address space.
 * Everything else (demand commit, mmap, memfd) builds on this in S3+.
 *
 * fd inheritance is not wired here: S2's only v2 program (MMTEST) uses
 * no descriptors.  Returns the pid, or -1 (pid slot released) on failure.
 */
/* P5 S5 (D4, row 86): the spawn_ex payload + pool (shared by both arch
   trap layers, which marshal the caller's pointers into the caller's slot
   while still in the caller's context; the spawn worker consumes it). */
#ifdef __x86_64__
/* Gate C2: backed by spawn_block in process.c so MAX_PROCESSES=2048 stays
 * out of static kernel .bss. */
struct ho_spawn_ex *spawn_ex_pool;
#else
struct ho_spawn_ex spawn_ex_pool[MAX_PROCESSES];
/* SEC-OBS-A (security-plan.md observation A): every pool indexed by raw
 * pid must cover the whole PID space; catch any future shrink at compile
 * time rather than as an out-of-bounds write in trap dispatch. */
_Static_assert(sizeof(spawn_ex_pool) / sizeof(spawn_ex_pool[0]) >= MAX_PROCESSES,
               "pid-indexed spawn_ex_pool must be at least MAX_PROCESSES");
#endif

/* D4.1: apply the spawn_ex fd semantics to a freshly created child:
   (1) child fd table = parent copy (fs_reopen per open slot -- this is
   what INHERIT_FDS means for WebKit), (2) fdmap pairs as dup2 in the
   child (dst CLOEXEC cleared; glib's source==target trick relies on it),
   (3) the CLOEXEC sweep (map first, sweep second -- gspawn's order).
   The whole map is validated before the first mutation, so an illegal
   src/dst fails atomically (-EBADF) with nothing half-applied. */
static int spawn_ex_apply_fds(struct process *child, struct process *parent,
                              const struct ho_spawn_ex *ex) {
  for (int k = 0; k < ex->fdmap_n; k++) {
    int src = ex->fdmap_src[k];
    int dst = ex->fdmap_dst[k];
    if (!parent || src < 0 || src >= MAX_OPEN_FDS || dst < 0 ||
        dst >= MAX_OPEN_FDS || parent->open_fds[src] == -1)
      return -EBADF;
  }
  if (!parent)
    return 0;
  child->num_open_fds = 0;
  for (int i = 0; i < MAX_OPEN_FDS; i++) {
    child->open_fds[i] = parent->open_fds[i];
    if (child->open_fds[i] != -1) {
      fs_reopen(child->open_fds[i]);
      child->num_open_fds++;
    }
  }
  fd_cloexec_copy(child->fd_cloexec, parent->fd_cloexec);
  for (int k = 0; k < ex->fdmap_n; k++) {
    int src = ex->fdmap_src[k];
    int dst = ex->fdmap_dst[k];
    if (src == dst) {
      /* file_dup2's oldfd==newfd early return skips the CLOEXEC clear;
         dup2 semantics still clear it (D4.1 / D3.2). */
      fd_cloexec_clear(child->fd_cloexec, dst);
      continue;
    }
    if (file_dup2(child, src, dst) < 0)
      return -EBADF; /* validated above; stay atomic if it still fails */
  }
  for (int i = 0; i < MAX_OPEN_FDS; i++) {
    if (child->open_fds[i] != -1 && fd_cloexec_test(child->fd_cloexec, i))
      file_close(child, i);
  }
  return 0;
}

/* GB-308: was 16.  A Linux-ABI process silently lost argv[17] and beyond --
 * measured 21 args in, argc=16 delivered, which truncated `keytool -genkeypair
 * -storepass changeit ...` at its password flag and made every real JDK tool
 * invocation subtly wrong with no diagnostic.  HO_EXEC_MAX_ARGS is 128 and the
 * flat-string path already allows HO_EXEC_ARGV_LEN per element, so matching
 * that ceiling is the honest limit rather than a silent 16. */
#define COMPAT_MAX_ARGV 128
/* C1-k5 (C8-game stop 1): 128 entries, was 24 (the excess was dropped
   silently).  The env strings no longer pass through the 512-byte `s`
   buffer either: they are copied straight from the PCB blob (HO_ENV_LEN),
   so one entry may be as long as the blob.  More entries than this is
   -E2BIG for the spawn.  Stack cost: envp[] 1 KiB + off[] 512 B. */
#define COMPAT_MAX_ENV 128
#define COMPAT_STR_MAX 512

/* Write `s` (with its NUL) at the descending stack cursor and report its
 * address.  Small helper so the argv/envp and the auxv strings share one
 * placement rule: bytes go down, the array slots point up at them. */
static int compat_put_str(struct process *child, uint64_t *sp, const char *s,
                          uint64_t *addr) {
  int n = 0;
  while (s[n]) n++;
  *sp -= (uint64_t)n + 1;
  if (vm_kwrite(child, *sp, s, n + 1) != 0) return -EFAULT;
  *addr = *sp;
  return 0;
}

/* cp/exec: the compat auxv, shared by the spawn loader's startup block
 * (compat_stack_block) and execve(2) (linux_exec.c) so the frozen contract
 * (docs/rw-ldso-design.md section 3) has exactly one writer.  Fills `w` (at
 * least COMPAT_AUXV_WORDS) and returns the number of words written, AT_NULL
 * pair included.  The set and its order are unchanged from GB-164. */
int compat_auxv_fill(uint64_t *w, uint64_t phdr, uint32_t phnum,
                     uint64_t interp_base, uint64_t entry,
                     uint64_t platform_addr, uint64_t rnd_addr,
                     uint64_t execfn_addr) {
  int k = 0;
  w[k++] = 3;  w[k++] = phdr;          /* AT_PHDR   */
  w[k++] = 4;  w[k++] = 56;            /* AT_PHENT  */
  w[k++] = 5;  w[k++] = (uint64_t)phnum; /* AT_PHNUM */
  w[k++] = 6;  w[k++] = 4096;          /* AT_PAGESZ */
  w[k++] = 7;  w[k++] = interp_base;   /* AT_BASE (0 for a static image) */
  w[k++] = 8;  w[k++] = 0;             /* AT_FLAGS  */
  w[k++] = 9;  w[k++] = entry;         /* AT_ENTRY: the EXECUTABLE's entry */
  w[k++] = 11; w[k++] = 0;             /* AT_UID    */
  w[k++] = 12; w[k++] = 0;             /* AT_EUID   */
  w[k++] = 13; w[k++] = 0;             /* AT_GID    */
  w[k++] = 14; w[k++] = 0;             /* AT_EGID   */
  w[k++] = 15; w[k++] = platform_addr; /* AT_PLATFORM -> "x86_64" */
#ifdef __x86_64__
  w[k++] = 16; w[k++] = arch_linux_hwcap(); /* AT_HWCAP: CPUID.1:EDX */
#else
  w[k++] = 16; w[k++] = 0;             /* AT_HWCAP  */
#endif
  w[k++] = 17; w[k++] = 100;           /* AT_CLKTCK */
  w[k++] = 23; w[k++] = 0;             /* AT_SECURE */
  w[k++] = 25; w[k++] = rnd_addr;      /* AT_RANDOM */
  w[k++] = 26; w[k++] = 0;             /* AT_HWCAP2 */
  w[k++] = 31; w[k++] = execfn_addr;   /* AT_EXECFN */
#ifdef __x86_64__
  w[k++] = LSF_AT_MINSIGSTKSZ;         /* AT_MINSIGSTKSZ (51) */
  w[k++] = lsf_min_sigstksz(arch_fpu_sig_image_bytes());
#endif
  w[k++] = 0;  w[k++] = 0;             /* AT_NULL   */
  return k;
}

/* Layer the SysV AMD64 process-initialization block on a COMPAT process's
 * stack and point its entry at it:
 *
 *     %rsp -> argc, argv[0..argc-1], NULL, envp[0..envc-1], NULL, auxv, AT_NULL
 *
 * Both arrays come from the PCB blobs (sys_readargv / sys_readenv, the same
 * source SYS_GETARGV / SYS_GETENV serve to native programs), so a Linux program
 * sees exactly what its launcher passed.
 *
 * Two entry points share the block:
 *   - static compat binary: start == entry == base + e_entry, AT_BASE == 0;
 *   - interpreter pair:     start == ld.so's entry, entry == the EXECUTABLE's
 *                           entry (AT_ENTRY), AT_BASE == the ld.so load base.
 * Getting AT_ENTRY wrong here is silent: ld.so would happily relocate and
 * then jump back into itself instead of main (docs/rw-ldso-design.md §2).
 *
 * Measured need (2026-11-02): the block used to hardcode argc = 1 and an empty
 * envp.  That is enough for `hello`, but a real program dies on it: Doom reads
 * "-iwad <file>" from argv and the X11 display name from DISPLAY, so with the
 * fixed block it reported "no IWAD" and Xlib would have had no display at all.
 *
 * Bounded deliberately (16 argv / 24 env / 512 B each): the whole block stays a
 * few KiB, far inside the 64 KiB stack window the loader prefaults, and
 * vm_kwrite validates every page it touches so a bad layout faults here with a
 * line instead of a triple fault later.
 */
static int compat_stack_block(struct process *child, int pid, uint64_t start,
                              uint64_t entry, uint64_t phdr, uint32_t phnum,
                              uint64_t interp_base, const char *execfn) {
  struct process *grp = process_group(child);
  char s[COMPAT_STR_MAX];
  uint64_t argp[COMPAT_MAX_ARGV + 1];
  uint64_t envp[COMPAT_MAX_ENV + 1];
  uint64_t sp = USER_MAIN_STK_TOP_V2;

  int argc = grp ? sys_readargv(grp, -1, 0, 0) : 0;
  int envc = grp ? sys_readenv(grp, -1, 0, 0) : 0;
  if (argc < 0) argc = 0;
  if (envc < 0) envc = 0;
  if (argc > COMPAT_MAX_ARGV) argc = COMPAT_MAX_ARGV;
  if (envc > COMPAT_MAX_ENV) return -E2BIG; /* C1-k5: no silent truncation */

  /* Strings first, highest address first, so the arrays below them can be laid
     down front-to-back without tracking each string's end.  C1-k5: each env
     entry is copied straight from the PCB blob (no 512-byte bounce). */
  int have_ldpath = 0;
  {
    /* start offsets of the envc entries in grp->env */
    static const char kEmpty[1] = {0};
    int off[COMPAT_MAX_ENV];
    int pos = 0;
    for (int i = 0; i < envc; i++) {
      off[i] = pos < HO_ENV_LEN ? pos : -1;
      while (pos < HO_ENV_LEN && grp->env[pos]) pos++;
      if (pos < HO_ENV_LEN) pos++;
    }
    for (int i = envc - 1; i >= 0; i--) {
      const char *e = off[i] >= 0 ? &grp->env[off[i]] : kEmpty;
      int n = 0;
      while (off[i] >= 0 && off[i] + n < HO_ENV_LEN && e[n]) n++;
      /* Does the parent already own the library path?  Compared byte-wise:
         the kernel is freestanding (no strncmp). */
      {
        static const char kLd[] = "LD_LIBRARY_PATH=";
        int is_ld = 1;
        for (int j = 0; kLd[j]; j++) {
          if (j >= n || e[j] != kLd[j]) { is_ld = 0; break; }
        }
        if (is_ld) have_ldpath = 1;
      }
      sp -= (uint64_t)n + 1;
      if (n > 0 && vm_kwrite(child, sp, e, n) != 0) return -EFAULT;
      if (vm_kwrite(child, sp + (uint64_t)n, kEmpty, 1) != 0) return -EFAULT;
      envp[i] = sp;
    }
  }
  /* F3 (plan Appendix A, docs/rw-ldso-design.md): the frozen DSO resolution
     order is DT_RUNPATH -> LD_LIBRARY_PATH -> /LIB64, and /LIB64 is where the
     compat runtime stages its DSOs.  glibc's ld.so has no /LIB64 in its
     compiled-in default search path, so without this entry "stage it in
     /LIB64" only works for a parent that exports LD_LIBRARY_PATH itself --
     and a program launched from the desktop has NO environment at all
     (measured on the M3 gate: envc == 0, so every DSO lookup failed with
     "cannot open shared object file").  Supply the fallback here, once, so
     every Linux-ABI process gets the same library path regardless of who
     launched it; a parent that sets its own value keeps it. */
  if (!have_ldpath && envc < COMPAT_MAX_ENV) {
    uint64_t ldpath_addr = 0;
    if (compat_put_str(child, &sp, "LD_LIBRARY_PATH=/LIB64", &ldpath_addr) != 0)
      return -EFAULT;
    envp[envc++] = ldpath_addr;
  }
  for (int i = argc - 1; i >= 0; i--) {
    int n = sys_readargv(grp, i, s, (int)sizeof s);
    if (n < 0) {
      s[0] = '\0';
      n = 0;
    }
    sp -= (uint64_t)n + 1;
    if (vm_kwrite(child, sp, s, n + 1) != 0) return -EFAULT;
    argp[i] = sp;
  }
  {
    static int argv_diag;
    if (argv_diag < 4) {
      argv_diag++;
      struct kline ka;
      kl_init(&ka);
      kl_s(&ka, "[LCOMPAT] argv argc=");
      kl_i(&ka, argc);
      for (int i = 0; i < argc && i < 3; i++) {
        int n = sys_readargv(grp, i, s, (int)sizeof s);
        kl_s(&ka, " a");
        kl_i(&ka, i);
        kl_s(&ka, "=");
        kl_s(&ka, n > 0 ? s : "?");
      }
      kl_s(&ka, " execfn=");
      kl_s(&ka, execfn ? execfn : "?");
      kl_s(&ka, "\n");
      kl_emit(&ka);
    }
  }
  uint64_t name_addr;
  if (argc > 0) {
    name_addr = argp[0];
  } else {
    /* A name-only spawn (the wave path) has no argv blob: argv[0] is the
       program name, exactly as a shell would pass it. */
    const char *nm = child->name[0] ? child->name : "PROGRAM";
    int nlen = 0;
    while (nm[nlen]) nlen++;
    sp -= (uint64_t)nlen + 1;
    if (vm_kwrite(child, sp, nm, nlen + 1) != 0) return -EFAULT;
    name_addr = sp;
    argp[0] = name_addr;
    argc = 1;
  }
  argp[argc] = 0;
  envp[envc] = 0;

  /* Auxiliary strings below the argv strings: AT_PLATFORM (glibc derives its
     hwcaps subdirectory from it; "x86_64" is what Linux reports for this
     class) and AT_EXECFN (the path the loader was asked to execute — Linux
     puts the execve() argument here, not argv[0]). */
  uint64_t platform_addr = 0, execfn_addr = 0;
  if (compat_put_str(child, &sp, "x86_64", &platform_addr) != 0) return -EFAULT;
  if (compat_put_str(child, &sp, (execfn && execfn[0]) ? execfn : "PROGRAM",
                     &execfn_addr) != 0)
    return -EFAULT;

  /* The fixed part of the block, laid out by ADDRESS rather than by luck:
   *
   *     rsp -> argc            (16-byte aligned, SysV)
   *            argv[0..argc-1], NULL
   *            envp[0..envc-1], NULL
   *            auxv pairs, AT_NULL
   *            AT_RANDOM's 16 bytes
   *            the strings
   *
   * musl's _start reads argc at %rsp and argv at %rsp+8, so argv[0] must sit
   * exactly 8 bytes above the argc word, and %rsp must be 16-aligned.  An
   * earlier cut placed the arrays in descending order and then re-aligned %rsp
   * to 16: that leaves an 8-byte hole between argc and argv[0] whenever the
   * array sizes make the base 16-aligned.  With argc=3 it happened to line up
   * (argv and DISPLAY arrived); with argc=1 the guest read argv[0] == NULL and
   * an empty environment, and Doom then asked libXau for $HOME and died.
   * Computing argv_base first makes the layout independent of the counts. */
  uint64_t w[COMPAT_AUXV_WORDS];   /* 20+ pairs + AT_SYSINFO_EHDR + AT_NULL */
  uint64_t rnd_addr = (sp - 16) & ~(uint64_t)0xF;
  uint64_t arrays = (uint64_t)(argc + 1) * 8 + (uint64_t)(envc + 1) * 8;
  uint64_t vdso_va = vm_map_vdso(child->as);

  /* The auxv set is the frozen compat contract (docs/rw-ldso-design.md §3,
   * plan F1).  Every entry is required by real glibc ld.so 2.31:
   *   AT_PHDR/AT_PHNUM/AT_PHENT  let it read the exe's dynamic section from
   *                              the kernel's mapping (it never re-opens it);
   *   AT_BASE                    where ld.so itself was mapped;
   *   AT_ENTRY                   where to transfer after relocation;
   *   AT_SECURE/AT_UID..EGID     credential/secure-mode queries;
   *   AT_PLATFORM                hwcaps subdirectory name;
   *   AT_HWCAP                   CPUID.1:EDX, exactly what Linux x86_64
   *                              reports (ELF_HWCAP); measured by the
   *                              kernel, never a guess (glibc 2.31 overwrites
   *                              it with HWCAP_X86_64 and reads CPUID itself);
   *   AT_CLKTCK (100)            sysconf(_SC_CLK_TCK);
   *   AT_RANDOM                  stack-guard seed (16 bytes);
   *   AT_HWCAP2 (0)              no HWCAP2_FSGSBASE: CR4.FSGSBASE stays off,
   *                              so ring 3 must use arch_prctl for FS/GS;
   *   AT_EXECFN                  the program path for diagnostics;
   *   AT_MINSIGSTKSZ             cp P1 / F2: the signal frame this kernel
   *                              really plants (lsf_min_sigstksz: 1536 with
   *                              XSAVE/AVX, 1216 without), as Linux 5.14+
   *                              reports it -- glibc 2.34+ sysconf(
   *                              _SC_MINSIGSTKSZ) and Wine size altstacks by
   *                              it. */
  int k = compat_auxv_fill(w, phdr, phnum, interp_base, entry, platform_addr,
                            rnd_addr, execfn_addr);
  if (vdso_va && k >= 2 && k + 2 <= COMPAT_AUXV_WORDS) {
    w[k - 2] = 33; /* AT_SYSINFO_EHDR */
    w[k - 1] = vdso_va;
    w[k++] = 0;
    w[k++] = 0;
  }

  /* argv[0] must sit 8 mod 16 (so %rsp = &argc is 16-aligned).  The auxv is
   * derived from envp's end below, so no alignment hole can separate it from
   * the arrays.  Measured (M2/M3): the old code nudged only argv down, and
   * whenever (argc+envc) made the arrays land 16-aligned the hole read as
   * {0,0} = AT_NULL -- glibc saw no auxv, took its "invoked directly as ld.so"
   * path (`mono --version` -> "--version: invalid ELF header") and printed its
   * usage text instead of running the program. */
  uint64_t auxv_top = (rnd_addr - (uint64_t)k * 8) & ~(uint64_t)0xF;
  uint64_t argv_addr = (auxv_top - arrays) & ~(uint64_t)0x7;
  if ((argv_addr & 0xF) == 0) argv_addr -= 8; /* argv[0] must be 8 mod 16 */
  uint64_t envp_addr = argv_addr + (uint64_t)(argc + 1) * 8;
  /* ld.so does NOT get an auxv pointer from the kernel: it walks argc ->
   * argv -> envp and takes the auxv from the word after the envp NULL
   * terminator.  So the auxv must start EXACTLY where the envp array ends --
   * an alignment hole there reads as type AT_NULL and glibc's ld.so then
   * concludes it was invoked directly (measured: the M1 hello printed ld.so's
   * usage text as soon as one environment entry made the arrays land on a
   * 16-byte boundary and the old code inserted its 8-byte nudge below them). */
  uint64_t auxv_addr = envp_addr + (uint64_t)(envc + 1) * 8;

  uint8_t rnd[16];
  net_get_random_bytes(rnd, 16);
  if (vm_kwrite(child, rnd_addr, rnd, 16) != 0) return -EFAULT;

  if (vm_kwrite(child, auxv_addr, w, k * 8) != 0) return -EFAULT;
  if (vm_kwrite(child, argv_addr, argp, (int)((argc + 1) * 8)) != 0)
    return -EFAULT;
  if (vm_kwrite(child, envp_addr, envp, (int)((envc + 1) * 8)) != 0)
    return -EFAULT;

  /* GB-199: when an interpreter is entered, its startup contract is the auxv
     pairs above (AT_PHDR/AT_ENTRY/AT_BASE name the executable and the
     interpreter).  One line per entry, one uart record per line (GB-082). */
  if (interp_base) {
    struct kline k;
    kl_init(&k);
    kl_s(&k, "auxv: AT_PAGESZ=0x1000");
    kl_c(&k, '\n');
    kl_emit(&k);
    kl_init(&k);
    kl_s(&k, "auxv: AT_PHDR=");
    kl_hex(&k, (unsigned long)phdr);
    kl_c(&k, '\n');
    kl_emit(&k);
    kl_init(&k);
    kl_s(&k, "auxv: AT_ENTRY=");
    kl_hex(&k, (unsigned long)entry); /* the EXECUTABLE's entry, not ld.so's */
    kl_c(&k, '\n');
    kl_emit(&k);
    kl_init(&k);
    kl_s(&k, "auxv: AT_BASE=");
    kl_hex(&k, (unsigned long)interp_base);
    kl_c(&k, '\n');
    kl_emit(&k);
  }

  sp = argv_addr - 8;
  uint64_t argcw = (uint64_t)argc;
  if (vm_kwrite(child, sp, &argcw, 8) != 0) return -EFAULT;

  /* start != entry for an interpreter pair: enter ld.so, tell it about the
   * executable.  All GPRs on a fresh PCB are zero (process_create_internal_v2
   * clears context[0..35]), so ld.so's %rdx — the rtld_fini slot glibc
   * ignores at _start and sets itself before calling the exe — is 0. */
  process_set_entry(pid, start, sp);
  return 0;
}

/* The v2 loader body, shared by spawn2 (ex == 0) and spawn_ex (ex != 0).
 * Returns the child pid or -errno; the spawn2 wrapper below maps a
 * negative result back to the historical -1 so existing callers see the
 * unchanged contract. */
static int load_v2_internal(const char* filename, int stdin_fd, int stdout_fd,
                            int stderr_fd, int caller_pid, const char *args,
                            const struct ho_spawn_ex *ex) {
  if (!filename) return -EINVAL;
  uart_puts("Loading program for scheduler (v2 AS): ");
  uart_puts(filename);
  uart_puts("\n");

  int pid = -1;
  /* Famine pacing — same contract as the v1 loop above: try immediately,
     park ~10 ms, ride out a draining transient (budget) but bail when
     the table is stuck (no slot freed for the stall window).  The stall
     bail applies to CHILD spawns only — see the v1 loop for why a boot
     load must never give up early. */
  uint64_t t_start = timer_get_ms();
  uint32_t budget_ms = (caller_pid < 0) ? LOAD_RETRY_BOOT_MS
                                        : LOAD_RETRY_CHILD_MS;
  uint64_t last_progress = t_start;
  int free_before = -1;
  for (;;) {
    /* Same headroom rationale as the v1 loader, in frames now: a wave
       load must leave WAVE_LOAD_RESERVE blocks' worth of frames free so
       child spawns always find memory (design section 2.2). */
    if (caller_pid < 0 &&
        frame_free_count() <= (int)WAVE_LOAD_RESERVE * FRAME_BLOCK_FRAMES) {
      /* boot headroom: wait, do not burn a reserve */
      /* blk-cache reclaim (docs/blk-cache.md section 6.5): cached units
         eat free frames; evict until the headroom (plus slack) holds
         before re-waiting. */
      (void)frame_reclaim_to_free_frames(
          WAVE_LOAD_RESERVE * FRAME_BLOCK_FRAMES + 8192);
    } else {
      pid = process_create_v2();
      if (pid >= 0)
        break;
    }
    uint64_t now = timer_get_ms();
    if (now - t_start >= budget_ms)
      break;
    int free_now = process_free_slots();
    if (free_now != free_before) {
      free_before = free_now;
      last_progress = now;
    } else if (caller_pid >= 0 &&
               now - last_progress >= LOAD_RETRY_STALL_MS) {
      break; /* child: stuck table, waiting further extends the famine */
    }
    for (volatile int spin = 0; spin < 400000; spin++) { /* ~10 ms park */
      if (timer_get_ms() - t_start >= budget_ms)
        break;
    }
  }
  if (pid < 0) {
    uart_puts("Loader (v2) starved (slot pressure): ");
    uart_puts(filename);
    uart_puts("\n");
    return -EAGAIN; /* slot/AS pressure (D4.4's -EAGAIN class) */
  }

  struct process *child = process_get_pcb(pid);
  struct addr_space *as = child ? child->as : 0;
  if (!child || !as) {
    process_free(pid);
    return -ENOMEM;
  }
  for (int i = 0; i < 31 && filename[i] != '\0'; i++) {
    child->name[i] = filename[i];
    child->name[i + 1] = '\0';
  }
  struct process *parent = process_get_pcb(caller_pid);
  if (parent)
    parent = process_group(parent);
  if (parent) {
    child->parent_pid = parent->pid;
    for (int i = 0; i < (int)sizeof child->cwd; i++)
      child->cwd[i] = parent->cwd[i];
    vdisp_inherit(child, parent); /* icewm.md §9 */
    /* P6.3: a spawned child inherits the group's environment blob (set
       by execve(envp); execv() forwards `environ`, so an exec'd parent
       hands its environment down).  The spawn contract carries no envp
       -- execve() stays the explicit form.  S5 flip: the v2 loader is
       the live path, so the copy must live here too (the v1 body below
       keeps its copy for the rollback lever).  spawn_ex carries its own
       envp blob (D4.5 / D3.1: NULL = empty), so the inheritance is
       skipped for it. */
    if (!ex) {
      for (int i = 0; i < HO_ENV_LEN; i++)
        child->env[i] = parent->env[i];
      child->envc = parent->envc;
    }
  } else {
    child->cwd[0] = '/';
    child->cwd[1] = '\0';
  }
  /* /proc/self/exe's answer, from the path the loader was handed (the cwd is
     established above, so a relative name resolves the way the loader will
     actually open it). */
  set_exe_path(child, filename);
  if (ex) {
    /* D4.5/D3.1: envp as given (NULL marshalled to empty); argv[0] stored
       as given (WebKit's aux main parses argv[1..]).  Dispositions are
       all-default by construction (fresh PCB; D4.2). */
    for (int i = 0; i < HO_ENV_LEN; i++)
      child->env[i] = ex->env[i];
    child->envc = ex->envc;
    proc_set_argv_array(child, ex->argvblob, ex->argc);
    /* Flat args string for get_args() consumers: the blob's entries
       space-joined (argv blob keeps spaces, the flat string cannot). */
    int pos = 0, fi = 0;
    for (int k = 0; k < ex->argc && fi < HO_FLAT_ARGS_LEN - 1; k++) {
      while (pos < HO_EXEC_ARGV_LEN && ex->argvblob[pos] && fi < HO_FLAT_ARGS_LEN - 1)
        child->args[fi++] = ex->argvblob[pos++];
      if (pos < HO_EXEC_ARGV_LEN && ex->argvblob[pos] == '\0')
        pos++;
      if (k + 1 < ex->argc && fi < HO_FLAT_ARGS_LEN - 1)
        child->args[fi++] = ' ';
    }
    child->args[fi] = '\0';
  }
  if (!ex) {
    int ai = 0;
    if (args) {
      while (args[ai] && ai < HO_FLAT_ARGS_LEN - 1) {
        child->args[ai] = args[ai];
        ai++;
      }
    }
    child->args[ai] = '\0';
    char flat[HO_FLAT_ARGS_LEN + 64];
    int fi = 0;
    for (int i = 0; child->name[i] && fi < 63; i++)
      flat[fi++] = child->name[i];
    if (fi)
      flat[fi++] = ' ';
    for (int i = 0; child->args[i] && fi < HO_FLAT_ARGS_LEN - 1; i++)
      flat[fi++] = child->args[i];
    flat[fi] = '\0';
    proc_split_argv(child, flat);
  }

  /* P2.5 (S5 flip): spawn fd inheritance.  The v1 loader's wiring applies
     verbatim to a v2 PCB -- fds are group state, not AS state -- and the
     utility-test programs (CUTTEST/…) and PIPETEST/SHTEST spawn children
     with pipe ends on fd 0/1/2.  spawn_ex (ex != 0) replaces this block
     with the D4.1 copy+map+sweep, applied after the image load below. */
  if (ex) {
    ; /* spawn_ex: see the D4.1 block after the image/region setup */
  } else if (parent && child) {
    if (stdin_fd >= 0 && stdin_fd < MAX_OPEN_FDS &&
        parent->open_fds[stdin_fd] != -1) {
      child->open_fds[0] = parent->open_fds[stdin_fd];
      fs_reopen(child->open_fds[0]);
      child->num_open_fds++;
    }
    if (stdout_fd >= 0 && stdout_fd < MAX_OPEN_FDS &&
        parent->open_fds[stdout_fd] != -1) {
      child->open_fds[1] = parent->open_fds[stdout_fd];
      fs_reopen(child->open_fds[1]);
      child->num_open_fds++;
    }
    if (stderr_fd >= 0 && stderr_fd < MAX_OPEN_FDS &&
        parent->open_fds[stderr_fd] != -1) {
      child->open_fds[2] = parent->open_fds[stderr_fd];
      fs_reopen(child->open_fds[2]);
      child->num_open_fds++;
    } else {
      /* Default: inherit the parent's fd 2 only when it is NOT a pipe
         (same rule and rationale as the v1 loader: a duplicated pipe end
         keeps reader/writer counts alive and self-deadlocks full pipes). */
      int gf = parent->open_fds[2];
      if (gf != -1 && !file_gfd_is_pipe(gf)) {
        child->open_fds[2] = gf;
        fs_reopen(gf);
        child->num_open_fds++;
      }
    }
    /* GB-095 probe (rate-limited): was a harness-spawned child's stderr pipe
       (fd2) actually installed, or dropped?  When load_v2_internal receives a
       stderr_fd that the MAX_OPEN_FDS/open table guard rejects, child->open_fds[2]
       stays unset and the child's error() diagnostics (rc>0 cases) are written
       to a dead fd 2 and lost — measured as pipeinstall=0, fd2=0xFFFFFFFF. */
    {
      static int gb095_n;
      if (gb095_n < 40) {
        int ispipe = (stderr_fd >= 0 && stderr_fd < MAX_OPEN_FDS
                      && parent->open_fds[stderr_fd] != -1);
        struct kline k; kl_init(&k);
        kl_s(&k, "[GB095-FD] ");
        kl_s(&k, filename ? filename : "(null)");
        kl_s(&k, " stderr_fd="); kl_i(&k, stderr_fd);
        kl_s(&k, " pipeinstall="); kl_i(&k, ispipe ? 1 : 0);
        kl_s(&k, " fd2="); kl_hex(&k, child->open_fds[2]);
        kl_s(&k, "\n"); kl_emit(&k);
        gb095_n++;
      }
    }

  }

  struct file f;
  uint8_t *vfs_img = 0;
  uint32_t vfs_len = 0, vfs_pages = 0;
  /* M5: an image under an NFS mount comes through the VFS, not fat16_open().
   * fs_read_image() answers 1 for an NFS-routed path (whole image in kernel
   * memory), 0 for a FAT16 path (legacy cluster loader below, unchanged) and
   * < 0 for a real read failure. */
  int vfs_rc = fs_read_image(filename, &vfs_img, &vfs_len, &vfs_pages);
  if (vfs_rc < 0) {
    uart_puts("Failed to open file: ");
    uart_puts(filename);
    uart_puts("\n");
    process_free(pid);
    return -ENOENT;
  }

  uint32_t fsize = 0;
  int is_elf = 0;
  if (vfs_rc == 1) {
    fsize = vfs_len;
    is_elf = (fsize >= 4 && vfs_img[0] == 0x7f && vfs_img[1] == 'E' &&
              vfs_img[2] == 'L' && vfs_img[3] == 'F');
  } else {
    if (fat16_open(filename, &f) != 0) {
      uart_puts("Failed to open file: ");
      uart_puts(filename);
      uart_puts("\n");
      process_free(pid);
      return -ENOENT;
    }
    fsize = f.fat16.entry.file_size;
    if (fsize == 0) {
      /* D4.4: a missing image surfaces as a zero-size entry (fat16_open
         creates on miss), and an empty image can never be executed -- the
         documented -ENOENT.  The spawn2 wrapper below folds it back to -1. */
      fat16_close(&f);
      process_free(pid);
      return -ENOENT;
    }
    /* GB-013 (ELF loader, docs/elf-loader.md §2): dispatch on the first four
       bytes.  0x7fELF -> the ELF mapper (x86_64 only; ARM never loads ELF);
       anything else -> the existing flat .bin loader, unchanged.  Peek the
       magic 4 bytes into a tiny scratch and branch. */
    {
      uint64_t magicw = 0;
      /* dest is a physical address integer; &magicw is a stack VA == phys
         (kernel direct map), so the read lands in the local. */
      if (fat16_read_direct_pos(f.fat16.entry.start_cluster, fsize,
                                virt_to_phys(&magicw), 4, 0) == 4) {
        uint8_t *mb = (uint8_t *)&magicw; /* little-endian: bytes 0..3 = magic */
        is_elf = (mb[0] == 0x7f && mb[1] == 'E' && mb[2] == 'L' && mb[3] == 'F');
      }
    }
  }
  uint64_t elf_entry = 0;
  uint64_t elf_phdr = 0;
  uint32_t elf_phnum = 0;
  uint64_t elf_sp = USER_MAIN_STK_TOP_V2;
  uint64_t elf_interp_base = 0;
  uint64_t elf_exe_entry = 0;
  int elf_native = 0;
  if (is_elf) {
    /* M0 freeze (docs/shared-libs.md §4 lane B): which track does this image
       belong to?  On x86_64, a PT_INTERP naming the native interpreter
       (/LDHOBBY.SO) is a native dynamically linked program; EVERY other image
       — in particular every Linux compat binary — stays on the Linux-ABI path,
       which still refuses PT_INTERP with ELF_ERR_INTERP and the same serial
       message.  aarch64 has no compat track, so every ELF there is native. */
    uint32_t lflags = 0;
#if defined(__x86_64__)
    /* Two tracks, and the probe decides: an image naming /LDHOBBY.SO is the
       native dynamic track; everything else gets the explicit Linux-interp
       opt-in, which is a no-op for a static compat binary and the whole
       point for a glibc one (docs/rw-ldso-design.md).  An image read through
       the VFS (NFS) is probed from its buffer, a FAT16 image from its cluster
       chain — the same predicate on the same bytes. */
    int native = (vfs_rc == 1)
                     ? elf_loader_probe_native_buf(vfs_img, fsize)
                     : elf_loader_probe_native(f.fat16.entry.start_cluster, fsize);
    if (native == 1)
      lflags = ELF_LOAD_NATIVE;
    else
      lflags = ELF_LOAD_COMPAT_INTERP;
    /* P1 (S7, docs/cp-address-space.md open question 3: every Linux-ABI
       process, not only Wine): the compat track gets the compat address
       space before its image is mapped, so a low-linked ET_EXEC and any low
       MAP_FIXED are legal.  CP_COMPAT_AS=0 keeps the native layout. */
    if (CP_COMPAT_AS && native != 1 && vm_as_set_layout(as, VM_LAYOUT_COMPAT) != 0)
      uart_puts("v2 loader: compat layout refused; staying native\n");
#else
    lflags = ELF_LOAD_NATIVE;
#endif
    struct elf_load_info elf_info;
    int erc = (vfs_rc == 1)
                  ? elf_loader_load_image(as, vfs_img, fsize, lflags, &elf_info)
                  : elf_loader_load(as, f.fat16.entry.start_cluster, fsize,
                                    lflags, &elf_info);
    if (vfs_rc == 1) {
      for (uint32_t i = 0; i < vfs_pages; i++)
        frame_free(virt_to_phys(vfs_img) + (uint64_t)i * FRAME_SIZE);
      vfs_img = 0;
    } else {
      fat16_close(&f);
    }
    if (erc != 0) {
      /* Name the refusal: a silent -ENOMEM here reads as "the program never
         ran", which is the least diagnosable failure in the boot log. */
      struct kline ke;
      kl_init(&ke);
      kl_s(&ke, "v2 loader: ELF load refused rc=");
      kl_i(&ke, erc);
      kl_s(&ke, " size=");
      kl_i(&ke, (long)fsize);
      kl_s(&ke, " file=");
      kl_s(&ke, filename);
      kl_s(&ke, "\n");
      kl_emit(&ke);
      process_free(pid);
      return erc; /* -ENOEXEC / -ENOMEM / -ENOSPC / -ENOENT */
    }
    elf_entry = elf_info.entry;
    elf_exe_entry = elf_info.exe_entry;
    elf_phdr = elf_info.phdr;
    elf_phnum = elf_info.phnum;
    elf_sp = elf_info.sp;
    elf_native = elf_info.native;
    elf_interp_base = elf_info.interp_base;
    elf_exe_entry = elf_info.exe_entry;
    if (elf_info.interpreted) {
      /* One line of evidence that the interpreter path ran: the gate reads it
         from the serial log instead of re-deriving it from the source. */
      struct kline k;
      kl_init(&k);
      kl_s(&k, "elf loader: PT_INTERP mapped: interp_base=");
      kl_hex(&k, elf_info.interp_base);
      kl_s(&k, " exe_base=");
      kl_hex(&k, elf_info.base);
      kl_s(&k, " exe_entry=");
      kl_hex(&k, elf_exe_entry);
      kl_s(&k, " start=");
      kl_hex(&k, elf_entry);
      kl_c(&k, '\n');
      kl_emit(&k);
    }
  } else if (vfs_rc == 1) {
    int mrc = v2_map_image_buf(as, vfs_img, fsize, vfs_pages);
    if (mrc != 0) {
      if (mrc == -1) {
        for (uint32_t i = 0; i < vfs_pages; i++)
          frame_free(virt_to_phys(vfs_img) + (uint64_t)i * FRAME_SIZE);
      }
      process_free(pid);
      return -ENOEXEC;
    }
    vfs_img = 0;
    vfs_pages = 0;
  } else if (v2_map_image(as, &f, fsize) != 0) {
    fat16_close(&f);
    process_free(pid);
    return -ENOEXEC;
  } else {
    fat16_close(&f);
  }
  /* Main-stack region (the 64 KiB guard below stays a hole).  S3: demand
     materializes every stack page on first touch, so the loader only
     creates the region -- the old eager top-64-KiB commit is gone (the
     design's "committed on load: IMAGE only"). */
  if (vm_region_insert(as, USER_MAIN_STK_LIMIT_V2, USER_MAIN_STK_SIZE,
                       VM_PROT_READ | VM_PROT_WRITE, VMK_STACK,
                       VM_MAP_PRIVATE, 0, 0) != 0) {
    uart_puts("v2 loader: stack region insert failed\n");
    process_free(pid);
    return -ENOMEM;
  }
  /* P2.5 (S5 flip): the heap slot, demand-zero (the user malloc's arena). */
  if (v2_insert_heap(as) != 0) {
    process_free(pid);
    return -ENOMEM;
  }

  /* P5 S5 (D4.1): spawn_ex fd semantics -- after a successful image load
     (a load failure must not leak the reopened fd references) and before
     the child is made runnable (process_set_entry below).  -EBADF fails
     the whole spawn atomically and releases the child slot. */
  if (ex && spawn_ex_apply_fds(child, parent, ex) != 0) {
    process_free(pid);
    return -EBADF;
  }

  /* M2 stdio: after ALL fd inheritance (spawn2's pipe wiring above and
     spawn_ex's copy+map+sweep here), give every unassigned stdio slot a real
     /dev/console file object.  This runs with caller_pid == -1 (boot wave, no
     parent) too: the old fd-0-only /dev/null block was wiped by
     spawn_ex_apply_fds, and fd 1/2 were never assigned at all when there was
     no parent -- exactly the shape Mono's Console ctor rejects.  Compat
     only: this function sets PROC_FLAG_LINUX_ABI further below, so the
     decision is passed in (is_elf && !elf_native) rather than read off the
     PCB. */
  child_ensure_console_stdio(child, is_elf && !elf_native);

#ifdef __x86_64__
  /* GB-068 follow-on: the stack is a DEMAND-ZERO region (VM_MAP_PRIVATE with
     phys 0, inserted above), so its pages exist logically but not physically.
     enter_user_space copies the 296-byte initial frame into the user stack FROM
     KERNEL MODE (`rep movsq` to gs:[24]-320), and a kernel-mode write cannot be
     demand-paged -- there is no user trap to service. Measured: after fixing
     target_sp to the real stack top, the frame copy faulted at CR2=0x17FFFFFED0
     (the last page of the stack, 0x18 into the copy) and triple-faulted the CPU.
     vm_touch materializes the pages so the kernel may write them directly, which
     is exactly what this contract needs. The v1 path never hit this because it
     maps the whole 32 MB region up front.
     Touch a full page below the top: the frame window is [TOP-320, TOP). */
  /* GB-068 follow-on 2: ONE page is not enough. -d int capture of the reset
     showed the actual triple fault:
       v=0e e=0002 i=0 cpl=0 IP=0008:700349ca SP=0010:17fffff9f0 CR2=17fffff9e8
     IP 700349ca is `call get_cpuid` -- a CALL pushes its return address, and with
     SP already at 0x17fffff9f0 the push writes exactly CR2. So the KERNEL was
     running on the user stack, ~0x600 below the top, and descended onto a
     demand-zero page it cannot fault in from CPL=0: #PF -> #DF -> triple fault ->
     QEMU reboot. That is the 195-reboot loop.
     The resume tail legitimately uses the user stack for the frame window and for
     frames pushed before the iretq, so map the whole guard-sized span up front
     rather than the single page the frame itself needs. USER_MAIN_STK_GUARD is
     64 KiB and the region below it stays demand-zero. */
  if (child->as &&
      vm_touch(child, USER_MAIN_STK_TOP_V2 - USER_MAIN_STK_GUARD,
               USER_MAIN_STK_GUARD, /*write=*/1) != 0) {
    uart_puts("v2 loader: stack prefault failed\n");
    process_free(pid);
    return -ENOMEM;
  }
  if (is_elf && !elf_native) {
    /* GB-013: the ELF mapper set the runtime entry (base+e_entry).  Mark the
       process Linux-ABI so its x86_64 syscall traps route to the compat table
       (GB-014).  Only the COMPAT track gets this flag: a native dynamically
       linked program (PT_INTERP) uses HobbyOS syscalls, and marking it would
       send every call through the Linux table. */
    child->abi_flags |= PROC_FLAG_LINUX_ABI;
    /* GB-078 (2026-10-21): a Linux program reads its arguments from the STACK,
       per the SysV AMD64 process-initialization contract: at _start %rsp points
       at argc, with argv[], a NULL, envp[], a NULL, and the auxv pairs above it.
       This kernel never wrote that block -- argv lived only in the PCB
       (proc_set_argv_array), which a HobbyOS program reaches via sys_readargv and
       a musl binary cannot see. Measured: a real static-pie probe entered at
       USER_IMG_BASE+0x1c18 and faulted at VA=0x1800000008, i.e. %rsp+0x10 (the
       argv[0] slot), in a HOLE -- eight bytes above the top of the stack region.
       So: lay the block down and point %rsp at argc. The stack is already
       prefaulted above, and vm_kwrite self-validates each page, so this is a
       placement rather than an allocation. */
    /* GB-164: one helper owns the whole block (argv/envp from the PCB blobs,
       auxv, %rsp).  Two measured walls live in its comment: musl needs
       AT_RANDOM (GB-163) and a real program needs its own argv/envp (Doom's
       "-iwad" and DISPLAY). */
#ifdef GB199_NO_AUXV
    /* GB-199 falsifier: enter the same interpreter with no argc/argv/envp/auxv.
       The jump must then fault at a named address (the gate builds this with
       GB199_NO_AUXV=1); it is never a shipped configuration. */
    if (elf_interp_base) {
      uart_puts("GB199-NOAUXV: startup stack omitted for the entered interpreter\n");
      process_set_entry(pid, elf_entry, USER_MAIN_STK_TOP_V2);
    } else
#endif
    int sbr = compat_stack_block(child, pid, elf_entry, elf_exe_entry, elf_phdr,
                                 elf_phnum, elf_interp_base, filename);
    if (sbr != 0) {
      uart_puts(sbr == -E2BIG ? "v2 loader: startup block: env has more than COMPAT_MAX_ENV entries (E2BIG)\n"
                              : "v2 loader: startup block write failed\n");
      process_free(pid);
      return sbr == -E2BIG ? -E2BIG : -EFAULT;
    }
  } else if (is_elf) {
    /* Native track (static ET_DYN or PT_INTERP): arguments come from the PCB
       via SYS_GETARGS, not from an auxv block, so the stack is plain top-of-
       stack.  The interpreter (if any) starts at interp_base + its e_entry and
       reads struct hb_start at USER_START_BASE; the kernel passes no registers. */
    process_set_entry(pid, elf_entry, elf_sp);
  } else {
    process_set_entry(pid, USER_IMG_BASE, USER_MAIN_STK_TOP_V2 - 8);
  }
#else
  if (is_elf)
    process_set_entry(pid, elf_entry, elf_sp);
  else
    process_set_entry(pid, USER_IMG_BASE, USER_MAIN_STK_TOP_V2);
#endif
  {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "v2 loader: PID=");
    kl_i(&kl, (long)pid);
    kl_s(&kl, " entry=");
    kl_hex(&kl, (unsigned long)(is_elf ? elf_entry : USER_IMG_BASE));
    kl_s(&kl, " sp=");
    kl_hex(&kl, (unsigned long)USER_MAIN_STK_TOP_V2);
    kl_s(&kl, " resident=");
    kl_i(&kl, (long)as->resident_frames);
    kl_s(&kl, " tables=");
    kl_i(&kl, (long)as->table_frames);
    /* GB-138 (clause 2): prove the Linux-ABI flag at runtime, not by trusting the
       source.  An ELF member shows PROC_FLAG_LINUX_ABI (0x1) set; a native .bin
       shows 0 -- so a W0 gate can read the flag straight from the log instead of
       re-deriving whether the member went through elf_loader_load. */
    kl_s(&kl, " abi=");
    kl_hex(&kl, (unsigned long)child->abi_flags);
    /* M0 freeze: which track the ELF took, and where the interpreter landed
       (0 = none).  Read straight from the loader's report, so a gate never has
       to re-derive whether PT_INTERP was honoured. */
    kl_s(&kl, " native=");
    kl_i(&kl, (long)elf_native);
    kl_s(&kl, " interp=");
    kl_hex(&kl, (unsigned long)elf_interp_base);
    kl_s(&kl, "\n");
    kl_emit(&kl);
  }

  /* L9 (prefetch): with the process runnable (process_set_entry above),
     hand the rest of a large image to a background loader kernel task.
     Self-gating (image-size threshold) + non-fatal when the spawn fails
     (slot / block pressure): the demand path still carries the image. */
  vm_image_prefetch_autostart(as);
  return pid;
}

/* The spawn2/v1-compat entry (spawn2's worker path): unchanged contract
 * (child pid or -1).  The v2 loader body above reports negative errnos
 * for spawn_ex; fold them back to the historical -1 here. */
int load_and_run_program_v2(const char* filename, int stdin_fd,
                            int stdout_fd, int stderr_fd, int caller_pid,
                            const char *args) {
  /* GB-072 remainder / GB-067 unblocker: one arrival line per wave program.
   * A program that runs and a program that never loaded are otherwise the same
   * console silence, which is what made earlier re-stage probes unreadable.
   * Printed before and after the load so a failure to arrive is visible too.
   * GB-082: each line is built with kline and emitted as ONE uart_puts so it
   * cannot be fused mid-line with another core's record on SMP. */
  {
    struct kline k; kl_init(&k);
    kl_s(&k, "[WAVE-TRY] ");
    kl_s(&k, filename ? filename : "(null)");
    kl_c(&k, '\n');
    kl_emit(&k);
  }
  int r = load_v2_internal(filename, stdin_fd, stdout_fd, stderr_fd,
                           caller_pid, args, 0);
  {
    struct kline k; kl_init(&k);
    kl_s(&k, "[ARRIVED] ");
    kl_s(&k, filename ? filename : "(null)");
    kl_s(&k, r < 0 ? " rc<0\n" : " rc>0\n");
    kl_emit(&k);
  }
  return r < 0 ? -1 : r;
}

/* P5 S5 (D4, row 86): the spawn_ex loader (both arch spawn_ex workers call
 * this).  Returns the child pid or -errno: -ENOENT (no image), -ENOEXEC
 * (bad image), -EBADF (illegal fdmap, atomic), -EAGAIN (slot/AS pressure),
 * -ENOMEM (frames/regions).  The caller's parked WAIT_SPAWN context is
 * released by the caller's spawn worker with this value. */
int load_and_run_spawn_ex(const struct ho_spawn_ex *ex) {
  if (!ex)
    return -EINVAL;
  return load_v2_internal(ex->filename, -1, -1, -1, ex->caller_pid, 0, ex);
}

/**
 * SYS_EXEC: replace the CURRENT process's image with a program loaded from
 * disk, preserving its pid, fd table, cwd and stack (POSIX exec semantics).
 *
 * The process is running when this runs, so the new image is read over the
 * old one IN PLACE in the process's existing physical region (nothing needs
 * re-mapping); the trap frame's ELR is redirected to USER_VIRT_BASE so the
 * syscall return enters the new program. On success this never returns to
 * the caller; on failure the caller continues running with errno set.
 *
 * Returns 0 on success (i.e. the new image was installed and the saved
 * frame now points at it), or a negative errno (-ENOENT, -ENOEXEC) leaving
 * the current program intact.
 */
int process_exec_current(struct trap_frame *tf, const char *path,
                         const char *args, const char *new_name,
                         const char *env, int envc,
                         const char *argvblob, int argc) {
  struct process *cur = current_process();
  if (!cur)
    return -EINVAL;
  if (!path)
    return -EINVAL;

  /* P1 (D7): cwd and address space are group state; exec replaces the
     group's image.  P5 (D3.4): from a secondary thread (or with live
     siblings) POSIX requires every other thread to die first -- the
     caller survives as the new single-threaded image. */
  struct process *grp = process_group(cur);

  /* Resolve a relative path against the process cwd (which the shell
     keeps as e.g. "/" or "/subdir" — no trailing slash). */
  char abs[VFS_PATH_MAX];
  int al = 0;
  if (path[0] == '/') {
    for (al = 0; path[al] && al < VFS_PATH_MAX - 2; al++) abs[al] = path[al];
  } else {
    int cl = 0;
    for (; grp->cwd[cl] && cl < VFS_PATH_MAX - 2; cl++) abs[cl] = grp->cwd[cl];
    if (cl > 0 && abs[cl - 1] != '/') abs[cl++] = '/';
    for (int pi = 0; path[pi] && cl < VFS_PATH_MAX - 2; pi++, cl++) abs[cl] = path[pi];
    al = cl;
  }
  abs[al] = '\0';

  struct file f;
  uint8_t *vfs_img = 0;
  uint32_t vfs_len = 0, vfs_pages = 0;
  int vfs_rc = fs_read_image(abs, &vfs_img, &vfs_len, &vfs_pages);
  if (vfs_rc < 0)
    return (vfs_rc == -EACCES || vfs_rc == -ENOEXEC || vfs_rc == -ENOMEM)
               ? vfs_rc
               : -ENOENT;

  uint32_t fsize = 0;
  if (vfs_rc == 1) {
    fsize = vfs_len;
  } else {
    if (fat16_open(abs, &f) != 0)
      return -ENOENT;
    fsize = f.fat16.entry.file_size;
    if (fsize == 0) {
      fat16_close(&f);
      return -ENOENT;
    }
  }
  if (fsize > (uint32_t)(grp->as ? USER_IMG_SIZE : MAX_PROGRAM_SIZE)) {
    if (vfs_rc == 1) {
      for (uint32_t i = 0; i < vfs_pages; i++)
        frame_free(virt_to_phys(vfs_img) + (uint64_t)i * FRAME_SIZE);
    } else {
      fat16_close(&f);
    }
    return -ENOEXEC;
  }

  /* D3.4: past this point the image replaces the old one, so the other
     threads must already be gone (their next tick would execute clobbered
     memory).  A later load failure leaves the caller single-threaded on
     the old image -- documented deviation from "no state change". */
  if (cur->is_thread || grp->live_threads > 1)
    process_exec_terminate_siblings(grp, cur);

  /* P2.5 (S5 flip): v2 exec -- replace the group's AS with a fresh one
     holding the new image (fresh frames at USER_IMG_BASE + the main-stack
     reserve) and redirect the live trap frame. */
  if (grp->as) {
    vm_arch_restore_kernel();
    process_vfork_release(grp); /* C1-thr: a vfork child gives the memory back */
    struct addr_space *old = grp->as;
    grp->as = 0;
    vm_as_teardown(old);
    struct addr_space *nas = vm_as_create((uint64_t)grp->pid);
    if (!nas) {
      if (vfs_rc == 1) {
        for (uint32_t i = 0; i < vfs_pages; i++)
          frame_free(virt_to_phys(vfs_img) + (uint64_t)i * FRAME_SIZE);
      } else {
        fat16_close(&f);
      }
      return -ENOMEM;
    }
    uint64_t exec_entry = USER_IMG_BASE;
    uint64_t exec_sp =
#ifdef __x86_64__
        USER_MAIN_STK_TOP_V2 - 8;
#else
        USER_MAIN_STK_TOP_V2;
#endif
    int is_elf = (vfs_rc == 1 && fsize >= 4 && vfs_img[0] == 0x7f &&
                  vfs_img[1] == 'E' && vfs_img[2] == 'L' && vfs_img[3] == 'F');
    if (vfs_rc == 1 && is_elf) {
      struct elf_load_info elf_info;
      int erc = elf_loader_load_image(nas, vfs_img, fsize, ELF_LOAD_NATIVE,
                                      &elf_info);
      for (uint32_t i = 0; i < vfs_pages; i++)
        frame_free(virt_to_phys(vfs_img) + (uint64_t)i * FRAME_SIZE);
      if (erc != 0) {
        vm_as_teardown(nas);
        return erc;
      }
      exec_entry = elf_info.entry;
      exec_sp = elf_info.sp;
    } else if (vfs_rc == 1) {
      int mrc = v2_map_image_buf(nas, vfs_img, fsize, vfs_pages);
      if (mrc != 0) {
        if (mrc == -1) {
          for (uint32_t i = 0; i < vfs_pages; i++)
            frame_free(virt_to_phys(vfs_img) + (uint64_t)i * FRAME_SIZE);
        }
        vm_as_teardown(nas);
        return -ENOEXEC;
      }
    } else {
      if (v2_map_image(nas, &f, fsize) != 0) {
        fat16_close(&f);
        vm_as_teardown(nas);
        return -ENOEXEC;
      }
      fat16_close(&f);
    }
    if (vm_region_insert(nas, USER_MAIN_STK_LIMIT_V2, USER_MAIN_STK_SIZE,
                         VM_PROT_READ | VM_PROT_WRITE, VMK_STACK,
                         VM_MAP_PRIVATE, 0, 0) != 0) {
      vm_as_teardown(nas);
      return -ENOMEM;
    }
    if (v2_insert_heap(nas) != 0) {
      vm_as_teardown(nas);
      return -ENOMEM;
    }
    int vi;
    for (vi = 0; new_name && new_name[vi] && vi < 31; vi++)
      cur->name[vi] = new_name[vi];
    cur->name[vi] = '\0';
    /* The executable path /proc/self/exe answers: `abs` is already resolved
       against the caller's cwd.  Set on the caller and the group anchor so a
       thread that exec'd does not leave the leader with the old path. */
    set_exe_path(cur, abs);
    if (grp != cur) set_exe_path(grp, abs);
    for (vi = 0; args && args[vi] && vi < HO_FLAT_ARGS_LEN - 1; vi++)
      cur->args[vi] = args[vi];
    cur->args[vi] = '\0';
    grp->as = nas;
    vm_arch_switch(nas);
    grp->heap_brk = USER_HEAP_BASE_V2;
    grp->anon_map_count = 0;
    /* Exec resets the TLS register state: the incoming image has NOT
       installed a TLS block, and a fork-inherited foreign TP (the parent
       shell's image) must not leak into it -- otherwise the new program's
       lazy __errno_location() sees TP != 0, skips its install, and its
       first errno store lands at [old image's TLS + offset], a hole in
       the new image (observed: mkdir killed writing errno=EEXIST at
       0x100002C3D0 after fork+exec from the shell). */
    grp->tls_base = 0;
#ifdef __x86_64__
    /* cp P1: and the user GS base (Linux exec starts the image with gsbase
       0).  The caller is the running thread, so clear the live
       KERNEL_GS_BASE as well -- the image is entered from this trap. */
    grp->gs_base = 0;
    (void)process_set_user_gs(cur, 0);
#endif
    /* P5 (D3.1-D3.3): the same success-path apply as the v1 tail --
       environment, signal-state reset, FD_CLOEXEC sweep. */
    process_exec_apply(grp, env, envc);
    /* P5 (D3-order): install the pre-load marshalled argv[] blob. */
    proc_set_argv_array(grp, argvblob, argc);
    tf->elr = exec_entry;
    grp->context[33] = exec_sp;
    /* M6/L36: the frame's lr slot must name the NEW image's stack, not the
       pre-exec stack (restore_context resumes from context[30]; a signal at
       the first resume would otherwise plant around the old SP). */
    grp->context[30] = grp->context[33];
    arch_set_user_sp(grp->context[33]);
#ifdef __x86_64__
    /* GB-068 follow-on, exec flavour: the spawn loader pre-materializes the
       top USER_MAIN_STK_GUARD of the fresh stack because the x64 resume
       path runs ON the user stack at CPL0 and cannot demand-page it; the
       exec path did not.  The exec'd image's start-up frame sits below the
       argv/env strings, so a big enough environment (the IceWM session's:
       DISPLAY, FONTCONFIG_FILE, PATH, ...) put RSP on the second page:
       -d int showed  v=0e cpl=0 SP=17fffff000 CR2=17ffffeff8 -> #DF ->
       triple fault (`ls` in a shell under HBHOST rebooted the VM). */
    if (vm_touch(grp, USER_MAIN_STK_TOP_V2 - USER_MAIN_STK_GUARD,
                 USER_MAIN_STK_GUARD, /*write=*/1) != 0)
      uart_puts("v2 exec: stack prefault failed\n");
#endif
    tf->regs[0] = 0;
    /* L9 (prefetch): same background-load hand-off as the spawn loaders
       (self-gating; non-fatal when the spawn fails). */
    vm_image_prefetch_autostart(grp->as);
    return 0;
  }

  uint64_t base = grp->user_phys_base;

  /* Zero image + bss [0, MAX_PROGRAM_SIZE) so the new program starts
     with clean bss (spawn gets a freshly-allocated region; exec reuses).
     The stack lives near the TOP of the 32MB region, untouched here. */
  volatile uint8_t *zp = (volatile uint8_t *)phys_to_virt(base);
  for (uint32_t z = 0; z < MAX_PROGRAM_SIZE; z++)
    zp[z] = 0;

  int n = 0;
  if (vfs_rc == 1) {
    for (uint32_t i = 0; i < vfs_len; i++) zp[i] = vfs_img[i];
    for (uint32_t i = 0; i < vfs_pages; i++)
      frame_free(virt_to_phys(vfs_img) + (uint64_t)i * FRAME_SIZE);
    n = (int)vfs_len;
  } else {
    n = fat16_read(&f, phys_to_virt(base), MAX_PROGRAM_SIZE);
    fat16_close(&f);
  }
  if (n <= 0)
    return -ENOENT;
  __builtin___clear_cache((char *)phys_to_virt(base), (char *)phys_to_virt(base) + n);

  int i;
  for (i = 0; new_name && new_name[i] && i < 31; i++)
    grp->name[i] = new_name[i];
  grp->name[i] = '\0';
  set_exe_path(grp, abs);
  for (i = 0; args && args[i] && i < HO_FLAT_ARGS_LEN - 1; i++)
    grp->args[i] = args[i];
  grp->args[i] = '\0';

  /* Exec resets the address-space state: fresh heap top, no anonymous
     mappings (the new image's data/bss start at the load cap), and NO TLS
     register: a fork-inherited foreign TP would defeat the new image's
     lazy/crt0 TLS install (same 0x2C3D0-class errno-hole as the v2 path). */
  grp->tls_base = 0;
#ifdef __x86_64__
  grp->gs_base = 0; /* cp P1: v1 images are native; never a user GS */
#endif
  grp->heap_brk = USER_HEAP_BASE;
  grp->anon_map_count = 0;
  for (int i = 0; i < USER_ANON_MAX_REGS; i++) {
    grp->anon_maps[i].addr = 0;
    grp->anon_maps[i].len = 0;
  }

  /* P5 (D3.1-D3.3): the new environment, the signal-state reset and the
     FD_CLOEXEC sweep -- all success-path only. */
  process_exec_apply(grp, env, envc);

  /* P5 (D3-order): install the pre-load marshalled argv[] blob; empty
     leaves crt0 on its name+flat-args fallback. */
  proc_set_argv_array(grp, argvblob, argc);

  /* Redirect the running process into the fresh image. regs[0]=0 is the
     exec() success return that the new program never actually reads. */
  tf->elr = USER_VIRT_BASE;
  tf->regs[0] = 0;
  return 0;
}

/* --- SYS_GETARGV plumbing (see process.h struct process.eargv) --- */

/* Split a flat, space-separated args string into the process's argv blob,
 * with the same whitespace semantics as user-space parse_args().  Used at
 * spawn time so every spawned program exposes a positional-parameter
 * array (argv[0] is prepended by the caller: the binary name). */
void proc_split_argv(struct process *p, const char *args) {
  p = process_group(p); /* P1 (D7): the argv blob is group state */
  int narg = 0;
  int pos = 0;
  p->eargc = 0;
  p->eargv[0] = '\0';
  const char *s = args ? args : "";
  while (*s && narg < HO_EXEC_MAX_ARGS) {
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')
      s++;
    if (!*s)
      break;
    while (*s && *s != ' ' && *s != '\t' && *s != '\n' && *s != '\r'
           && pos < HO_EXEC_ARGV_LEN - 1) {
      p->eargv[pos++] = *s++;
    }
    if (pos < HO_EXEC_ARGV_LEN)
      p->eargv[pos++] = '\0';
    narg++;
  }
  if (pos < HO_EXEC_ARGV_LEN)
    p->eargv[pos] = '\0';
  p->eargc = narg;

}

/* P2.5 (S5): is [addr, addr+len) readable (write=0) / writable (write=1)
 * caller user space?  A v2 process answers to the address-space walk --
 * vm_range_ok demand-commits the pages (S2 semantics), so a raw access
 * after this check is safe; v1 keeps the flat-window test. */
static int pl_user_ok(struct process *p, uint64_t addr, uint64_t len,
                      int write) {
  if (len == 0)
    len = 1;
  if (p && p->as)
    return vm_range_ok(p, addr, len, write) == 0;
  if (addr < USER_VIRT_BASE || addr + len - 1 >= USER_VIRT_BASE + USER_REGION_SIZE)
    return 0;
  return 1;
}

/* Copy a NUL-terminated user string into kernel memory with full bounds
 * checking (mirrors the static u_strcpy in each trap.c). Returns 1 on
 * success (dst NUL-terminated), 0 on bad/out-of-range pointer. */
static int pl_strcpy(struct process *p, const char *src, char *dst, int cap) {
  if (!src || cap <= 1)
    return 0;
  int i = 0;
  for (;;) {
    if (i >= cap - 1)
      break;
    /* Validate + materialize the page holding src[i] before the raw load
       below (a raw user deref must never fault the kernel).  Deliberately
       NOT the whole cap up front: a short string that starts near the TOP
       of a mapped region (a user-stack argv element can sit ~0x240 below
       the stack top, and the w6-run 64->4096 cap bump made the old
       pl_user_ok(src, cap) reach past the region end) was judged
       unreadable and silently dropped -> the exec'd program lost that
       argument (w8-torture: TORTURE exec child argv[2] dropped, child
       exits the 7-default instead of 10..17).  Per-page validation reads
       exactly the bytes copied. */
    if (!pl_user_ok(p, ((uint64_t)&src[i]) & ~0xFFFULL, 1, 0))
      return 0;
    char c = src[i];
    dst[i] = c;
    if (c == 0)
      return 1;
    i++;
  }
  dst[i] = '\0';
  return 1;
}

/* Copy a caller-space argv[] array into a kernel blob BEFORE exec replaces
 * the image (P5 D3-order fix: the elements live in the OLD image and are
 * clobbered by the load, so they must be read early).  Layout matches the
 * process argv blob (NUL-separated, 63-char elements, <= max entries).
 * argv may be NULL; a bad element stops the copy (the caller falls back to
 * name + flat args, as before).  Always returns 0; *count_out gets the
 * number of elements captured. */
int proc_marshal_argv(struct process *p, char *const *argv, char *dst, int cap,
                      int *count_out) {
  if (!dst || !count_out || cap <= 0)
    return -1;
  p = process_group(p);
  *count_out = 0;
  dst[0] = '\0';
  if (!argv)
    return 0;
  int pos = 0;
  for (int ai = 0; ai < HO_EXEC_MAX_ARGS; ai++) {
    /* Validate the array slot itself before the raw load below. */
    if (!pl_user_ok(p, (uint64_t)(argv + ai), sizeof(char *), 0))
      break;
    if (argv[ai] == 0)
      break;
    /* w6-run: one argv element can be a whole shell command line (make
     * runs recipe lines via `sh -c '<line>'`, one long argv[2]); the
     * original 64-byte cap truncated it to 63 chars and in-OS build
     * commands died with "no input files".  Per-arg cap = HO_EXEC_ARGV_LEN
     * (4096): the S2 kernel link line (~59 objects -> ~1.3 KB) is a single
     * argv element; the whole blob stays bounded by the same constant. */
    char one[HO_EXEC_ARGV_LEN];
    if (!pl_strcpy(p, (const char *)argv[ai], one, sizeof one))
      break;
    if (pos >= cap - 1)
      break;
    for (int k = 0; one[k] && pos < cap - 1; k++)
      dst[pos++] = one[k];
    if (pos < cap)
      dst[pos++] = '\0';
    (*count_out)++;
  }
  if (pos < cap)
    dst[pos] = '\0';
  return 0;
}

/* Install a marshalled argv blob (proc_marshal_argv) as group state; runs
 * on the exec success path.  argv may be NULL/empty (leaves eargc == 0 so
 * crt0 falls back to name+args). */
int proc_set_argv_array(struct process *p, const char *blob, int count) {
  p = process_group(p); /* P1 (D7): the argv blob is group state */
  p->eargc = 0;
  p->eargv[0] = '\0';
  if (!blob || count <= 0)
    return 0;
  int pos = 0;
  for (int k = 0; k < count && pos < HO_EXEC_ARGV_LEN - 1; k++) {
    while (pos < HO_EXEC_ARGV_LEN - 1 && blob[pos]) {
      p->eargv[pos] = blob[pos];
      pos++;
    }
    if (pos < HO_EXEC_ARGV_LEN - 1) {
      p->eargv[pos] = '\0';
      pos++;
    }
  }
  p->eargv[pos] = '\0';
  p->eargc = count;
  return 0;
}

/* Syscall 64 (SYS_GETARGV): read the process's positional parameters.
 * idx == -1 returns the argument count (>= 0).  idx >= 0 copies the
 * idx-th argument (NUL-terminated) into buf (size bytes) and returns the
 * number of bytes copied (excluding the NUL), or -1 when idx is out of
 * range. */
int sys_readargv(struct process *p, int idx, char *buf, int size) {
  p = process_group(p); /* P1 (D7): the argv blob is group state */
  if (!p)
    return -1;
  if (idx == -1)
    return p->eargc;
  if (idx < 0 || idx >= p->eargc)
    return -1;
  int pos = 0;
  for (int ai = 0; ai < idx; ai++) {
    while (pos < HO_EXEC_ARGV_LEN && p->eargv[pos])
      pos++;
    if (pos < HO_EXEC_ARGV_LEN)
      pos++; /* skip the NUL */
  }
  int len = 0;
  while (pos + len < HO_EXEC_ARGV_LEN && p->eargv[pos + len])
    len++;
  if (len == 0)
    return -1;
  if (size <= 0)
    return len;
  int n = len < size - 1 ? len : size - 1;
  for (int i = 0; i < n; i++)
    buf[i] = p->eargv[pos + i];
  if (n > 0)
    buf[n] = '\0';
  return n;
}
