#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"
#include "fs.h"
#include "fat16.h"
#include "process.h"
#include "errno.h"

extern int process_kill(int pid);

static void test_fs_file_open_close(void) {
  uart_puts("  Running test_fs_file_open_close...\n");
  tests_run++;

  // Create a mock process context since file_open relies on it
  int pid = process_create();
  EXPECT_EQ((pid >= 0), 1);
  process_get_pcb(pid)->is_kernel_process = 1;

  // Manually set current cpu's pid to mock running process
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);

  struct process *cur = current_process();
  // Open a known file
  int fd = file_open(cur, "TEST.TXT", 0);
  EXPECT_EQ((fd >= 0), 1); // Should successfully assign a local FD
  /* GB-108: fds 0-2 are stdio and must never be handed out by an implicit
   * allocation.  Before the fix this open returned 0 (stdin), and in the
   * boot wave the second implicit open took fd 1 and redirected stdout. */
  EXPECT_EQ((fd >= 3), 1);
  EXPECT_EQ((cur->open_fds[fd] >= 0), 1); // Should have a global fd
  EXPECT_EQ(cur->num_open_fds, 1);

  // Read from the file
  char buf[10];
  int bytes = file_read(cur, fd, buf, 10, 0);
  EXPECT_EQ(bytes, 0); // TEST.TXT is empty initially

  // Close the file
  int res = file_close(cur, fd);
  EXPECT_EQ(res, 0);
  EXPECT_EQ(cur->open_fds[fd], -1);
  EXPECT_EQ(cur->num_open_fds, 0);

  // Cleanup
  set_current_process_pid(0, old_pid);
  // We don't have a process_destroy, but process_kill marks it exited
  process_kill(pid);
}

/* SEC-6: allocation failure must not strand a slot claiming to be a real
 * file.  Before the fix, file_alloc() defaulted every slot to FAT16, so any
 * caller failing between alloc and type-set left a fake FAT16 with garbage
 * start_cluster/cursor that later operations would act on.  Now slots are
 * UNINIT until set, and no path may leave them stranded in either state. */
extern int fs_test_slot_type(int gfd); /* test hook over global_file_table */

static void test_file_slot_sentinel(void) {
  tests_run++;
  uart_puts("  Running test_file_slot_sentinel...\n");

  int pid = process_create();
  EXPECT_EQ((pid >= 0), 1);
  process_get_pcb(pid)->is_kernel_process = 1;
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);
  struct process *cur = current_process();

  /* Allocates a slot, then fails after allocation (ENOENT). */
  EXPECT_EQ(file_open(cur, "/dev/bogus", 0), -ENOENT);
  /* A real open still works and reuses slots cleanly. */
  int fd = file_open(cur, "TEST.TXT", 0);
  EXPECT_EQ((fd >= 0), 1);
  file_close(cur, fd);

  /* No slot may be left UNINIT (abandoned) — every alloc path resets or
     completes.  (And none may masquerade as FAT16: that was the bug.) */
  int strayed = 0;
  for (int g = 0; g < MAX_GLOBAL_FILES; g++)
    if (fs_test_slot_type(g) == (int)FILE_TYPE_UNINIT) strayed++;
  EXPECT_EQ(strayed, 0);

  set_current_process_pid(0, old_pid);
  process_kill(pid);
}

/* SEC-9 (security-plan.md #9): file_close must be idempotent — the fd slot
 * is claimed under proc_lock at close time, so a second close of the same
 * fd (the loser of a teardown/close race) is a plain no-op error and can
 * never drive ref_count below the true count. */
static void test_file_close_idempotent(void) {
  tests_run++;
  uart_puts("  Running test_file_close_idempotent...\n");

  int pid = process_create();
  EXPECT_EQ((pid >= 0), 1);
  process_get_pcb(pid)->is_kernel_process = 1;
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);
  struct process *cur = current_process();

  int fd = file_open(cur, "/dev/null", 0);
  EXPECT_EQ((fd >= 0), 1);
  int gfd = cur->open_fds[fd];
  int fd2 = file_dup(cur, fd); /* same slot, ref_count 2 */
  EXPECT_EQ((fd2 >= 0 && fd2 != fd), 1);

  /* First close drops one reference; the dup keeps the slot alive. */
  EXPECT_EQ(file_close(cur, fd), 0);
  EXPECT_EQ(fs_test_slot_type(gfd), (int)FILE_TYPE_DEVNULL);

  /* Second close releases the last reference: slot returns to EMPTY. */
  EXPECT_EQ(file_close(cur, fd2), 0);
  EXPECT_EQ(fs_test_slot_type(gfd), (int)FILE_TYPE_EMPTY);

  /* Repeat closes of both fds are no-op errors and leave the freed slot
     alone — this is what a losing racer does after the winner closed. */
  EXPECT_EQ(file_close(cur, fd), -1);
  EXPECT_EQ(file_close(cur, fd2), -1);
  EXPECT_EQ(fs_test_slot_type(gfd), (int)FILE_TYPE_EMPTY);

  set_current_process_pid(0, old_pid);
  process_kill(pid);
}

/* ---- P6.1 (browser.md section 6): record locks + ftruncate --------------
 *
 * The fcntl record-lock commands are driven through the same kernel entry
 * point the trap layer calls (file_fcntl), with the LP64 struct flock built
 * byte-wise in a local buffer -- the kernel parses user memory byte-by-byte,
 * so this exercises exactly the production layout.
 */

static uint8_t flock_buf[32] __attribute__((aligned(8)));

static void flock_build(int type, int64_t start, int64_t len) {
  for (int i = 0; i < 32; i++) flock_buf[i] = 0;
  flock_buf[0] = (uint8_t)(type & 0xFF);
  flock_buf[1] = (uint8_t)((type >> 8) & 0xFF);
  /* l_whence = SEEK_SET (0) */
  uint64_t ustart = (uint64_t)start;
  for (int i = 0; i < 8; i++) flock_buf[8 + i] = (uint8_t)(ustart >> (8 * i));
  uint64_t ulen = (uint64_t)len;
  for (int i = 0; i < 8; i++) flock_buf[16 + i] = (uint8_t)(ulen >> (8 * i));
}

static int flock_type(void) {
  return (int)(int16_t)((uint16_t)flock_buf[0] | ((uint16_t)flock_buf[1] << 8));
}

static int64_t flock_field64(int off) {
  uint64_t v = 0;
  for (int i = 0; i < 8; i++) v |= ((uint64_t)flock_buf[off + i]) << (8 * i);
  return (int64_t)v;
}

static int flock_pid(void) {
  uint32_t v = 0;
  for (int i = 0; i < 4; i++) v |= ((uint32_t)flock_buf[24 + i]) << (8 * i);
  return (int)v;
}

static int flock_cmd(struct process *p, int fd, int cmd) {
  return file_fcntl(p, fd, cmd, (uint64_t)flock_buf);
}

static void test_fs_record_locks(void) {
  uart_puts("  Running test_fs_record_locks...\n");
  tests_run++;

  int pid1 = process_create();
  int pid2 = process_create();
  EXPECT_EQ((pid1 >= 0), 1);
  EXPECT_EQ((pid2 >= 0), 1);
  process_get_pcb(pid1)->is_kernel_process = 1;
  process_get_pcb(pid2)->is_kernel_process = 1;

  int old_pid = cpu_current_pids[0];

  set_current_process_pid(0, pid1);
  struct process *p1 = current_process();
  int fd1 = file_open(p1, "TEST.TXT", 0);
  EXPECT_EQ((fd1 >= 0), 1);

  set_current_process_pid(0, pid2);
  struct process *p2 = current_process();
  int fd2 = file_open(p2, "TEST.TXT", 0);
  EXPECT_EQ((fd2 >= 0), 1);

  /* Disjoint regions: both writers succeed. */
  flock_build(K_F_WRLCK, 0, 20);
  EXPECT_EQ(flock_cmd(p1, fd1, K_F_SETLK), 0);
  flock_build(K_F_WRLCK, 30, 10);
  EXPECT_EQ(flock_cmd(p2, fd2, K_F_SETLK), 0);

  /* Overlap with a foreign write lock: -EAGAIN (both request types). */
  flock_build(K_F_WRLCK, 15, 5);
  EXPECT_EQ(flock_cmd(p2, fd2, K_F_SETLK), -EAGAIN);
  flock_build(K_F_RDLCK, 15, 5);
  EXPECT_EQ(flock_cmd(p2, fd2, K_F_SETLK), -EAGAIN);

  /* F_GETLK reports the conflicting holder (type/start/len/pid). */
  flock_build(K_F_WRLCK, 15, 5);
  EXPECT_EQ(flock_cmd(p2, fd2, K_F_GETLK), 0);
  EXPECT_EQ(flock_type(), K_F_WRLCK);
  EXPECT_EQ((int)flock_field64(8), 0);
  EXPECT_EQ((int)flock_field64(16), 20);
  EXPECT_EQ(flock_pid(), pid1);

  /* A range touching only the caller's own lock reports no conflict. */
  flock_build(K_F_WRLCK, 30, 10);
  EXPECT_EQ(flock_cmd(p2, fd2, K_F_GETLK), 0);
  EXPECT_EQ(flock_type(), K_F_UNLCK);

  /* F_SETLKW degrades to one non-blocking attempt kernel-side. */
  flock_build(K_F_WRLCK, 16, 2);
  EXPECT_EQ(flock_cmd(p2, fd2, K_F_SETLKW), -EAGAIN);

  /* Unlock p1's region; p2 may now take it. */
  flock_build(K_F_UNLCK, 0, 20);
  EXPECT_EQ(flock_cmd(p1, fd1, K_F_SETLK), 0);
  flock_build(K_F_WRLCK, 0, 20);
  EXPECT_EQ(flock_cmd(p2, fd2, K_F_SETLK), 0);

  /* Closing an fd drops that process's locks on the file (POSIX). */
  flock_build(K_F_WRLCK, 50, 5);
  EXPECT_EQ(flock_cmd(p2, fd2, K_F_SETLK), 0);
  set_current_process_pid(0, pid1);
  EXPECT_EQ(file_close(p1, fd1), 0);
  flock_build(K_F_WRLCK, 50, 5);
  EXPECT_EQ(flock_cmd(p2, fd2, K_F_GETLK), 0);
  EXPECT_EQ(flock_type(), K_F_UNLCK); /* p1's lock vanished with its fd */

  set_current_process_pid(0, pid2);
  /* A whole-file lock still conflicts with p2's own region (same pid, so
   * it replaces rather than blocks) and then blocks foreign readers. */
  flock_build(K_F_WRLCK, 0, 0);
  EXPECT_EQ(flock_cmd(p2, fd2, K_F_SETLK), 0);
  flock_build(K_F_RDLCK, 0, 0);
  EXPECT_EQ(flock_cmd(p2, fd2, K_F_GETLK), 0);
  EXPECT_EQ(flock_type(), K_F_UNLCK); /* own lock: no conflict */

  flock_build(K_F_UNLCK, 0, 0);
  EXPECT_EQ(flock_cmd(p2, fd2, K_F_SETLK), 0);

  EXPECT_EQ(file_close(p2, fd2), 0);
  set_current_process_pid(0, old_pid);
  process_kill(pid1);
  process_kill(pid2);
}

static void test_fs_ftruncate(void) {
  uart_puts("  Running test_fs_ftruncate...\n");
  tests_run++;

  int pid = process_create();
  EXPECT_EQ((pid >= 0), 1);
  process_get_pcb(pid)->is_kernel_process = 1;

  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);
  struct process *p = current_process();

  int fd = file_open(p, "P6TR.TMP", 0x42 /* O_RDWR | O_CREAT */);
  EXPECT_EQ((fd >= 0), 1);

  uint8_t out[100];
  uint8_t in[128];
  for (int i = 0; i < 100; i++) out[i] = (uint8_t)(i + 1);
  EXPECT_EQ(file_write(p, fd, out, 100, 0), 100);

  struct k_stat st;
  int err = 0;
  EXPECT_EQ(file_stat_fd(p, fd, &st, &err), 0);
  EXPECT_EQ((int)st.st_size, 100);

  /* Shrink: read back exactly the kept bytes. */
  EXPECT_EQ(file_ftruncate(p, fd, 40), 0);
  err = 0;
  EXPECT_EQ(file_stat_fd(p, fd, &st, &err), 0);
  EXPECT_EQ((int)st.st_size, 40);
  err = 0;
  EXPECT_EQ(file_seek(p, fd, 0, 0, &err), 0);
  EXPECT_EQ(file_read(p, fd, in, sizeof in, 0), 40);
  EXPECT_EQ(in[0], 1);
  EXPECT_EQ(in[39], 40);

  /* Extend: zero fill, size grows back. */
  EXPECT_EQ(file_ftruncate(p, fd, 100), 0);
  err = 0;
  EXPECT_EQ(file_stat_fd(p, fd, &st, &err), 0);
  EXPECT_EQ((int)st.st_size, 100);
  for (int i = 0; i < 128; i++) in[i] = 0xAA;
  err = 0;
  EXPECT_EQ(file_seek(p, fd, 0, 0, &err), 0);
  EXPECT_EQ(file_read(p, fd, in, sizeof in, 0), 100);
  EXPECT_EQ(in[39], 40);
  EXPECT_EQ(in[40], 0);
  EXPECT_EQ(in[99], 0);

  /* Truncate to zero frees the chain; bad lengths are rejected. */
  EXPECT_EQ(file_ftruncate(p, fd, 0), 0);
  err = 0;
  EXPECT_EQ(file_stat_fd(p, fd, &st, &err), 0);
  EXPECT_EQ((int)st.st_size, 0);
  EXPECT_EQ(file_ftruncate(p, fd, -1), -EINVAL);

  EXPECT_EQ(file_close(p, fd), 0);
  extern int vfs_unlink(const char *path);
  EXPECT_EQ(vfs_unlink("/P6TR.TMP"), 0);

  set_current_process_pid(0, old_pid);
  process_kill(pid);
}

/* W3-kernel (selfhost): the EXACT mkfs.fat -C access pattern that the
 * w2-mkfs in-OS smoke lost.  mkfs.fat -C does open(O_CREAT|O_EXCL|O_RDWR),
 * ftruncate(fd, size) to pre-size the image, then lseek(0) + write its
 * content (boot sector / FATs / root dir) into the freshly-extended file.
 * The w2 report showed: file + chain + dir-entry persist, but the CONTENT
 * bytes written AFTER the ftruncate read back as all zeros.  Fixing this is
 * the kernel side of the selfhosting S3 gate.  This test pins
 * extend-then-write persistence through the full process/file layer that
 * the syscall dispatchers call, including a raw-disk readback so a
 * hypothetical in-memory-only write cannot pass.
 */
static void test_fs_ftruncate_extend_then_write(void) {
  uart_puts("  Running test_fs_ftruncate_extend_then_write...\n");
  tests_run++;

  int pid = process_create();
  EXPECT_EQ(pid >= 0, 1);
  process_get_pcb(pid)->is_kernel_process = 1;
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);
  struct process *p = current_process();

  /* When FAT16 is mounted at /boot (ext2 root), target /boot/W3FTX.IMG so
   * raw fat16_open("W3FTX.IMG") below reads back from the same volume. */
  const char *w3path = fat16_part_offset() > 0 ? "/boot/W3FTX.IMG" : "W3FTX.IMG";

  /* mkfs -C: open a fresh image with O_CREAT. */
  int fd = file_open(p, w3path, 0x42 /* O_RDWR | O_CREAT */);
  EXPECT_EQ(fd >= 0, 1);

  /* ftruncate to the target image size (4 KiB in 512-B sectors, cluster
     size on this volume is 32 KiB, so this spans several clusters). */
  const int64_t IMG_SIZE = 4 * 1024 * 1024; /* 4 MiB, like mkfs -C blocks */
  int err = 0;
  EXPECT_EQ(file_ftruncate(p, fd, IMG_SIZE), 0);

  struct k_stat st;
  EXPECT_EQ(file_stat_fd(p, fd, &st, &err), 0);
  EXPECT_EQ((int64_t)st.st_size, IMG_SIZE); /* extended size must be visible */

  /* mkfs then lseeks to 0 and writes real content. */
  err = 0;
  EXPECT_EQ(file_seek(p, fd, 0, 0, &err), 0);

  uint8_t out[2048];
  for (int i = 0; i < (int)sizeof out; i++)
    out[i] = (uint8_t)(0x5A ^ (i & 0xFF)); /* distinctive, non-zero */
  EXPECT_EQ(file_write(p, fd, out, sizeof out, 0), (int)sizeof out);

  /* Same-handle readback at 0 must return what was written (kernel cat
     read the w2 probe back blank — this is the exact symptom). */
  uint8_t in[2048];
  err = 0;
  EXPECT_EQ(file_seek(p, fd, 0, 0, &err), 0);
  for (int z = 0; z < (int)sizeof in; z++) in[z] = 0xAA;
  EXPECT_EQ(file_read(p, fd, in, sizeof in, 0), (int)sizeof in);
  int bad = 0;
  for (int i = 0; i < (int)sizeof in; i++)
    if (in[i] != (uint8_t)(0x5A ^ (i & 0xFF))) bad++;
  EXPECT_EQ(bad, 0);

  /* Close, reopen by path, and read back: persistence across reopen is
     the disk-persistence check (a size kept only in the handle fails). */
  EXPECT_EQ(file_close(p, fd), 0);
  fd = file_open(p, w3path, 0);
  EXPECT_EQ(fd >= 0, 1);
  EXPECT_EQ(file_stat_fd(p, fd, &st, &err), 0);
  EXPECT_EQ((int64_t)st.st_size, IMG_SIZE);
  err = 0;
  EXPECT_EQ(file_seek(p, fd, 0, 0, &err), 0);
  for (int z = 0; z < (int)sizeof in; z++) in[z] = 0xAA;
  EXPECT_EQ(file_read(p, fd, in, sizeof in, 0), (int)sizeof in);
  bad = 0;
  for (int i = 0; i < (int)sizeof in; i++)
    if (in[i] != (uint8_t)(0x5A ^ (i & 0xFF))) bad++;
  EXPECT_EQ(bad, 0);
  EXPECT_EQ(file_close(p, fd), 0);

  /* Raw-disk readback through the fat16 layer (fat16_read pulls straight
     from the media via virtio_blk — no user/handle cache): a re-open of
     the same path must surface the written bytes on the disk itself. */
  {
    struct file rf;
    EXPECT_EQ(fat16_open("W3FTX.IMG", &rf), 0);
    EXPECT_EQ(rf.fat16.entry.file_size, (uint32_t)IMG_SIZE);
    EXPECT_EQ(fat16_seek(&rf, 0), 0);
    uint8_t raw[2048];
    for (int z = 0; z < (int)sizeof raw; z++) raw[z] = 0xAA;
    int rn = fat16_read(&rf, raw, sizeof raw);
    fat16_close(&rf);
    EXPECT_EQ(rn, (int)sizeof raw);
    int bad = 0;
    for (int i = 0; i < (int)sizeof raw; i++)
      if (raw[i] != (uint8_t)(0x5A ^ (i & 0xFF))) bad++;
    EXPECT_EQ(bad, 0);
  }

  extern int fat16_unlink(const char *filename);
  EXPECT_EQ(fat16_unlink("W3FTX.IMG"), 0);

  set_current_process_pid(0, old_pid);
  process_kill(pid);
}

static void test_fs_devnull_devurandom(void); /* GB-017 (defined below) */

/* SEC-2 (security-plan.md #2): the console writer must never dereference a
 * user pointer it cannot validate.  Rejection paths only — nothing is
 * emitted to the serial log. */
static void test_fs_console_write_user_guards(void) {
  tests_run++;
  uart_puts("  Running test_fs_console_write_user_guards...\n");

  char buf[8] = "hello\n";

  /* No process context: nothing to validate against -> -EFAULT (the old
     code range-checked the raw pointer and read it in kernel mode). */
  EXPECT_EQ(console_write_user(0, buf, 6), -EFAULT);

  /* v1-style process without an address space: reads outside the legacy
     window are rejected outright. */
  struct process fake;
  for (unsigned i = 0; i < sizeof(fake); i++)
    ((unsigned char *)&fake)[i] = 0;
  EXPECT_EQ(console_write_user(&fake, buf, 6), -EFAULT); /* kernel VA: not user memory */
}

/* C1-k5 (docs/cp-k5.md §1): the open-file table and the pipe pool grow past
 * their static parts (512 files / 256 pipes) on demand, and fd allocation
 * honours the soft RLIMIT_NOFILE.  300 native pipes = 600 open files: on the
 * base kernel the 257th pipe() failed (MAX_GLOBAL_FILES / 2 pipes) and the
 * 512th file slot was the last. */
extern int fs_gft_live(void);
static void test_fs_table_growth(void) {
  uart_puts("  Running test_fs_table_growth...\n");
  tests_run++;
  int pid = process_create();
  EXPECT_EQ((pid >= 0), 1);
  if (pid < 0) return;
  process_get_pcb(pid)->is_kernel_process = 1;
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);
  struct process *cur = current_process();
  EXPECT_EQ((int)cur->rlim_nofile_cur, FD_RLIM_SOFT_DEFAULT);
  EXPECT_EQ((int)cur->rlim_nofile_max, MAX_OPEN_FDS);
#ifdef __x86_64__
  enum { NP = 300 };
  static int fds[NP][2];
  int made = 0;
  for (int i = 0; i < NP; i++) {
    if (file_pipe(cur, fds[i]) != 0) break;
    made++;
  }
  EXPECT_EQ(made, NP);
  EXPECT_EQ((fs_gft_live() > GFT_STATIC), 1);
  /* every pipe works, including the ones in the frame-pool chunks */
  int good = 0;
  for (int i = 0; i < made; i++) {
    char c = (char)('a' + i % 26), r = 0;
    if (file_write(cur, fds[i][1], &c, 1, 0) == 1 &&
        file_read(cur, fds[i][0], &r, 1, 0) == 1 && r == c)
      good++;
  }
  EXPECT_EQ(good, made);
  /* the soft limit bounds allocation: with it at the current count + 1, one
     more fd fits and the next dup is EMFILE */
  uint32_t save = cur->rlim_nofile_cur;
  int top = 0;
  for (int i = 0; i < MAX_OPEN_FDS; i++)
    if (cur->open_fds[i] != -1) top = i;
  cur->rlim_nofile_cur = (uint32_t)(top + 2);
  int d1 = file_dup(cur, fds[0][0]);
  EXPECT_EQ(d1, top + 1);
  EXPECT_EQ(file_dup(cur, fds[0][0]), -EMFILE);
  EXPECT_EQ(file_dup2(cur, fds[0][0], top + 2), -EINVAL);
  if (d1 >= 0) file_close(cur, d1);
  cur->rlim_nofile_cur = save;
  for (int i = 0; i < made; i++) {
    file_close(cur, fds[i][0]);
    file_close(cur, fds[i][1]);
  }
  int strayed = 0;
  for (int g = 0; g < MAX_GLOBAL_FILES; g++)
    if (fs_test_slot_type(g) == (int)FILE_TYPE_UNINIT) strayed++;
  EXPECT_EQ(strayed, 0);
#endif
  set_current_process_pid(0, old_pid);
  process_kill(pid);
}

void fs_test_suite(void) {
  uart_puts("fs_test_suite:\n");
  test_fs_table_growth(); /* C1-k5: chunked file table + pipe pool, soft limit */

  test_fs_file_open_close();
  test_file_slot_sentinel(); /* SEC-6: no stranded/untyped slots */
  test_file_close_idempotent(); /* SEC-9: claim-once close semantics */
  test_fs_record_locks();
  test_fs_ftruncate();
  test_fs_ftruncate_extend_then_write(); /* W3-kernel: mkfs -C extend-then-write */
  test_fs_devnull_devurandom(); /* GB-017 */
  test_fs_console_write_user_guards(); /* SEC-2 */
}

/* GB-017: /dev/null and /dev/urandom device nodes served by the file layer.
 * /dev/null: write(3)=3 (sink), read(1)=0 (EOF).  /dev/urandom: read(16)=16
 * (never silently short), consecutive reads differ.  Independent of GB-014's
 * syscall-table routing (coordinator 2026-10-18). */
static void test_fs_devnull_devurandom(void) {
  uart_puts("  Running test_fs_devnull_devurandom...\n");
  tests_run++;
  int pid = process_create();
  EXPECT_EQ((pid >= 0), 1);
  process_get_pcb(pid)->is_kernel_process = 1;
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);
  struct process *cur = current_process();

  /* /dev/null: open(O_WRONLY), write("abc",3)=3, read after reopen=EOF. */
  int nw = file_open(cur, "/dev/null", 0x1 /*O_WRONLY*/);
  EXPECT_EQ((nw >= 0), 1);
  int wr = file_write(cur, nw, "abc", 3, 0);
  EXPECT_EQ(wr, 3); /* sink accepts the whole write */
  int nc = file_close(cur, nw);
  EXPECT_EQ(nc, 0);

  int nr = file_open(cur, "/dev/null", 0x0 /*O_RDONLY*/);
  EXPECT_EQ((nr >= 0), 1);
  char c;
  int rd = file_read(cur, nr, &c, 1, 0);
  EXPECT_EQ(rd, 0); /* EOF */
  /* GB-019: F_GETFL on a NON-socket returns the O_* flags it was opened with
     (Linux semantics), not -ENOTSOCK.  This is what a compat ioctl/fcntl
     F_GETFL must answer on a regular/device fd. */
  EXPECT_EQ(file_fcntl(cur, nr, K_F_GETFL, 0), 0x0);  /* opened O_RDONLY=0 */
  EXPECT_EQ(file_fcntl(cur, nr, K_F_SETFL, K_O_NONBLOCK), 0);  /* set O_NONBLOCK */
  EXPECT_EQ(file_fcntl(cur, nr, K_F_GETFL, 0), K_O_NONBLOCK);  /* now reflects it */
  /* select(2) on /dev/null must report ready (not -EBADF). */
  {
    uint32_t rbits[1] = {1u << nr}, wbits[1] = {1u << nr}, ebits[1] = {0};
    int s = file_select_words_us(cur, nr + 1, rbits, wbits, ebits, 1, 0);
    EXPECT_EQ(s, 2);
    EXPECT_EQ((rbits[0] & (1u << nr)) != 0, 1);
    EXPECT_EQ((wbits[0] & (1u << nr)) != 0, 1);
  }
  EXPECT_EQ(file_close(cur, nr), 0);

  /* /dev/urandom: open(O_RDONLY), read(16)=16, consecutive draws differ. */
  int ur = file_open(cur, "/dev/urandom", 0x0);
  EXPECT_EQ((ur >= 0), 1);
  char b1[16], b2[16];
  int r1 = file_read(cur, ur, b1, 16, 0);
  EXPECT_EQ(r1, 16); /* never silently short */
  int r2 = file_read(cur, ur, b2, 16, 0);
  EXPECT_EQ(r2, 16);
  int differs = 0;
  for (int i = 0; i < 16; i++) if (b1[i] != b2[i]) differs = 1;
  EXPECT_EQ(differs, 1); /* two fresh draws are not all-equal */
  EXPECT_EQ(file_close(cur, ur), 0);

  /* an unresolvable /dev/foo must be ENOENT, not silently accepted. */
  int bad = file_open(cur, "/dev/no-such-node", 0x0);
  EXPECT_EQ(bad, -ENOENT);

  /* M2 stdio: /dev/console is a real char device.  Mono's System.Console ctor
     wraps each stdio fd in FileStream(IntPtr), which fstat()s the handle; a
     bare fd number with no file object behind it throws ArgumentException
     ("handle"/"Invalid") before the first managed statement.  So: fstat must
     answer S_IFCHR|0644, read must be EOF, and lseek must be ESPIPE (a
     non-seekable character device), not EBADF/EINVAL. */
  int cfd = file_open(cur, "/dev/console", 0x2 /*O_RDWR*/);
  EXPECT_EQ((cfd >= 0), 1);
  struct k_stat cst;
  int cerr = 0;
  EXPECT_EQ(file_stat_fd(cur, cfd, &cst, &cerr), 0);
  EXPECT_EQ((cst.st_mode & K_S_IFMT), K_S_IFCHR);
  EXPECT_EQ((cst.st_mode & 07777), 0644);
  EXPECT_EQ(file_read(cur, cfd, &c, 1, 0), 0); /* no input source: EOF */
  cerr = 0;
  EXPECT_EQ((int)file_seek(cur, cfd, 0, 0, &cerr), -1);
  EXPECT_EQ(cerr, ESPIPE);
  /* select(2) on /dev/console reports write-ready (not -EBADF). */
  {
    uint32_t rbits[1] = {0}, wbits[1] = {1u << cfd}, ebits[1] = {0};
    int s = file_select_words_us(cur, cfd + 1, rbits, wbits, ebits, 1, 0);
    EXPECT_EQ(s, 1);
    EXPECT_EQ((wbits[0] & (1u << cfd)) != 0, 1);
  }
  EXPECT_EQ(file_close(cur, cfd), 0);

  /* select(2) on a regular root-ext2 file must report ready (not -EBADF;
   * apt-get's https method selects on its partial output file fd). */
  {
    int efd = file_open(cur, "/SELECT_TST.TMP", 0x42 /* O_RDWR | O_CREAT */);
    EXPECT_EQ(efd >= 0, 1);
    if (efd >= 0 && efd < 32) {
      uint32_t rbits[1] = {1u << efd}, wbits[1] = {1u << efd}, ebits[1] = {0};
      int s = file_select_words_us(cur, efd + 1, rbits, wbits, ebits, 1, 0);
      EXPECT_EQ(s, 2);
      EXPECT_EQ((rbits[0] & (1u << efd)) != 0, 1);
      EXPECT_EQ((wbits[0] & (1u << efd)) != 0, 1);
      EXPECT_EQ(file_close(cur, efd), 0);
    }
    extern int vfs_unlink(const char *path);
    (void)vfs_unlink("/SELECT_TST.TMP");
  }

  /* fstat-by-path agrees with fstat-by-fd for the node. */
  struct k_stat pst;
  int perr = 0;
  EXPECT_EQ(file_stat_path(cur, "/dev/console", &pst, &perr), 0);
  EXPECT_EQ((pst.st_mode & K_S_IFMT), K_S_IFCHR);

  set_current_process_pid(0, old_pid);
}


#endif // KERNEL_MODE_UNIT_TEST
