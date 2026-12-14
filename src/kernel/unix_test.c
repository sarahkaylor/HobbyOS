#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"
#include "unix.h"
#include "fs.h"
#include "vfs.h"
#include "pipe.h"
#include "process.h"
#include "errno.h"
#include "frame.h"

/* P4 (docs/browser/p4-ipc-design.md section 8, Tier 2): the usock state
 * machine + fd-accounting + codec + poll engine, driven directly.  Blocking
 * cases go through the park path with a mock current process (fs_test
 * precedent): a park is observable as -2 + PROC_STATE_BLOCKED + the mask
 * bit, no scheduler needed. */

extern int process_kill(int pid); /* fs_test precedent (not in process.h) */
extern struct usock *fs_test_usock(struct process *p, int fd); /* fs.c */
extern int usock_test_live(void);                              /* unix.c */

/* Large scratch buffers come from the frame pool, never from .bss.  The ARM
 * kernel's whole static footprint must stay under the limine placement line
 * (linker.ld ASSERT, docs/blk-cache.md section 11), and the three ring-sized
 * statics this file used to hold (2 x 512 KiB + 512 KiB + 16 B, 1.5 MiB) put the
 * MODE=unit_tests image 1.05 MiB over it: the ARM unit tier could not link. */
#define UT_RING_FRAMES (K_UNIX_RING / FRAME_SIZE)

static uint8_t *ut_scratch_alloc(int frames) {
  uint64_t pa = frame_alloc_contig(frames);
  return pa ? (uint8_t *)phys_to_virt(pa) : 0;
}

static void ut_scratch_free(uint8_t *base, int frames) {
  if (!base) return;
  for (int i = 0; i < frames; i++)
    frame_free(virt_to_phys(base) + (uint64_t)i * FRAME_SIZE);
}

/* Runtime-computed address of a kernel symbol.  The AArch64 kernel boots
 * relocated (limine places the raw image at a slide; boot.s's adrp-based
 * BSS/vector setup has handled this since the multi-arch boot work), so a
 * symbol's only valid address is one computed at runtime (PC-relative).
 * clang will happily constant-fold `&sym` in an aggregate initializer into
 * a .rodata template holding the LINK address — which points into unrelated
 * memory at runtime; the volatile read here defeats that folding. */
static volatile uint64_t test_addr_salt;
#define RT_ADDR(p) ((uint64_t)(uintptr_t)(p) ^ test_addr_salt)

/* --- pair lifecycle ----------------------------------------------------- */

static void test_unix_pair_alloc_close(void) {
  uart_puts("  Running test_unix_pair_alloc_close...\n");
  tests_run++;

  struct usock *u = usock_alloc_pair(K_UNIX_STREAM);
  ASSERT(u != 0);
  EXPECT_EQ(u->type, K_UNIX_STREAM);
  EXPECT_EQ(u->connected, 1);
  EXPECT_EQ(u->refs[0], 1);
  EXPECT_EQ(u->refs[1], 1);

  /* dup-style refs, then the close matrix: one end gone keeps the pair. */
  usock_reopen(u, 0);
  EXPECT_EQ(u->refs[0], 2);
  usock_close(u, 0);
  EXPECT_EQ(u->refs[0], 1);
  usock_close(u, 0);
  EXPECT_EQ(u->refs[0], 0);
  EXPECT_EQ(u->in_use, 1); /* peer still open */
  usock_close(u, 0);       /* double close is a no-op */
  EXPECT_EQ(u->refs[0], 0);
  usock_close(u, 1);
  EXPECT_EQ(u->in_use, 0); /* both ends gone: slot recycled */

  /* Unconnected endpoint: socket(AF_UNIX), no peer ever. */
  struct usock *s = usock_alloc_single(K_UNIX_DGRAM);
  ASSERT(s != 0);
  EXPECT_EQ(s->connected, 0);
  EXPECT_EQ(s->refs[1], 0);
  EXPECT_EQ(usock_type(s), K_UNIX_DGRAM);
  usock_close(s, 0);
  EXPECT_EQ(s->in_use, 0);

  /* Pool exhaustion: exactly MAX_UNIX_PAIRS live pairs. */
  static struct usock *held[MAX_UNIX_PAIRS];
  int n = 0;
  while (n < MAX_UNIX_PAIRS) {
    held[n] = usock_alloc_pair(K_UNIX_STREAM);
    if (!held[n]) break;
    n++;
  }
  EXPECT_EQ(n, MAX_UNIX_PAIRS);
  ASSERT(usock_alloc_pair(K_UNIX_STREAM) == 0);
  for (int i = 0; i < n; i++) {
    usock_close(held[i], 0);
    usock_close(held[i], 1);
  }
  struct usock *again = usock_alloc_pair(K_UNIX_STREAM);
  ASSERT(again != 0); /* slot reuse works */
  usock_close(again, 0);
  usock_close(again, 1);
}

/* --- STREAM ------------------------------------------------------------- */

static void test_unix_stream_basic(void) {
  uart_puts("  Running test_unix_stream_basic...\n");
  tests_run++;

  struct usock *u = usock_alloc_pair(K_UNIX_STREAM);
  ASSERT(u != 0);

  const char msg[] = "hello";
  EXPECT_EQ(usock_send(u, 0, msg, 5, 1), 5);   /* end 0 -> chan[0] */
  EXPECT_EQ(usock_available(u, 1), 5);         /* end 1 drains chan[0] */
  EXPECT_EQ(usock_available(u, 0), 0);

  char buf[8] = {0};
  EXPECT_EQ(usock_recv(u, 1, buf, 5, 1), 5);
  EXPECT_EQ(buf[0], 'h');
  EXPECT_EQ(buf[4], 'o');
  EXPECT_EQ(usock_available(u, 1), 0);
  /* Empty + peer alive + nonblock: EAGAIN, never a park. */
  EXPECT_EQ(usock_recv(u, 1, buf, 5, 1), -EAGAIN);

  /* Full-ring write reports a partial write (65536), the remainder is not
   * lost: the caller retries. */
  /* big: K_UNIX_RING + 16 bytes (one extra frame); drain: K_UNIX_RING. */
  const int scratch_frames = 2 * UT_RING_FRAMES + 1;
  uint8_t *scratch = ut_scratch_alloc(scratch_frames);
  ASSERT(scratch != 0);
  uint8_t *big = scratch;
  char *drain = (char *)(scratch + (uint64_t)(UT_RING_FRAMES + 1) * FRAME_SIZE);
  for (int i = 0; i < K_UNIX_RING + 16; i++) big[i] = (uint8_t)(i & 0xFF);
  EXPECT_EQ(usock_send(u, 0, big, K_UNIX_RING + 16, 1), K_UNIX_RING);
  EXPECT_EQ(usock_available(u, 1), K_UNIX_RING);
  EXPECT_EQ(usock_send(u, 0, big, 1, 1), -EAGAIN); /* ring is full */

  /* Never a stack array: K_UNIX_RING overflows the kernel stack (64 KiB per
   * core) and faults nondeterministically.  drain is frame-pool scratch. */
  EXPECT_EQ(usock_recv(u, 1, drain, K_UNIX_RING, 1), K_UNIX_RING);
  EXPECT_EQ(drain[0], (char)big[0]);
  EXPECT_EQ(drain[K_UNIX_RING - 1], (char)big[K_UNIX_RING - 1]);
  ut_scratch_free(scratch, scratch_frames);

  /* Nonblock flag round-trip (fcntl F_SETFL plumbing). */
  usock_set_nonblock(u, 1, 1);
  EXPECT_EQ(usock_get_nonblock(u, 1), 1);
  usock_set_nonblock(u, 1, 0);
  EXPECT_EQ(usock_get_nonblock(u, 1), 0);

  usock_close(u, 0);
  usock_close(u, 1);
}

static void test_unix_stream_eof_epipe(void) {
  uart_puts("  Running test_unix_stream_eof_epipe...\n");
  tests_run++;

  struct usock *u = usock_alloc_pair(K_UNIX_STREAM);
  ASSERT(u != 0);

  const char msg[] = "tail";
  EXPECT_EQ(usock_send(u, 0, msg, 4, 1), 4);

  /* Sender closes: queued data survives; read drains, then EOF (0). */
  usock_close(u, 0);
  char buf[8];
  EXPECT_EQ(usock_recv(u, 1, buf, 4, 0), 4);
  EXPECT_EQ(usock_recv(u, 1, buf, 4, 0), 0);

  /* Write into the closed peer: -EPIPE, no signal (P5 adds SIGPIPE). */
  EXPECT_EQ(usock_send(u, 1, msg, 4, 0), -EPIPE);

  usock_close(u, 1);

  /* DGRAM read with a dead peer: ECONNRESET, not EOF. */
  struct usock *d = usock_alloc_pair(K_UNIX_DGRAM);
  ASSERT(d != 0);
  usock_close(d, 0);
  int got = 0, trunc = 0, nfds = 0, ctrunc = 0;
  struct k_iovec io = {(uint64_t)buf, 8};
  EXPECT_EQ(usock_recv_msg(d, 1, &io, 1, 8, &got, &trunc, 0, 0, &nfds,
                           &ctrunc, 1, 0),
            -ECONNRESET);
  usock_close(d, 1);
}

/* --- SEQPACKET / DGRAM message queue ------------------------------------ */

static void test_unix_msg_framing(void) {
  uart_puts("  Running test_unix_msg_framing...\n");
  tests_run++;

  struct usock *u = usock_alloc_pair(K_UNIX_SEQPACKET);
  ASSERT(u != 0);

  static uint8_t payload[K_UNIX_MSG_MAX];
  for (int i = 0; i < (int)sizeof payload; i++) payload[i] = (uint8_t)i;

  /* Two sends -> exactly two recvs, boundaries intact.  iovec bases are
   * runtime-computed (RT_ADDR): a folded static would carry the link
   * address, not the boot-relocated runtime one. */
  struct k_iovec io1 = {RT_ADDR(payload), 1};
  struct k_iovec io2 = {RT_ADDR(payload), 7000};
  EXPECT_EQ(usock_send_msg(u, 0, &io1, 1, 1, 0, 0, 1), 1);
  EXPECT_EQ(usock_send_msg(u, 0, &io2, 1, 7000, 0, 0, 1), 7000);

  static uint8_t out[K_UNIX_MSG_MAX];
  struct k_iovec rio = {RT_ADDR(out), K_UNIX_MSG_MAX};
  int got = 0, trunc = 0, nfds = 0, ctrunc = 0;
  EXPECT_EQ(usock_recv_msg(u, 1, &rio, 1, K_UNIX_MSG_MAX, &got, &trunc, 0, 0,
                           &nfds, &ctrunc, 1, 0),
            1);
  EXPECT_EQ(got, 1);
  EXPECT_EQ(trunc, 0);
  EXPECT_EQ(usock_recv_msg(u, 1, &rio, 1, K_UNIX_MSG_MAX, &got, &trunc, 0, 0,
                           &nfds, &ctrunc, 1, 0),
            7000);
  EXPECT_EQ(got, 7000);
  EXPECT_EQ(out[0], 0);
  EXPECT_EQ(out[6999], (uint8_t)6999);

  /* Cap: > 8192 is EMSGSIZE; the queue depth is K_UNIX_MSGS queued messages
   * (explicit count — the ring cursors alone cannot represent 8-of-8), so
   * the 9th send backpressures. */
  struct k_iovec oversize = {RT_ADDR(payload), K_UNIX_MSG_MAX + 1};
  EXPECT_EQ(usock_send_msg(u, 0, &oversize, 1, K_UNIX_MSG_MAX + 1, 0, 0, 1),
            -EMSGSIZE);

  for (int i = 0; i < K_UNIX_MSGS; i++)
    EXPECT_EQ(usock_send_msg(u, 0, &io1, 1, 1, 0, 0, 1), 1);
  EXPECT_EQ(usock_send_msg(u, 0, &io1, 1, 1, 0, 0, 1), -EAGAIN);
  for (int i = 0; i < K_UNIX_MSGS; i++)
    EXPECT_EQ(usock_recv_msg(u, 1, &rio, 1, K_UNIX_MSG_MAX, &got, &trunc, 0, 0,
                             &nfds, &ctrunc, 1, 0),
              1);

  /* EOF after peer close; truncation flags. */
  usock_close(u, 0);
  EXPECT_EQ(usock_recv_msg(u, 1, &rio, 1, K_UNIX_MSG_MAX, &got, &trunc, 0, 0,
                           &nfds, &ctrunc, 1, 0),
            0);
  usock_close(u, 1);

  /* Small recv buffer: MSG_TRUNC data truncation, excess discarded. */
  struct usock *t = usock_alloc_pair(K_UNIX_SEQPACKET);
  ASSERT(t != 0);
  struct k_iovec big = {RT_ADDR(payload), 100};
  EXPECT_EQ(usock_send_msg(t, 0, &big, 1, 100, 0, 0, 1), 100);
  struct k_iovec small = {RT_ADDR(out), 16};
  EXPECT_EQ(usock_recv_msg(t, 1, &small, 1, 16, &got, &trunc, 0, 0, &nfds,
                           &ctrunc, 1, 0),
            16);
  EXPECT_EQ(got, 16);
  EXPECT_EQ(trunc, 1);
  usock_close(t, 0);
  usock_close(t, 1);
}

/* --- park path (mock current process) ----------------------------------- */

static void test_unix_park_marks(void) {
  uart_puts("  Running test_unix_park_marks...\n");
  tests_run++;

  int pid = process_create();
  ASSERT(pid >= 0);
  process_get_pcb(pid)->is_kernel_process = 1;
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);

  struct usock *u = usock_alloc_pair(K_UNIX_STREAM);
  ASSERT(u != 0);

  char buf[4];
  int r = usock_recv(u, 0, buf, 4, 0); /* empty: park */
  EXPECT_EQ(r, -2);
  EXPECT_EQ(process_get_pcb(pid)->state, PROC_STATE_BLOCKED);
  ASSERT(pid_mask_test(&u->chan[1].rwait, pid));
  process_get_pcb(pid)->state = PROC_STATE_RUNNING;
  pid_mask_zero(&u->chan[1].rwait);

  /* Full ring: a writer parks on chan[0]'s writer mask. */
  uint8_t *big = ut_scratch_alloc(UT_RING_FRAMES);
  ASSERT(big != 0);
  EXPECT_EQ(usock_send(u, 0, big, K_UNIX_RING, 1), K_UNIX_RING);
  ut_scratch_free(big, UT_RING_FRAMES);
  r = usock_send(u, 0, buf, 1, 0);
  EXPECT_EQ(r, -2);
  EXPECT_EQ(process_get_pcb(pid)->state, PROC_STATE_BLOCKED);
  ASSERT(pid_mask_test(&u->chan[0].wwait, pid));
  process_get_pcb(pid)->state = PROC_STATE_RUNNING;
  pid_mask_zero(&u->chan[0].wwait);

  /* Dead peer: EPIPE immediately, never a park. */
  usock_close(u, 1);
  process_get_pcb(pid)->state = PROC_STATE_RUNNING;
  EXPECT_EQ(usock_send(u, 0, buf, 1, 0), -EPIPE);
  EXPECT_EQ(process_get_pcb(pid)->state, PROC_STATE_RUNNING);

  usock_close(u, 0);
  set_current_process_pid(0, old_pid);
  process_kill(pid);
}

/* --- pure codec --------------------------------------------------------- */

static void test_ipc_poll_map_table(void) {
  uart_puts("  Running test_ipc_poll_map_table...\n");
  tests_run++;

  /* Data readable, POLLIN requested. */
  EXPECT_EQ(ipc_poll_map(1, 0, 0, 0, K_POLLIN), K_POLLIN);
  /* Readable but only POLLOUT requested: nothing reported. */
  EXPECT_EQ(ipc_poll_map(1, 0, 0, 0, K_POLLOUT), 0);
  /* Writable, POLLOUT requested. */
  EXPECT_EQ(ipc_poll_map(0, 1, 0, 0, K_POLLOUT), K_POLLOUT);
  /* POLLERR/POLLHUP are always reported regardless of requests. */
  EXPECT_EQ(ipc_poll_map(0, 0, 1, 0, 0), K_POLLERR);
  EXPECT_EQ(ipc_poll_map(0, 0, 0, 1, 0), K_POLLHUP);
  EXPECT_EQ(ipc_poll_map(1, 0, 0, 1, K_POLLIN), K_POLLIN | K_POLLHUP);
  EXPECT_EQ(ipc_poll_map(0, 1, 1, 0, K_POLLOUT), K_POLLOUT | K_POLLERR);
}

static void test_ipc_cmsg_codec(void) {
  uart_puts("  Running test_ipc_cmsg_codec...\n");
  tests_run++;

  uint8_t ctrl[K_IPC_CTRL_MAX];
  int fds[2] = {7, 42};
  uint32_t used = ipc_cmsg_emit(ctrl, fds, 2);
  EXPECT_EQ(used, 24);
  EXPECT_EQ(ipc_cmsg_len(2), 24);
  EXPECT_EQ(ipc_cmsg_space(2), 24);
  EXPECT_EQ(ipc_cmsg_space(1), 24);

  struct ipc_cmsg_fds parsed;
  /* Emitted cmsg sits in a CMSG_SPACE-sized buffer: accepted. */
  EXPECT_EQ(ipc_cmsg_parse(ctrl, ipc_cmsg_space(2), &parsed), 0);
  EXPECT_EQ(parsed.nfds, 2);
  EXPECT_EQ(parsed.fds[0], 7);
  EXPECT_EQ(parsed.fds[1], 42);
  /* Raw CMSG_LEN-sized buffer (no pad byte): accepted too. */
  EXPECT_EQ(ipc_cmsg_parse(ctrl, 24, &parsed), 0);
  EXPECT_EQ(parsed.nfds, 2);

  /* Malformed: short header, length past the block, non-multiple-of-4
   * payload, unknown level, unknown type, zero fds. */
  EXPECT_EQ(ipc_cmsg_parse(ctrl, 8, &parsed), -EINVAL);
  uint8_t bad[32];
  for (int i = 0; i < 32; i++) bad[i] = 0;
  bad[0] = 200; /* cmsg_len huge */
  EXPECT_EQ(ipc_cmsg_parse(bad, 32, &parsed), -EINVAL);
  uint32_t len = ipc_cmsg_len(1);
  uint8_t one[32];
  ipc_cmsg_emit(one, fds, 1);
  one[0] = (uint8_t)(len + 2); /* clen - 16 not a multiple of 4 */
  EXPECT_EQ(ipc_cmsg_parse(one, ipc_cmsg_space(1), &parsed), -EINVAL);
  ipc_cmsg_emit(one, fds, 1);
  one[8] = 99; /* unknown level (LP64: cmsg_level @8) */
  EXPECT_EQ(ipc_cmsg_parse(one, ipc_cmsg_space(1), &parsed), -EINVAL);
  ipc_cmsg_emit(one, fds, 1);
  one[12] = 99; /* unknown type (LP64: cmsg_type @12) */
  EXPECT_EQ(ipc_cmsg_parse(one, ipc_cmsg_space(1), &parsed), -EINVAL);
  ipc_cmsg_emit(one, fds, 1);
  one[0] = 16; /* zero-fd SCM_RIGHTS */
  EXPECT_EQ(ipc_cmsg_parse(one, 16, &parsed), -EINVAL);

  /* Cap: > 16 fds across cmsgs is EMSGSIZE. */
  uint32_t two = ipc_cmsg_emit(ctrl, fds, 2);
  uint32_t oneu = ipc_cmsg_emit(ctrl + ipc_cmsg_space(2), fds, 1);
  EXPECT_EQ(ipc_cmsg_parse(ctrl, ipc_cmsg_space(2) + ipc_cmsg_space(1),
                           &parsed),
            0);
  EXPECT_EQ(parsed.nfds, 3);
  (void)two;
  (void)oneu;

  /* fit() accounting: 0 fds fit nothing, 1 fd fits 24 bytes, 2 fds fit 24. */
  EXPECT_EQ(ipc_cmsg_fit(0, 16), 0);
  EXPECT_EQ(ipc_cmsg_fit(23, 16), 0);
  EXPECT_EQ(ipc_cmsg_fit(24, 16), 2);
  EXPECT_EQ(ipc_cmsg_fit(32, 16), 4); /* 16+16=32 -> 4 fds */

  /* sendmsg/recvmsg flag validation. */
  EXPECT_EQ(ipc_msg_flags_ok(0, 0), 0);
  EXPECT_EQ(ipc_msg_flags_ok(K_MSG_NOSIGNAL, 0), 0);
  EXPECT_EQ(ipc_msg_flags_ok(K_MSG_DONTWAIT, 0), 0);
  EXPECT_EQ(ipc_msg_flags_ok(K_MSG_CMSG_CLOEXEC, 0), -EINVAL); /* recv-only */
  EXPECT_EQ(ipc_msg_flags_ok(K_MSG_CMSG_CLOEXEC, 1), 0);
  /* 0005: NOSIGNAL accepted on recv too (Linux parity -- ignored on recv). */
  EXPECT_EQ(ipc_msg_flags_ok(K_MSG_NOSIGNAL, 1), 0);
  EXPECT_EQ(ipc_msg_flags_ok(K_MSG_PEEK, 1), 0);
  EXPECT_EQ(ipc_msg_flags_ok(K_MSG_PEEK, 0), -EOPNOTSUPP);
  EXPECT_EQ(ipc_msg_flags_ok(0x1000, 0), -EINVAL);
}

/* --- poll engine + fd machine (mock current process) -------------------- */

static void test_file_poll_engine(void) {
  uart_puts("  Running test_file_poll_engine...\n");
  tests_run++;

  int pid = process_create();
  ASSERT(pid >= 0);
  process_get_pcb(pid)->is_kernel_process = 1;
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);

  struct process *cur = current_process();

  /* Argument validation. */
  struct k_pollfd fds[2];
  EXPECT_EQ(file_poll(cur, fds, -1, 0), -EINVAL);
  /* C1-k5: the engine's own bound is the fd table now (the native sys_poll
     still refuses nfds > K_FD_SETSIZE before calling it; the compat poll
     bounds nfds by RLIMIT_NOFILE). */
  EXPECT_EQ(file_poll(cur, fds, MAX_OPEN_FDS + 1, 0), -EINVAL);

  /* Pipe with data reports POLLIN; empty pipe with 0 timeout reports 0. */
  int pfd[2];
  EXPECT_EQ(file_pipe(cur, pfd), 0);
  fds[0].fd = pfd[0];
  fds[0].events = K_POLLIN;
  fds[0].revents = 0x7FFF;
  EXPECT_EQ(file_poll(cur, fds, 1, 0), 0);
  EXPECT_EQ(fds[0].revents, 0);
  EXPECT_EQ(file_write(cur, pfd[1], "z", 1, 0), 1);
  EXPECT_EQ(file_poll(cur, fds, 1, 0), 1);
  EXPECT_EQ(fds[0].revents, K_POLLIN);

  /* bad fd -> POLLNVAL, not a whole-call EBADF. */
  fds[1].fd = 30;
  fds[1].events = K_POLLIN;
  fds[1].revents = 0;
  EXPECT_EQ(file_poll(cur, fds, 2, 0), 2);
  EXPECT_EQ(fds[0].revents, K_POLLIN);
  EXPECT_EQ(fds[1].revents, K_POLLNVAL);

  /* fd == -1 is ignored. */
  fds[1].fd = -1;
  fds[1].revents = 0;
  EXPECT_EQ(file_poll(cur, fds, 2, 0), 1);
  EXPECT_EQ(fds[1].revents, 0);

  /* Writer closed -> readable EOF + POLLHUP. */
  EXPECT_EQ(file_close(cur, pfd[1]), 0);
  fds[1].fd = -1;
  EXPECT_EQ(file_poll(cur, fds, 1, 0), 1);
  EXPECT_EQ(fds[0].revents, K_POLLIN | K_POLLHUP);
  EXPECT_EQ(file_close(cur, pfd[0]), 0);

  set_current_process_pid(0, old_pid);
  process_kill(pid);
}

static void test_unix_fd_message_machine(void) {
  uart_puts("  Running test_unix_fd_message_machine...\n");
  tests_run++;

  int pid = process_create();
  ASSERT(pid >= 0);
  process_get_pcb(pid)->is_kernel_process = 1;
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);

  struct process *cur = current_process();
  struct process *pg = process_group(cur);
  int baseline = pg->num_open_fds;

  /* A pipe whose write-end reference will travel as an SCM_RIGHTS payload
   * (§4.2 step 1: fs_msg_ref_gfd; the message owns the reference). */
  int pfd[2];
  EXPECT_EQ(file_pipe(cur, pfd), 0);
  int g_w = pg->open_fds[pfd[1]];
  ASSERT(g_w >= 0);

  /* Capacity pre-check path: a full receiver table answers EMFILE. */
  int saved_n = pg->num_open_fds;
  pg->num_open_fds = MAX_OPEN_FDS;
  EXPECT_EQ(fs_msg_install_gfd(cur, g_w), -EMFILE);
  pg->num_open_fds = saved_n;

  /* Enqueue a carrier message on a socketpair; close the ORIGINAL sender fd
   * before the receiver drains — the message ref must keep the pipe end
   * alive. */
  struct usock *u = usock_alloc_pair(K_UNIX_SEQPACKET);
  ASSERT(u != 0);
  EXPECT_EQ(fs_msg_ref_gfd(g_w), 0);
  const char data[] = "krb";
  struct k_iovec io = {(uint64_t)data, 3};
  int g[1] = {g_w};
  EXPECT_EQ(usock_send_msg(u, 0, &io, 1, 3, g, 1, 1), 3);
  EXPECT_EQ(file_close(cur, pfd[1]), 0);
  usock_close(u, 0); /* sender gone; the queued message survives */

  char out[16];
  struct k_iovec rio = {(uint64_t)out, 16};
  int got = 0, trunc = 0, nfds = 0, ctrunc = 0;
  int fds_out[K_IPC_MAX_FDS];
  EXPECT_EQ(usock_recv_msg(u, 1, &rio, 1, 16, &got, &trunc, fds_out,
                           K_IPC_MAX_FDS, &nfds, &ctrunc, 1, 0),
            3);
  EXPECT_EQ(got, 3);
  EXPECT_EQ(nfds, 1);
  EXPECT_EQ(ctrunc, 0);
  EXPECT_EQ(out[0], 'k');

  /* The installed fd works: write through it, read it back. */
  int installed = fds_out[0];
  ASSERT(installed >= 0);
  EXPECT_EQ(file_write(cur, installed, "Q", 1, 0), 1);
  char q[2];
  EXPECT_EQ(file_read(cur, pfd[0], q, 1, 0), 1);
  EXPECT_EQ(q[0], 'Q');

  /* fstat on the received fd: FIFO. */
  struct k_stat st;
  int err = 0;
  EXPECT_EQ(file_stat_fd(cur, installed, &st, &err), 0);
  EXPECT_EQ(st.st_mode & 0xF000, K_S_IFIFO);

  EXPECT_EQ(file_close(cur, installed), 0);
  EXPECT_EQ(file_close(cur, pfd[0]), 0);
  usock_close(u, 1);

  /* Discard path: receiver closes with a message queued -> the message's
   * references are released, so the writer side of the pipe really goes
   * away (observable as POLLHUP after the data is drained). */
  int pfd2[2];
  EXPECT_EQ(file_pipe(cur, pfd2), 0);
  int g_w2 = pg->open_fds[pfd2[1]];
  EXPECT_EQ(file_write(cur, pfd2[1], "abc", 3, 0), 3);
  struct usock *u2 = usock_alloc_pair(K_UNIX_SEQPACKET);
  ASSERT(u2 != 0);
  EXPECT_EQ(fs_msg_ref_gfd(g_w2), 0);
  EXPECT_EQ(usock_send_msg(u2, 0, &io, 1, 3, &g_w2, 1, 1), 3);
  EXPECT_EQ(file_close(cur, pfd2[1]), 0);
  usock_close(u2, 1); /* receiver end closes: queued message discarded */
  usock_close(u2, 0);

  char drain[4];
  EXPECT_EQ(file_read(cur, pfd2[0], drain, 3, 0), 3);
  struct k_pollfd pf = {pfd2[0], K_POLLIN, 0};
  EXPECT_EQ(file_poll(cur, &pf, 1, 0), 1);
  EXPECT_EQ(pf.revents, K_POLLIN | K_POLLHUP); /* no writer refs left */
  EXPECT_EQ(file_close(cur, pfd2[0]), 0);

  /* Everything released: the fd table is back at its baseline. */
  EXPECT_EQ(pg->num_open_fds, baseline);

  set_current_process_pid(0, old_pid);
  process_kill(pid);
}

/* §6: F_GETFD/F_SETFD ride the single fd_cloexec mask for every fd type;
 * SOCK_CLOEXEC is recorded at socketpair creation; dup/dup2 clear the bit on
 * the destination fd only.  (This is the kernel-level home of the dup/dup2
 * acceptance: libc.a exposes no real dup — the only dup2 in the archive is
 * an ENOSYS FILE-layer stub — so the in-OS test covers the fcntl surface.) */
static void test_fd_cloexec_flags(void) {
  uart_puts("  Running test_fd_cloexec_flags...\n");
  tests_run++;

  int pid = process_create();
  ASSERT(pid >= 0);
  process_get_pcb(pid)->is_kernel_process = 1;
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);

  struct process *cur = current_process();
  struct process *pg = process_group(cur);
  int baseline = pg->num_open_fds;

  int pfd[2];
  EXPECT_EQ(file_pipe(cur, pfd), 0);
  EXPECT_EQ(file_fcntl(cur, pfd[0], K_F_GETFD, 0), 0);
  EXPECT_EQ(file_fcntl(cur, pfd[0], K_F_SETFD, K_FD_CLOEXEC), 0);
  EXPECT_EQ(file_fcntl(cur, pfd[0], K_F_GETFD, 0), K_FD_CLOEXEC);
  EXPECT_EQ(file_fcntl(cur, pfd[0], K_F_SETFD, 0), 0);
  EXPECT_EQ(file_fcntl(cur, pfd[0], K_F_GETFD, 0), 0);

  /* dup copies the file, clears the flag on the new fd, keeps the source. */
  EXPECT_EQ(file_fcntl(cur, pfd[1], K_F_SETFD, K_FD_CLOEXEC), 0);
  int nd = file_dup(cur, pfd[1]);
  ASSERT(nd >= 0);
  EXPECT_EQ(file_fcntl(cur, nd, K_F_GETFD, 0), 0);
  EXPECT_EQ(file_fcntl(cur, pfd[1], K_F_GETFD, 0), K_FD_CLOEXEC);

  /* dup2 onto an open, CLOEXEC-flagged fd: cleared on the target. */
  EXPECT_EQ(file_fcntl(cur, nd, K_F_SETFD, K_FD_CLOEXEC), 0);
  EXPECT_EQ(file_dup2(cur, pfd[1], nd), nd);
  EXPECT_EQ(file_fcntl(cur, nd, K_F_GETFD, 0), 0);
  EXPECT_EQ(file_fcntl(cur, pfd[1], K_F_GETFD, 0), K_FD_CLOEXEC);
  EXPECT_EQ(file_close(cur, nd), 0);

  /* SOCK_CLOEXEC is recorded on both ends at creation. */
  int sfds[2];
  EXPECT_EQ(file_socketpair(cur, K_AF_UNIX, K_SOCK_STREAM | K_SOCK_CLOEXEC, 0,
                            sfds),
            0);
  EXPECT_EQ(file_fcntl(cur, sfds[0], K_F_GETFD, 0), K_FD_CLOEXEC);
  EXPECT_EQ(file_fcntl(cur, sfds[1], K_F_GETFD, 0), K_FD_CLOEXEC);
  /* dup of a unix fd keeps the usock ref discipline (close of the copy must
   * not EOF the peer while another fd still refers to the end). */
  int nd3 = file_dup(cur, sfds[0]);
  ASSERT(nd3 >= 0);
  EXPECT_EQ(file_fcntl(cur, nd3, K_F_GETFD, 0), 0);
  char buf[2];
  EXPECT_EQ(file_close(cur, nd3), 0);
  EXPECT_EQ(file_write(cur, sfds[0], "k", 1, 0), 1);
  EXPECT_EQ(file_read(cur, sfds[1], buf, 1, 0), 1);
  EXPECT_EQ(buf[0], 'k');
  EXPECT_EQ(file_close(cur, sfds[0]), 0);
  EXPECT_EQ(file_close(cur, sfds[1]), 0);

  EXPECT_EQ(file_close(cur, pfd[0]), 0);
  EXPECT_EQ(file_close(cur, pfd[1]), 0);
  EXPECT_EQ(pg->num_open_fds, baseline);

  set_current_process_pid(0, old_pid);
  process_kill(pid);
}


/* --- IceWM M1 (icewm.md section 4.1): named AF_UNIX stream sockets ------ */

/* Build a struct sockaddr_un in `sa`; abstract names get the leading NUL.
 * Returns the address length a client would pass (Linux convention: path
 * includes the terminating NUL, abstract is exact). */
static int mk_sun(uint8_t *sa, const char *path, int abstract) {
  for (int i = 0; i < K_UNIX_SUN_LEN; i++) sa[i] = 0;
  sa[0] = K_AF_UNIX;
  int n = 0;
  int off = abstract ? 3 : 2;
  while (path[n]) {
    sa[off + n] = (uint8_t)path[n];
    n++;
  }
  return abstract ? 3 + n : 2 + n + 1;
}

struct named_env {
  int pid, old_pid, baseline, live;
  struct process *cur;
};

static void named_env_enter(struct named_env *e) {
  e->pid = process_create();
  process_get_pcb(e->pid)->is_kernel_process = 1;
  e->old_pid = cpu_current_pids[0];
  set_current_process_pid(0, e->pid);
  e->cur = current_process();
  e->baseline = process_group(e->cur)->num_open_fds;
  e->live = usock_test_live();
}

static void named_env_leave(struct named_env *e) {
  EXPECT_EQ(process_group(e->cur)->num_open_fds, e->baseline);
  EXPECT_EQ(usock_test_live(), e->live); /* no pool entry leaked */
  set_current_process_pid(0, e->old_pid);
  process_kill(e->pid);
}

static int nb_stream(struct process *cur) {
  return file_socket(cur, K_AF_UNIX, K_SOCK_STREAM | K_SOCK_NONBLOCK, 0);
}

static void test_unix_named_roundtrip(void) {
  uart_puts("  Running test_unix_named_roundtrip...\n");
  tests_run++;
  struct named_env e;
  named_env_enter(&e);
  ASSERT(e.pid >= 0);
  struct process *cur = e.cur;

  uint8_t sa[K_UNIX_SUN_LEN], out[K_UNIX_SUN_LEN];
  int salen = mk_sun(sa, "/tmp/.X11-unix/X0", 0);
  int olen = 0;

  int lfd = nb_stream(cur);
  ASSERT(lfd >= 0);
  /* Unbound: getsockname reports the bare family. */
  EXPECT_EQ(file_sockname(cur, lfd, 0, out, &olen), 0);
  EXPECT_EQ(olen, 2);
  EXPECT_EQ(file_bind(cur, lfd, sa, salen), 0);
  EXPECT_EQ(file_bind(cur, lfd, sa, salen), -EINVAL); /* already bound */
  EXPECT_EQ(file_listen(cur, lfd, 4), 0);
  EXPECT_EQ(file_sockname(cur, lfd, 0, out, &olen), 0);
  EXPECT_EQ(olen, salen);
  EXPECT_EQ(out[2], '/');
  EXPECT_EQ(out[2 + 16], '0');
  EXPECT_EQ(out[2 + 17], 0);
  EXPECT_EQ(file_sockname(cur, lfd, 1, out, &olen), -ENOTCONN);

  /* Listener: not readable until a connection is pending. */
  struct k_pollfd pf = {lfd, K_POLLIN, 0};
  EXPECT_EQ(file_poll(cur, &pf, 1, 0), 0);

  int cfd = nb_stream(cur);
  ASSERT(cfd >= 0);
  EXPECT_EQ(file_connect_sa(cur, cfd, sa, salen), 0);
  EXPECT_EQ(file_connect_sa(cur, cfd, sa, salen), -EISCONN);
  EXPECT_EQ(file_poll(cur, &pf, 1, 0), 1);
  EXPECT_EQ(pf.revents, K_POLLIN);

  /* Linux AF_UNIX: the client may write before accept. */
  EXPECT_EQ(file_write(cur, cfd, "hi", 2, 0), 2);

  olen = 0;
  int sfd = file_accept(cur, lfd, 0, out, &olen);
  ASSERT(sfd >= 0);
  EXPECT_EQ(olen, 2); /* unnamed client */
  EXPECT_EQ(file_poll(cur, &pf, 1, 0), 0); /* queue drained */
  EXPECT_EQ(file_accept(cur, lfd, 0, 0, 0), -EAGAIN); /* nonblocking */

  /* Names: client's peer is the listener path; server's peer unnamed;
   * the accepted end's local name is the listener's. */
  EXPECT_EQ(file_sockname(cur, cfd, 1, out, &olen), 0);
  EXPECT_EQ(olen, salen);
  EXPECT_EQ(file_sockname(cur, sfd, 1, out, &olen), 0);
  EXPECT_EQ(olen, 2);
  EXPECT_EQ(file_sockname(cur, sfd, 0, out, &olen), 0);
  EXPECT_EQ(olen, salen);

  char buf[8];
  EXPECT_EQ(file_read(cur, sfd, buf, 8, 0), 2);
  EXPECT_EQ(buf[0], 'h');
  EXPECT_EQ(buf[1], 'i');
  EXPECT_EQ(file_write(cur, sfd, "xyz", 3, 0), 3);
  struct k_pollfd cp = {cfd, K_POLLIN | K_POLLOUT, 0};
  EXPECT_EQ(file_poll(cur, &cp, 1, 0), 1);
  EXPECT_EQ(cp.revents, K_POLLIN | K_POLLOUT);
  EXPECT_EQ(file_read(cur, cfd, buf, 8, 0), 3);
  EXPECT_EQ(buf[2], 'z');
  /* Empty, peer alive, O_NONBLOCK (SOCK_NONBLOCK): EAGAIN. */
  EXPECT_EQ(file_read(cur, cfd, buf, 8, 0), -EAGAIN);

  /* SO_ACCEPTCONN / SO_PEERCRED (real peer pid + uid/gid hook) / SO_SNDBUF. */
  int v = -1, vlen = 4;
  EXPECT_EQ(file_socket_getopt(cur, lfd, K_SOL_SOCKET, K_SO_ACCEPTCONN, &v,
                               &vlen), 0);
  EXPECT_EQ(v, 1);
  EXPECT_EQ(file_socket_getopt(cur, cfd, K_SOL_SOCKET, K_SO_ACCEPTCONN, &v,
                               &vlen), 0);
  EXPECT_EQ(v, 0);
  uint32_t cred[3] = {7, 7, 7};
  int clen = 12;
  EXPECT_EQ(file_socket_getopt(cur, sfd, K_SOL_SOCKET, K_SO_PEERCRED, cred,
                               &clen), 0);
  EXPECT_EQ(clen, 12);
  EXPECT_EQ(cred[0], (uint32_t)cur->tgid);
  EXPECT_EQ(cred[1], 0u);
  EXPECT_EQ(cred[2], 0u);
  clen = 4;
  EXPECT_EQ(file_socket_getopt(cur, sfd, K_SOL_SOCKET, K_SO_PEERCRED, cred,
                               &clen), -EINVAL);
  EXPECT_EQ(file_socket_setopt(cur, cfd, K_SOL_SOCKET, K_SO_SNDBUF, &v, 4), 0);
  int prio = 6;
  EXPECT_EQ(file_socket_setopt(cur, cfd, K_SOL_SOCKET, K_SO_PRIORITY, &prio, 4), 0);
  v = -1;
  vlen = 4;
  EXPECT_EQ(file_socket_getopt(cur, cfd, K_SOL_SOCKET, K_SO_PRIORITY, &v, &vlen), 0);
  EXPECT_EQ(v, 6);
  int rbuf_force = 134217728;
  EXPECT_EQ(file_socket_setopt(cur, cfd, K_SOL_SOCKET, K_SO_RCVBUFFORCE, &rbuf_force, 4), 0);
  uint8_t bpf_fprog[16] = {10, 0};
  EXPECT_EQ(file_socket_setopt(cur, cfd, K_SOL_SOCKET, K_SO_ATTACH_FILTER, bpf_fprog, 16), 0);
  EXPECT_EQ(file_socket_setopt(cur, cfd, K_SOL_SOCKET, K_SO_ATTACH_FILTER, bpf_fprog, 4), -EINVAL);
  EXPECT_EQ(file_socket_setopt(cur, cfd, K_SOL_SOCKET, K_SO_DETACH_FILTER, 0, 0), 0);

  /* Peer close: the survivor reads EOF and polls POLLIN|POLLHUP. */
  EXPECT_EQ(file_close(cur, cfd), 0);
  struct k_pollfd sp = {sfd, K_POLLIN, 0};
  EXPECT_EQ(file_poll(cur, &sp, 1, 0), 1);
  /* POLLERR rides along: the P4 probe reports a dead peer's write side
   * as POLLOUT|POLLERR and POLLERR is always reported (unchanged P4). */
  EXPECT_EQ(sp.revents, K_POLLIN | K_POLLHUP | K_POLLERR);
  EXPECT_EQ(file_read(cur, sfd, buf, 8, 0), 0);
  EXPECT_EQ(file_write(cur, sfd, "x", 1, 0), -EPIPE);

  EXPECT_EQ(file_close(cur, sfd), 0);
  EXPECT_EQ(file_close(cur, lfd), 0);
  named_env_leave(&e);
}

static void test_unix_named_errors(void) {
  uart_puts("  Running test_unix_named_errors...\n");
  tests_run++;
  struct named_env e;
  named_env_enter(&e);
  ASSERT(e.pid >= 0);
  struct process *cur = e.cur;

  uint8_t pa[K_UNIX_SUN_LEN], ab[K_UNIX_SUN_LEN], xx[K_UNIX_SUN_LEN];
  int palen = mk_sun(pa, "/tmp/sock-e", 0);
  int ablen = mk_sun(ab, "/tmp/sock-e", 1); /* same text, abstract key */
  int xxlen = mk_sun(xx, "/tmp/absent", 0);

  int a = nb_stream(cur), b = nb_stream(cur), c = nb_stream(cur);
  ASSERT(a >= 0 && b >= 0 && c >= 0);
  EXPECT_EQ(file_bind(cur, a, pa, palen), 0);
  EXPECT_EQ(file_bind(cur, b, pa, palen), -EADDRINUSE);
  /* Path and abstract names are distinct keys. */
  EXPECT_EQ(file_bind(cur, b, ab, ablen), 0);

  /* Bound but not listening: ECONNREFUSED (path and abstract). */
  EXPECT_EQ(file_connect_sa(cur, c, pa, palen), -ECONNREFUSED);
  EXPECT_EQ(file_connect_sa(cur, c, ab, ablen), -ECONNREFUSED);
  /* No such name: path ENOENT, abstract ECONNREFUSED (Linux). */
  EXPECT_EQ(file_connect_sa(cur, c, xx, xxlen), -ENOENT);
  uint8_t ax[K_UNIX_SUN_LEN];
  int axlen = mk_sun(ax, "nobody", 1);
  EXPECT_EQ(file_connect_sa(cur, c, ax, axlen), -ECONNREFUSED);

  /* Bad addresses. */
  uint8_t bad[K_UNIX_SUN_LEN];
  for (int i = 0; i < K_UNIX_SUN_LEN; i++) bad[i] = 0;
  bad[0] = K_AF_INET;
  EXPECT_EQ(file_bind(cur, c, bad, 16), -EINVAL);
  EXPECT_EQ(file_bind(cur, c, pa, 1), -EINVAL);
  EXPECT_EQ(file_bind(cur, c, pa, K_UNIX_SUN_LEN + 1), -EINVAL);
  EXPECT_EQ(file_connect_sa(cur, c, pa, 2), -EINVAL); /* unnamed */

  /* accept on a non-listener; listen on DGRAM; ops on a pipe. */
  EXPECT_EQ(file_accept(cur, a, 0, 0, 0), -EINVAL);
  int d = file_socket(cur, K_AF_UNIX, K_SOCK_DGRAM, 0);
  ASSERT(d >= 0);
  EXPECT_EQ(file_listen(cur, d, 1), -EOPNOTSUPP);
  int pfd[2];
  EXPECT_EQ(file_pipe(cur, pfd), 0);
  EXPECT_EQ(file_bind(cur, pfd[0], pa, palen), -ENOTSOCK);
  EXPECT_EQ(file_listen(cur, 50, 1), -EBADF);
  EXPECT_EQ(file_accept(cur, 60, 0, 0, 0), -EBADF);
  EXPECT_EQ(file_shutdown(cur, a, 0), -ENOTCONN); /* unconnected */

  /* Type mismatch: a SEQPACKET client at a STREAM listener. */
  EXPECT_EQ(file_listen(cur, a, 2), 0);
  int q = file_socket(cur, K_AF_UNIX, K_SOCK_SEQPACKET, 0);
  ASSERT(q >= 0);
  EXPECT_EQ(file_connect_sa(cur, q, pa, palen), -EPROTOTYPE);

  /* Listener close frees the name: rebinding it now succeeds. */
  EXPECT_EQ(file_close(cur, a), 0);
  EXPECT_EQ(file_connect_sa(cur, c, pa, palen), -ENOENT);
  int a2 = nb_stream(cur);
  ASSERT(a2 >= 0);
  EXPECT_EQ(file_bind(cur, a2, pa, palen), 0);

  /* Autobind: family-only bind picks a unique abstract name. */
  int z = nb_stream(cur);
  ASSERT(z >= 0);
  uint8_t fam[2] = {K_AF_UNIX, 0};
  EXPECT_EQ(file_bind(cur, z, fam, 2), 0);
  uint8_t out[K_UNIX_SUN_LEN];
  int olen = 0;
  EXPECT_EQ(file_sockname(cur, z, 0, out, &olen), 0);
  EXPECT_EQ(olen, 2 + 6);
  EXPECT_EQ(out[2], 0);

  int fds[] = {b, c, d, pfd[0], pfd[1], q, a2, z};
  for (unsigned i = 0; i < sizeof fds / sizeof fds[0]; i++)
    EXPECT_EQ(file_close(cur, fds[i]), 0);
  named_env_leave(&e);
}

static void test_unix_named_backlog_park(void) {
  uart_puts("  Running test_unix_named_backlog_park...\n");
  tests_run++;
  struct named_env e;
  named_env_enter(&e);
  ASSERT(e.pid >= 0);
  struct process *cur = e.cur;
  struct process *pcb = process_get_pcb(e.pid);

  uint8_t sa[K_UNIX_SUN_LEN];
  int salen = mk_sun(sa, "bl", 1);

  /* Blocking listener, empty queue: accept parks (acc_wait + BLOCKED). */
  int l = file_socket(cur, K_AF_UNIX, K_SOCK_STREAM, 0);
  ASSERT(l >= 0);
  EXPECT_EQ(file_bind(cur, l, sa, salen), 0);
  EXPECT_EQ(file_listen(cur, l, 0), 0); /* backlog 0 admits one (Linux) */
  struct usock *lu =
      fs_test_usock(cur, l);
  ASSERT(lu != 0);
  int r = file_accept(cur, l, 0, 0, 0);
  EXPECT_EQ(r, -2);
  EXPECT_EQ(pcb->state, PROC_STATE_BLOCKED);
  ASSERT(pid_mask_test(&lu->acc_wait, e.pid));
  pcb->state = PROC_STATE_RUNNING;
  pid_mask_zero(&lu->acc_wait);
  EXPECT_EQ(process_group(cur)->num_open_fds, e.baseline + 1); /* no leak */

  /* Queue capacity 1: the second nonblocking connect is EAGAIN, a
   * blocking one parks on conn_wait. */
  int c1 = nb_stream(cur), c2 = nb_stream(cur);
  int c3 = file_socket(cur, K_AF_UNIX, K_SOCK_STREAM, 0);
  ASSERT(c1 >= 0 && c2 >= 0 && c3 >= 0);
  EXPECT_EQ(file_connect_sa(cur, c1, sa, salen), 0);
  EXPECT_EQ(file_connect_sa(cur, c2, sa, salen), -EAGAIN);
  r = file_connect_sa(cur, c3, sa, salen);
  EXPECT_EQ(r, -2);
  EXPECT_EQ(pcb->state, PROC_STATE_BLOCKED);
  ASSERT(pid_mask_test(&lu->conn_wait, e.pid));
  pcb->state = PROC_STATE_RUNNING;

  /* accept4 flags: CLOEXEC + NONBLOCK land on the new fd; accepting wakes
   * (clears) the parked connector mask. */
  int s1 = file_accept(cur, l, K_SOCK_CLOEXEC | K_SOCK_NONBLOCK, 0, 0);
  ASSERT(s1 >= 0);
  EXPECT_EQ(pid_mask_empty(&lu->conn_wait), 1);
  EXPECT_EQ(file_fcntl(cur, s1, K_F_GETFD, 0), K_FD_CLOEXEC);
  EXPECT_EQ(file_fcntl(cur, s1, K_F_GETFL, 0) & K_O_NONBLOCK, K_O_NONBLOCK);
  EXPECT_EQ(file_accept(cur, l, 0x4, 0, 0), -EINVAL); /* bad flag */
  /* Room again: the retried connect succeeds. */
  EXPECT_EQ(file_connect_sa(cur, c2, sa, salen), 0);

  /* shutdown(SHUT_WR) on the client: server drains then EOF; client
   * writes fail EPIPE; the server can still write back. */
  EXPECT_EQ(file_write(cur, c1, "ab", 2, 0), 2);
  EXPECT_EQ(file_shutdown(cur, c1, 1), 0);
  EXPECT_EQ(file_shutdown(cur, c1, 3), -EINVAL);
  EXPECT_EQ(file_write(cur, c1, "c", 1, 0), -EPIPE);
  char buf[4];
  EXPECT_EQ(file_read(cur, s1, buf, 4, 0), 2);
  struct k_pollfd sp = {s1, K_POLLIN, 0};
  EXPECT_EQ(file_poll(cur, &sp, 1, 0), 1);
  EXPECT_EQ(sp.revents, K_POLLIN); /* half-close: no POLLHUP */
  EXPECT_EQ(file_read(cur, s1, buf, 4, 0), 0);
  EXPECT_EQ(file_write(cur, s1, "k", 1, 0), 1);
  EXPECT_EQ(file_read(cur, c1, buf, 4, 0), 1);
  EXPECT_EQ(buf[0], 'k');

  /* Listener closes with c2 still queued: c2's client sees EOF/EPIPE. */
  EXPECT_EQ(file_close(cur, l), 0);
  EXPECT_EQ(file_read(cur, c2, buf, 4, 0), 0);
  EXPECT_EQ(file_write(cur, c2, "x", 1, 0), -EPIPE);

  int fds[] = {c1, c2, c3, s1};
  for (unsigned i = 0; i < sizeof fds / sizeof fds[0]; i++)
    EXPECT_EQ(file_close(cur, fds[i]), 0);
  named_env_leave(&e);
}

/* An X server's shape: one listener, many clients alive at once (> the
 * old 16-pair pool and > the old 32-fd table), all torn down cleanly. */
static void test_unix_named_many_clients(void) {
  uart_puts("  Running test_unix_named_many_clients...\n");
  tests_run++;
  struct named_env e;
  named_env_enter(&e);
  ASSERT(e.pid >= 0);
  struct process *cur = e.cur;

  uint8_t sa[K_UNIX_SUN_LEN];
  int salen = mk_sun(sa, "/tmp/.X11-unix/X9", 0);
  int l = nb_stream(cur);
  ASSERT(l >= 0);
  EXPECT_EQ(file_bind(cur, l, sa, salen), 0);
  EXPECT_EQ(file_listen(cur, l, 128), 0); /* clamped to the kernel queue */

#define NCLI 20
  int cli[NCLI], srv[NCLI];
  int ok = 1;
  for (int i = 0; i < NCLI; i++) {
    cli[i] = nb_stream(cur);
    srv[i] = -1;
    if (cli[i] < 0 || file_connect_sa(cur, cli[i], sa, salen) != 0) ok = 0;
    if (ok) srv[i] = file_accept(cur, l, K_SOCK_NONBLOCK, 0, 0);
    if (srv[i] < 0) ok = 0;
    if (!ok) break;
  }
  EXPECT_EQ(ok, 1);
  EXPECT_EQ(process_group(cur)->num_open_fds, e.baseline + 1 + 2 * NCLI);
  if (ok) {
    for (int i = 0; i < NCLI; i++) {
      char m = (char)('A' + i);
      EXPECT_EQ(file_write(cur, cli[i], &m, 1, 0), 1);
    }
    for (int i = NCLI - 1; i >= 0; i--) {
      char m = 0;
      EXPECT_EQ(file_read(cur, srv[i], &m, 1, 0), 1);
      EXPECT_EQ(m, (char)('A' + i));
    }
  }
  for (int i = 0; i < NCLI; i++) {
    if (cli[i] >= 0) file_close(cur, cli[i]);
    if (srv[i] >= 0) file_close(cur, srv[i]);
  }
#undef NCLI
  EXPECT_EQ(file_close(cur, l), 0);
  named_env_leave(&e);

  /* Every pair went back to the pool: a full pool's worth allocates. */
  static struct usock *held[MAX_UNIX_PAIRS];
  int n = 0;
  while (n < MAX_UNIX_PAIRS && (held[n] = usock_alloc_pair(K_UNIX_STREAM)))
    n++;
  EXPECT_EQ(n, MAX_UNIX_PAIRS);
  for (int i = 0; i < n; i++) {
    usock_close(held[i], 0);
    usock_close(held[i], 1);
  }
}

/* Gate C2: real SO_PEERCRED, SO_PASSCRED + SCM_CREDENTIALS (alone & combined
 * with SCM_RIGHTS + MSG_CTRUNC), and non-destructive MSG_PEEK across STREAM,
 * SEQPACKET, and DGRAM (verifying zero double fd dup & truncated DGRAM advance). */
static void test_unix_c2_peercred_scm_creds_peek(void) {
  uart_puts("  Running test_unix_c2_peercred_scm_creds_peek...\n");
  tests_run++;

  struct named_env e;
  named_env_enter(&e);
  ASSERT(e.pid >= 0);
  struct process *cur = e.cur;
  struct process *pg = process_group(cur);

  /* 1. SO_PEERCRED on unconnected vs socketpair vs named connect/accept. */
  int unconn = nb_stream(cur);
  ASSERT(unconn >= 0);
  struct k_ucred uc = {77, 77, 77};
  int ulen = K_UCRED_SIZE;
  EXPECT_EQ(file_socket_getopt(cur, unconn, K_SOL_SOCKET, K_SO_PEERCRED, &uc,
                               &ulen), 0);
  EXPECT_EQ(uc.pid, 0);
  EXPECT_EQ(uc.uid, ~0u);
  EXPECT_EQ(uc.gid, ~0u);
  EXPECT_EQ(file_close(cur, unconn), 0);

  /* Named connect/accept across two distinct PIDs: verify peer PIDs differ! */
  int pid2 = process_create();
  ASSERT(pid2 >= 0);
  struct process *p2 = process_get_pcb(pid2);
  p2->is_kernel_process = 1;

  uint8_t sa[K_UNIX_SUN_LEN];
  int salen = mk_sun(sa, "c2-peercred-sock", 1);
  int lfd = nb_stream(cur);
  ASSERT(lfd >= 0);
  EXPECT_EQ(file_bind(cur, lfd, sa, salen), 0);
  EXPECT_EQ(file_listen(cur, lfd, 4), 0);

  /* Switch current process to pid2 for client connect(). */
  set_current_process_pid(0, pid2);
  int cfd = nb_stream(p2);
  ASSERT(cfd >= 0);
  EXPECT_EQ(file_connect_sa(p2, cfd, sa, salen), 0);

  /* Client sees listener's PID (e.pid). */
  ulen = K_UCRED_SIZE;
  EXPECT_EQ(file_socket_getopt(p2, cfd, K_SOL_SOCKET, K_SO_PEERCRED, &uc,
                               &ulen), 0);
  EXPECT_EQ(uc.pid, e.pid);

  /* Switch back to server e.pid for accept(). */
  set_current_process_pid(0, e.pid);
  int sfd = file_accept(cur, lfd, K_SOCK_NONBLOCK, 0, 0);
  ASSERT(sfd >= 0);

  /* Server sees client's PID (pid2). */
  ulen = K_UCRED_SIZE;
  EXPECT_EQ(file_socket_getopt(cur, sfd, K_SOL_SOCKET, K_SO_PEERCRED, &uc,
                               &ulen), 0);
  EXPECT_EQ(uc.pid, pid2);

  /* 2. SO_PASSCRED get/set + implicit SCM_CREDENTIALS on STREAM. */
  int pass = -1, plen = 4;
  EXPECT_EQ(file_socket_getopt(cur, sfd, K_SOL_SOCKET, K_SO_PASSCRED, &pass,
                               &plen), 0);
  EXPECT_EQ(pass, 0);
  pass = 1;
  EXPECT_EQ(file_socket_setopt(cur, sfd, K_SOL_SOCKET, K_SO_PASSCRED, &pass, 4),
            0);
  pass = 0;
  EXPECT_EQ(file_socket_getopt(cur, sfd, K_SOL_SOCKET, K_SO_PASSCRED, &pass,
                               &plen), 0);
  EXPECT_EQ(pass, 1);

  /* Client writes plain byte (like D-Bus NUL byte); server receives cred. */
  set_current_process_pid(0, pid2);
  char nul = 0;
  EXPECT_EQ(file_write(p2, cfd, &nul, 1, 0), 1);

  set_current_process_pid(0, e.pid);
  char rbyte = 0x55;
  EXPECT_EQ(file_unix_recv_peek(cur, sfd, (uint64_t)(uintptr_t)&rbyte, 1, 1), 1);
  EXPECT_EQ(rbyte, 0);
  rbyte = 0x55;
  struct k_iovec riov = { (uint64_t)(uintptr_t)&rbyte, 1 };
  struct k_ucred got_cred = {0, 0, 0};
  int got = 0, trunc = 0, nfds = 0, ctrunc = 0, has_c = 0;
  int send_end = -1;
  struct usock *su = file_test_unix_get(cur, sfd, &send_end);
  ASSERT(su != 0);
  EXPECT_EQ(usock_recv_msg_ex(su, send_end, &riov, 1, 1, &got, &trunc, 0, 0,
                              &nfds, &got_cred, &has_c, &ctrunc, 1, 0, 0), 1);
  EXPECT_EQ(rbyte, 0);
  EXPECT_EQ(has_c, 1);
  EXPECT_EQ(got_cred.pid, pid2);

  set_current_process_pid(0, pid2);
  EXPECT_EQ(file_close(p2, cfd), 0);
  set_current_process_pid(0, e.pid);
  EXPECT_EQ(file_close(cur, sfd), 0);
  EXPECT_EQ(file_close(cur, lfd), 0);
  process_kill(pid2);

  /* 3. Combined SCM_CREDENTIALS + SCM_RIGHTS + MSG_PEEK (zero double fd dup)
   *    on both STREAM and SEQPACKET. */
  int types[2] = { K_UNIX_STREAM, K_UNIX_SEQPACKET };
  for (int ti = 0; ti < 2; ti++) {
    int base_fds = pg->num_open_fds;
    struct usock *u = usock_alloc_pair(types[ti]);
    ASSERT(u != 0);
    usock_set_passcred(u, 1, 1);

    /* Empty non-blocking peek returns -EAGAIN. */
    char pbuf[16];
    EXPECT_EQ(usock_recv_peek(u, 1, pbuf, 8, 1), -EAGAIN);

    int pfd[2];
    EXPECT_EQ(file_pipe(cur, pfd), 0);
    int g_w = pg->open_fds[pfd[1]];
    EXPECT_EQ(fs_msg_ref_gfd(g_w), 0);

    const char *msg = "hello-c2";
    struct k_iovec sio = { (uint64_t)(uintptr_t)msg, 8 };
    struct k_ucred sc = { e.pid, 0, 0 };
    EXPECT_EQ(usock_send_msg_ex(u, 0, &sio, 1, 8, &g_w, 1, &sc, 1, 1), 8);
    EXPECT_EQ(file_close(cur, pfd[1]), 0); /* only queued msg holds write end */
    int fds_before_peek = pg->num_open_fds;

    /* Peek 4 bytes: non-destructive, zero fds installed, MSG_TRUNC on SEQPACKET. */
    for (int k = 0; k < 16; k++) pbuf[k] = 0;
    struct k_iovec pio = { (uint64_t)(uintptr_t)pbuf, 4 };
    int pgot = 0, ptrunc = 0, pnfds = 0, pctrunc = 0, phas_c = 0;
    struct k_ucred pcred = {0, 0, 0};
    int installed_peek[2] = {-1, -1};
    EXPECT_EQ(usock_recv_msg_ex(u, 1, &pio, 1, 4, &pgot, &ptrunc,
                                installed_peek, 2, &pnfds, &pcred, &phas_c,
                                &pctrunc, 1, 0, 1), 4);
    EXPECT_EQ(pbuf[0], 'h');
    EXPECT_EQ(pbuf[3], 'l');
    EXPECT_EQ(pnfds, 0); /* NO double fd dup on peek! */
    EXPECT_EQ(pg->num_open_fds, fds_before_peek);
    EXPECT_EQ(phas_c, 1);
    EXPECT_EQ(pcred.pid, e.pid);
    if (types[ti] == K_UNIX_SEQPACKET) EXPECT_EQ(ptrunc, 1);

    /* Second peek reads all 8 bytes intact. */
    for (int k = 0; k < 16; k++) pbuf[k] = 0;
    EXPECT_EQ(usock_recv_peek(u, 1, pbuf, 8, 1), 8);
    EXPECT_EQ(pbuf[0], 'h');
    EXPECT_EQ(pbuf[7], '2');

    /* Consuming recvmsg receives all 8 bytes + SCM_CREDENTIALS + SCM_RIGHTS. */
    for (int k = 0; k < 16; k++) pbuf[k] = 0;
    struct k_iovec cio = { (uint64_t)(uintptr_t)pbuf, 8 };
    int cgot = 0, ctrunc_m = 0, cnfds = 0, cctrunc = 0, chas_c = 0;
    struct k_ucred ccred = {0, 0, 0};
    int installed[2] = {-1, -1};
    EXPECT_EQ(usock_recv_msg_ex(u, 1, &cio, 1, 8, &cgot, &ctrunc_m,
                                installed, 2, &cnfds, &ccred, &chas_c,
                                &cctrunc, 1, 0, 0), 8);
    EXPECT_EQ(pbuf[0], 'h');
    EXPECT_EQ(pbuf[7], '2');
    EXPECT_EQ(ctrunc_m, 0);
    EXPECT_EQ(cctrunc, 0);
    EXPECT_EQ(chas_c, 1);
    EXPECT_EQ(ccred.pid, e.pid);
    EXPECT_EQ(cnfds, 1);
    ASSERT(installed[0] >= 0);

    /* Installed fd works and has exact refcount. */
    EXPECT_EQ(file_write(cur, installed[0], "Z", 1, 0), 1);
    char z = 0;
    EXPECT_EQ(file_read(cur, pfd[0], &z, 1, 0), 1);
    EXPECT_EQ(z, 'Z');

    EXPECT_EQ(file_close(cur, installed[0]), 0);
    EXPECT_EQ(file_close(cur, pfd[0]), 0);
    usock_close(u, 0);
    usock_close(u, 1);
    EXPECT_EQ(pg->num_open_fds, base_fds);
  }

  /* 4. DGRAM MSG_PEEK + truncated consuming recv advancing past tail cleanly. */
  {
    struct usock *ud = usock_alloc_pair(K_UNIX_DGRAM);
    ASSERT(ud != 0);
    EXPECT_EQ(usock_send(ud, 0, "ABCDEFGH", 8, 1), 8);
    EXPECT_EQ(usock_send(ud, 0, "1234", 4, 1), 4);
    char b[10];
    EXPECT_EQ(usock_recv_peek(ud, 1, b, 3, 1), 3);
    EXPECT_EQ(b[0], 'A');
    EXPECT_EQ(b[2], 'C');
    /* Consuming 4 bytes of 8-byte dgram must discard remaining 4 bytes. */
    EXPECT_EQ(usock_recv(ud, 1, b, 4, 1), 4);
    EXPECT_EQ(b[3], 'D');
    /* Next dgram must start cleanly at '1', not 'E'! */
    EXPECT_EQ(usock_recv(ud, 1, b, 10, 1), 4);
    EXPECT_EQ(b[0], '1');
    EXPECT_EQ(b[3], '4');
    usock_close(ud, 0);
    usock_close(ud, 1);
  }

  /* 5. MEMFD over SCM_RIGHTS refcount discipline (Gate C2/C7 DRI3):
   *    fs_msg_ref_gfd must take a vm_object_ref so closing sender then
   *    receiver does not double-unref the memfd vm_object. */
  {
    int base_fds = pg->num_open_fds;
    int mfd = file_memfd_create(cur, "c2-scm-memfd", 0);
    ASSERT(mfd >= 0);
    EXPECT_EQ(file_write(cur, mfd, "M42!", 4, 0), 4);
    int g_m = pg->open_fds[mfd];
    EXPECT_EQ(fs_msg_ref_gfd(g_m), 0);
    struct usock *um = usock_alloc_pair(K_UNIX_STREAM);
    ASSERT(um != 0);
    const char *tag = "M";
    struct k_iovec sio = { (uint64_t)(uintptr_t)tag, 1 };
    EXPECT_EQ(usock_send_msg_ex(um, 0, &sio, 1, 1, &g_m, 1, 0, 0, 1), 1);
    EXPECT_EQ(file_close(cur, mfd), 0); /* sender closes before receiver reads */
    char rb = 0;
    struct k_iovec rio = { (uint64_t)(uintptr_t)&rb, 1 };
    int got = 0, trunc = 0, nfds = 0, ctrunc = 0, has_c = 0;
    int rfd[2] = {-1, -1};
    EXPECT_EQ(usock_recv_msg_ex(um, 1, &rio, 1, 1, &got, &trunc, rfd, 2, &nfds,
                                0, &has_c, &ctrunc, 1, 0, 0), 1);
    EXPECT_EQ(nfds, 1);
    ASSERT(rfd[0] >= 0);
    EXPECT_EQ(file_seek(cur, rfd[0], 0, 0, 0), 0);
    char mbuf[5] = {0};
    EXPECT_EQ(file_read(cur, rfd[0], mbuf, 4, 0), 4);
    EXPECT_EQ(mbuf[0], 'M');
    EXPECT_EQ(mbuf[3], '!');
    EXPECT_EQ(file_close(cur, rfd[0]), 0);
    usock_close(um, 0);
    usock_close(um, 1);
    EXPECT_EQ(pg->num_open_fds, base_fds);
  }

  named_env_leave(&e);
}

static void test_unix_path_attrs_run_tmpfs_and_msg_trunc(void) {
  uart_puts("  Running test_unix_path_attrs_run_tmpfs_and_msg_trunc...\n");
  tests_run++;

  struct named_env e;
  named_env_enter(&e);
  struct process *cur = e.cur;

  /* 1. Non-tmpfs bound AF_UNIX pathname socket: stat S_IFSOCK, chmod/chown via
   *    vfs_setattr_path, unlink clears bind so immediate re-bind succeeds. */
  const char *epath = "/ut_ext_usock.sock";
  struct usock *u1 = usock_alloc_single(K_UNIX_STREAM);
  ASSERT(u1 != 0);
  struct usock_name nm;
  nm.len = 0;
  for (int i = 0; epath[i]; i++) nm.bytes[nm.len++] = (uint8_t)epath[i];
  EXPECT_EQ(usock_bind(u1, 0, &nm), 0);
  usock_set_path_mode(u1, 0755);

  struct k_stat ks;
  int err = 0;
  EXPECT_EQ(file_stat_path(cur, epath, &ks, &err), 0);
  EXPECT_EQ((int)(ks.st_mode & K_S_IFMT), (int)K_S_IFSOCK);
  EXPECT_EQ((int)(ks.st_mode & 07777u), 0755);

  struct vfs_setattr sa;
  sa.valid = VFS_SA_MODE;
  sa.mode = 0777u;
  EXPECT_EQ(vfs_setattr_path(epath, 1, &sa), 0);
  EXPECT_EQ(file_stat_path(cur, epath, &ks, &err), 0);
  EXPECT_EQ((int)(ks.st_mode & 07777u), 0777);

  /* Unlinking unbinds u1 so u2 can re-bind the same path while u1 stays open. */
  EXPECT_EQ(vfs_unlink(epath), 0);
  EXPECT_EQ(file_stat_path(cur, epath, &ks, &err), -1);
  struct usock *u2 = usock_alloc_single(K_UNIX_STREAM);
  ASSERT(u2 != 0);
  EXPECT_EQ(usock_bind(u2, 0, &nm), 0);
  EXPECT_EQ(vfs_unlink(epath), 0);
  usock_close(u1, 0);
  usock_close(u2, 0);

  /* 2. /run tmpfs is shared between Linux-ABI and native processes (XSESSION). */
  uint32_t saved_abi = cur->abi_flags;
  cur->abi_flags |= PROC_FLAG_LINUX_ABI;
  EXPECT_EQ(vfs_mkdir("/run/ut_dbus"), 0);
  int fd = file_open(cur, "/run/ut_dbus/env", 0100 | 2 | 01000 /* O_CREAT|O_RDWR|O_TRUNC */);
  ASSERT(fd >= 0);
  EXPECT_EQ(file_write(cur, fd, "OK=1\n", 5, 0), 5);
  EXPECT_EQ(file_close(cur, fd), 0);
  /* Native process (abi_flags == 0) must see the exact same /run file! */
  cur->abi_flags = 0;
  EXPECT_EQ(file_stat_path(cur, "/run/ut_dbus/env", &ks, &err), 0);
  EXPECT_EQ((int)ks.st_size, 5);
  EXPECT_EQ(vfs_unlink("/run/ut_dbus/env"), 0);
  EXPECT_EQ(vfs_rmdir("/run/ut_dbus"), 0);
  cur->abi_flags = saved_abi;

  /* 3. MSG_PEEK | MSG_TRUNC on SOCK_DGRAM with bufcap=0 returns full length
   *    without consuming the message. */
  struct usock *ud = usock_alloc_pair(K_UNIX_DGRAM);
  ASSERT(ud != 0);
  const char *msg = "hello-trunc";
  struct k_iovec sio = {(uint64_t)(uintptr_t)msg, 11};
  EXPECT_EQ(usock_send_msg_ex(ud, 0, &sio, 1, 11, 0, 0, 0, 0, 1), 11);
  int got = 0, trunc = 0, nfds = 0, ctrunc = 0, has_c = 0;
  struct k_iovec zero_io = {0, 0};
  EXPECT_EQ(usock_recv_msg_ex(ud, 1, &zero_io, 1, 0, &got, &trunc, 0, 0, &nfds,
                              0, &has_c, &ctrunc, 1, 0, 3 /* PEEK|TRUNC */),
            11);
  EXPECT_EQ(got, 0);
  EXPECT_EQ(trunc, 1);
  char buf[16] = {0};
  struct k_iovec rio = {(uint64_t)(uintptr_t)buf, sizeof buf};
  EXPECT_EQ(usock_recv_msg_ex(ud, 1, &rio, 1, (int)sizeof buf, &got, &trunc,
                              0, 0, &nfds, 0, &has_c, &ctrunc, 1, 0, 0),
            11);
  EXPECT_EQ(trunc, 0);
  EXPECT_EQ(buf[0], 'h');
  EXPECT_EQ(buf[10], 'c');
  usock_close(ud, 0);
  usock_close(ud, 1);

  named_env_leave(&e);
}

static void test_unix_keyed_poll_and_probe_ex(void) {
  uart_puts("  Running test_unix_keyed_poll_and_probe_ex...\n");
  tests_run++;
  extern int file_poll_keybit(struct process *p, int fd);
  extern int file_fd_notifies(struct process *p, int fd);

  struct named_env e;
  named_env_enter(&e);
  struct process *cur = e.cur;

  int sv[2] = {-1, -1};
  EXPECT_EQ(file_socketpair(cur, K_AF_UNIX, K_SOCK_STREAM, 0, sv), 0);
  int kb0 = file_poll_keybit(cur, sv[0]);
  int kb1 = file_poll_keybit(cur, sv[1]);
  /* Both ends share the same keyed bloom bit (< 63), NOT keyless 64. */
  ASSERT(kb0 >= 0 && kb0 < 63);
  EXPECT_EQ(kb0, kb1);
  EXPECT_EQ(file_fd_notifies(cur, sv[0]), 1);

  int end0 = -1;
  struct usock *u = file_test_unix_get(cur, sv[0], &end0);
  ASSERT(u != 0);

  /* Send bumps poll_seq; non-full recv must NOT spuriously bump poll_seq. */
  uint64_t seq0 = poll_seq_snapshot();
  EXPECT_EQ(file_write(cur, sv[0], "abcd", 4, 0), 4);
  uint64_t seq1 = poll_seq_snapshot();
  ASSERT(seq1 > seq0);

  int r = 0, w = 0, err = 0, hup = 0, rdhup = 0;
  usock_probe_ex(u, 1 - end0, &r, &w, &err, &hup, &rdhup);
  EXPECT_EQ(r, 1);
  EXPECT_EQ(w, 1);
  EXPECT_EQ(err, 0);
  EXPECT_EQ(hup, 0);
  EXPECT_EQ(rdhup, 0);

  char buf[8] = {0};
  EXPECT_EQ(file_read(cur, sv[1], buf, 4, 0), 4);
  uint64_t seq2 = poll_seq_snapshot();
  EXPECT_EQ(seq2, seq1);

  /* SHUT_WR notifies pollers and reports rdhup=1 under single usock_probe_ex. */
  EXPECT_EQ(usock_shutdown(u, end0, 1 /* SHUT_WR */), 0);
  ASSERT(poll_seq_snapshot() > seq2);
  usock_probe_ex(u, 1 - end0, &r, &w, &err, &hup, &rdhup);
  EXPECT_EQ(r, 1);
  EXPECT_EQ(rdhup, 1);
  EXPECT_EQ(hup, 0);

  EXPECT_EQ(file_close(cur, sv[0]), 0);
  EXPECT_EQ(file_close(cur, sv[1]), 0);
  named_env_leave(&e);
}

void unix_test_suite(void) {
  uart_puts("unix_test_suite:\n");
  test_unix_pair_alloc_close();
  test_unix_stream_basic();
  test_unix_stream_eof_epipe();
  test_unix_msg_framing();
  test_unix_park_marks();
  test_ipc_poll_map_table();
  test_ipc_cmsg_codec();
  test_file_poll_engine();
  test_unix_fd_message_machine();
  test_fd_cloexec_flags();
  test_unix_named_roundtrip();
  test_unix_named_errors();
  test_unix_named_backlog_park();
  test_unix_named_many_clients();
  test_unix_c2_peercred_scm_creds_peek();
  test_unix_path_attrs_run_tmpfs_and_msg_trunc();
  test_unix_keyed_poll_and_probe_ex();
}

#endif // KERNEL_MODE_UNIT_TEST
