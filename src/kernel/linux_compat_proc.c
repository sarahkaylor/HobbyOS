/*
 * src/kernel/linux_compat_proc.c — the Linux-ABI process / identity / stat /
 * signal subsystem (docs/linux-abi.md §6/§8, gaming.md §2.2 #2).
 *
 * WHAT THIS FILE OWNS
 * -------------------
 * Exactly one array, l_tab_proc[], whose entries answer the numbers a Linux
 * program asks about *itself*: signal dispositions and masks, identity of its
 * files, resource limits, and the kernel's notion of time and memory.  The
 * dispatch contract (return 1 after writing tf->regs[0], 0 = "not mine") lives
 * in src/include/linux_compat.h; the numbers come from linux_syscall.h.
 *
 * Nothing here allocates, blocks, or reaches into another process's address
 * space.  Every user pointer goes through l_copy_from_user / l_copy_to_user /
 * l_copy_cstr, so a bogus pointer is -EFAULT, never a kernel fault.
 *
 * SIGNALS — WHAT IS REAL AND WHAT IS NOT (read this before trusting a row)
 * -----------------------------------------------------------------------
 * The kernel already has a signal implementation (process_sigaction,
 * process_signal, process_signal_deliver, process_sigreturn in process.c, used
 * by SIGTEST.BIN).  This file does NOT reimplement it; it MARSHALS the Linux
 * syscall's 32-byte struct sigaction (NOT the 152-byte userspace one — see the
 * layout note above l_proc_rt_sigaction) into the kernel's 40-byte struct
 * ho_sigaction and calls the native path.  That gives us, today, for free:
 *
 *   - disposition storage per process group (rt_sigaction) including the
 *     sa_restorer the native delivery engine needs to return from a handler;
 *   - real delivery: a raised SIGINT/SIGTERM/SIGPIPE/SIGHUP/SIGCHLD is planted
 *     as the native HOS3 frame on the guest stack, the guest handler runs with
 *     rdi = signum, and the musl restorer's `mov $15,%rax; syscall` lands in
 *     this file's rt_sigreturn, which calls process_sigreturn() and resumes the
 *     interrupted context.  The probe proves that round trip.
 *
 *   - the native engine can only DELIVER a few numbers (sig_deliverable() in
 *     process.c excludes SIGILL/ABRT/BUS/SEGV/USR1/USR2/STOP); the rest are
 *     stored and silently deferred.  Documented, not hidden.
 *
 * What is *storage only* (honest TODO, needs kernel work outside this lane's
 * file set — process.h has no field for either):
 *
 *   - the signal MASK (rt_sigprocmask).  It round-trips correctly here but the
 *     delivery engine does not consult it, so a blocked signal can still be
 *     delivered.  Single-threaded programs (Doom) block nothing that they then
 *     rely on being deferred; a program that does would see an early handler.
 *   - sigaltstack.  Stored and returned; delivery always uses the normal stack
 *     (SA_ONSTACK is not honoured).
 *   - SA_SIGINFO.  The native frame carries signum in rdi only; the
 *     (signo, siginfo_t*, ucontext_t*) form receives garbage in rsi/rdx.  A
 *     handler that reads siginfo must not be installed until the frame engine
 *     grows a Linux-shaped ucontext.
 *   - per-thread masks (docs §8 asks for per-thread): the table below is keyed
 *     by pid, and a thread has its own pid, so it is per-thread by accident of
 *     the native clone model — but the delivery engine delivers per GROUP.
 *
 * STAT — why it is not a FAT16 re-implementation
 * ----------------------------------------------
 * fs.c already resolves both an fd and a path to FAT16 metadata and fills a
 * native struct k_stat (st_ino synthesized from the dirent's sector/offset,
 * mode from the attribute byte, REAL size, real FAT mtime).  This file
 * translates that into the 144-byte Linux layout, so the two ABIs can never
 * disagree about a file's size — and Doom's WAD is opened, seeked and read by
 * size, while libX11 fstats its sockets and musl's stdio probes its files.
 *
 * JOB CONTROL / NICE / AFFINITY — WHAT IS MODELLED
 * -----------------------------------------------
 * The PCB has a pid, a parent_pid and a group anchor (tgid); it has no pgid,
 * no session, no nice value and no CPU mask, and this lane may not add fields
 * to process.h.  Each handler below therefore translates onto the anchor and
 * reports what is TRUE of this kernel instead of inventing state:
 *
 *   getpgid/getsid     the group anchor's pid (sid == pgid here).
 *   setpgid(0,0)       success — every process is already its own anchor.
 *   setpgid(other)     -EPERM; joining a group is not expressible.
 *   setsid             -EPERM; Linux's own refusal for a group leader.
 *   getpriority        nice 0 (raw 20) for every target.
 *   setpriority        non-negative nice accepted and ignored (a one-class
 *                      scheduler cannot honour it and it can never be a
 *                      correctness failure); negative nice is -EPERM.
 *   sched_getaffinity  the online CPU set, 8 bytes written, the caller's whole
 *                      128-byte buffer zeroed first (see the handler).
 *   sched_setaffinity  accepted, not enforced: the scheduler has no per-process
 *                      mask, and affinity is a hint.
 *   prctl              PR_SET/GET_NAME, PR_SET/GET_DUMPABLE, PR_SET/GET_PDEATHSIG
 *                      (see the handler for exactly how much each one does).
 */
#include "linux_compat.h"
#include "sig_trace.h"

#include <stdint.h>

#include "arch/trap.h"
#include "errno.h"
#include "frame.h"
#include "fs.h"
#include "kline.h"
#include "linux_layout.h"
#include "linux_compat_sysfs_drm.h"
#include "linux_syscall.h"
#include "lock.h"
#include "process.h"
#include "timer.h"
#include "vm.h"
#include "vfs.h" /* cp/exec: VFS_PATH_MAX */
#include "tmpfs.h"
#include "ext2_vfs.h"
#include "linux_exec.h"
#include "linux_compat_cred.h"
#include "linux_compat_ns.h"
#include "linux_compat_seccomp.h"
#include "linux_compat_procfs.h"

/* The layouts this file writes into guest memory.  A drift here corrupts a
   struct the guest then trusts, so lock them at compile time (docs §6, and the
   measurements on this workstation that the probe's differential run repeats).
   linux_sigaction_t is the USERSPACE struct (what libX11's <signal.h> declares,
   152 B); rt_sigaction's own argument is the 32-byte kernel form declared just
   above its handler — both are asserted, because getting either wrong is
   silent. */
#ifdef LINUX_LAYOUT_ARM64
typedef char l_proc_stat_size_assert[sizeof(linux_stat_t) == 128 ? 1 : -1];
#else
typedef char l_proc_stat_size_assert[sizeof(linux_stat_t) == 144 ? 1 : -1];
#endif
typedef char l_proc_sigaction_size_assert[sizeof(linux_sigaction_t) == 152 ? 1 : -1];
typedef char l_proc_stack_size_assert[sizeof(linux_stack_t) == 24 ? 1 : -1];

/* ---- helpers ------------------------------------------------------------ */

static void l_zero(void *dst, uint64_t n) {
  uint8_t *b = (uint8_t *)dst;
  for (uint64_t i = 0; i < n; i++) b[i] = 0;
}

/* The per-process slot for the compat-only state below.  Keyed by pid: a
   thread has its own pid, so a mask/sigaltstack set inside a thread stays
   there (Linux's per-thread semantics, by construction). */
static int l_slot(struct process *p) {
  if (!p) return -1;
  if (p->pid < 0 || p->pid >= MAX_PROCESSES) return -1;
  return p->pid;
}

static int l_ret(struct trap_frame *tf, int rc) {
  tf->regs[0] = (uint64_t)(int64_t)rc;
  return 1;
}

/* ---- compat-only per-process state --------------------------------------
 * process.h has no room for these (it is another lane's file), so they live
 * here as pid-indexed tables: MAX_PROCESSES entries, no allocation, no lock
 * needed for a naturally-aligned 64-bit store on this target.  See the header
 * comment for exactly how much of this the delivery engine honours today. */
static uint64_t l_sigmask[MAX_PROCESSES];

/* sa_flags per (pid, signal).  The native PCB stores handler/mask/restorer
   but not the flag word, and the compat delivery engine needs SA_ONSTACK and
   SA_SIGINFO to build a correct frame.  Keyed like everything else here. */
static uint32_t l_sigflags[MAX_PROCESSES][HO_SIG_MAX];

/* C1-thr: sa_mask per (group anchor, signal).  The native PCB never stored
   it (process_sigaction reports 0 for it), so a handler ran with only the
   interrupted mask: Wine's SIGUSR1 handler (sa_mask = the server block set)
   was protected only by the engine's old no-nesting rule, and a handler
   could not see its own signal blocked.  linux_compat_signal_deliver() ORs
   it (and the signal itself, unless SA_NODEFER) into the thread's mask. */
static uint64_t l_samask[MAX_PROCESSES][HO_SIG_MAX];

struct l_altstack_state {
  uint64_t ss_sp;
  uint64_t ss_size;
  int32_t ss_flags;
  int32_t in_use;
};
static struct l_altstack_state l_altstack[MAX_PROCESSES];

/* POSIX process group ID and session ID per group leader (host PID, 0 = self).
 * Inherited across fork() so forked children (e.g. Chrome Crashpad / daemons)
 * are NOT group leaders and can call setsid(2) / setpgid(2) per POSIX. */
static int l_pgid[MAX_PROCESSES];
static int l_sid[MAX_PROCESSES];

static int l_pgid_host(struct process *p) {
  struct process *g = process_group(p);
  if (!g || g->pid <= 0 || g->pid >= MAX_PROCESSES) return 0;
  int v = __atomic_load_n(&l_pgid[g->pid], __ATOMIC_ACQUIRE);
  return v > 0 ? v : g->pid;
}

static int l_sid_host(struct process *p) {
  struct process *g = process_group(p);
  if (!g || g->pid <= 0 || g->pid >= MAX_PROCESSES) return 0;
  int v = __atomic_load_n(&l_sid[g->pid], __ATOMIC_ACQUIRE);
  return v > 0 ? v : g->pid;
}

static int l_pid_in_caller_ns(struct process *caller, int hpid) {
  if (!caller || hpid <= 0) return 0;
  struct process *t = process_get_pcb(hpid);
  if (t && t->state != PROC_STATE_FREE) {
    int v = linux_ns_vpid_in_caller(caller, t);
    return v > 0 ? v : 0;
  }
  /* Original leader already reaped: visible in root pidns as hpid. */
  struct process *cg = process_group(caller);
  return (cg && linux_ns_getpid(caller) == cg->pid) ? hpid : 0;
}

/* --- accessors for linux_compat_thr.c's frame engine ---------------------
 * One file owns the state; the engine that builds Linux rt_sigframes asks. */
uint64_t linux_compat_sigmask_get(struct process *p) {
  int slot = l_slot(p);
  return slot < 0 ? 0 : l_sigmask[slot];
}

void linux_compat_sigmask_set(struct process *p, uint64_t mask) {
  int slot = l_slot(p);
  if (slot < 0) return;
  mask &= ~((1ull << (L_SIGKILL - 1)) | (1ull << (L_SIGSTOP - 1)));
  l_sigmask[slot] = mask;
}

int linux_compat_altstack_get(struct process *p, uint64_t *sp, uint64_t *size,
                              int *flags) {
  int slot = l_slot(p);
  if (slot < 0 || !l_altstack[slot].in_use) return -1;
  if (sp) *sp = l_altstack[slot].ss_sp;
  if (size) *size = l_altstack[slot].ss_size;
  if (flags) *flags = l_altstack[slot].ss_flags;
  return 0;
}

uint64_t linux_compat_samask_get(struct process *p, int sig) {
  int slot = l_slot(process_group(p));
  if (slot < 0 || sig <= 0 || sig >= HO_SIG_MAX) return 0;
  return l_samask[slot][sig];
}

/* H4-kglitch round 2 (H2-F2): a process the kernel creates from scratch
   (spawn_ex, the wave/XSTART loaders) starts with an empty signal mask, no
   sigaltstack and no SA_* flag words, as a Linux process started by a parent
   that blocks nothing does.  These arrays are indexed by pid slot and were
   never reset there, so the new process inherited the slot's last occupant:
   a Wine client that died with ntdll's server_block_set (SIGINT included)
   blocked.  p8launch spawn_ex()es `wine` onto such a slot from a session's
   5th relaunch on; wine forks the wineserver (fork copies the mask), and
   that server ignored `wineserver -k`'s SIGINT for 10.5 s until SIGKILL
   (linux_probe_sigmask via tools/cp/kglitch/sigmask-gate.sh).  fork and
   clone overwrite all of it afterwards (linux_compat_sig_fork/_clone).
   Called from process.c's fresh-PCB init for every new slot. */
void linux_compat_sig_slot_reset(struct process *p);
void linux_compat_sig_slot_reset(struct process *p) {
  int cs = l_slot(p);
  if (cs < 0) return;
  l_sigmask[cs] = 0;
  for (int i = 0; i < HO_SIG_MAX; i++) {
    l_sigflags[cs][i] = 0;
    l_samask[cs][i] = 0;
  }
  l_altstack[cs].ss_sp = 0;
  l_altstack[cs].ss_size = 0;
  l_altstack[cs].ss_flags = 0;
  l_altstack[cs].in_use = 0;
  __atomic_store_n(&l_pgid[cs], 0, __ATOMIC_RELEASE);
  __atomic_store_n(&l_sid[cs], 0, __ATOMIC_RELEASE);
  linux_cred_slot_reset(p);
  linux_ns_slot_reset(p);
  linux_seccomp_slot_reset(p);
}

/* C1-thr: a new THREAD (clone CLONE_THREAD) starts with its creator's signal
   mask -- Linux copies `blocked` in copy_process, and glibc 2.31's
   pthread_create relies on it (start_thread sets no mask).  It used to start
   with whatever the pid slot's previous occupant left: musl's pthread_exit
   blocks every signal before it exits, so a raw clone landing on that slot
   began with 0xFFFFFFFC7FFBFEFF and never took a tgkill (linux_probe_thr S5).
   Its sigaltstack is cleared (CLONE_VM without CLONE_VFORK, as Linux does).
   Called before the thread is READY. */
void linux_compat_sig_clone(struct process *creator, struct process *thr);
void linux_compat_sig_clone(struct process *creator, struct process *thr) {
  int ps = l_slot(creator), cs = l_slot(thr);
  if (ps < 0 || cs < 0) return;
  l_sigmask[cs] = l_sigmask[ps];
  l_altstack[cs].ss_sp = 0;
  l_altstack[cs].ss_size = 0;
  l_altstack[cs].ss_flags = 0;
  l_altstack[cs].in_use = 0;
  linux_cred_on_clone(creator, thr);
  linux_ns_on_clone(creator, thr);
  linux_seccomp_on_clone(creator, thr);
}

int linux_compat_sigflags_get(struct process *p, int sig) {
  /* Dispositions (and therefore their flags) are group state: a handler
     installed by one thread is entered by any thread, with that thread's
     stack rules.  Resolve the anchor before the pid lookup. */
  int slot = l_slot(process_group(p));
  if (slot < 0 || sig <= 0 || sig >= HO_SIG_MAX) return 0;
  return (int)l_sigflags[slot][sig];
}

/* The umask is process state in POSIX but a single kernel-wide value here:
 * every compat process is uid 0 and FAT16 carries no permission bits, so a
 * shared value changes no observable answer — it only has to round-trip. */
static uint32_t l_umask = 022;

/* cp/sys: fork() inherits the signal mask and alternate stack of the
   calling thread and the dispositions' flag words of its process (Linux
   copy_process; the handlers themselves are native PCB state, copied by
   linux_compat_fork_child).  Called before the child is READY. */
void linux_compat_sig_fork(struct process *parent, struct process *child);
void linux_compat_sig_fork(struct process *parent, struct process *child) {
  int ps = l_slot(parent), cs = l_slot(child);
  int gs = l_slot(process_group(parent));
  if (ps < 0 || cs < 0 || gs < 0) return;
  l_sigmask[cs] = l_sigmask[ps];
  for (int i = 0; i < HO_SIG_MAX; i++) l_sigflags[cs][i] = l_sigflags[gs][i];
  for (int i = 0; i < HO_SIG_MAX; i++) l_samask[cs][i] = l_samask[gs][i];
  l_altstack[cs] = l_altstack[ps];
  __atomic_store_n(&l_pgid[cs], l_pgid_host(parent), __ATOMIC_RELEASE);
  __atomic_store_n(&l_sid[cs], l_sid_host(parent), __ATOMIC_RELEASE);
  linux_cred_on_fork(parent, child);
}

/* cp/exec: the signal state execve(2) resets (Linux flush_signal_handlers +
   the altstack clear in exec): every disposition's flag word goes to 0 for
   the group (the handlers themselves are reset by process_exec_apply), and the
   exec'ing thread's alternate stack is disabled.  The mask is kept. */
void linux_compat_sig_exec(struct process *p);
void linux_compat_sig_exec(struct process *p) {
  int s = l_slot(p), gs = l_slot(process_group(p));
  if (gs >= 0)
    for (int i = 0; i < HO_SIG_MAX; i++) l_sigflags[gs][i] = 0;
  if (s >= 0) {
    l_altstack[s].ss_sp = 0;
    l_altstack[s].ss_size = 0;
    l_altstack[s].ss_flags = 0;
    l_altstack[s].in_use = 0;
  }
}

/* cp/sys: the creation mask the compat /tmp applies (tmpfs.c). */
uint32_t linux_compat_umask(void) { return l_umask; }

/* Console budget for the "refused a handler install" diagnostic (below): one
   line per distinct refusal is evidence, an unbounded stream is a flood.  The
   record rides the [LCOMPAT] prefix so the probe gate prints it. */
static int l_sa_diag;

/* ---- stat --------------------------------------------------------------- */

static void l_stat_fill(const struct k_stat *ks, linux_stat_t *o) {
  l_zero(o, sizeof *o);
  /* M6/L30: the device comes from the volume (fs.c), not from a constant.
     glibc's dlopen keys "is this object already loaded?" on (st_dev, st_ino);
     reporting 0 for every volume left the pair keyed on the synthetic inode
     alone, so files on two different filesystems with equal inode numbers
     answered the same link map.  Linux reports one st_dev per mount. */
  o->st_dev = (uint64_t)ks->st_dev;
  o->st_ino = ks->st_ino;
  o->st_nlink = ks->st_nlink > 0 ? (uint64_t)ks->st_nlink : 1;
  o->st_mode = ks->st_mode;
  o->st_uid = ks->st_uid;
  o->st_gid = ks->st_gid;
  o->st_rdev = ks->st_rdev;
  o->st_size = (int64_t)ks->st_size;
  o->st_blksize = (int64_t)ks->st_blksize;
  o->st_blocks = (int64_t)ks->st_blocks;
  /* FAT has no atime and no ctime; the dirent's real modify time is the only
     timestamp the volume carries, so all three report it (docs §6 leaves the
     nanoseconds at 0 — a FAT timestamp has 2-second resolution). */
  o->st_atim.tv_sec = (int64_t)ks->st_atime;
  o->st_mtim.tv_sec = (int64_t)ks->st_mtime;
  o->st_ctim.tv_sec = (int64_t)ks->st_ctime;
}

/* Resolve a user path (honoring dirfd, chroot, and symlink follow mode) and
   fill the Linux layout.  Returns 0 or -errno. */
static int l_stat_path_at_ex(struct process *p, int dirfd, uint64_t upath,
                             int follow_links, linux_stat_t *o) {
  char path[VFS_PATH_MAX];
  int r = l_copy_cstr(p, path, upath, sizeof path);
  if (r != 0) return r;
  char abs[VFS_PATH_MAX];
  char cap_dir[VFS_PATH_MAX];
  const char *use_path = path;
  int chrooted = linux_ns_has_chroot(p);
  if (chrooted) {
    r = linux_ns_resolve_path_ex(p, dirfd, path,
                                 follow_links ? LNS_FOLLOW_SYMLINKS : 0, abs,
                                 sizeof abs);
    if (r != 0) return r;
    use_path = abs;
  } else {
    int expanded = 0;
    r = linux_ns_resolve_fd_subpath_base_ex(p, dirfd, path, follow_links, abs,
                                            sizeof abs, &expanded);
    if (r != 0) return r;
    if (expanded > 0 || (dirfd != L_AT_FDCWD && path[0] != '/'))
      use_path = abs;
  }
  struct k_stat ks;
  int err = 0;
  if (chrooted) linux_ns_cap_dirfd_begin(p, dirfd, path, cap_dir, sizeof cap_dir);
  int sr = file_stat_path_ex(p, use_path, follow_links, &ks, &err);
  if (chrooted) linux_ns_cap_dirfd_end(p);
  if (sr != 0)
    return -(err ? err : EIO);
  l_stat_fill(&ks, o);
  return 0;
}

static int l_stat_path(struct process *p, uint64_t upath, linux_stat_t *o) {
  return l_stat_path_at_ex(p, L_AT_FDCWD, upath, 1, o);
}

static int l_stat_fd(struct process *p, int fd, linux_stat_t *o) {
  struct k_stat ks;
  int err = 0;
  if (file_stat_fd(p, fd, &ks, &err) != 0) return -(err ? err : EBADF);
  l_stat_fill(&ks, o);
  return 0;
}

static int l_proc_stat(struct process *p, struct trap_frame *tf) {
  uint64_t upath = l_arg(tf, 0);
  uint64_t ust = l_arg(tf, 1);
  if (!ust) return l_ret(tf, -EFAULT);
  linux_stat_t o;
  int rc = l_stat_path(p, upath, &o);
  if (rc != 0) return l_ret(tf, rc);
  if (l_copy_to_user(p, ust, &o, sizeof o) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

static int l_proc_fstat(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t ust = l_arg(tf, 1);
  if (!ust) return l_ret(tf, -EFAULT);
  linux_stat_t o;
  int rc = l_stat_fd(p, fd, &o);
  if (rc != 0) return l_ret(tf, rc);
  if (l_copy_to_user(p, ust, &o, sizeof o) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

static int l_proc_lstat(struct process *p, struct trap_frame *tf) {
  uint64_t upath = l_arg(tf, 0);
  uint64_t ust = l_arg(tf, 1);
  if (!ust) return l_ret(tf, -EFAULT);
  linux_stat_t o;
  int rc = l_stat_path_at_ex(p, L_AT_FDCWD, upath, 0, &o);
  if (rc != 0) return l_ret(tf, rc);
  if (l_copy_to_user(p, ust, &o, sizeof o) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

/* newfstatat(dirfd, path, st, flags).  Supports absolute paths, AT_FDCWD and
   dirfd-relative paths (chroot-aware), AT_SYMLINK_NOFOLLOW, and AT_EMPTY_PATH. */
static int l_proc_newfstatat(struct process *p, struct trap_frame *tf) {
  int dirfd = (int)l_argi(tf, 0);
  uint64_t upath = l_arg(tf, 1);
  uint64_t ust = l_arg(tf, 2);
  int flags = (int)l_argi(tf, 3);
  if (!ust) return l_ret(tf, -EFAULT);
  char path[VFS_PATH_MAX];
  int r = l_copy_cstr(p, path, upath, sizeof path);
  if (r != 0) return l_ret(tf, r);
  linux_stat_t o;
  int rc;
  if (path[0] == '\0') {
    if (!(flags & L_AT_EMPTY_PATH) || dirfd == L_AT_FDCWD) return l_ret(tf, -ENOENT);
    rc = l_stat_fd(p, dirfd, &o);
  } else {
    int follow = (flags & L_AT_SYMLINK_NOFOLLOW) ? 0 : 1;
    rc = l_stat_path_at_ex(p, dirfd, upath, follow, &o);
  }
  if (rc != 0) return l_ret(tf, rc);
  if (l_copy_to_user(p, ust, &o, sizeof o) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

/* ---- readlink / readlinkat --------------------------------------------- */

/* The virtual symlinks a compat program actually reads.
 *
 * MEASURED on the host against the real RimWorld binary (tools/rw/proc-usage.sh,
 * 2026-11-02): readlinkat("/proc/self/exe") once with a 4096 buffer, then
 * readlink("/proc/self/exe") 6x with 99-byte buffers from the startup and
 * render threads; readlink("/proc/self") once (the kernel answers the pid as
 * a decimal string); and NO readlink of /proc/self/fd/N (the fds there are
 * re-opened by PATH, which is why the open path resolves that link, below).
 *
 * /proc/self/exe answers the executable the loader was asked to run, never
 * the interpreter it entered and never the truncated display name in
 * p->name.  That distinction is load-bearing: Unity's SDL derives its data
 * directory from this link, and with ld.so there it reports "There is no data
 * folder" (measured on the host; see docs/rimworld-launch-log.md).
 *
 * Return: > 0 length copied into `out` (never NUL-terminated, like
 * readlink(2)); 0 = "not a virtual link, decide from the volume" (the
 * caller's sentinel); < 0 = -errno.  (0 rather than 1 on purpose: a pid
 * string for pid < 10 is one character long and used to be mistaken for the
 * sentinel — measured on the first probe boot, /proc/self answered ENOENT.)
 */
static int l_streq(const char *a, const char *b) {
  if (!a || !b) return 0;
  while (*a && *a == *b) { a++; b++; }
  return *a == '\0' && *b == '\0';
}

static int l_dec(char *out, unsigned v) {
  char tmp[12];
  int n = 0;
  if (v == 0) { out[0] = '0'; return 1; }
  while (v && n < 11) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
  for (int i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
  return n;
}

/* "/proc/self/fd/<decimal>" exactly. */
static int l_self_fd_path(const char *path, int *fd_out) {
  static const char pfx[] = "/proc/self/fd/";
  int i = 0;
  for (; pfx[i]; i++)
    if (path[i] != pfx[i]) return 0;
  const char *n = path + i;
  if (!*n) return 0;
  unsigned v = 0;
  for (; *n; n++) {
    if (*n < '0' || *n > '9') return 0;
    v = v * 10 + (unsigned)(*n - '0');
    if (v > 100000u) return 0;
  }
  *fd_out = (int)v;
  return 1;
}

static int l_readlink_target(struct process *p, const char *path, char *out,
                             uint64_t cap) {
  if (path[0] != '/') return -ENOENT;
  struct process *g = p ? process_group(p) : 0;
  const char *src = 0;
  char buf[VFS_PATH_MAX]; /* cp/exec: an fd's path is a whole VFS path */
  int fd = -1;

  if (linux_ns_has_chroot(p) && !linux_ns_chroot_allows(p, path)) return 0;

  if (l_streq(path, "/dev/fd")) {
    src = "/proc/self/fd";
  } else if (l_streq(path, "/dev/stdin")) {
    src = "/proc/self/fd/0";
  } else if (l_streq(path, "/dev/stdout")) {
    src = "/proc/self/fd/1";
  } else if (l_streq(path, "/dev/stderr")) {
    src = "/proc/self/fd/2";
  } else if (l_streq(path, "/proc/self")) {
    int n = l_dec(buf, (unsigned)(p ? linux_ns_getpid(p) : 0));
    buf[n] = '\0';
    src = buf;
  } else if (l_streq(path, "/proc/self/exe") ||
             l_streq(path, "/proc/thread-self/exe")) {
    /* The loaded executable's path (absolute at load time).  Fall back to the
       display name for a process that predates the field / a kernel thread.
       Reverse container chroot/mnt_ns mounts so readlink(/proc/self/exe)
       returns the container-visible path (e.g. for CEF re-exec & resources). */
    const char *raw_exe =
        (g && g->exe_path[0]) ? g->exe_path : (p ? p->name : "/");
    char norm_exe[VFS_PATH_MAX];
    if (raw_exe[0] != '/') {
      uint64_t n = 0;
      norm_exe[n++] = '/';
      for (int i = 0; raw_exe[i] && n < sizeof norm_exe - 1; i++)
        norm_exe[n++] = raw_exe[i];
      norm_exe[n] = '\0';
      raw_exe = norm_exe;
    }
    (void)linux_ns_strip_chroot(p, raw_exe, buf, (int)sizeof buf);
    src = buf;
  } else if (l_streq(path, "/proc/self/cwd") ||
             l_streq(path, "/proc/thread-self/cwd")) {
    const char *raw_cwd = (g && g->cwd[0]) ? g->cwd : "/";
    (void)linux_ns_strip_chroot(p, raw_cwd, buf, (int)sizeof buf);
    src = buf;
  } else if (l_streq(path, "/proc/self/root") ||
             l_streq(path, "/proc/thread-self/root")) {
    (void)linux_ns_proc_root_target(p, g ? g : p, buf, (int)sizeof buf);
    src = buf;
  } else if (l_self_fd_path(path, &fd)) {
    int r = linux_ns_fd_readlink_path(p, g, fd, buf, (int)sizeof buf);
    if (r == -ENOENT) {
      int lr = fs_fd_link_target(g ? g : p, fd, buf, (int)sizeof buf);
      if (lr >= 0) r = 0;
    }
    if (r != 0) return r; /* -EBADF for a closed fd, -ENOENT for a nameless one */
    src = buf;
  } else if (path[0] == '/' && path[1] == 'p' && path[2] == 'r' &&
             path[3] == 'o' && path[4] == 'c' && path[5] == '/') {
    /* /proc/<pid>/{exe,cwd,root,fd/N} */
    const char *q = path + 6;
    if (*q >= '0' && *q <= '9') {
      unsigned pid = 0;
      while (*q >= '0' && *q <= '9' && pid <= 100000u) {
        pid = pid * 10u + (unsigned)(*q - '0');
        q++;
      }
      int hpid = (pid > 0 && pid < (unsigned)MAX_PROCESSES)
                     ? linux_ns_resolve_pid(p, (int)pid)
                     : -ESRCH;
      struct process *tp = (hpid > 0 && hpid < MAX_PROCESSES)
                               ? process_get_pcb(hpid)
                               : 0;
      if (tp && tp->state != PROC_STATE_FREE) {
        struct process *tg = process_group(tp);
        if (l_streq(q, "/exe")) {
          const char *raw_exe =
              (tg && tg->exe_path[0]) ? tg->exe_path : tp->name;
          char norm_exe[VFS_PATH_MAX];
          if (raw_exe[0] != '/') {
            uint64_t n = 0;
            norm_exe[n++] = '/';
            for (int i = 0; raw_exe[i] && n < sizeof norm_exe - 1; i++)
              norm_exe[n++] = raw_exe[i];
            norm_exe[n] = '\0';
            raw_exe = norm_exe;
          }
          (void)linux_ns_strip_chroot(p, raw_exe, buf, (int)sizeof buf);
          src = buf;
        } else if (l_streq(q, "/cwd")) {
          const char *rcwd = (tg && tg->cwd[0]) ? tg->cwd : "/";
          (void)linux_ns_strip_chroot(p, rcwd, buf, (int)sizeof buf);
          src = buf;
        } else if (l_streq(q, "/root")) {
          (void)linux_ns_proc_root_target(p, tp, buf, (int)sizeof buf);
          src = buf;
        } else if (q[0] == '/' && q[1] == 'f' && q[2] == 'd' && q[3] == '/') {
          const char *np = q + 4;
          unsigned fdv = 0;
          int ok = (*np >= '0' && *np <= '9');
          while (*np && ok) {
            if (*np < '0' || *np > '9' || fdv > 100000u) { ok = 0; break; }
            fdv = fdv * 10u + (unsigned)(*np - '0');
            np++;
          }
          if (ok) {
            if (!linux_procfs_can_inspect(p, tg)) return -EACCES;
            int r = linux_ns_fd_readlink_path(p, tg, (int)fdv, buf, (int)sizeof buf);
            if (r == -ENOENT) {
              int lr = fs_fd_link_target(tg, (int)fdv, buf, (int)sizeof buf);
              if (lr >= 0) r = 0;
            }
            if (r != 0) return r;
            src = buf;
          }
        }
      }
    }
    if (!src) return 0;
  } else {
    int sn = linux_sysfs_drm_readlink(path, out, (int)cap);
    if (sn > 0) return sn;
    return 0; /* not a virtual link */
  }

  uint64_t len = 0;
  while (src[len]) len++;
  uint64_t n = len < cap ? len : cap; /* truncated, but no NUL terminator */
  for (uint64_t k = 0; k < n; k++) out[k] = src[k];
  return (int)n;
}

static int l_readlink_at(struct process *p, int dirfd, uint64_t upath,
                         uint64_t ubuf, int64_t bufsz) {
  char raw[VFS_PATH_MAX];
  int rr = l_copy_cstr(p, raw, upath, sizeof raw);
  if (rr != 0) return rr;
  char abs[VFS_PATH_MAX];
  int empty_fd = (raw[0] == '\0' && dirfd != L_AT_FDCWD);
  if (empty_fd) {
    int br = file_path_of(p, dirfd, abs, sizeof abs);
    if (br == -EBADF) return -EBADF;
    if (br != 0 || abs[0] != '/') return -ENOENT;
  } else {
    int r = l_resolve_at_path_ex(p, dirfd, upath, 0, abs, sizeof abs);
    if (r != 0) return r;
  }
  if (bufsz <= 0) return -EINVAL;
  char cap_dir[VFS_PATH_MAX];
  int chrooted = !empty_fd && linux_ns_has_chroot(p);
  if (chrooted) linux_ns_cap_dirfd_begin(p, dirfd, raw, cap_dir, sizeof cap_dir);
  char target[VFS_PATH_MAX];
  uint64_t tcap = (uint64_t)bufsz < sizeof target ? (uint64_t)bufsz : sizeof target;
  int n = l_readlink_target(p, abs, target, tcap);
  if (l_streq(abs, "/proc/self/exe")) {
    /* M6/AD-9 diagnostic: Unity resolves its data folder through this link
       from more than one thread; record which caller and what answer, so a
       failure is attributable instead of guessed at. */
    static int exe_reports;
    if (exe_reports < 12) {
      exe_reports++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[LCOMPAT] readlink exe pid=");
      kl_i(&kl, (long)(process_group(p) ? process_group(p)->pid : 0));
      kl_s(&kl, " bufsz=");
      kl_i(&kl, (long)bufsz);
      kl_s(&kl, " -> ");
      kl_i(&kl, n);
      kl_s(&kl, "\n");
      kl_emit(&kl);
    }
  }
  if (n == 0) {
    /* Try real VFS symlinks (ext2 root /, tmpfs, etc.) using the single
       chroot-aware host path `abs` before falling back to -EINVAL/-ENOENT. */
    int vr = vfs_readlink(abs, target, (int)tcap);
    if (vr > 0) {
      if (chrooted) linux_ns_cap_dirfd_end(p);
      if (l_copy_to_user(p, ubuf, target, (uint64_t)vr) != 0) return -EFAULT;
      return vr;
    }
    if (vr < 0 && vr != -EINVAL && vr != -ENOENT) {
      if (chrooted) linux_ns_cap_dirfd_end(p);
      return vr;
    }
    struct k_stat ks;
    int err = 0;
    int sr = file_stat_path_ex(p, abs, 0, &ks, &err);
    if (chrooted) linux_ns_cap_dirfd_end(p);
    if (sr != 0)
      return -(err ? err : ENOENT);
    return -EINVAL;
  }
  if (chrooted) linux_ns_cap_dirfd_end(p);
  if (n < 0) return n;
  if (l_copy_to_user(p, ubuf, target, (uint64_t)n) != 0) return -EFAULT;
  return n;
}

static int l_proc_readlink(struct process *p, struct trap_frame *tf) {
  return l_ret(tf, l_readlink_at(p, L_AT_FDCWD, l_arg(tf, 0), l_arg(tf, 1),
                                 l_argi(tf, 2)));
}

static int l_proc_readlinkat(struct process *p, struct trap_frame *tf) {
  return l_ret(tf, l_readlink_at(p, (int)l_argi(tf, 0), l_arg(tf, 1),
                                 l_arg(tf, 2), l_argi(tf, 3)));
}

/* ---- signals ----------------------------------------------------------- */

/* THE STRUCT rt_sigaction TAKES IS NOT THE ONE IN <signal.h>.
 *
 * docs/linux-abi.md §6 pins a 152-byte struct sigaction (handler 0, mask
 * 8..135, flags 136, restorer 144).  That is the USERSPACE shape a C program
 * declares; glibc and musl both CONVERT it to a 32-byte kernel struct in their
 * sigaction() wrapper before the syscall.  The raw ABI is:
 *
 *     sa_handler    0   (8 bytes)
 *     sa_flags      8   (8 bytes, unsigned long)
 *     sa_restorer  16   (8 bytes)
 *     sa_mask      24   (8 bytes when the caller's sigsetsize is 8; the
 *                        kernel writes exactly 32 bytes back into oldact)
 *
 * MEASURED, twice: on this workstation a raw rt_sigaction query after a libc
 * install returns {handler, 0x04000000 (SA_RESTORER), <code ptr>, 0} at
 * 0/8/16/24 with bytes 32+ untouched; on the guest, decoding the 152-byte
 * shape put 0x800000 (stack garbage) in sa_restorer and every handler install
 * failed EINVAL, which is exactly the failure libX11 reads as "no signals".
 * So: read and write the 32-byte form, and never fetch more than 32 bytes
 * (a caller's oldact is a 32-byte object; writing 152 would smash its stack).
 */
struct l_kernel_sigaction {
  uint64_t sa_handler;
  uint64_t sa_flags;
  uint64_t sa_restorer;
  uint64_t sa_mask;
};
typedef char l_ksa_size_assert[sizeof(struct l_kernel_sigaction) == 32 ? 1 : -1];

static int l_proc_rt_sigaction(struct process *p, struct trap_frame *tf) {
  int sig = (int)l_argi(tf, 0);
  uint64_t uact = l_arg(tf, 1);
  uint64_t uold = l_arg(tf, 2);
  uint64_t setsize = l_arg(tf, 3);
  /* The kernel only ever has an 8-byte sigset; musl passes _NSIG/8 == 8.  A
     different width is a caller bug and Linux answers EINVAL. */
  if (setsize != 8) return l_ret(tf, -EINVAL);
  if (l_slot(p) < 0) return l_ret(tf, -EINVAL);

  struct l_kernel_sigaction ka;
  struct ho_sigaction ha;
  struct ho_sigaction ho;
  l_zero(&ha, sizeof ha);
  l_zero(&ho, sizeof ho);
  int have_act = 0;
  if (uact) {
    if (l_copy_from_user(p, &ka, uact, sizeof ka) != 0) return l_ret(tf, -EFAULT);
    have_act = 1;
    ha.sa_handler = ka.sa_handler;
    ha.sa_mask[0] = ka.sa_mask;
    ha.sa_mask[1] = 0;
    ha.sa_flags = (int)(uint32_t)ka.sa_flags;
    ha.sa_restorer = ka.sa_restorer;
#ifndef __x86_64__
    /* On AArch64, glibc 2.41 does NOT set SA_RESTORER (0x04000000) and leaves
       ka.sa_restorer uninitialized on the stack; the kernel supplies the vDSO
       __kernel_rt_sigreturn trampoline instead. */
    if (ha.sa_handler > 1 && (!(ka.sa_flags & L_SA_RESTORER) || ha.sa_restorer == 0)) {
      extern uint64_t arm64_vdso_sigreturn_va(void) __attribute__((weak));
      if (arm64_vdso_sigreturn_va)
        ha.sa_restorer = arm64_vdso_sigreturn_va();
    }
#endif
    /* A caller that installed a real handler without SA_RESTORER expects the
       KERNEL's trampoline (Linux has one).  We have none to hand out on x86_64,
       so fall back to the restorer already stored for this group. */
    if (ha.sa_handler > 1 && ha.sa_restorer == 0) {
      struct process *grp = process_group(p);
      if (grp) ha.sa_restorer = grp->sig_restorer;
    }
  }
  int rc = process_sigaction(sig, have_act ? &ha : 0, uold ? &ho : 0);
  if (rc < 0) {
    /* Name the wall once instead of leaving a bare EINVAL in the guest's
       errno: the native path refuses a real handler whose restorer is not
       readable (or a signal outside the frozen set).  libX11 treats a failing
       sigaction as "this kernel cannot do signals". */
    if (rc == -EINVAL && have_act && ha.sa_handler > 1 && l_sa_diag < 4) {
      l_sa_diag++;
      struct process *grp = process_group(p);
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[LCOMPAT] sigaction refused sig=");
      kl_i(&kl, (long)sig);
      kl_s(&kl, " handler=");
      kl_hex(&kl, (unsigned long)ha.sa_handler);
      kl_s(&kl, " restorer=");
      kl_hex(&kl, (unsigned long)ha.sa_restorer);
      kl_s(&kl, " restorer_ok=");
      kl_i(&kl, grp ? (long)process_user_ok(grp, ha.sa_restorer, 4, 0) : -1);
      kl_s(&kl, "\n");
      kl_emit(&kl);
    }
    return l_ret(tf, rc);
  }
  /* Record the flag word: the native PCB keeps handler/mask/restorer but not
     flags, and the compat frame engine needs SA_ONSTACK/SA_SIGINFO. */
  uint64_t old_samask = 0;
  uint32_t old_flags = 0;
  {
    int slot = l_slot(process_group(p));
    if (slot >= 0 && sig > 0 && sig < HO_SIG_MAX) {
      old_samask = l_samask[slot][sig];
      old_flags = l_sigflags[slot][sig];
      if (have_act) {
        l_sigflags[slot][sig] = (uint32_t)ka.sa_flags;
        /* SIGKILL/SIGSTOP can never be blocked (Linux sigdelsetmask). */
        l_samask[slot][sig] = ka.sa_mask & ~((1ull << (L_SIGKILL - 1)) |
                                             (1ull << (L_SIGSTOP - 1)));
      }
    }
  }
  if (uold) {
    /* Exactly the 32 bytes the ABI defines — see the layout note above. */
    struct l_kernel_sigaction ko;
    l_zero(&ko, sizeof ko);
    ko.sa_handler = ho.sa_handler;
    ko.sa_flags = (uint64_t)old_flags; /* C1-thr: as sa_mask below */
    ko.sa_restorer = ho.sa_restorer;
    ko.sa_mask = old_samask; /* C1-thr: the native mirror never kept it */
    if (l_copy_to_user(p, uold, &ko, sizeof ko) != 0) return l_ret(tf, -EFAULT);
  }
  return l_ret(tf, 0);
}

/* rt_sigprocmask(how, set, oldset, sigsetsize): the 8-byte kernel sigset.
   SIGKILL/SIGSTOP cannot be blocked; Linux drops those bits silently rather
   than failing, and so do we. */
static int l_proc_rt_sigprocmask(struct process *p, struct trap_frame *tf) {
  int how = (int)l_argi(tf, 0);
  uint64_t uset = l_arg(tf, 1);
  uint64_t uold = l_arg(tf, 2);
  uint64_t setsize = l_arg(tf, 3);
  if (setsize != 8) return l_ret(tf, -EINVAL);
  int slot = l_slot(p);
  if (slot < 0) return l_ret(tf, -EINVAL);
  if (uset) {
    uint64_t set;
    if (l_copy_from_user(p, &set, uset, sizeof set) != 0) return l_ret(tf, -EFAULT);
    /* M6/L33: Linux writes the mask as it was BEFORE the change into oldset.
       This used to write the POST-change mask, so musl's __block_all_sigs()
       (SIG_BLOCK, all ones, oldset = &set) captured "all blocked" as the
       thread's saved mask, and every musl thread then restored that mask in
       start() — i.e. every thread ran with SIGPWR/SIGUSR1 blocked and no park
       could be interrupted (measured by linux_probe_futex_sig).  Same shape
       for glibc's pthread_sigmask. */
    uint64_t before = l_sigmask[slot];
    uint64_t old = before;
    if (how == L_SIG_BLOCK) old |= set;
    else if (how == L_SIG_UNBLOCK) old &= ~set;
    else if (how == L_SIG_SETMASK) old = set;
    else return l_ret(tf, -EINVAL);
    /* bit (signo-1): SIGKILL 9, SIGSTOP 19 */
    old &= ~((1ull << (L_SIGKILL - 1)) | (1ull << (L_SIGSTOP - 1)));
    l_sigmask[slot] = old;
    if (uold) {
      if (l_copy_to_user(p, uold, &before, sizeof before) != 0)
        return l_ret(tf, -EFAULT);
    }
    return l_ret(tf, 0);
  } else if (how != L_SIG_BLOCK && how != L_SIG_UNBLOCK && how != L_SIG_SETMASK) {
    return l_ret(tf, -EINVAL);
  }
  if (uold) {
    uint64_t cur = l_sigmask[slot];
    if (l_copy_to_user(p, uold, &cur, sizeof cur) != 0) return l_ret(tf, -EFAULT);
  }
  return l_ret(tf, 0);
}

/* rt_sigpending(127): the set of signals that are both pending and blocked.
 * musl's sigpending() and any program that polls its own pending set use it;
 * before this the guest got -ENOSYS and could not tell "no signal" from "the
 * call is missing". */
static int l_proc_rt_sigpending(struct process *p, struct trap_frame *tf) {
  uint64_t uset = l_arg(tf, 0);
  uint64_t setsize = l_arg(tf, 1);
  if (setsize != 8) return l_ret(tf, -EINVAL);
  int slot = l_slot(p);
  if (slot < 0) return l_ret(tf, -EINVAL);
  struct process *grp = process_group(p);
  uint64_t pend = p->sig_pending | p->sig_pending_dir |
                  (grp != p ? grp->sig_pending : 0);
  uint64_t out = pend & l_sigmask[slot];
  if (l_copy_to_user(p, uset, &out, sizeof out) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

/* rt_sigreturn: the guest's restorer has just executed `syscall` with rax=15.
   The active frame is the NATIVE HOS3 frame planted by
   process_signal_deliver(), so the native restore is exactly right — and it
   writes the restored rax itself, so this handler must NOT touch regs[0]
   afterwards (doing so clobbers the interrupted syscall's return value).
   process_sigreturn() writes -EINVAL into regs[0] on a stale call and the
   process continues, which is the documented defensive behaviour. */
static int l_proc_rt_sigreturn(struct process *p, struct trap_frame *tf) {
  /* Compat processes are entered through a Linux x86-64 rt_sigframe (built by
     linux_compat_thr.c), not the native HOS3 frame: the guest's restorer is
     glibc's __restore_rt and its handler reads a Linux ucontext_t.  The
     native restore would read the Linux frame as an HOS3 one. */
  extern int linux_compat_sigreturn(struct process *p, struct trap_frame *tf);
  return linux_compat_sigreturn(p, tf);
}

/* sigaltstack(ss, old_ss).  Stored and reported faithfully; the delivery
   engine always builds its frame on the normal stack (SA_ONSTACK is not
   honoured by the native engine — see the file header). */
static int l_proc_sigaltstack(struct process *p, struct trap_frame *tf) {
  uint64_t uss = l_arg(tf, 0);
  uint64_t uold = l_arg(tf, 1);
  int slot = l_slot(p);
  if (slot < 0) return l_ret(tf, -EINVAL);
  if (uss) {
    linux_stack_t st;
    if (l_copy_from_user(p, &st, uss, sizeof st) != 0) return l_ret(tf, -EFAULT);
    /* Only SS_DISABLE / SS_ONSTACK(->refused) / SS_AUTODISARM(ignored) exist. */
    if ((uint32_t)st.ss_flags & ~(uint32_t)(1 | 2 | 0x80000000u))
      return l_ret(tf, -EINVAL);
    if (st.ss_flags & 1) return l_ret(tf, -EINVAL); /* SS_ONSTACK on input */
    /* cp P1 / F2: Linux refuses an enabled altstack below MINSIGSTKSZ (2048,
       the UAPI constant) with ENOMEM.  The real frame (AT_MINSIGSTKSZ,
       lsf_min_sigstksz: 1536 with XSAVE/AVX, 1216 without) is smaller, so
       every stack Linux accepts can carry this kernel's frame. */
    if (!(st.ss_flags & 2) && st.ss_size < 2048) return l_ret(tf, -ENOMEM);
    l_altstack[slot].ss_flags = (st.ss_flags & 2) ? 2 : 0;
    if (l_altstack[slot].ss_flags == 2) {
      l_altstack[slot].ss_sp = 0;
      l_altstack[slot].ss_size = 0;
    } else {
      l_altstack[slot].ss_sp = (uint64_t)(uintptr_t)st.ss_sp;
      l_altstack[slot].ss_size = st.ss_size;
    }
    l_altstack[slot].in_use = 1;
  }
  if (uold) {
    linux_stack_t st;
    l_zero(&st, sizeof st);
    if (l_altstack[slot].in_use) {
      st.ss_sp = (void *)(uintptr_t)l_altstack[slot].ss_sp;
      st.ss_flags = l_altstack[slot].ss_flags;
      st.ss_size = l_altstack[slot].ss_size;
    } else {
      st.ss_flags = 2; /* SS_DISABLE: nothing installed */
    }
    if (l_copy_to_user(p, uold, &st, sizeof st) != 0) return l_ret(tf, -EFAULT);
  }
  return l_ret(tf, 0);
}

/* M6/L32: what the compat kill/tkill/tgkill path ACTUALLY answered, and for
   which occupant of the pid slot.  Mono's Boehm GC treats pthread_kill's
   return as a tri-state: 0 = ack expected, ESRCH = "thread is gone, skip",
   anything else = fatal (GC_suspend_all: `cmp $3,%eax; je skip` then
   GC_log_printf("pthread_kill failed at suspend: errcode= %d") + abort()).
   So a single row naming tid, state, generation and rc decides whether a
   failed suspend is our errno or Mono's stale list.  Rate-limited: the game
   sends hundreds of these, and the first ~60 around the first suspend are
   the whole story. */
static void l_sig_row(const char *op, int tgid, int pid, int sig,
                      struct trap_frame *tf, int rc) {
  static int rows;
  if (rows >= SIGTR(60))
    return;
  rows++;
  struct process *t = process_get_pcb(pid);
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[TGTK] op=");
  kl_s(&kl, op);
  kl_s(&kl, " tgid=");
  kl_i(&kl, tgid);
  kl_s(&kl, " tid=");
  kl_i(&kl, pid);
  kl_s(&kl, " sig=");
  kl_i(&kl, sig);
  kl_s(&kl, " st=");
  kl_i(&kl, t ? t->state : -1);
  kl_s(&kl, " th=");
  kl_i(&kl, t && t->is_thread ? 1 : 0);
  kl_s(&kl, " ptgid=");
  kl_i(&kl, t ? t->tgid : -1);
  kl_s(&kl, " gen=");
  kl_i(&kl, (long)process_slot_seq(pid));
  kl_s(&kl, " fut=");
  kl_hex(&kl, t ? (unsigned long)t->futex_uaddr : 0);
  kl_s(&kl, " rc=");
  kl_i(&kl, rc);
  kl_s(&kl, " pc=");
  kl_hex(&kl, (unsigned long)tf->elr);
  kl_c(&kl, '\n');
  kl_emit(&kl);
}

/* kill(pid, sig) / tgkill(tgid, tid, sig).  sig == 0 is the existence probe
   (no signal); everything else goes through the native process_signal(), so
   dispositions and the default action are the same ones SIGTEST.BIN
   exercises.  If the default action just killed the CALLER's own group we must
   not return to a released image: schedule away (the native sys_kill does
   exactly this, and it never returns). */
static int l_signal_one(struct trap_frame *tf, const char *op, int tgid,
                        int pid, int sig) {
  struct process *cur = current_process();
  /* PID namespace translation & scoping: a target outside caller's PID ns
     is invisible (-ESRCH). */
  if (pid == -1 && op[0] == 'k') {
    /* kill(-1, sig): signal every visible process in caller's PID ns except
       caller and PID 1. */
    if (sig < 0 || sig >= HO_SIG_MAX) return l_ret(tf, -EINVAL);
    int sent = 0;
    int denied = 0;
    struct process *cgrp = cur ? process_group(cur) : 0;
    for (int i = 1; i < MAX_PROCESSES; i++) {
      struct process *t = process_get_pcb(i);
      if (!t || t->is_thread || t->state == PROC_STATE_FREE ||
          t->state == PROC_STATE_EXITED || t->state == PROC_STATE_THREAD_DONE)
        continue;
      if (cgrp && t == cgrp) continue;
      int tv = linux_ns_vpid_in_caller(cur, t);
      if (tv <= 1) continue; /* outside ns or ns PID 1 */
      if (!linux_cred_can_signal(cur, t, sig)) {
        denied = 1;
        continue;
      }
      if (sig > 0) {
        (void)process_signal_directed(i, sig, 0);
        if (t->state == PROC_STATE_EXITED) linux_ns_on_exit(t);
      }
      sent = 1;
    }
    return l_ret(tf, sent ? 0 : (denied ? -EPERM : -ESRCH));
  }

  int hpid = pid;
  if (pid > 0) {
    hpid = linux_ns_resolve_pid(cur, pid);
    if (hpid <= 0) return l_ret(tf, -ESRCH);
  } else if (pid < -1) {
    int gp = linux_ns_resolve_pid(cur, -pid);
    if (gp <= 0) return l_ret(tf, -ESRCH);
    hpid = -gp;
  }
  if (tgid > 0) {
    int htg = linux_ns_resolve_pid(cur, tgid);
    if (htg <= 0) return l_ret(tf, -ESRCH);
    struct process *tp = process_get_pcb(hpid);
    if (!tp || tp->tgid != htg) return l_ret(tf, -ESRCH);
  }

  if (sig == 0) {
    /* The existence probe.  pid 0 means the caller's own group and a negative
       pid names the group -pid; neither sends anything, so resolve them to the
       process whose liveness is being asked about instead of treating pid 0 as
       "the pid 0 process" (which would answer about the idle task). */
    int probe = hpid;
    if (probe == 0) return l_ret(tf, cur ? 0 : -ESRCH);
    if (probe < 0) probe = -probe;
    /* C1-k6: a group whose leader thread has exited still exists. */
    extern int process_pid_alive(int pid);
    if (process_pid_alive(probe))
      return l_ret(tf, 0);
    return l_ret(tf, -ESRCH);
  }
  if (sig < 0 || sig >= HO_SIG_MAX) {
    l_sig_row(op, tgid, hpid, sig, tf, -EINVAL);
    return l_ret(tf, -EINVAL);
  }
  /* M6/L46: tkill/tgkill name a TASK, kill names a process.  The direction
     decides which pending set holds the bit (see process_signal_directed). */
  struct process *tgt = hpid > 0 ? process_get_pcb(hpid) : 0;
  if (cur && tgt && tgt->state != PROC_STATE_FREE &&
      tgt->state != PROC_STATE_EXITED &&
      tgt->state != PROC_STATE_THREAD_DONE &&
      !linux_cred_can_signal(cur, tgt, sig)) {
    return l_ret(tf, -EPERM);
  }
  int directed = (op[0] == 't'); /* "tkill" / "tgkill" vs "kill" */
  int rc = process_signal_directed(hpid, sig, directed);
  l_sig_row(op, tgid, hpid, sig, tf, rc);
  if (tgt && process_group(tgt) &&
      process_group(tgt)->state == PROC_STATE_EXITED) {
    linux_ns_on_exit(process_group(tgt));
    linux_seccomp_on_exit(process_group(tgt));
  }
  cur = current_process();
  if (cur) {
    struct process *cgrp = process_group(cur);
    int st = cgrp ? cgrp->state : cur->state;
    if (st == PROC_STATE_EXITED || st == PROC_STATE_FREE ||
        st == PROC_STATE_THREAD_DONE) {
      tf->regs[0] = (uint64_t)(int64_t)rc;
      schedule(tf, 0);
      return 1; /* not reached: schedule() never returns here */
    }
  }
  return l_ret(tf, rc);
}

static int l_proc_kill(struct process *p, struct trap_frame *tf) {
  (void)p;
  return l_signal_one(tf, "kill", 0, (int)l_argi(tf, 0), (int)l_argi(tf, 1));
}

/* tkill(tid, sig): the single-thread form musl's raise()/abort() actually
   use (measured: an ENOSYS on 200 makes raise() a silent no-op). */
static int l_proc_tkill(struct process *p, struct trap_frame *tf) {
  (void)p;
  int tid = (int)l_argi(tf, 0);
  int sig = (int)l_argi(tf, 1);
  if (tid <= 0) return l_ret(tf, -EINVAL);
  return l_signal_one(tf, "tkill", 0, tid, sig);
}

static int l_proc_tgkill(struct process *p, struct trap_frame *tf) {
  (void)p;
  int tgid = (int)l_argi(tf, 0);
  int tid = (int)l_argi(tf, 1);
  int sig = (int)l_argi(tf, 2);
  if (tid <= 0) return l_ret(tf, -EINVAL);
  return l_signal_one(tf, "tgkill", tgid, tid, sig);
}

/* ---- resource limits --------------------------------------------------- */

#define L_RLIMIT_CPU 0
#define L_RLIMIT_FSIZE 1
#define L_RLIMIT_DATA 2
#define L_RLIMIT_CORE 4

/* Every limit this kernel can state truthfully.  RLIMIT_NOFILE is real
   (C1-k5, docs/cp-k5.md §2): a per-group soft/hard pair, hard <= the table
   (MAX_OPEN_FDS), soft honoured by every fd-allocating path in fs.c.
   RLIMIT_STACK is the 8 MiB demand-paged main stack (vm.h
   USER_MAIN_STK_SIZE), a hard limit, so cur == max.  A resource the kernel
   does not model reads back as RLIM_INFINITY except RLIMIT_CORE, which is
   genuinely 0 (no core dumps) -- the alternative was inventing numbers. */
static int l_rlimit_get(struct process *g, int resource, linux_rlimit_t *rl) {
  switch (resource) {
  case L_RLIMIT_NOFILE:
    rl->rlim_cur = (uint64_t)process_fd_limit(g);
    rl->rlim_max = (g && g->rlim_nofile_max) ? (uint64_t)g->rlim_nofile_max
                                             : (uint64_t)MAX_OPEN_FDS;
    if (rl->rlim_max > (uint64_t)MAX_OPEN_FDS) rl->rlim_max = (uint64_t)MAX_OPEN_FDS;
    if (rl->rlim_cur > rl->rlim_max) rl->rlim_cur = rl->rlim_max;
    return 0;
  case L_RLIMIT_STACK:
    rl->rlim_cur = rl->rlim_max = (uint64_t)USER_MAIN_STK_SIZE;
    return 0;
  case L_RLIMIT_CORE:
    rl->rlim_cur = rl->rlim_max = 0;
    return 0;
  case L_RLIMIT_CPU:
  case L_RLIMIT_FSIZE:
  case L_RLIMIT_DATA:
    rl->rlim_cur = rl->rlim_max = L_RLIM_INFINITY;
    return 0;
  default:
    if (resource >= 0 && resource < 16) {
      rl->rlim_cur = rl->rlim_max = L_RLIM_INFINITY;
      return 0;
    }
    return -EINVAL;
  }
}

/* setrlimit semantics (Linux do_prlimit): cur > max is -EINVAL.  Every compat
   process is uid 0 (CAP_SYS_RESOURCE), so the hard limit may also be raised,
   up to the table (Linux: sysctl nr_open; beyond it -EPERM).  RLIMIT_NOFILE
   is stored on the group anchor; the other resources are validated and
   accepted, not enforced (nothing in the kernel enforces them; refusing would
   break a program that lowers its own soft limit). */
static int l_rlimit_set(struct process *g, int resource, const linux_rlimit_t *nr) {
  linux_rlimit_t cur;
  int rc = l_rlimit_get(g, resource, &cur);
  if (rc != 0) return rc;
  if (nr->rlim_cur > nr->rlim_max) return -EINVAL;
  {
    struct process *me = current_process();
    if (nr->rlim_max > cur.rlim_max &&
        !(linux_ns_in_init_userns(me) &&
          linux_cred_capable(me, L_CAP_SYS_RESOURCE)))
      return -EPERM;
  }
  if (resource != L_RLIMIT_NOFILE) return 0;
  if (nr->rlim_max > (uint64_t)MAX_OPEN_FDS) return -EPERM;
  if (!g) return -ESRCH;
  g->rlim_nofile_max = (uint32_t)nr->rlim_max;
  g->rlim_nofile_cur = (uint32_t)nr->rlim_cur;
  return 0;
}

static int l_proc_setrlimit(struct process *p, struct trap_frame *tf) {
  int resource = (int)l_argi(tf, 0);
  uint64_t url = l_arg(tf, 1);
  if (!url) return l_ret(tf, -EFAULT);
  linux_rlimit_t rl;
  if (l_copy_from_user(p, &rl, url, sizeof rl) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, l_rlimit_set(process_group(p), resource, &rl));
}

static int l_proc_getrlimit(struct process *p, struct trap_frame *tf) {
  int resource = (int)l_argi(tf, 0);
  uint64_t url = l_arg(tf, 1);
  if (!url) return l_ret(tf, -EFAULT);
  linux_rlimit_t rl;
  int rc = l_rlimit_get(process_group(p), resource, &rl);
  if (rc != 0) return l_ret(tf, rc);
  if (l_copy_to_user(p, url, &rl, sizeof rl) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

/* prlimit64(pid, resource, new, old).  pid 0, the caller, or any live process
   (every compat process is uid 0: Linux's permission check passes).  old is
   read before new is applied, as Linux does. */
static int l_proc_prlimit64(struct process *p, struct trap_frame *tf) {
  int pid = (int)l_argi(tf, 0);
  int resource = (int)l_argi(tf, 1);
  uint64_t unew = l_arg(tf, 2);
  uint64_t uold = l_arg(tf, 3);
  struct process *t = p;
  if (pid != 0 && !(p && (pid == p->pid || pid == process_group(p)->pid))) {
    t = process_get_pcb(pid);
    if (!t || t->state == PROC_STATE_FREE || t->state == PROC_STATE_EXITED)
      return l_ret(tf, -ESRCH);
  }
  struct process *g = process_group(t);
  linux_rlimit_t nr;
  if (unew && l_copy_from_user(p, &nr, unew, sizeof nr) != 0) return l_ret(tf, -EFAULT);
  linux_rlimit_t rl;
  int rc = l_rlimit_get(g, resource, &rl);
  if (rc != 0) return l_ret(tf, rc);
  if (unew) {
    rc = l_rlimit_set(g, resource, &nr);
    if (rc != 0) return l_ret(tf, rc);
  }
  if (uold) {
    if (l_copy_to_user(p, uold, &rl, sizeof rl) != 0) return l_ret(tf, -EFAULT);
  }
  return l_ret(tf, 0);
}

/* ---- sysinfo / times / getrusage / umask ------------------------------- */

/* Linux's struct sysinfo is 112 bytes: uptime @0, loads[3] @8, totalram @32,
   freeram @40, sharedram @48, bufferram @56, totalswap @64, freeswap @72,
   procs (u16) @80, pad @82, totalhigh @88, freehigh @96, mem_unit (u32) @104,
   then 4 bytes of trailing padding.  mem_unit = 1 says "every size is in
   bytes", which is what we fill. */
struct l_proc_sysinfo {
  int64_t uptime;
  uint64_t loads[3];
  uint64_t totalram;
  uint64_t freeram;
  uint64_t sharedram;
  uint64_t bufferram;
  uint64_t totalswap;
  uint64_t freeswap;
  uint16_t procs;
  uint16_t pad;
  uint32_t pad2;
  uint64_t totalhigh;
  uint64_t freehigh;
  uint32_t mem_unit;
  uint32_t _f;
};
typedef char l_proc_sysinfo_size_assert[sizeof(struct l_proc_sysinfo) == 112 ? 1 : -1];

static int l_proc_sysinfo(struct process *p, struct trap_frame *tf) {
  uint64_t usi = l_arg(tf, 0);
  if (!usi) return l_ret(tf, -EFAULT);
  struct l_proc_sysinfo si;
  l_zero(&si, sizeof si);
  si.uptime = (int64_t)(timer_get_ms() / 1000);
  /* Physical memory in 32 MiB blocks (frame.h FRAME_BLOCK_SIZE). */
  uint64_t blk = (uint64_t)FRAME_BLOCK_SIZE;
  int total = process_get_total_blocks();
  int freeb = phys_block_free_count();
  si.totalram = (total > 0 ? (uint64_t)total : 0) * blk;
  si.freeram = (freeb > 0 ? (uint64_t)freeb : 0) * blk;
  /* Lockless O(1) live-process count (avoids proc_lock + 512-slot scan). */
  int n = process_get_live_count();
  si.procs = (uint16_t)(n < 0 ? 0 : n);
  /* Load averages are not tracked: 0 is "no information", which is what a
     program reading /proc/loadavg tolerates; inventing a value would not. */
  si.mem_unit = 1;
  if (l_copy_to_user(p, usi, &si, sizeof si) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

/* times(2): returns the uptime in CLK_TCK ticks (100 Hz, the Linux x86_64
   value) and fills struct tms = 4 clock_t (32 bytes).  There is no per-process
   CPU accounting in this kernel, so the four counters are honestly 0; the
   return value — the only part anything in the target set reads — is real. */
static int l_proc_times(struct process *p, struct trap_frame *tf) {
  uint64_t utms = l_arg(tf, 0);
  if (utms) {
    int64_t tms[4];
    l_zero(tms, sizeof tms);
    if (l_copy_to_user(p, utms, tms, sizeof tms) != 0) return l_ret(tf, -EFAULT);
  }
  tf->regs[0] = (uint64_t)(int64_t)(timer_get_ms() / (1000 / L_CLK_TCK));
  return 1;
}

/* getrusage(who, struct rusage *) -- 144 bytes (C1-k5, docs/cp-k5.md §4).
   RUSAGE_THREAD is the calling thread, RUSAGE_SELF the whole group (exited
   threads included), RUSAGE_CHILDREN every reaped descendant; CPU time comes
   from schedule()'s accounting (all of it in ru_utime), nvcsw/nivcsw are real
   switch counts.  O(1): no slot walk, no lock. */
static int l_proc_getrusage(struct process *p, struct trap_frame *tf) {
  int who = (int)l_argi(tf, 0);
  uint64_t uru = l_arg(tf, 1);
  if (who != L_RUSAGE_SELF && who != L_RUSAGE_CHILDREN && who != 1)
    return l_ret(tf, -EINVAL);
  if (!uru) return l_ret(tf, -EFAULT);
  struct ho_rusage ru;
  process_rusage(p, who, &ru);
  typedef char ru_size_assert[sizeof ru == 144 ? 1 : -1];
  (void)sizeof(ru_size_assert);
  /* l_copy_to_user tries lockless vm_copy_fast first and validates on miss. */
  if (l_copy_to_user(p, uru, &ru, sizeof ru) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

/* umask(mask): set and return the previous value (mode bits only). */
static int l_proc_umask(struct process *p, struct trap_frame *tf) {
  (void)p;
  uint32_t old = l_umask;
  l_umask = (uint32_t)l_argi(tf, 0) & 0777u;
  return l_ret(tf, (int)old);
}

/* ---- access / faccessat ------------------------------------------------ */

/* Every compat process is uid 0, so R_OK/W_OK always pass for an existing
   path.  X_OK needs an execute bit: FAT16 has none of its own, so regular
   files are reported 0755 (Linux vfat's mode= behaviour) and X_OK passes for
   them.  stat() and access() read the same fill, and they must agree -- they
   did not while only the fd-based fill in fs.c carried the exec bits, and
   Files.isExecutable() stayed false for every file as a result. */
static int l_access_common(struct process *p, int dirfd, uint64_t upath,
                           int mode, int flags) {
  if (mode & ~7) return -EINVAL;
  if (flags & ~(L_AT_SYMLINK_NOFOLLOW | L_AT_EACCESS | L_AT_EMPTY_PATH))
    return -EINVAL;
  int use_real_ids = (flags & L_AT_EACCESS) == 0;
  char path[VFS_PATH_MAX];
  int r = l_copy_cstr(p, path, upath, sizeof path);
  if (r != 0) return r;
  if (path[0] == '\0') {
    if (!(flags & L_AT_EMPTY_PATH)) return -ENOENT;
    if (dirfd == L_AT_FDCWD) {
      struct process *grp = process_group(p);
      if (!grp || !grp->cwd[0]) return -ENOENT;
      int i = 0;
      for (; grp->cwd[i] && i < (int)sizeof path - 1; i++) path[i] = grp->cwd[i];
      path[i] = '\0';
    } else {
      struct k_stat ks;
      int err = 0;
      if (file_stat_fd(p, dirfd, &ks, &err) != 0) return -(err ? err : EBADF);
      return linux_cred_check_perm(p, &ks, mode, use_real_ids);
    }
  }
  char abs[VFS_PATH_MAX];
  char cap_dir[VFS_PATH_MAX];
  const char *use_path = path;
  int follow = !(flags & L_AT_SYMLINK_NOFOLLOW);
  int chrooted = linux_ns_has_chroot(p);
  if (chrooted) {
    r = linux_ns_resolve_path_ex(p, dirfd, path,
                                 follow ? LNS_FOLLOW_SYMLINKS : 0, abs,
                                 sizeof abs);
    if (r != 0) return r;
    use_path = abs;
  } else {
    int expanded = 0;
    r = linux_ns_resolve_fd_subpath_base_ex(p, dirfd, path, follow, abs,
                                            sizeof abs, &expanded);
    if (r != 0) return r;
    if (expanded > 0 || (dirfd != L_AT_FDCWD && path[0] != '/')) {
      use_path = abs;
    } else if (vfs_abs_path(path, abs, sizeof abs) == 0) {
      use_path = abs;
    }
  }
  struct k_stat ks;
  int err = 0;
  if (chrooted) linux_ns_cap_dirfd_begin(p, dirfd, path, cap_dir, sizeof cap_dir);
  int sr = file_stat_path_ex(p, use_path, follow, &ks, &err);
  if (chrooted) linux_ns_cap_dirfd_end(p);
  if (sr != 0)
    return -(err ? err : ENOENT);
  return linux_cred_check_perm(p, &ks, mode, use_real_ids);
}

static int l_proc_access(struct process *p, struct trap_frame *tf) {
  return l_ret(tf, l_access_common(p, L_AT_FDCWD, l_arg(tf, 0),
                                   (int)l_argi(tf, 1), 0));
}

static int l_proc_faccessat(struct process *p, struct trap_frame *tf) {
  return l_ret(tf, l_access_common(p, (int)l_argi(tf, 0), l_arg(tf, 1),
                                   (int)l_argi(tf, 2), 0));
}

static int l_proc_faccessat2(struct process *p, struct trap_frame *tf) {
  return l_ret(tf, l_access_common(p, (int)l_argi(tf, 0), l_arg(tf, 1),
                                   (int)l_argi(tf, 2), (int)l_argi(tf, 3)));
}

/* ---- process_vm_readv / process_vm_writev (cp/sys) ---------------------
 *
 * wineserver reads (and writes) client memory with these
 * (server/ptrace.c:345-404, HAVE_PROCESS_VM_READV/WRITEV = 1 in our build's
 * config.h).  Its fallback on ENOSYS/EPERM is ptrace + /proc/<pid>/mem
 * (ptrace.c:406-), neither of which exists here, so the calls are
 * implemented: every byte moves through a kernel bounce buffer between the
 * target's address space (vm_user_read / vm_kwrite on the TARGET process,
 * which validate and demand-fault its pages) and the caller's.  Linux
 * semantics: the byte count transferred; a failure before the first byte is
 * the error (-EFAULT for a bad remote range, -ESRCH for no such process);
 * a later failure ends the transfer short.  flags must be 0. */
#ifdef LINUX_ABI_ARM64
#define L_SYS_process_vm_readv 270
#define L_SYS_process_vm_writev 271
#else
#define L_SYS_process_vm_readv 310
#define L_SYS_process_vm_writev 311
#endif
#define L_PVM_IOV_MAX 1024
#define L_PVM_CHUNK 512

static int l_pvm_iov(struct process *p, uint64_t vec, uint64_t i,
                     uint64_t *base, uint64_t *len) {
  uint64_t io[2];
  if (l_copy_from_user(p, io, vec + i * 16, sizeof io) != 0) return -EFAULT;
  *base = io[0];
  *len = io[1];
  return 0;
}

static int l_proc_vm_rw(struct process *p, struct trap_frame *tf, int write) {
  int pid = (int)l_argi(tf, 0);
  uint64_t lvec = l_arg(tf, 1), lcnt = l_arg(tf, 2);
  uint64_t rvec = l_arg(tf, 3), rcnt = l_arg(tf, 4);
  uint64_t flags = l_arg(tf, 5);
  if (flags != 0) return l_ret(tf, -EINVAL);
  if (lcnt > L_PVM_IOV_MAX || rcnt > L_PVM_IOV_MAX) return l_ret(tf, -EINVAL);
  struct process *t = pid > 0 ? process_get_pcb(pid) : 0;
  if (!t || t->state == PROC_STATE_FREE || t->state == PROC_STATE_EXITED)
    return l_ret(tf, -ESRCH);
  t = process_group(t);
  if (!t || !t->as) return l_ret(tf, -ESRCH);
  uint64_t li = 0, loff = 0, lbase = 0, llen = 0;
  uint64_t ri = 0, roff = 0, rbase = 0, rlen = 0;
  if (lcnt && l_pvm_iov(p, lvec, 0, &lbase, &llen)) return l_ret(tf, -EFAULT);
  if (rcnt && l_pvm_iov(p, rvec, 0, &rbase, &rlen)) return l_ret(tf, -EFAULT);
  int64_t total = 0;
  uint8_t bounce[L_PVM_CHUNK];
  while (li < lcnt && ri < rcnt) {
    if (loff >= llen) {
      if (++li >= lcnt) break;
      if (l_pvm_iov(p, lvec, li, &lbase, &llen)) return l_ret(tf, total ? total : -EFAULT);
      loff = 0;
      continue;
    }
    if (roff >= rlen) {
      if (++ri >= rcnt) break;
      if (l_pvm_iov(p, rvec, ri, &rbase, &rlen)) return l_ret(tf, total ? total : -EFAULT);
      roff = 0;
      continue;
    }
    uint64_t n = llen - loff;
    if (rlen - roff < n) n = rlen - roff;
    if (n > L_PVM_CHUNK) n = L_PVM_CHUNK;
    int bad;
    if (!write) {
      bad = vm_user_read(t, rbase + roff, bounce, (int)n) != 0;
      if (!bad && l_copy_to_user(p, lbase + loff, bounce, n) != 0) {
        if (!total) return l_ret(tf, -EFAULT);
        break;
      }
    } else {
      if (l_copy_from_user(p, bounce, lbase + loff, n) != 0) {
        if (!total) return l_ret(tf, -EFAULT);
        break;
      }
      bad = vm_kwrite(t, rbase + roff, bounce, (int)n) != 0;
    }
    if (bad) {
      if (!total) return l_ret(tf, -EFAULT);
      break;
    }
    total += (int64_t)n;
    loff += n;
    roff += n;
  }
  return l_ret(tf, total);
}

static int l_proc_process_vm_readv(struct process *p, struct trap_frame *tf) {
  return l_proc_vm_rw(p, tf, 0);
}

static int l_proc_process_vm_writev(struct process *p, struct trap_frame *tf) {
  return l_proc_vm_rw(p, tf, 1);
}

/* ---- identity: prctl, nice, job control, affinity ----------------------- */

/* Resolve a pid argument the way Linux's getpgid/getsid/prlimit do: 0 is the
 * caller, a pid that names no live process is -ESRCH. */
static struct process *l_pcb_of(struct process *p, int pid, int *err) {
  *err = 0;
  if (pid == 0) return p;
  if (p && pid == p->pid) return p;
  struct process *t = process_get_pcb(pid);
  if (!t || t->state == PROC_STATE_FREE || t->state == PROC_STATE_EXITED) {
    *err = -ESRCH;
    return 0;
  }
  return t;
}

/* prctl(option, a2, a3, a4, a5).  glibc's pthread_create sets the 16-byte comm
 * (PR_SET_NAME) and reads it back for /proc/self/task/<tid>/comm-shaped
 * diagnostics; Mono's crash reporter asks for dumpability.  The answered set is
 * exactly the one the task/plan names:
 *
 *   PR_SET_NAME / PR_GET_NAME   round-trip through p->name, the native PCB's own
 *                               32-byte name.  Linux TRUNCATES a longer comm to
 *                               15 characters (16 bytes including NUL) rather
 *                               than refusing it — copied faithfully.  NOTE:
 *                               p->name is also what /proc/self/exe is
 *                               synthesized from (l_readlink_target), so naming
 *                               the MAIN process changes that path too; the
 *                               common caller, pthread_setname_np on a worker,
 *                               renames a thread PCB and leaves it alone.
 *   PR_SET_DUMPABLE             0 (accepted, recorded nowhere).  HobbyOS has no
 *                               core-dump path and no ptrace, so the flag has
 *                               nothing to gate; PR_GET_DUMPABLE reports the
 *                               default 1 a process that never set it reads.
 *   PR_SET_PDEATHSIG            0 (clearing a hook that was never armed) is
 *                               trivially true; a NON-ZERO signal is -ENOSYS,
 *                               because the PCB has no field and the reaper is
 *                               the parent's waitpid — promising a delivery
 *                               that can never happen would be worse.
 *   PR_GET_PDEATHSIG            writes 0 (nothing is ever armed).
 *   anything else               -EINVAL, which is Linux's answer for an option
 *                               the kernel does not know.
 */
#ifndef L_PR_SET_CHILD_SUBREAPER
#define L_PR_SET_CHILD_SUBREAPER 36
#endif
#ifndef L_PR_GET_CHILD_SUBREAPER
#define L_PR_GET_CHILD_SUBREAPER 37
#endif

int linux_compat_pdeathsig_allowed(struct process *ch) {
  if (!ch || !ch->pdeathsig) return 0;
  struct linux_cred snap;
  if (linux_cred_get_snapshot(ch, &snap) == 0 && snap.dumpable == 0 &&
      (snap.euid != ch->pdeathsig_uid || snap.egid != ch->pdeathsig_gid)) {
    ch->pdeathsig = 0;
    return 0;
  }
  return 1;
}

static int l_proc_prctl(struct process *p, struct trap_frame *tf) {
  int op = (int)l_argi(tf, 0);
  uint64_t a2 = l_arg(tf, 1);
  uint64_t a3 = l_arg(tf, 2);
  uint64_t a4 = l_arg(tf, 3);
  uint64_t a5 = l_arg(tf, 4);

  {
    int64_t cred_ret = 0;
    if (linux_cred_prctl(p, op, a2, a3, a4, a5, &cred_ret))
      return l_ret(tf, (int)cred_ret);
    int64_t sc_ret = 0;
    if (linux_seccomp_prctl(p, op, a2, a3, a4, a5, &sc_ret))
      return l_ret(tf, (int)sc_ret);
  }

  switch (op) {
  case L_PR_SET_NAME: {
      char name[L_PR_NAME_LEN];
      int r = l_copy_cstr(p, name, a2, sizeof name);
      if (r == -EFAULT) return l_ret(tf, r);
      if (r != 0) {
        /* No NUL inside 16 bytes: Linux's truncation case, not an error. Read
           the 15 characters it would keep and terminate them here. */
        if (l_copy_from_user(p, name, a2, L_PR_NAME_LEN - 1) != 0)
          return l_ret(tf, -EFAULT);
        name[L_PR_NAME_LEN - 1] = '\0';
      }
      if (!p) return l_ret(tf, -ESRCH);
      for (int i = 0; i < (int)sizeof p->name; i++) p->name[i] = '\0';
      for (int i = 0; i < L_PR_NAME_LEN - 1 && name[i]; i++) p->name[i] = name[i];
      return l_ret(tf, 0);
    }
  case L_PR_GET_NAME: {
      char out[L_PR_NAME_LEN];
      l_zero(out, sizeof out);
      if (p)
        for (int i = 0; i < L_PR_NAME_LEN - 1 && p->name[i]; i++)
          out[i] = p->name[i];
      if (l_copy_to_user(p, a2, out, sizeof out) != 0) return l_ret(tf, -EFAULT);
      return l_ret(tf, 0);
    }
  case L_PR_SET_DUMPABLE:
    return l_ret(tf, 0);
  case L_PR_GET_DUMPABLE:
    return l_ret(tf, 1);
  case L_PR_SET_PDEATHSIG: {
      uint64_t sig = l_arg(tf, 1);
      if (sig > 64ULL) return l_ret(tf, -EINVAL);
      struct process *grp = process_group(p);
      if (!grp) return l_ret(tf, -ESRCH);
      grp->pdeathsig = (uint8_t)sig;
      if (sig != 0) {
        struct linux_cred snap;
        if (linux_cred_get_snapshot(grp, &snap) == 0) {
          grp->pdeathsig_uid = snap.euid;
          grp->pdeathsig_gid = snap.egid;
        }
      }
      return l_ret(tf, 0);
    }
  case L_PR_GET_PDEATHSIG: {
      if (!a2) return l_ret(tf, -EFAULT);
      struct process *grp = process_group(p);
      if (!grp) return l_ret(tf, -ESRCH);
      (void)linux_compat_pdeathsig_allowed(grp);
      int sig = (int)grp->pdeathsig;
      if (l_copy_to_user(p, a2, &sig, sizeof sig) != 0)
        return l_ret(tf, -EFAULT);
      return l_ret(tf, 0);
    }
  case L_PR_SET_CHILD_SUBREAPER: {
      struct process *grp = process_group(p);
      if (!grp) return l_ret(tf, -ESRCH);
      grp->is_subreaper = (a2 != 0) ? 1u : 0u;
      return l_ret(tf, 0);
    }
  case L_PR_GET_CHILD_SUBREAPER: {
      struct process *grp = process_group(p);
      if (!grp) return l_ret(tf, -ESRCH);
      int val = grp->is_subreaper ? 1 : 0;
      if (!a2 || l_copy_to_user(p, a2, &val, sizeof val) != 0)
        return l_ret(tf, -EFAULT);
      return l_ret(tf, 0);
    }
  case 0x59616d61: /* PR_SET_PTRACER (Yama): Chrome + Wine call with PR_SET_PTRACER_ANY */
    return l_ret(tf, 0);
  case 52: /* PR_GET_SPECULATION_CTRL */
    if (a3 || a4 || a5) return l_ret(tf, -EINVAL);
    if (a2 == 0 /* PR_SPEC_STORE_BYPASS */ || a2 == 1 /* PR_SPEC_INDIRECT_BRANCH */)
      return l_ret(tf, 1 | 2 /* PR_SPEC_PRCTL | PR_SPEC_ENABLE */);
    return l_ret(tf, -ENODEV);
  case 53: /* PR_SET_SPECULATION_CTRL */
    if (a4 || a5) return l_ret(tf, -EINVAL);
    if (a2 != 0 && a2 != 1) return l_ret(tf, -ENODEV);
    if (a3 == 2 /* PR_SPEC_ENABLE */ || a3 == 4 /* PR_SPEC_DISABLE */ ||
        a3 == 8 /* PR_SPEC_FORCE_DISABLE */)
      return l_ret(tf, 0);
    return l_ret(tf, -ERANGE);
  case 59: /* PR_SET_SYSCALL_USER_DISPATCH (cp/sys) */
    /* -EINVAL, i.e. what a Linux < 5.11 kernel answers: Syscall User
       Dispatch is not implemented.  Upstream Wine 11.0 never asks for it
       (no PR_SET_SYSCALL_USER_DISPATCH anywhere in the pinned tree; its
       prctl calls are PR_SET_NAME, dlls/ntdll/unix/env.c:501, and
       PR_SET_PTRACER, dlls/ntdll/unix/server.c:1656, whose result is
       ignored).  The per-thread arming seen on the host
       (docs/cp-p0-host.md §4) is Proton's Wine, which only uses it to catch
       Windows code issuing raw `syscall`; refusing it costs that catch, not
       a crash.  Named here so the row is explicit, not a default. */
    return l_ret(tf, -EINVAL);
  default:
    return l_ret(tf, -EINVAL);
  }
}

/* getpriority(which, who) / setpriority(which, who, prio).
 *
 * The native scheduler has ONE priority class.  The truthful answers are:
 *   - getpriority reports nice 0 for everything.  The RAW syscall returns
 *     20 - nice (range 1..40) so that a -1 return stays unambiguous, and every
 *     libc wrapper subtracts 20 again; L_PRIO_BASE is that 20.
 *   - setpriority ACCEPTS a non-negative nice (a request to be scheduled less
 *     aggressively): the one-class round-robin already treats every process
 *     equally, so running at default priority is never a correctness failure,
 *     and refusing would abort a program that only wanted to be polite.
 *     A NEGATIVE nice (raise priority above default) is -EPERM, which is also
 *     what unprivileged Linux answers: this kernel has no priority to raise
 *     and no capability model to grant one.
 * which/who are still validated (EINVAL / ESRCH) so a typo cannot read as a
 * real answer. */
static int l_proc_getpriority(struct process *p, struct trap_frame *tf) {
  int which = (int)l_argi(tf, 0);
  int who = (int)l_argi(tf, 1);
  int err = 0;

  if (which < L_PRIO_PROCESS || which > L_PRIO_USER) return l_ret(tf, -EINVAL);
  if (which == L_PRIO_USER) {
    /* Every compat process is uid 0; any other uid owns nothing here. */
    if (who != 0) return l_ret(tf, -ESRCH);
    return l_ret(tf, L_PRIO_BASE - (int)p->nice);
  }
  struct process *t = l_pcb_of(p, who, &err);
  if (err != 0 || !t) return l_ret(tf, err ? err : -ESRCH);
  if (which == L_PRIO_PGRP) t = process_group(t);
  return l_ret(tf, L_PRIO_BASE - (int)t->nice);
}

static int l_proc_setpriority(struct process *p, struct trap_frame *tf) {
  int which = (int)l_argi(tf, 0);
  int who = (int)l_argi(tf, 1);
  int prio = (int)l_argi(tf, 2);
  int err = 0;

  if (which < L_PRIO_PROCESS || which > L_PRIO_USER) return l_ret(tf, -EINVAL);
  if (prio < L_NICE_MIN) prio = L_NICE_MIN;
  if (prio > L_NICE_MAX) prio = L_NICE_MAX;
  struct process *t = p;
  if (which == L_PRIO_USER) {
    if (who != 0) return l_ret(tf, -ESRCH);
  } else {
    t = l_pcb_of(p, who, &err);
    if (err != 0 || !t) return l_ret(tf, err ? err : -ESRCH);
    if (which == L_PRIO_PGRP) t = process_group(t);
  }
  sched_set_nice(t, (int8_t)prio);
  return l_ret(tf, 0);
}

/* setpgid / getpgid / getpgrp / setsid / getsid.
 *
 * Tracked per group leader in l_pgid[] / l_sid[] (0 = own pid), inherited
 * across fork() in linux_compat_sig_fork() and reset in slot_reset().
 * This gives real POSIX session/group semantics (Chrome Crashpad's fork+setsid
 * subprocess launch, daemon double-forks, shell job control) without adding
 * Linux fields to struct process. */
static int l_proc_getpgid(struct process *p, struct trap_frame *tf) {
  int err = 0;
  struct process *t = l_pcb_of(p, (int)l_argi(tf, 0), &err);
  if (err != 0 || !t) return l_ret(tf, err ? err : -ESRCH);
  return l_ret(tf, l_pid_in_caller_ns(p, l_pgid_host(t)));
}

static int l_proc_getpgrp(struct process *p, struct trap_frame *tf) {
  if (!p) return l_ret(tf, -ESRCH);
  return l_ret(tf, l_pid_in_caller_ns(p, l_pgid_host(p)));
}

static int l_proc_getsid(struct process *p, struct trap_frame *tf) {
  int err = 0;
  struct process *t = l_pcb_of(p, (int)l_argi(tf, 0), &err);
  if (err != 0 || !t) return l_ret(tf, err ? err : -ESRCH);
  return l_ret(tf, l_pid_in_caller_ns(p, l_sid_host(t)));
}

static int l_proc_setpgid(struct process *p, struct trap_frame *tf) {
  int req_pid = (int)l_argi(tf, 0);
  int req_pgid = (int)l_argi(tf, 1);
  if (req_pgid < 0) return l_ret(tf, -EINVAL);
  int err = 0;
  struct process *t = l_pcb_of(p, req_pid, &err);
  if (err != 0 || !t) return l_ret(tf, err ? err : -ESRCH);
  struct process *pgrp = process_group(p);
  struct process *tgrp = process_group(t);
  if (!pgrp || !tgrp) return l_ret(tf, -ESRCH);
  if (tgrp != pgrp && tgrp->parent_pid != pgrp->pid)
    return l_ret(tf, -ESRCH);
  int new_pgid = tgrp->pid;
  if (req_pgid > 0) {
    new_pgid = linux_ns_resolve_pid(p, req_pgid);
    if (new_pgid <= 0) return l_ret(tf, -EPERM);
  }
  uint64_t f = spinlock_acquire_irqsave(&proc_lock);
  int t_sid = l_sid_host(tgrp);
  int p_sid = l_sid_host(pgrp);
  if (t_sid != p_sid) {
    spinlock_release_irqrestore(&proc_lock, f);
    return l_ret(tf, -EPERM);
  }
  if (t_sid == tgrp->pid && new_pgid != tgrp->pid) {
    spinlock_release_irqrestore(&proc_lock, f);
    return l_ret(tf, -EPERM);
  }
  if (new_pgid != tgrp->pid) {
    int found = 0;
    for (int i = 1; i < MAX_PROCESSES; i++) {
      struct process *q = process_get_pcb(i);
      if (!q || q->is_thread || q->state == PROC_STATE_FREE ||
          q->state == PROC_STATE_EXITED || q->state == PROC_STATE_THREAD_DONE)
        continue;
      if (l_pgid_host(q) == new_pgid && l_sid_host(q) == p_sid) {
        found = 1;
        break;
      }
    }
    if (!found) {
      spinlock_release_irqrestore(&proc_lock, f);
      return l_ret(tf, -EPERM);
    }
  }
  __atomic_store_n(&l_pgid[tgrp->pid], new_pgid, __ATOMIC_RELEASE);
  spinlock_release_irqrestore(&proc_lock, f);
  return l_ret(tf, 0);
}

static int l_proc_setsid(struct process *p, struct trap_frame *tf) {
  if (!p) return l_ret(tf, -ESRCH);
  struct process *grp = process_group(p);
  if (!grp || grp->pid <= 0 || grp->pid >= MAX_PROCESSES)
    return l_ret(tf, -ESRCH);
  int my_pid = grp->pid;
  uint64_t f = spinlock_acquire_irqsave(&proc_lock);
  if (l_pgid_host(grp) == my_pid) {
    spinlock_release_irqrestore(&proc_lock, f);
    return l_ret(tf, -EPERM);
  }
  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct process *q = process_get_pcb(i);
    if (!q || q->is_thread || q->state == PROC_STATE_FREE ||
        q->state == PROC_STATE_EXITED || q->state == PROC_STATE_THREAD_DONE)
      continue;
    if (l_pgid_host(q) == my_pid) {
      spinlock_release_irqrestore(&proc_lock, f);
      return l_ret(tf, -EPERM);
    }
  }
  __atomic_store_n(&l_pgid[my_pid], my_pid, __ATOMIC_RELEASE);
  __atomic_store_n(&l_sid[my_pid], my_pid, __ATOMIC_RELEASE);
  spinlock_release_irqrestore(&proc_lock, f);
  return l_ret(tf, linux_ns_getpid(p));
}

/* sched_getaffinity(pid, len, mask) / sched_setaffinity(pid, len, mask).
 *
 * THE SHAPE: a caller passes a 128-byte cpu_set_t (CPU_SETSIZE = 1024 bits),
 * x86_64's kernel mask is one 8-byte word (nr_cpu_ids <= 64), and the syscall
 * RETURNS THE NUMBER OF BYTES WRITTEN (8) — not 0.  len < 8 is -EINVAL, not a
 * short write.
 *
 * DEVIATION, deliberate and measured against glibc: Linux leaves the guest
 * bytes past the 8 it wrote UNTOUCHED, and glibc's sched_getaffinity does not
 * zero the cpu_set_t first, so a caller that CPU_COUNTs its full 128-byte set
 * counts its own stack garbage on a real kernel too.  We zero every byte the
 * caller declared, which makes CPU_COUNT deterministic; the bits at and above
 * the online CPU count stay 0 either way.
 *
 * setaffinity is ACCEPTED, NOT ENFORCED: the native scheduler runs any ready
 * process on whichever CPU idles first and has no per-process mask (adding one
 * is scheduler work outside this lane's files).  Success is safe because
 * affinity is a performance hint; a caller that verifies with getaffinity sees
 * the online set — the same thing it asked for in every program that pins to
 * "all CPUs" and a superset for one that pins to a subset. */
static int l_proc_sched_getaffinity(struct process *p, struct trap_frame *tf) {
  int pid = (int)l_argi(tf, 0);
  uint64_t len = l_arg(tf, 1);
  uint64_t umask = l_arg(tf, 2);
  int err = 0;

  if (len < L_CPUMASK_KERNEL_BYTES) return l_ret(tf, -EINVAL);
  if (!umask) return l_ret(tf, -EFAULT);
  struct process *t = l_pcb_of(p, pid, &err);
  if (err != 0 || !t) return l_ret(tf, err ? err : -ESRCH);

  uint8_t buf[L_CPUMASK_BYTES];
  l_zero(buf, sizeof buf);
#if defined(__x86_64__)
  int ncpu = (int)smp_init_count();
#else
  int ncpu = MAX_CPUS;
#endif
  if (ncpu <= 0) ncpu = process_get_num_cpus();
  if (ncpu < 1) ncpu = 1;
  if (ncpu > L_CPUMASK_MAX_CPUS) ncpu = L_CPUMASK_MAX_CPUS;
  uint64_t boot_mask = (ncpu >= 64) ? ~0ULL : ((1ULL << ncpu) - 1ULL);
  uint64_t online = sched_online_mask() | boot_mask;
  uint64_t effective = t->cpu_affinity & online;
  if (effective == 0) effective = online;
  for (int i = 0; i < L_CPUMASK_KERNEL_BYTES; i++)
    buf[i] = (uint8_t)((effective >> (i * 8)) & 0xffu);

  uint64_t n = len > sizeof buf ? (uint64_t)sizeof buf : len;
  if (l_copy_to_user(p, umask, buf, n) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, L_CPUMASK_KERNEL_BYTES);
}

static int l_proc_sched_setaffinity(struct process *p, struct trap_frame *tf) {
  int pid = (int)l_argi(tf, 0);
  uint64_t len = l_arg(tf, 1);
  uint64_t umask = l_arg(tf, 2);
  int err = 0;

  /* Linux wants len to be a multiple of sizeof(long); anything smaller than
     the kernel mask is EINVAL. */
  if (len < L_CPUMASK_KERNEL_BYTES || (len & (L_CPUMASK_KERNEL_BYTES - 1)) != 0)
    return l_ret(tf, -EINVAL);
  if (!umask) return l_ret(tf, -EFAULT);
  uint64_t mask = 0;
  if (l_copy_from_user(p, &mask, umask, sizeof mask) != 0)
    return l_ret(tf, -EFAULT);

  struct process *t = l_pcb_of(p, pid, &err);
  if (err != 0 || !t) return l_ret(tf, err ? err : -ESRCH);

  int rc = sched_set_affinity(t, mask);
  if (rc != 0) return l_ret(tf, rc);

  extern volatile int scheduler_started;
  if (t == p && scheduler_started) {
    uint32_t cur_cpu = get_cpuid();
    if (cur_cpu < 64 && !(t->cpu_affinity & (1ULL << cur_cpu))) {
      tf->regs[0] = 0;
      schedule(tf, 1);
      return 1;
    }
  }
  return l_ret(tf, 0);
}

/* statx(332) — deliberately -ENOSYS.  glibc 2.31's stat()/fstatat() TRY statx
 * and, on ENOSYS, fall back to newfstatat (262), which this table implements
 * against the real FAT16 metadata.  Implementing statx would mean a second,
 * 256-byte layout and stx_mask/timestamp semantics to keep in sync with the
 * 144-byte one, for callers that already have a working path. */
static int l_proc_statx(struct process *p, struct trap_frame *tf) {
  (void)p;
  (void)tf;
  return l_ret(tf, -ENOSYS);
}

/* ---- the table --------------------------------------------------------- */


/* ---- timer resolution + scheduler queries + rt_sigtimedwait (Mono) ------- */

/* clock_getres(229); a NULL resolver only validates the clock id.  Mono
 * sizes its timer wheels from this.  C1-k6: the clocks read the TSC in
 * microseconds and timeouts are met by a one-shot timer, so 1 us is the
 * honest answer; the COARSE clocks keep the 100 Hz tick's 10 ms (Linux
 * answers a jiffy for them). */
static int l_proc_clock_getres(struct process *p, struct trap_frame *tf) {
  int clockid = (int)l_argi(tf, 0);
  uint64_t ures = l_arg(tf, 1);
  if (clockid < 0 || clockid > 11) return l_ret(tf, -EINVAL);
  if (!ures) return l_ret(tf, 0);
  struct { int64_t sec; int64_t nsec; } ts = {0, 1000};
  if (clockid == 5 || clockid == 6) ts.nsec = 10000000;
  if (l_copy_to_user(p, ures, &ts, sizeof ts) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

/* sched_getparam(143).  Every process is SCHED_OTHER, whose sched_priority is
 * 0 on Linux — this is an exact answer, not a stub. */
static int l_proc_sched_getparam(struct process *p, struct trap_frame *tf) {
  uint64_t uparam = l_arg(tf, 1);
  if (!uparam) return l_ret(tf, -EFAULT);
  int prio = 0;
  if (l_copy_to_user(p, uparam, &prio, sizeof prio) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

/* sched_getscheduler(145): SCHED_OTHER (0) for everyone. */
static int l_proc_sched_getscheduler(struct process *p, struct trap_frame *tf) {
  (void)p;
  return l_ret(tf, 0);
}

/* rt_sigtimedwait(137).  The compat class has no queued-signal model (the
 * header of process.c says so), so a blocking wait would have nothing to wake
 * it: report "nothing pending" with -EAGAIN and let the caller retry.  glibc's
 * sigwait loops tolerate it; Mono reaches thread creation and the managed
 * runtime with this answer (measured). */
/* C1-k6 round 2: a signal of the set that IS pending is taken now (blocked
 * SIG_DFL signals are queued since round 1, docs/cp-k6.md §4): its number
 * is returned and siginfo filled (si_signo, si_code, si_pid).  Nothing
 * pending is still -EAGAIN at once, whatever the timeout (no blocking wait:
 * the Mono note above). */
static int l_proc_rt_sigtimedwait(struct process *p, struct trap_frame *tf) {
  extern int l_sig_dequeue(struct process *cur, uint64_t mask, int *code, int *pid);
  uint64_t uset = l_arg(tf, 0), uinfo = l_arg(tf, 1);
  if (l_arg(tf, 3) != 8) return l_ret(tf, -EINVAL);
  uint64_t set = 0;
  if (!uset || l_copy_from_user(p, &set, uset, 8) != 0) return l_ret(tf, -EFAULT);
  set &= ~((1ull << (9 - 1)) | (1ull << (19 - 1)));
  int code = 0, pid = 0;
  int sig = l_sig_dequeue(p, set, &code, &pid);
  if (!sig) return l_ret(tf, -EAGAIN);
  if (uinfo) {
    uint8_t si[128];
    for (int i = 0; i < 128; i++) si[i] = 0;
    uint32_t v[6] = {(uint32_t)sig, 0, (uint32_t)code, 0, (uint32_t)pid, 0};
    for (int w = 0; w < 6; w++)
      for (int b = 0; b < 4; b++) si[w * 4 + b] = (uint8_t)(v[w] >> (8 * b));
    if (l_copy_to_user(p, uinfo, si, sizeof si) != 0) return l_ret(tf, -EFAULT);
  }
  return l_ret(tf, sig);
}


/* statfs(137).  The compat class's processes see one filesystem; report the
 * FAT page size and Linux's 255-byte name limit with free space taken from a
 * zeroed counter (Mono only asks to decide whether it can write a temp file).
 * Layout is the 120-byte x86-64 struct statfs. */
struct l_statfs {
  int64_t f_type, f_bsize;
  uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
  int32_t f_fsid[2];
  int64_t f_namelen, f_frsize, f_flags, f_spare[4];
};
static int l_proc_statfs(struct process *p, struct trap_frame *tf) {
  uint64_t upath = l_arg(tf, 0);
  uint64_t uout = l_arg(tf, 1);
  if (!uout) return l_ret(tf, -EFAULT);
  char abs[VFS_PATH_MAX];
  int r = l_resolve_at_path(p, L_AT_FDCWD, upath, abs, sizeof abs);
  if (r != 0) return l_ret(tf, r);
  struct l_statfs st;
  for (unsigned i = 0; i < sizeof st; i++) ((uint8_t *)&st)[i] = 0;
  struct vfs_statfs vsf;
  for (unsigned i = 0; i < sizeof vsf; i++) ((uint8_t *)&vsf)[i] = 0;
  if (vfs_statfs_path(abs, &vsf) == 0) {
    st.f_type = (int64_t)vsf.f_type;
    st.f_bsize = (int64_t)(vsf.bsize ? vsf.bsize : 4096);
    st.f_blocks = vsf.blocks;
    st.f_bfree = vsf.bfree;
    st.f_bavail = vsf.bavail;
    st.f_files = vsf.files;
    st.f_ffree = vsf.ffree;
    st.f_fsid[0] = (int32_t)(vsf.fsid & 0xFFFFFFFFu);
    st.f_fsid[1] = (int32_t)((vsf.fsid >> 32) & 0xFFFFFFFFu);
    st.f_namelen = (int64_t)(vsf.namelen ? vsf.namelen : 255);
    st.f_frsize = st.f_bsize;
    st.f_flags = (int64_t)vsf.flags;
  } else {
    /* Virtual/non-statfs fallback (e.g. /proc, /sys, /dev). */
    st.f_type = 0x4d44; /* MSDOS_SUPER_MAGIC */
    st.f_bsize = 4096;
    st.f_namelen = 255;
    st.f_frsize = 4096;
  }
  if (l_copy_to_user(p, uout, &st, sizeof st) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

/* Gate C1/C2: fstatfs(138) fallback for non-tmpfs, non-ext2 fds (tmpfs_compat
 * and ext2_compat answer first for their own fds and decline everything else). */
static int l_proc_fstatfs(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t uout = l_arg(tf, 1);
  int ft = file_fd_type(p, fd);
  if (ft < 0) return l_ret(tf, -EBADF);
  if (!uout) return l_ret(tf, -EFAULT);
  struct l_statfs st;
  l_zero(&st, sizeof st);
  st.f_bsize = 4096;
  st.f_namelen = 255;
  st.f_frsize = 4096;
  switch ((file_type_t)ft) {
  case FILE_TYPE_PIPE:
    st.f_type = 0x50495045LL; /* PIPEFS_MAGIC */
    break;
  case FILE_TYPE_SOCKET:
  case FILE_TYPE_UNIXSOCK:
    st.f_type = 0x534f434bLL; /* SOCKFS_MAGIC */
    break;
  case FILE_TYPE_NFS:
  case FILE_TYPE_NFSDIR:
    st.f_type = 0x6969LL; /* NFS_SUPER_MAGIC */
    break;
  case FILE_TYPE_PROCFD:
  case FILE_TYPE_PROCTASK:
  case FILE_TYPE_PROCMAPS:
  case FILE_TYPE_PROCINFO:
    st.f_type = 0x9fa0LL; /* PROC_SUPER_MAGIC */
    break;
  case FILE_TYPE_MEMFD:
  case FILE_TYPE_TMPFS:
  case FILE_TYPE_TMPFSDIR:
  case FILE_TYPE_DEVNULL:
  case FILE_TYPE_DEVZERO:
  case FILE_TYPE_DEVURANDO:
  case FILE_TYPE_DEVINPUT:
  case FILE_TYPE_DEVFB:
  case FILE_TYPE_CONSOLE:
  case FILE_TYPE_DEVGPU:
  case FILE_TYPE_DEVSND:
  case FILE_TYPE_DRM:
  case FILE_TYPE_DRIDIR:
  case FILE_TYPE_HBRDP:
    st.f_type = (int64_t)TMPFS_MAGIC;
    break;
  case FILE_TYPE_TIMERFD:
  case FILE_TYPE_EPOLL:
  case FILE_TYPE_EVENTFD:
  case FILE_TYPE_SIGNALFD:
  case FILE_TYPE_INOTIFY:
  case FILE_TYPE_PIDFD:
  case FILE_TYPE_NTSYNC:
    st.f_type = 0x09041934LL; /* ANON_INODE_FS_MAGIC */
    break;
  case FILE_TYPE_EXT2:
  case FILE_TYPE_EXT2DIR:
    st.f_type = 0xef53LL; /* EXT2_SUPER_MAGIC */
    break;
  case FILE_TYPE_PTY:
  case FILE_TYPE_PTSDIR:
    st.f_type = 0x1cd1LL; /* DEVPTS_SUPER_MAGIC */
    break;
  default:
    st.f_type = 0x4d44LL; /* MSDOS_SUPER_MAGIC */
    break;
  }
  if (l_copy_to_user(p, uout, &st, sizeof st) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

/* Gate C1/C2: pidfd_open(434) — returns an O_CLOEXEC pidfd for a live
 * thread-group leader.  Readable (POLLIN) when the target exits. */
#ifndef L_SYS_getpgrp
#define L_SYS_getpgrp    111
#endif
#ifndef L_SYS_fstatfs
#define L_SYS_fstatfs    138
#endif
#ifndef L_SYS_waitid
#define L_SYS_waitid     247
#endif
#ifndef L_SYS_pidfd_open
#define L_SYS_pidfd_open 434
#endif

static int l_proc_pidfd_open(struct process *p, struct trap_frame *tf) {
  int vpid = (int)l_argi(tf, 0);
  uint32_t flags = (uint32_t)l_argi(tf, 1);
  if (vpid <= 0) return l_ret(tf, -EINVAL);
  if (flags & ~0x800u /* PIDFD_NONBLOCK */) return l_ret(tf, -EINVAL);
  int hpid = linux_ns_resolve_pid(p, vpid);
  if (hpid <= 0) return l_ret(tf, -ESRCH);
  uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
  struct process *t = process_get_pcb(hpid);
  int err = 0;
  if (!t || t->state == PROC_STATE_FREE) err = -ESRCH;
  else if (t->is_thread) err = -EINVAL;
  spinlock_release_irqrestore(&proc_lock, pf);
  if (err) return l_ret(tf, err);
  return l_ret(tf, file_pidfd_create(p, hpid, (int)flags));
}

/* Rewind and park a compat syscall (same contract as linux_compat_fd.c l_park). */
static int l_proc_park(struct process *p, struct trap_frame *tf) {
  if (linux_compat_sig_deliverable(p)) {
    uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
    if (p->state == PROC_STATE_BLOCKED) p->state = PROC_STATE_RUNNING;
    spinlock_release_irqrestore(&proc_lock, pf);
    return l_ret(tf, -EINTR);
  }
#ifdef __x86_64__
  if ((tf->cs & 3) == 3) tf->elr -= 2;
#else
  tf->elr -= 4;
#endif
  p->sig_park_kind = 2;
  p->sig_park_nr = 0;
  save_context(p, tf);
  schedule(tf, 0);
  return 1;
}

/* Gate C1/C2: waitid(247) — P_ALL(0), P_PID(1), P_PGID(2), P_PIDFD(3).
 * Supports WNOHANG(1), WSTOPPED(2), WEXITED(4), WCONTINUED(8), WNOWAIT(0x01000000). */
static int l_proc_waitid(struct process *p, struct trap_frame *tf) {
  int which = (int)l_argi(tf, 0);
  int upid = (int)l_argi(tf, 1);
  uint64_t uinfop = l_arg(tf, 2);
  int options = (int)l_argi(tf, 3);
  uint64_t uru = l_arg(tf, 4);

  const int valid_opts = 1 | 2 | 4 | 8 | 0x01000000;
  if (options & ~valid_opts) return l_ret(tf, -EINVAL);
  if (!(options & (2 | 4 | 8))) return l_ret(tf, -EINVAL);

  uint32_t pid_seq = 0;
  if (which == 3 /* P_PIDFD */) {
    if (upid < 0) return l_ret(tf, -EBADF);
    int resolved = file_pidfd_pid(p, upid, &pid_seq);
    if (resolved < 0) return l_ret(tf, resolved);
    which = 1; /* P_PID */
    upid = resolved;
  } else if (which == 1 /* P_PID */) {
    if (upid <= 0) return l_ret(tf, -EINVAL);
    int hpid = linux_ns_resolve_pid(p, upid);
    if (hpid <= 0) return l_ret(tf, -ECHILD);
    upid = hpid;
  } else if (which == 2 /* P_PGID */) {
    if (upid < 0) return l_ret(tf, -EINVAL);
    if (upid == 0) upid = process_group(p)->pid;
    else {
      int hpid = linux_ns_resolve_pid(p, upid);
      if (hpid <= 0) return l_ret(tf, -ECHILD);
      upid = hpid;
    }
  } else if (which != 0 /* P_ALL */) {
    return l_ret(tf, -EINVAL);
  }

  if (uinfop && !l_user_ok(p, uinfop, 128, 1)) return l_ret(tf, -EFAULT);
  if (uru && !l_user_ok(p, uru, (uint64_t)sizeof(struct ho_rusage), 1))
    return l_ret(tf, -EFAULT);

  for (;;) {
    uint64_t seen = poll_seq_snapshot();
    int child_pid = 0, child_st = 0;
    struct ho_rusage ru;
    l_zero(&ru, sizeof ru);
    int rc = process_waitid_try(p, which, upid, pid_seq, options,
                                &child_pid, &child_st, uru ? &ru : 0);
    if (rc < 0) return l_ret(tf, rc);
    if (rc == 1) {
      struct process *ch = process_get_pcb(child_pid);
      int si_vpid = ch ? linux_ns_vpid_in_caller(p, ch) : child_pid;
      if (si_vpid <= 0) si_vpid = child_pid;
      if (uinfop) {
        uint8_t si[128];
        l_zero(si, sizeof si);
        uint32_t code = ((child_st & 0x7f) == 0) ? 1u /* CLD_EXITED */
                                                 : 2u /* CLD_KILLED */;
        uint32_t status = ((child_st & 0x7f) == 0)
                              ? (uint32_t)((child_st >> 8) & 0xff)
                              : (uint32_t)(child_st & 0x7f);
        /* 64-bit Linux siginfo_t: signo@0, errno@4, code@8, pad@12,
         * si_pid@16, si_uid@20, si_status@24 (byte-wise LE). */
        uint32_t w[7] = {17u /* SIGCHLD */, 0u, code, 0u,
                         (uint32_t)si_vpid, 0u, status};
        for (int i = 0; i < 7; i++)
          for (int b = 0; b < 4; b++)
            si[i * 4 + b] = (uint8_t)(w[i] >> (8 * b));
        if (l_copy_to_user(p, uinfop, si, sizeof si) != 0)
          return l_ret(tf, -EFAULT);
      }
      if (uru && l_copy_to_user(p, uru, &ru, sizeof ru) != 0)
        return l_ret(tf, -EFAULT);
      return l_ret(tf, 0);
    }
    if (options & 1 /* WNOHANG */) {
      if (uinfop) {
        uint8_t si[128];
        l_zero(si, sizeof si);
        if (l_copy_to_user(p, uinfop, si, sizeof si) != 0)
          return l_ret(tf, -EFAULT);
      }
      return l_ret(tf, 0);
    }
    if (linux_compat_sig_deliverable(p)) return l_ret(tf, -EINTR);
    uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
    if (!process_park_ok_locked(p)) {
      spinlock_release_irqrestore(&proc_lock, pf);
      return l_ret(tf, -EINTR);
    }
    if (poll_park_locked(p, seen)) {
      spinlock_release_irqrestore(&proc_lock, pf);
      continue;
    }
    proc_set_deadline_us(p, timer_get_us() + 250000);
    p->state = PROC_STATE_BLOCKED;
    spinlock_release_irqrestore(&proc_lock, pf);
    return l_proc_park(p, tf);
  }
}

/* sched_get_priority_max/min(146/147): SCHED_OTHER has the single priority 0,
 * so Linux's answer for the default policy is 0 for both. */
static int l_proc_sched_prio_max(struct process *p, struct trap_frame *tf) {
  (void)p; (void)tf; return l_ret(tf, 0);
}
static int l_proc_sched_prio_min(struct process *p, struct trap_frame *tf) {
  (void)p; (void)tf; return l_ret(tf, 0);
}

/* sched_rr_get_interval(148): no SCHED_RR class exists, so the interval is 0. */
static int l_proc_sched_rr_interval(struct process *p, struct trap_frame *tf) {
  uint64_t uout = l_arg(tf, 1);
  struct { int64_t sec, nsec; } ts = {0, 0};
  if (!uout) return l_ret(tf, -EFAULT);
  if (l_copy_to_user(p, uout, &ts, sizeof ts) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}


/* sched_setscheduler(144).  Only SCHED_OTHER is real here; accepting it for
 * this process (or a thread of it) is exact, and anything else is refused
 * with -EPERM rather than silently pretended. */
static int l_proc_sched_setscheduler(struct process *p, struct trap_frame *tf) {
  int policy = (int)l_argi(tf, 2);
  if (policy != 0 /* SCHED_OTHER */) return l_ret(tf, -EPERM);
  (void)p;
  return l_ret(tf, 0);
}

/* rt_sigsuspend(130): atomically install `mask` and sleep until a signal is
 * delivered.  Linux restores the pre-suspend mask BEFORE running the handler
 * and the syscall returns -EINTR afterwards.
 *
 * This number is not optional for the RimWorld track: Boehm's GC suspend
 * handler is exactly
 *     sem_post(GC_suspend_ack_sem);
 *     do { sigsuspend(&{restart signal only}); } while (GC_world_is_stopped);
 * (libmonobdwgc GC_suspend_handler_inner, measured).  With the number missing
 * the guest got -ENOSYS, so every "suspended" worker busy-spun in user space
 * instead of parking: the world was never really stopped, the suspend acked
 * late or not at all, and the handshake's timing became a race (section 23:
 * the 8th SIGPWR planted, no [RT]). */
static int l_pending_under(struct process *p, uint64_t mask) {
  struct process *grp = process_group(p);
  uint64_t pend = p->sig_pending | p->sig_pending_dir;
  if (grp != p) pend |= grp->sig_pending;
  for (int s = 1; s < HO_SIG_MAX; s++) {
    uint64_t bit = 1ull << (s - 1);
    if (!(pend & bit)) continue;
    if (s == HO_SIGKILL || s == HO_SIGSTOP) continue;
    if (mask & bit) continue;
    if (grp->sig_handler[s] == HO_SIG_IGN) continue;
    return s;
  }
  return 0;
}

static int l_proc_rt_sigsuspend(struct process *p, struct trap_frame *tf) {
  uint64_t umask = l_arg(tf, 0);
  uint64_t size = l_arg(tf, 1);
  if (size != 8) return l_ret(tf, -EINVAL);
  uint64_t nm = 0;
  if (l_copy_from_user(p, &nm, umask, sizeof nm) != 0)
    return l_ret(tf, -EFAULT);
  /* SIGKILL/SIGSTOP cannot be blocked, exactly like rt_sigprocmask. */
  nm &= ~((1ull << (L_SIGKILL - 1)) | (1ull << (L_SIGSTOP - 1)));

  /* A signal already pending and permitted by the new mask delivers now. */
  if (l_pending_under(p, nm)) return l_ret(tf, -EINTR);

  p->sig_saved_mask = linux_compat_sigmask_get(p);
  p->sig_suspended = 1;
  linux_compat_sigmask_set(p, nm);
  /* The result must be in the saved frame: schedule() saves tf, and the
     guest resumes with rax from that copy (the l_block_ms rule). */
  tf->regs[0] = (uint64_t)(int64_t)-EINTR;
  {
    /* M6/L45: the pending check and the block MUST be one critical section.
       process_signal() holds proc_lock across "set the pending bit + wake any
       park", so a check made outside the lock can lose the wake: the signal
       lands after we saw "nothing pending" but before state=BLOCKED, the
       sender finds the thread still READY and wakes nobody, and sigsuspend
       then sleeps for ever with an unblocked signal pending on it.  That is
       exactly Boehm's GC restart signal (SIGXCPU) against a thread sitting in
       GC_suspend_handler_inner's sigsuspend: the world stop is never released,
       the suspended worker keeps every lock it held, and Mono's ThreadPool can
       never grow again.  Re-check under the same lock that the sender takes. */
    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    /* C1-thr: a task killed while inside the syscall is never re-parked. */
    int late = l_pending_under(p, nm) || (p->state == PROC_STATE_EXITED || p->state == PROC_STATE_THREAD_DONE);
    if (late) {
      /* The signal won the race: do not park.  Linux restores the
         pre-suspend mask and returns -EINTR; the handler runs at this
         syscall's trap exit. */
      p->sig_suspended = 0;
      linux_compat_sigmask_set(p, p->sig_saved_mask);
      p->sig_saved_mask = 0;
      spinlock_release_irqrestore(&proc_lock, flags);
      return l_ret(tf, -EINTR);
    }
    p->wake_ms = 0;
    p->sig_park_kind = 1;
    p->park_since_ms = timer_get_ms();
    p->state = PROC_STATE_BLOCKED;
    spinlock_release_irqrestore(&proc_lock, flags);
  }
  {
    /* One row per (thread) sigsuspend: the park this signal has to break.
       A restart signal that never wakes one of these is the starvation. */
    static uint8_t sp_rows[MAX_PROCESSES];
    int sp = (p->pid > 0 && p->pid < MAX_PROCESSES) ? p->pid : 0;
    if (sp && sp_rows[sp] < 3) {
      sp_rows[sp]++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SIGSP] pid=");
      kl_i(&kl, p->pid);
      kl_s(&kl, " mask=");
      kl_hex(&kl, (unsigned long)nm);
      kl_s(&kl, " pend=");
      kl_hex(&kl, (unsigned long)(p->sig_pending |
                                  (process_group(p) != p
                                       ? process_group(p)->sig_pending
                                       : 0)));
      kl_s(&kl, " inh=");
      kl_i(&kl, p->sig_in_handler);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
  schedule(tf, 0);
  return 1;
}

/* ---- execve / execveat (cp/exec) -----------------------------------------
 * linux_execve() (src/kernel/linux_exec.c) either installs the new image and
 * leaves the trap frame entering it (every GPR, rax included, already 0), or
 * returns -errno with the caller untouched, or -- past the point of no
 * return -- has killed the process and rescheduled, in which case `tf` now
 * belongs to another context and must not be written. */
static int l_proc_execve_common(struct process *p, struct trap_frame *tf,
                                int dirfd, uint64_t path, uint64_t argv,
                                uint64_t envp, int flags) {
  int rc = linux_execve(p, tf, dirfd, path, argv, envp, flags);
  if (rc == LX_EXEC_DONE || rc == LX_EXEC_GONE) return 1;
  return l_ret(tf, rc);
}

static int l_proc_execve(struct process *p, struct trap_frame *tf) {
  return l_proc_execve_common(p, tf, L_AT_FDCWD, l_arg(tf, 0), l_arg(tf, 1),
                              l_arg(tf, 2), 0);
}

static int l_proc_execveat(struct process *p, struct trap_frame *tf) {
  return l_proc_execve_common(p, tf, (int)l_argi(tf, 0), l_arg(tf, 1),
                              l_arg(tf, 2), l_arg(tf, 3), (int)l_argi(tf, 4));
}

const struct l_sysent l_tab_proc[] = { {L_SYS_rt_sigaction, l_proc_rt_sigaction, "rt_sigaction"}, {L_SYS_rt_sigprocmask, l_proc_rt_sigprocmask, "rt_sigprocmask"}, {L_SYS_rt_sigreturn, l_proc_rt_sigreturn, "rt_sigreturn"}, {L_SYS_sigaltstack, l_proc_sigaltstack, "sigaltstack"}, {L_SYS_kill, l_proc_kill, "kill"}, {L_SYS_tkill, l_proc_tkill, "tkill"}, {L_SYS_tgkill, l_proc_tgkill, "tgkill"}, {L_SYS_stat, l_proc_stat, "stat"}, {L_SYS_fstat, l_proc_fstat, "fstat"}, {L_SYS_lstat, l_proc_lstat, "lstat"}, {L_SYS_newfstatat, l_proc_newfstatat, "newfstatat"}, {L_SYS_statx, l_proc_statx, "statx"}, {L_SYS_readlink, l_proc_readlink, "readlink"}, {L_SYS_readlinkat, l_proc_readlinkat, "readlinkat"}, {L_SYS_getrlimit, l_proc_getrlimit, "getrlimit"}, {L_SYS_setrlimit, l_proc_setrlimit, "setrlimit"}, {L_SYS_prlimit64, l_proc_prlimit64, "prlimit64"}, {L_SYS_sysinfo, l_proc_sysinfo, "sysinfo"}, {L_SYS_times, l_proc_times, "times"}, {L_SYS_getrusage, l_proc_getrusage, "getrusage"}, {L_SYS_umask, l_proc_umask, "umask"}, {L_SYS_access, l_proc_access, "access"}, {L_SYS_faccessat, l_proc_faccessat, "faccessat"}, {L_SYS_faccessat2, l_proc_faccessat2, "faccessat2"}, {L_SYS_prctl, l_proc_prctl, "prctl"}, {L_SYS_getpriority, l_proc_getpriority, "getpriority"}, {L_SYS_setpriority, l_proc_setpriority, "setpriority"}, {L_SYS_setpgid, l_proc_setpgid, "setpgid"}, {L_SYS_getpgid, l_proc_getpgid, "getpgid"}, {L_SYS_setsid, l_proc_setsid, "setsid"}, {L_SYS_getsid, l_proc_getsid, "getsid"}, {L_SYS_sched_getaffinity, l_proc_sched_getaffinity, "sched_getaffinity"}, {L_SYS_sched_setaffinity, l_proc_sched_setaffinity, "sched_setaffinity"}, {L_SYS_execve, l_proc_execve, "execve"}, {L_SYS_execveat, l_proc_execveat, "execveat"},
  {L_SYS_clock_getres, l_proc_clock_getres, "clock_getres"},
  {L_SYS_sched_getparam, l_proc_sched_getparam, "sched_getparam"},
  {L_SYS_sched_getscheduler, l_proc_sched_getscheduler, "sched_getscheduler"},
  {L_SYS_rt_sigtimedwait, l_proc_rt_sigtimedwait, "rt_sigtimedwait"},
  {L_SYS_rt_sigpending, l_proc_rt_sigpending, "rt_sigpending"},
  {L_SYS_rt_sigsuspend, l_proc_rt_sigsuspend, "rt_sigsuspend"},
  {L_SYS_statfs, l_proc_statfs, "statfs"},
  {L_SYS_sched_get_priority_max, l_proc_sched_prio_max, "sched_get_priority_max"},
  {L_SYS_sched_get_priority_min, l_proc_sched_prio_min, "sched_get_priority_min"},
  {L_SYS_sched_rr_get_interval, l_proc_sched_rr_interval, "sched_rr_get_interval"},
  {L_SYS_sched_setscheduler, l_proc_sched_setscheduler, "sched_setscheduler"},
  /* cp/sys */
  {L_SYS_process_vm_readv, l_proc_process_vm_readv, "process_vm_readv"},
  {L_SYS_process_vm_writev, l_proc_process_vm_writev, "process_vm_writev"},
  /* Gate C1/C2 */
  {L_SYS_getpgrp, l_proc_getpgrp, "getpgrp"},
  {L_SYS_fstatfs, l_proc_fstatfs, "fstatfs"},
  {L_SYS_waitid, l_proc_waitid, "waitid"},
  {L_SYS_pidfd_open, l_proc_pidfd_open, "pidfd_open"},
  L_SYSENT_END
};

#ifdef KERNEL_MODE_UNIT_TEST
#include "unit_test.h"

static void l_proc_set_arg(struct trap_frame *tf, int i, uint64_t v) {
#ifdef __x86_64__
  static const unsigned char idx[6] = {5, 4, 3, 9, 7, 8};
  if (i >= 0 && i < 6) tf->regs[idx[i]] = v;
#else
  if (i >= 0 && i < 6) tf->regs[i] = v;
#endif
}

void c0_syscalls_test_suite(void) {
  uart_puts("c0_syscalls_test_suite:\n");
  uart_puts("  Running test_c0_pidfd_waitid_kbuf...\n");
  tests_run++;

  int parent_pid = process_create();
  ASSERT(parent_pid > 0);
  struct process *par = process_get_pcb(parent_pid);
  par->is_kernel_process = 1;
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, parent_pid);

  int child_pid = process_create();
  ASSERT(child_pid > 0);
  struct process *ch = process_get_pcb(child_pid);
  ch->is_kernel_process = 1;
  ch->parent_pid = parent_pid;
  ch->state = PROC_STATE_READY;

  /* 1. pidfd_create, O_CLOEXEC, live -> not readable, exited -> POLLIN. */
  int pfd = file_pidfd_create(par, child_pid, 0);
  ASSERT(pfd >= 0);
  EXPECT_EQ(file_fcntl(par, pfd, K_F_GETFD, 0), K_FD_CLOEXEC);
  EXPECT_EQ(file_fd_type(par, pfd), (int)FILE_TYPE_PIDFD);
  uint32_t seq = 0;
  EXPECT_EQ(file_pidfd_pid(par, pfd, &seq), child_pid);
  ASSERT(seq != 0);

  uint32_t rgen = 99, tgen = 99;
  int rev = file_poll_fd_ex(par, pfd, K_POLLIN, &rgen, &tgen);
  EXPECT_EQ(rev & K_POLLIN, 0);
  EXPECT_EQ((int)rgen, 0);

  /* 2. waitid_try on live child -> 0 (alive, not exited). */
  int out_pid = 0, out_st = 0;
  struct ho_rusage ru;
  EXPECT_EQ(process_waitid_try(par, 1 /* P_PID */, child_pid, seq, 4 /* WEXITED */,
                               &out_pid, &out_st, &ru), 0);

  /* 3. Simulate child exit -> pidfd becomes POLLIN (rx_gen 1), waitid WNOWAIT
   *    sees it without reaping, then normal waitid reaps it, then -ECHILD. */
  ch->exit_status = (42 << 8);
  ch->state = PROC_STATE_EXITED;
  rev = file_poll_fd_ex(par, pfd, K_POLLIN, &rgen, &tgen);
  EXPECT_EQ(rev & K_POLLIN, K_POLLIN);
  EXPECT_EQ((int)rgen, 1);

  EXPECT_EQ(process_waitid_try(par, 1, child_pid, seq, 4 | 0x01000000 /* WNOWAIT */,
                               &out_pid, &out_st, &ru), 1);
  EXPECT_EQ(out_pid, child_pid);
  EXPECT_EQ((out_st >> 8) & 0xff, 42);
  EXPECT_EQ((int)ch->state, (int)PROC_STATE_EXITED);

  out_pid = 0; out_st = 0;
  EXPECT_EQ(process_waitid_try(par, 0 /* P_ALL */, 0, 0, 4 /* WEXITED */,
                               &out_pid, &out_st, &ru), 1);
  EXPECT_EQ(out_pid, child_pid);
  EXPECT_EQ((out_st >> 8) & 0xff, 42);
  EXPECT_EQ((int)ch->state, (int)PROC_STATE_FREE);

  /* Already reaped -> -ECHILD. */
  EXPECT_EQ(process_waitid_try(par, 1, child_pid, seq, 4, &out_pid, &out_st, 0),
            -ECHILD);
  /* Stale seq after reuse is still readable (dead) on pidfd. */
  rev = file_poll_fd_ex(par, pfd, K_POLLIN, &rgen, &tgen);
  EXPECT_EQ(rev & K_POLLIN, K_POLLIN);

  /* 4. file_read_kbuf / file_write_kbuf across two memfds (sendfile/copy_file_range core). */
  int m1 = file_memfd_create(par, "c0_src", 0);
  int m2 = file_memfd_create(par, "c0_dst", 0);
  ASSERT(m1 >= 0 && m2 >= 0);
  EXPECT_EQ(file_fd_type(par, m1), (int)FILE_TYPE_MEMFD);
  const char payload[] = "HobbyOS-C0-sendfile-copy_file_range";
  int plen = (int)sizeof(payload) - 1;
  EXPECT_EQ(file_write_kbuf(par, m1, payload, plen, 0, 0), plen);

  int64_t roff = 8; /* "C0-..." */
  int64_t woff = 4;
  char tmp[64];
  int got = file_read_kbuf(par, m1, tmp, 11, &roff, 0);
  EXPECT_EQ(got, 11);
  EXPECT_EQ((int)roff, 19);
  EXPECT_EQ(file_write_kbuf(par, m2, tmp, got, &woff, 0), 11);
  EXPECT_EQ((int)woff, 15);
  /* Verify m1 cursor did NOT move on positioned read (still plen). */
  int err = 0;
  EXPECT_EQ((int)file_seek(par, m1, 0, 1, &err), plen);
  char verify[32];
  for (int i = 0; i < (int)sizeof verify; i++) verify[i] = 0;
  int64_t voff = 4;
  EXPECT_EQ(file_read_kbuf(par, m2, verify, 11, &voff, 0), 11);
  for (int i = 0; i < 11; i++)
    EXPECT_EQ(verify[i], payload[8 + i]);

  file_close(par, m1);
  file_close(par, m2);
  file_close(par, pfd);

  /* 5. PR_SET_CHILD_SUBREAPER / PR_GET_CHILD_SUBREAPER & orphan reparenting. */
  {
    par->as = vm_as_create((uint64_t)parent_pid);
    ASSERT(par->as != 0);
    int64_t ubuf = vm_mmap(par, 0, 4096, VM_PROT_READ | VM_PROT_WRITE,
                           VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
    ASSERT(ubuf > 0);
    struct trap_frame ptf;
    l_zero(&ptf, sizeof ptf);
    /* Get initial 0, set 1, get 1, EFAULT on NULL. */
    l_proc_set_arg(&ptf, 0, L_PR_GET_CHILD_SUBREAPER);
    l_proc_set_arg(&ptf, 1, (uint64_t)ubuf);
    EXPECT_EQ(l_proc_prctl(par, &ptf), 1);
    EXPECT_EQ((int)ptf.regs[0], 0);
    int got_sr = -1;
    EXPECT_EQ(l_copy_from_user(par, &got_sr, (uint64_t)ubuf, sizeof got_sr), 0);
    EXPECT_EQ(got_sr, 0);

    l_proc_set_arg(&ptf, 0, L_PR_SET_CHILD_SUBREAPER);
    l_proc_set_arg(&ptf, 1, 1);
    EXPECT_EQ(l_proc_prctl(par, &ptf), 1);
    EXPECT_EQ((int)ptf.regs[0], 0);
    EXPECT_EQ((int)par->is_subreaper, 1);

    l_proc_set_arg(&ptf, 0, L_PR_GET_CHILD_SUBREAPER);
    l_proc_set_arg(&ptf, 1, (uint64_t)ubuf);
    EXPECT_EQ(l_proc_prctl(par, &ptf), 1);
    EXPECT_EQ((int)ptf.regs[0], 0);
    EXPECT_EQ(l_copy_from_user(par, &got_sr, (uint64_t)ubuf, sizeof got_sr), 0);
    EXPECT_EQ(got_sr, 1);

    l_proc_set_arg(&ptf, 0, L_PR_GET_CHILD_SUBREAPER);
    l_proc_set_arg(&ptf, 1, 0);
    EXPECT_EQ(l_proc_prctl(par, &ptf), 1);
    EXPECT_EQ((int64_t)ptf.regs[0], -EFAULT);

    /* Multi-generation reparenting:
     * par (subreaper=1) -> inner (subreaper=1) -> mid -> {live_gc, zmb_gc}
     * Kill mid -> both reparent to inner (nearest living subreaper).
     * Kill inner -> both reparent to par; zmb_gc stays EXITED and is reaped by par. */
    int inner_pid = process_create();
    int mid_pid = process_create();
    int live_pid = process_create();
    int zmb_pid = process_create();
    ASSERT(inner_pid > 0 && mid_pid > 0 && live_pid > 0 && zmb_pid > 0);
    struct process *inner = process_get_pcb(inner_pid);
    struct process *mid = process_get_pcb(mid_pid);
    struct process *live_gc = process_get_pcb(live_pid);
    struct process *zmb_gc = process_get_pcb(zmb_pid);
    inner->parent_pid = parent_pid;
    inner->is_subreaper = 1;
    inner->state = PROC_STATE_BLOCKED;
    mid->parent_pid = inner_pid;
    mid->state = PROC_STATE_BLOCKED;
    live_gc->parent_pid = mid_pid;
    live_gc->state = PROC_STATE_BLOCKED;
    zmb_gc->parent_pid = mid_pid;
    zmb_gc->exit_status = (77 << 8);
    zmb_gc->state = PROC_STATE_EXITED;

    process_kill_group_sig(mid, HO_SIGTERM);
    EXPECT_EQ(live_gc->parent_pid, inner_pid);
    EXPECT_EQ(zmb_gc->parent_pid, inner_pid);
    EXPECT_EQ((int)zmb_gc->state, (int)PROC_STATE_EXITED);

    process_kill_group_sig(inner, HO_SIGTERM);
    EXPECT_EQ(live_gc->parent_pid, parent_pid);
    EXPECT_EQ(zmb_gc->parent_pid, parent_pid);
    EXPECT_EQ((int)zmb_gc->state, (int)PROC_STATE_EXITED);

    /* par reaps zmb_gc via waitid */
    out_pid = 0; out_st = 0;
    EXPECT_EQ(process_waitid_try(par, 1, zmb_pid, 0, 4, &out_pid, &out_st, 0), 1);
    EXPECT_EQ(out_pid, zmb_pid);
    EXPECT_EQ((out_st >> 8) & 0xff, 77);
    EXPECT_EQ((int)zmb_gc->state, (int)PROC_STATE_FREE);

    /* Non-subreaper parent dying reaps EXITED child and orphans live child to -1. */
    par->is_subreaper = 0;
    int mid2_pid = process_create();
    int zmb2_pid = process_create();
    ASSERT(mid2_pid > 0 && zmb2_pid > 0);
    struct process *mid2 = process_get_pcb(mid2_pid);
    struct process *zmb2 = process_get_pcb(zmb2_pid);
    mid2->parent_pid = parent_pid;
    mid2->state = PROC_STATE_BLOCKED;
    live_gc->parent_pid = mid2_pid;
    zmb2->parent_pid = mid2_pid;
    zmb2->state = PROC_STATE_EXITED;
    process_kill_group_sig(mid2, HO_SIGTERM);
    EXPECT_EQ(live_gc->parent_pid, -1);
    EXPECT_EQ((int)zmb2->state, (int)PROC_STATE_FREE);

    /* Clean up remaining test slots. */
    process_waitid_try(par, 1, mid_pid, 0, 4, &out_pid, &out_st, 0);
    process_waitid_try(par, 1, inner_pid, 0, 4, &out_pid, &out_st, 0);
    process_waitid_try(par, 1, mid2_pid, 0, 4, &out_pid, &out_st, 0);
    live_gc->state = PROC_STATE_FREE;
    struct addr_space *pas = par->as;
    par->as = 0;
    vm_as_teardown(pas);
  }

  /* 6. PR_SET_PDEATHSIG / PR_GET_PDEATHSIG validation, exec/fork rules, and delivery. */
  {
    par->as = vm_as_create((uint64_t)parent_pid);
    ASSERT(par->as != 0);
    int64_t ubuf = vm_mmap(par, 0, 4096, VM_PROT_READ | VM_PROT_WRITE,
                           VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, -1, 0);
    ASSERT(ubuf > 0);
    struct trap_frame ptf;
    l_zero(&ptf, sizeof ptf);

    /* Invalid signal numbers -> -EINVAL. */
    l_proc_set_arg(&ptf, 0, L_PR_SET_PDEATHSIG);
    l_proc_set_arg(&ptf, 1, 65ULL);
    EXPECT_EQ(l_proc_prctl(par, &ptf), 1);
    EXPECT_EQ((int64_t)ptf.regs[0], -EINVAL);

    l_proc_set_arg(&ptf, 0, L_PR_SET_PDEATHSIG);
    l_proc_set_arg(&ptf, 1, (uint64_t)(int64_t)-1);
    EXPECT_EQ(l_proc_prctl(par, &ptf), 1);
    EXPECT_EQ((int64_t)ptf.regs[0], -EINVAL);

    /* Set SIGTERM (15), get returns 15, NULL EFAULT, set 0 clears to 0. */
    l_proc_set_arg(&ptf, 0, L_PR_SET_PDEATHSIG);
    l_proc_set_arg(&ptf, 1, (uint64_t)HO_SIGTERM);
    EXPECT_EQ(l_proc_prctl(par, &ptf), 1);
    EXPECT_EQ((int64_t)ptf.regs[0], 0);

    int got_pd = -1;
    l_proc_set_arg(&ptf, 0, L_PR_GET_PDEATHSIG);
    l_proc_set_arg(&ptf, 1, (uint64_t)ubuf);
    EXPECT_EQ(l_proc_prctl(par, &ptf), 1);
    EXPECT_EQ((int64_t)ptf.regs[0], 0);
    EXPECT_EQ(l_copy_from_user(par, &got_pd, (uint64_t)ubuf, sizeof got_pd), 0);
    EXPECT_EQ(got_pd, HO_SIGTERM);

    l_proc_set_arg(&ptf, 0, L_PR_GET_PDEATHSIG);
    l_proc_set_arg(&ptf, 1, 0);
    EXPECT_EQ(l_proc_prctl(par, &ptf), 1);
    EXPECT_EQ((int64_t)ptf.regs[0], -EFAULT);

    l_proc_set_arg(&ptf, 0, L_PR_SET_PDEATHSIG);
    l_proc_set_arg(&ptf, 1, 0);
    EXPECT_EQ(l_proc_prctl(par, &ptf), 1);
    EXPECT_EQ((int64_t)ptf.regs[0], 0);
    EXPECT_EQ((int)par->pdeathsig, 0);

    /* Delivery on parent death: p_die -> pd_ch (pdeathsig=SIGTERM) -> killed on p_die exit. */
    int pd_par_pid = process_create();
    int pd_ch_pid = process_create();
    ASSERT(pd_par_pid > 0 && pd_ch_pid > 0);
    struct process *pd_par = process_get_pcb(pd_par_pid);
    struct process *pd_ch = process_get_pcb(pd_ch_pid);
    pd_par->parent_pid = parent_pid;
    pd_par->state = PROC_STATE_BLOCKED;
    pd_ch->parent_pid = pd_par_pid;
    pd_ch->state = PROC_STATE_BLOCKED;
    pd_ch->abi_flags |= PROC_FLAG_LINUX_ABI;
    pd_ch->pdeathsig = HO_SIGTERM;
    pd_ch->pdeathsig_uid = 0;
    pd_ch->pdeathsig_gid = 0;
    process_kill_group_sig(pd_par, HO_SIGKILL);
    EXPECT_EQ((int)pd_ch->state, (int)PROC_STATE_EXITED);
    EXPECT_EQ(pd_ch->exit_status, HO_SIGTERM);

    /* Clean up test slots. */
    int out_p = 0, out_s = 0;
    process_waitid_try(par, 1, pd_par_pid, 0, 4, &out_p, &out_s, 0);
    pd_ch->state = PROC_STATE_FREE;
    struct addr_space *pas2 = par->as;
    par->as = 0;
    vm_as_teardown(pas2);
  }

  set_current_process_pid(0, old_pid);
  par->state = PROC_STATE_FREE;

  {
    extern void linux_compat_misc_test_suite(void) __attribute__((weak));
    if (linux_compat_misc_test_suite)
      linux_compat_misc_test_suite();
  }
  {
    extern void linux_compat_pty_test_suite(void) __attribute__((weak));
    if (linux_compat_pty_test_suite)
      linux_compat_pty_test_suite();
  }
}
#endif
