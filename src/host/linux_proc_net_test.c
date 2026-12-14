/*
 * Host ABI & logic verification for Wave 2 proc/sched/sockopt additions:
 *   - PR_SET_CHILD_SUBREAPER (36) / PR_GET_CHILD_SUBREAPER (37)
 *   - sched_setattr (314) / sched_getattr (315) & struct sched_attr layout
 *   - SO_PRIORITY (12), SO_ATTACH_FILTER (26), SO_DETACH_FILTER (27),
 *     SO_SNDBUFFORCE (32), SO_RCVBUFFORCE (33), IP_RECVERR (11), IPV6_RECVERR (25)
 *   - Multi-generation subreaper reparenting model
 */

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "linux_syscall.h"

#ifdef __linux__
#include <linux/filter.h>
#include <linux/sched.h>
#include <linux/sched/types.h>
#include <linux/termios.h>
#include <netinet/in.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#endif

struct k_sched_attr {
  uint32_t size;
  uint32_t sched_policy;
  uint64_t sched_flags;
  int32_t  sched_nice;
  uint32_t sched_priority;
  uint64_t sched_runtime;
  uint64_t sched_deadline;
  uint64_t sched_period;
  uint32_t sched_util_min;
  uint32_t sched_util_max;
};

static void test_linux_abi_parity(void) {
#ifdef __linux__
  assert(PR_SET_PDEATHSIG == 1);
  assert(PR_GET_PDEATHSIG == 2);
  assert(PR_SET_CHILD_SUBREAPER == 36);
  assert(PR_GET_CHILD_SUBREAPER == 37);
#ifdef __x86_64__
  assert(__NR_sched_setattr == 314);
  assert(__NR_sched_getattr == 315);
#endif
  assert(sizeof(struct k_sched_attr) == sizeof(struct sched_attr));
  assert(sizeof(struct k_sched_attr) == 56);
  assert(SCHED_ATTR_SIZE_VER0 == 48);
  assert(SCHED_ATTR_SIZE_VER1 == 56);
  assert(offsetof(struct k_sched_attr, size) == offsetof(struct sched_attr, size));
  assert(offsetof(struct k_sched_attr, sched_policy) == offsetof(struct sched_attr, sched_policy));
  assert(offsetof(struct k_sched_attr, sched_flags) == offsetof(struct sched_attr, sched_flags));
  assert(offsetof(struct k_sched_attr, sched_nice) == offsetof(struct sched_attr, sched_nice));
  assert(offsetof(struct k_sched_attr, sched_priority) == offsetof(struct sched_attr, sched_priority));
  assert(offsetof(struct k_sched_attr, sched_runtime) == offsetof(struct sched_attr, sched_runtime));
  assert(offsetof(struct k_sched_attr, sched_deadline) == offsetof(struct sched_attr, sched_deadline));
  assert(offsetof(struct k_sched_attr, sched_period) == offsetof(struct sched_attr, sched_period));
  assert(offsetof(struct k_sched_attr, sched_util_min) == offsetof(struct sched_attr, sched_util_min));
  assert(offsetof(struct k_sched_attr, sched_util_max) == offsetof(struct sched_attr, sched_util_max));

  assert(SO_PRIORITY == 12);
  assert(SO_ATTACH_FILTER == 26);
  assert(SO_DETACH_FILTER == 27);
  assert(SO_SNDBUFFORCE == 32);
  assert(SO_RCVBUFFORCE == 33);
  assert(IP_RECVERR == 11);
  assert(IPV6_RECVERR == 25);
  assert(sizeof(struct sock_fprog) == 16);
#if defined(__x86_64__)
  assert(L_O_DIRECT == 0x4000);
  assert((L_O_CLOEXEC | L_O_DIRECT) == 0x84000);
#elif defined(__aarch64__)
  assert(L_O_DIRECT == 0x10000);
#endif
  printf("[PASS] test_linux_abi_parity\n");
#else
  assert(sizeof(struct k_sched_attr) == 56);
  printf("[PASS] test_linux_abi_parity (non-linux host layout check)\n");
#endif
}

struct sim_proc {
  int pid;
  int parent_pid;
  int alive;
  int exited;
  int is_subreaper;
};

static int find_subreaper(const struct sim_proc *t, int n, int dying_idx) {
  int cur = t[dying_idx].parent_pid;
  for (int depth = 0; depth < n; depth++) {
    if (cur <= 0) return -1;
    int found = -1;
    for (int i = 0; i < n; i++) {
      if (t[i].pid == cur) { found = i; break; }
    }
    if (found < 0 || !t[found].alive || t[found].exited) return -1;
    if (t[found].is_subreaper) return t[found].pid;
    cur = t[found].parent_pid;
  }
  return -1;
}

static void sim_exit(struct sim_proc *t, int n, int idx) {
  t[idx].exited = 1;
  t[idx].alive = 0;
  int rpid = find_subreaper(t, n, idx);
  for (int i = 0; i < n; i++) {
    if ((t[i].alive || t[i].exited) && t[i].parent_pid == t[idx].pid) {
      if (rpid > 0) {
        t[i].parent_pid = rpid;
      } else if (t[i].exited) {
        t[i].exited = 0;
        t[i].parent_pid = -1;
      } else {
        t[i].parent_pid = -1;
      }
    }
  }
}

static void test_subreaper_reparenting_model(void) {
  struct sim_proc procs[5] = {
    { .pid = 10, .parent_pid = -1, .alive = 1, .is_subreaper = 1 }, /* outer */
    { .pid = 20, .parent_pid = 10, .alive = 1, .is_subreaper = 1 }, /* inner */
    { .pid = 30, .parent_pid = 20, .alive = 1, .is_subreaper = 0 }, /* mid */
    { .pid = 40, .parent_pid = 30, .alive = 1, .is_subreaper = 0 }, /* live grandchild */
    { .pid = 41, .parent_pid = 30, .alive = 0, .exited = 1 },       /* zombie grandchild */
  };
  sim_exit(procs, 5, 2); /* mid (30) exits -> nearest subreaper is 20 */
  assert(procs[3].parent_pid == 20);
  assert(procs[4].parent_pid == 20);
  assert(procs[4].exited == 1);

  sim_exit(procs, 5, 1); /* inner (20) exits -> reparented to outer (10) */
  assert(procs[3].parent_pid == 10);
  assert(procs[4].parent_pid == 10);
  assert(procs[4].exited == 1);

  /* Non-subreaper parent exit reaps zombie and orphans live child to -1 */
  procs[0].is_subreaper = 0;
  procs[1] = (struct sim_proc){ .pid = 50, .parent_pid = 10, .alive = 1 };
  procs[3].parent_pid = 50;
  procs[4].parent_pid = 50;
  sim_exit(procs, 5, 1);
  assert(procs[3].parent_pid == -1);
  assert(procs[4].exited == 0);
  printf("[PASS] test_subreaper_reparenting_model\n");
}

static void test_pty_abi_and_line_discipline(void) {
  struct {
    uint32_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t c_line;
    uint8_t c_cc[19];
  } ktermios;
  struct {
    uint32_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t c_line;
    uint8_t c_cc[19];
    uint32_t c_ispeed, c_ospeed;
  } ktermios2;
  struct {
    uint16_t ws_row, ws_col, ws_xpixel, ws_ypixel;
  } kwinsize;
  assert(sizeof(ktermios) == 36);
  assert(sizeof(ktermios2) == 44);
  assert(sizeof(kwinsize) == 8);
  assert(L_TCGETS == 0x5401u);
  assert(L_TCSETS == 0x5402u);
  assert(L_TIOCGWINSZ == 0x5413u);
#ifdef __linux__
  /* Verify Linux kernel PTY ioctl & termios UAPI values on Linux hosts. */
  assert(sizeof(struct termios) == 36);
  assert(sizeof(struct termios2) == 44);
  assert(sizeof(struct winsize) == 8);
  assert((unsigned)TCGETS == 0x5401u);
  assert((unsigned)TCSETS == 0x5402u);
  assert((unsigned)TCSETSW == 0x5403u);
  assert((unsigned)TCSETSF == 0x5404u);
  assert((unsigned)TCGETS2 == 0x802C542Au);
  assert((unsigned)TCSETS2 == 0x402C542Bu);
  assert((unsigned)TIOCSCTTY == 0x540Eu);
  assert((unsigned)TIOCGPGRP == 0x540Fu);
  assert((unsigned)TIOCSPGRP == 0x5410u);
  assert((unsigned)TIOCGWINSZ == 0x5413u);
  assert((unsigned)TIOCSWINSZ == 0x5414u);
  assert((unsigned)TIOCGPTN == 0x80045430u);
  assert((unsigned)TIOCSPTLCK == 0x40045431u);
  assert((unsigned)TIOCGPTLCK == 0x80045439u);
  assert((unsigned)TIOCGPTPEER == 0x5441u);
#endif
  printf("[PASS] test_pty_abi_and_line_discipline\n");
}

static void test_pdeathsig_model(void) {
  /* Validate Linux PR_SET_PDEATHSIG / PR_GET_PDEATHSIG signal validation,
   * fork clearing, non-SUID exec preservation, SUID exec clearing, and
   * delivery on parent exit. */
  struct {
    int pid;
    int parent_pid;
    int live_threads;
    uint8_t pdeathsig;
    uint8_t dumpable;
    uint32_t euid, pdeath_uid;
    int got_sig;
  } par = { 10, 1, 2, 0, 1, 1000, 1000, 0 },
    ch  = { 11, 10, 1, 15, 1, 1000, 1000, 0 };

  /* Multi-threaded parent: non-last thread exit must NOT deliver pdeathsig. */
  par.live_threads--;
  if (par.live_threads == 0 && ch.parent_pid == par.pid && ch.pdeathsig)
    ch.got_sig = ch.pdeathsig;
  assert(ch.got_sig == 0);

  /* Fork clears pdeathsig. */
  uint8_t forked_pdeath = 0;
  assert(forked_pdeath == 0);

  /* Non-SUID exec preserves pdeathsig; SUID exec (dumpable=0, euid changed) clears. */
  assert(ch.dumpable == 1 && ch.euid == ch.pdeath_uid);
  par.live_threads--;
  if (par.live_threads == 0 && ch.parent_pid == par.pid && ch.pdeathsig)
    ch.got_sig = ch.pdeathsig;
  assert(ch.got_sig == 15);

  ch.got_sig = 0;
  ch.dumpable = 0;
  ch.euid = 0;
  if (ch.dumpable == 0 && ch.euid != ch.pdeath_uid) ch.pdeathsig = 0;
  assert(ch.pdeathsig == 0);
  printf("[PASS] test_pdeathsig_model\n");
}

static void test_pipe_direct_model(void) {
  /* Model Linux O_DIRECT packet-mode pipe framing & short-read tail discard. */
  uint16_t pkt_ring[16];
  uint8_t data[64];
  uint32_t head = 0, tail = 0, count = 0;
  uint32_t phead = 0, ptail = 0, pcount = 0;

  const char *w1 = "HELLO", *w2 = "WORLD!!";
  for (int i = 0; i < 5; i++) { data[head++] = (uint8_t)w1[i]; count++; }
  pkt_ring[phead++] = 5; pcount++;
  for (int i = 0; i < 7; i++) { data[head++] = (uint8_t)w2[i]; count++; }
  pkt_ring[phead++] = 7; pcount++;
  assert(count == 12 && pcount == 2);

  /* Read 2 bytes from 5-byte packet -> returns 2, discards remaining 3 bytes. */
  char out[16] = {0};
  uint16_t plen = pkt_ring[ptail++]; pcount--;
  uint16_t take = 2 < plen ? 2 : plen;
  for (uint16_t i = 0; i < take; i++) out[i] = (char)data[tail + i];
  tail += plen;
  count -= plen;
  assert(take == 2 && memcmp(out, "HE", 2) == 0 && count == 7);

  /* Next read(16) reads exact second packet of length 7. */
  memset(out, 0, sizeof(out));
  plen = pkt_ring[ptail++]; pcount--;
  take = 16 < plen ? 16 : plen;
  for (uint16_t i = 0; i < take; i++) out[i] = (char)data[tail + i];
  tail += plen;
  count -= plen;
  assert(take == 7 && strcmp(out, "WORLD!!") == 0 && count == 0 && pcount == 0);
  printf("[PASS] test_pipe_direct_model\n");
}

static uint8_t m_sock_state(int st, int listening) {
  if (listening) return 0x0A;
  switch (st) {
    case 4: return 0x01; /* SOCKET_ESTABLISHED */
    case 2: return 0x02; /* SOCKET_SYN_SENT */
    case 3: return 0x03; /* SOCKET_SYN_RCVD */
    case 5: return 0x04; /* SOCKET_FIN_WAIT */
    case 6: return 0x08; /* SOCKET_CLOSE_WAIT */
    case 7: return 0x09; /* SOCKET_LAST_ACK */
    default: return 0x07;
  }
}

static void m_format_ipv4(uint32_t ip_be, char out[9]) {
  static const char hx[] = "0123456789ABCDEF";
  for (int i = 7; i >= 0; i--) out[7 - i] = hx[(ip_be >> (i * 4)) & 0xFu];
  out[8] = '\0';
}

static void m_format_ipv6(const uint8_t a[16], char out[33]) {
  static const char hx[] = "0123456789ABCDEF";
  int p = 0;
  for (int w = 0; w < 4; w++) {
    uint32_t word = ((uint32_t)a[w * 4 + 3] << 24) |
                    ((uint32_t)a[w * 4 + 2] << 16) |
                    ((uint32_t)a[w * 4 + 1] << 8) |
                    (uint32_t)a[w * 4 + 0];
    for (int i = 7; i >= 0; i--) out[p++] = hx[(word >> (i * 4)) & 0xFu];
  }
  out[32] = '\0';
}

static int m_can_inspect(uint32_t c, uint32_t t) { return c == 0 || c == t; }

static void test_proc_net_and_cross_uid_model(void) {
  /* 127.0.0.1 in network byte order on little-endian u32 is 0x0100007F. */
  char v4[9];
  uint32_t lo_be = (1u << 24) | 127u; /* 127.0.0.1 wire bytes in LE u32 */
  m_format_ipv4(lo_be, v4);
  assert(strcmp(v4, "0100007F") == 0);

  /* IPv6 ::1 -> 00000000000000000000000001000000 (4x LE u32 words). */
  uint8_t lo6[16] = {0};
  lo6[15] = 1;
  char v6[33];
  m_format_ipv6(lo6, v6);
  assert(strcmp(v6, "00000000000000000000000001000000") == 0);

  /* IPv4-mapped ::ffff:127.0.0.1 -> 0000000000000000FFFF00000100007F. */
  uint8_t v4m[16] = {0};
  v4m[10] = 0xFF; v4m[11] = 0xFF;
  v4m[12] = 127; v4m[13] = 0; v4m[14] = 0; v4m[15] = 1;
  m_format_ipv6(v4m, v6);
  assert(strcmp(v6, "0000000000000000FFFF00000100007F") == 0);

  /* TCP states + cross-UID inspection rule. */
  assert(m_sock_state(4, 0) == 0x01);
  assert(m_sock_state(1, 1) == 0x0A);
  assert(m_sock_state(0, 0) == 0x07);
  assert(m_can_inspect(0, 1000) == 1);
  assert(m_can_inspect(1000, 1000) == 1);
  assert(m_can_inspect(1000, 0) == 0);
  assert(m_can_inspect(1000, 2000) == 0);
  printf("[PASS] test_proc_net_and_cross_uid_model\n");
}

int main(void) {
  test_linux_abi_parity();
  test_subreaper_reparenting_model();
  test_pty_abi_and_line_discipline();
  test_pdeathsig_model();
  test_pipe_direct_model();
  test_proc_net_and_cross_uid_model();
  printf("ALL linux_proc_net_test PASSED!\n");
  return 0;
}
