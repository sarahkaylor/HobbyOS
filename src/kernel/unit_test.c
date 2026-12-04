#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"
#include "blk_cache.h"
#include "page_cache.h"
#include "ext2_vfs.h"
#include "ext4_fsck.h"
#include "fat16.h"
#include "vfs.h"
#include "lock.h" /* lock-scope gate: see the end of run_all_unit_tests */

/* Longest single IRQ-off window the unit tier tolerates.  4x the measured
 * worst case (vm_lock, ~4.9 ms during the bulk page-table tests), and 90x
 * below the 435 ms the filesystem used to spend masked -- so it catches the
 * regression class without being flaky about a slow host.
 *
 * The window it is compared against is guest execution time: lockscale.c
 * subtracts host steal from the TSC wall clock, and reports the raw wall
 * window and the console bytes separately (docs/lock-scope.md §4a).  The
 * budget itself is deliberately arch- and host-independent -- no KVM-specific
 * allowance -- and ARM (TCG) and x64 (KVM) are held to the same number.  That
 * is what made the runner's 117 ms window a real finding rather than a
 * tolerance question: it was a device blit with interrupts masked
 * (virtio_gpu_flush_rects, BGA path), fixed in the code, not here. */
#define LOCK_IRQOFF_BUDGET_US 50000

int tests_run = 0;
int tests_failed = 0;

static uint64_t g_def_ext2_lba = 0;
static uint64_t g_def_ext2_nsecs = 0;

void unit_test_set_deferred_ext2_root(uint64_t lba, uint64_t nsecs) {
  g_def_ext2_lba = lba;
  g_def_ext2_nsecs = nsecs;
}

extern void halt(void); // From boot.s

void run_all_unit_tests(void) {
  uart_puts("\n==================================\n");
  uart_puts("    RUNNING KERNEL UNIT TESTS     \n");
  uart_puts("==================================\n");

  /* Frame allocator first: it asserts against a pristine pool (no
     process has taken a block yet), and its reuse checks rely on the
     rotating hint starting from zero. */
  frame_test_suite();
  fat16_test_suite();
  if (g_def_ext2_nsecs > 0) {
    int fsck_rc = ext2v_boot_fsck_root(g_def_ext2_lba, g_def_ext2_nsecs);
    int force_ro = 0;
    if (fsck_rc > 0 && (fsck_rc & EXT4_FSCK_UNFIXED) != 0) {
      int sb_ext4 = 0;
      uint16_t s_errors = 0;
      (void)ext2v_part_sb_info(g_def_ext2_lba, g_def_ext2_nsecs, &sb_ext4, &s_errors);
      if (s_errors == 3u) {
        uart_puts(sb_ext4 ? "[FSCK] / (ext4): unfixed errors with s_errors=panic; halting.\n"
                          : "[FSCK] / (ext2): unfixed errors with s_errors=panic; halting.\n");
        halt();
      }
      uart_puts(sb_ext4 ? "[FSCK] / (ext4): mounting read-only due to unfixed errors\n"
                        : "[FSCK] / (ext2): mounting read-only due to unfixed errors\n");
      force_ro = 1;
    } else if (fsck_rc < 0) {
      force_ro = 1;
    }
    const char *rel_unused = 0;
    struct vfs_mount *old_root = vfs_resolve_mount("/", &rel_unused);
    if (old_root) (void)vfs_mount_unregister(old_root);
    struct vfs_mount *rm_init = force_ro
        ? ext2v_init_root_ro(g_def_ext2_lba, g_def_ext2_nsecs)
        : ext2v_init_root(g_def_ext2_lba, g_def_ext2_nsecs);
    if (rm_init) {
      int is_ext4 = 0, is_ro = 1;
      uint16_t sb_magic = 0;
      (void)ext2v_root_info(&is_ext4, &is_ro, &sb_magic);
      if (is_ro) {
        uart_puts(is_ext4 ? "[UNIT] ext4 root mounted read-only at '/' (ESP FAT16 at '/boot')\n"
                          : "[UNIT] ext2 root mounted read-only at '/' (ESP FAT16 at '/boot')\n");
      } else {
        uart_puts(is_ext4 ? "[UNIT] ext4 root mounted at '/' (ESP FAT16 at '/boot')\n"
                          : "[UNIT] ext2 root mounted at '/' (ESP FAT16 at '/boot')\n");
      }
      if (fat16_is_mounted()) {
        extern const struct vfs_fs_ops *fat16_get_vfs_ops(void);
        (void)vfs_mkdir("/boot");
        (void)vfs_mount_register(VFS_FS_FAT16, "/boot", "fat16_esp", VFS_MNT_CI,
                                 fat16_get_vfs_ops(), 0);
      }
      tests_run++;
      struct vfs_mount *rm = ext2v_root_mount();
      if ((fsck_rc != EXT4_FSCK_OK && fsck_rc != EXT4_FSCK_FIXED) ||
          !rm || !rm->active || rm->type != VFS_FS_EXT2 ||
          (rm->flags & VFS_MNT_RO) != 0 || is_ro || sb_magic != 0xEF53u) {
        uart_puts("FAIL: deferred root mount/fsck/superblock check failed\n");
        tests_failed++;
      }
    } else {
      tests_run++;
      uart_puts("FAIL: deferred ext4/ext2 root mount failed\n");
      tests_failed++;
    }
  }
  locks_test_suite();
  pipe_test_suite();
  unix_test_suite(); /* P4: AF_UNIX pairs, cmsg codec, poll engine */
  fs_test_suite();
  mmu_test_suite();
  vm_test_suite();

  /* blk-cache init (docs/blk-cache.md section 7).  NOTE: the cache is
     enabled AFTER the frame/MMU/vm suites (not immediately after
     frame_test_suite) because vm_test's leak checks assert EXACT
     frame_free_count() equality across file reads (BIG.BIN): a live cache
     absorbs those pages and the equality cannot hold.  process/loader/
     trap/virtio_blk and everything after run with the cache live for
     integration coverage, and the blk-cache suites below verify it. */
  blk_cache_init();
  pcache_init();
  vfs_cache_init();

  process_test_suite();
  program_loader_test_suite();
  trap_test_suite();
  virtio_blk_test_suite();
  /* blk-cache suites; the press suite's strong definition lives in
     blk_cache_press_test.c (tests lane) and wins over the WEAK fallback
     defined here in blk_cache_test.c after the merge. */
  blk_cache_test_suite();
  vm_test_post_cache_suite();
  page_cache_test_suite();
  {
    extern void swap_test_suite(void);
    extern void vm_swap_oom_test_suite(void);
    swap_test_suite();
    vm_swap_oom_test_suite();
  }
  blk_cache_press_suite();
  virtio_gpu_test_suite();
  gpu_abi_m2_test_suite(); /* P6: Venus ABI (docs/gpu-abi.md §10) */
  virtio_input_test_suite();
  fb_ioctl_test_suite();
  vdisplay_test_suite();
  evdev_test_suite();
  input_node_test_suite();
  fb_mmap_test_suite();
  abi_t2_test_suite();
  virtio_net_test_suite();
  net_test_suite();
  net_rdma_test_suite();
  nfs_test_suite();
  vfs_test_suite();
  {
    extern void inotify_test_suite(void);
    inotify_test_suite();
  }
  {
    extern void epoll_et_test_suite(void);
    epoll_et_test_suite();
  }
  {
    extern void c0_syscalls_test_suite(void);
    c0_syscalls_test_suite();
  }
  {
    extern void linux_procfs_test_suite(void);
    linux_procfs_test_suite();
  }
  part_test_suite();
  timer_test_suite();
  smp_test_suite();
  time_test_suite();
  math_test_suite();
  elf_loader_test_suite(); /* docs/shared-libs.md lane B (empty until it lands) */
  {
    extern void linux_sysfs_drm_test_suite(void);
    linux_sysfs_drm_test_suite(); /* Gate C7: /sys/dev/char/226:* PCI discovery */
  }
  linux_compat_sandbox_test_suite(); /* Gate C6: Linux cred/ns/seccomp */
#ifdef __x86_64__
  linux_compat_pi_test_suite(); /* PI futex word state machine (M6 park) */
  fpu_sig_test_suite(); /* M6/L63: signal-frame FP image: alignment guard */
  trap_user_class_test_suite(); /* GB-243: GB-101 user-CS classifier decision */
  trap_badvec_arm_test_suite(); /* GB-244: pid-1 kernel-CS DR0 arming decision */
  {
    extern void nv_test_suite(void);
    nv_test_suite();
  }
  nv_core_test_suite(); /* AD102 VRAM buddy / GART / 5-level MMU / syncobj */
#else
  {
    extern void linux_compat_arm64_test_suite(void);
    linux_compat_arm64_test_suite();
  }
#endif

  /* -----------------------------------------------------------------------
   * Lock-scope gate (see src/kernel/lockscale.c).  This is the part that has
   * to survive future sessions: the kernel is only allowed to mask interrupts
   * where it must, and it may never reach a blocking point holding a
   * spinlock.  A regression here is a hard test failure, not a warning.
   * --------------------------------------------------------------------- */
  lock_print_report();
  tests_run++;
  if (lock_audit_blockholds() != 0) {
    uart_puts("FAIL: [BLOCKHOLD] a thread blocked while holding a spinlock\n");
    tests_failed++;
  }
  if (lock_audit_selflocks() != 0) {
    uart_puts("FAIL: [MUTEX-SELF] a lock was re-acquired by its own holder\n");
    tests_failed++;
  }
  if (lock_audit_reg_dropped() != 0) {
    uart_puts("FAIL: lock registry overflowed (some locks are unaudited)\n");
    tests_failed++;
  }
  if (lock_audit_irqmask_calls() != 0) {
    /* The kernel must not mask interrupts to protect a lock that only process
     * context takes: use spinlock_acquire (preemption only) or ylock_t.  This
     * is the invariant the whole lock-scope pass exists to keep. */
    uart_puts("FAIL: a PROCESS-class lock was taken with interrupts masked\n");
    tests_failed++;
  }
  if (lock_audit_irqoff_max_us() > LOCK_IRQOFF_BUDGET_US) {
    uart_puts("FAIL: interrupts stayed masked longer than the budget (see\n"
              "      the [LOCKHEALTH-IRQOFF] line for the lock and PC)\n");
    tests_failed++;
  }

  uart_puts("==================================\n");
  uart_puts("Tests run:    "); print_int(tests_run); uart_puts("\n");
  uart_puts("Tests failed: "); print_int(tests_failed); uart_puts("\n");

  if (tests_failed == 0) {
    uart_puts("UNIT TESTS PASSED\n");
  } else {
    uart_puts("UNIT TESTS FAILED\n");
  }
  uart_puts("==================================\n");

#ifdef __x86_64__
  extern int is_host;
  if (is_host) {
    uart_puts("[RDMA] Host mode detected - starting scheduler instead of halting.\n");
    return;
  }
#endif

  ext2v_shutdown_all();

  // Halt qemu
  halt();
}

#endif // KERNEL_MODE_UNIT_TEST
