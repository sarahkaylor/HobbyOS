#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"
#include "net.h"
#include "dhcp.h"
#include "virtio_net.h"
#include "frame.h"
#include "fs.h"
#include "process.h"
#include "timer.h"
#include "errno.h"
#include <stdint.h>

extern void uart_puts(const char *s);
extern int process_kill(int pid);

/* Bring up a mock current process, exactly like fs_test.c does: file_* and
 * the F1 socket helpers take a `struct process *` and the trap layer would
 * hand them current_process(). */
static struct process *net_test_begin(int *pid_out) {
  int pid = process_create();
  if (pid < 0) return 0;
  process_get_pcb(pid)->is_kernel_process = 1;
  set_current_process_pid(0, pid);
  *pid_out = pid;
  return current_process();
}

static void net_test_end(int pid) {
  set_current_process_pid(0, -1);
  process_kill(pid);
}

void net_test(void) {
  // Test ntohl / htonl
  ASSERT(ntohl(0x12345678) == 0x78563412);
  ASSERT(htonl(0x12345678) == 0x78563412);
  ASSERT(ntohs(0x1234) == 0x3412);

  // Test checksum (simple IP header example)
  uint8_t ip_header[] = {
    0x45, 0x00, 0x00, 0x73,
    0x00, 0x00, 0x40, 0x00,
    0x40, 0x11, 0x00, 0x00,
    0xc0, 0xa8, 0x00, 0x01,
    0xc0, 0xa8, 0x00, 0xc7
  };

  uint16_t sum = net_checksum(ip_header, sizeof(ip_header));
  EXPECT_EQ(sum, 0x61b8);
}

/* F1.1: SYS_SOCKET's kernel side -- create a socket into the fd table and
 * check the fd behaves as a socket (SO_TYPE, fcntl flags, error paths). */
static void test_net_socket_fd_table(void) {
  uart_puts("  Running test_net_socket_fd_table...\n");
  tests_run++;

  int pid = -1;
  struct process *cur = net_test_begin(&pid);
  ASSERT(cur != 0);

  int fd = file_socket(cur, K_AF_INET, K_SOCK_STREAM, 0);
  EXPECT_EQ((fd >= 0), 1);
  EXPECT_EQ(cur->open_fds[fd] >= 0, 1);

  int type = 0;
  int len = (int)sizeof(type);
  EXPECT_EQ(file_socket_getopt(cur, fd, K_SOL_SOCKET, K_SO_TYPE, &type, &len), 0);
  EXPECT_EQ(type, K_SOCK_STREAM);
  EXPECT_EQ(len, (int)sizeof(int));

  int err = -1;
  len = (int)sizeof(err);
  EXPECT_EQ(file_socket_getopt(cur, fd, K_SOL_SOCKET, K_SO_ERROR, &err, &len), 0);
  EXPECT_EQ(err, 0);

  /* fcntl round-trip on the O_NONBLOCK flag (F1.1/F1.3). */
  EXPECT_EQ(file_fcntl(cur, fd, K_F_GETFL, 0), 0);
  EXPECT_EQ(file_fcntl(cur, fd, K_F_SETFL, K_O_NONBLOCK), 0);
  EXPECT_EQ(file_fcntl(cur, fd, K_F_GETFL, 0), K_O_NONBLOCK);
  EXPECT_EQ(file_fcntl(cur, fd, K_F_SETFL, 0), 0);
  EXPECT_EQ(file_fcntl(cur, fd, K_F_GETFL, 0), 0);
  EXPECT_EQ(file_fcntl(cur, fd, 9 /* unknown cmd */, 0), -EINVAL);

  /* A datagram socket reports SOCK_DGRAM; duplicate create also works. */
  int fd2 = file_socket(cur, K_AF_INET, K_SOCK_DGRAM, K_IPPROTO_UDP);
  EXPECT_EQ((fd2 >= 0), 1);
  EXPECT_EQ((fd2 != fd), 1);
  len = (int)sizeof(type);
  EXPECT_EQ(file_socket_getopt(cur, fd2, K_SOL_SOCKET, K_SO_TYPE, &type, &len), 0);
  EXPECT_EQ(type, K_SOCK_DGRAM);

  /* Error paths: bad domain, mismatched protocol/type, unknown option. */
  /* P4 §6.6 (consented 2026-09-30): AF_UNIX is real now — the old "AF_UNIX
   * unsupported in v1 -> EAFNOSUPPORT" expectation flips to success; an
   * unsupported type (SOCK_RAW) is the remaining rejection. */
  int afu = file_socket(cur, K_AF_UNIX, K_SOCK_STREAM, 0);
  EXPECT_EQ((afu >= 0), 1);
  if (afu >= 0) EXPECT_EQ(file_close(cur, afu), 0);
  EXPECT_EQ(file_socket(cur, K_AF_UNIX, K_SOCK_RAW, 0), -EPROTONOSUPPORT);
  EXPECT_EQ(file_socket(cur, K_AF_INET, K_SOCK_STREAM, K_IPPROTO_UDP),
            -EPROTONOSUPPORT);
  len = (int)sizeof(type);
  EXPECT_EQ(file_socket_getopt(cur, fd, K_SOL_SOCKET, 1234, &type, &len),
            -ENOPROTOOPT);
  EXPECT_EQ(file_socket_getopt(cur, fd, 7 /* bad level */, K_SO_TYPE, &type, &len),
            -ENOPROTOOPT);
  EXPECT_EQ(file_socket_connect(cur, 99, 0x01010101, 0x5000), -EBADF);

  /* connect_fd on a non-socket fd: ENOTSOCK. */
  int ffd = file_open(cur, "TEST.TXT", 0);
  if (ffd >= 0) {
    EXPECT_EQ(file_socket_connect(cur, ffd, 0x01010101, 0x5000), -ENOTSOCK);
    /* GB-019 (merged 06a33970) changed a non-socket F_GETFL to return the
     * stored O_* flags (Linux semantics) instead of -ENOTSOCK.  This file was
     * opened with flags=0, so the answer is 0; the old -ENOTSOCK expectation
     * was stale and made the unit suite red on main. */
    EXPECT_EQ(file_fcntl(cur, ffd, K_F_GETFL, 0), 0);
    file_close(cur, ffd);
  }

  /* SO_REUSEADDR is an accepted no-op, in both directions. */
  int one = 1;
  EXPECT_EQ(file_socket_setopt(cur, fd, K_SOL_SOCKET, K_SO_REUSEADDR, &one, 4), 0);
  EXPECT_EQ(file_socket_getopt(cur, fd, K_SOL_SOCKET, K_SO_REUSEADDR, &one, &len), 0);
  EXPECT_EQ(one, 0);

  EXPECT_EQ(file_close(cur, fd), 0);
  EXPECT_EQ(file_close(cur, fd2), 0);
  net_test_end(pid);
}

/* F1.1/F1.3: the PCB-level handshake state machine -- a due SYN is
 * retransmitted, an exhausted budget fails with ETIMEDOUT, and a UDP
 * "connect" completes at once. */
static void test_net_connect_state(void) {
  uart_puts("  Running test_net_connect_state...\n");
  tests_run++;

  int pid = -1;
  struct process *cur = net_test_begin(&pid);
  ASSERT(cur != 0);

  int fd = file_socket(cur, K_AF_INET, K_SOCK_STREAM, 0);
  ASSERT(fd >= 0);
  struct socket_pcb *pcb = file_socket_pcb(cur, fd);
  ASSERT(pcb != 0);

  /* A fresh, never-connected TCP socket must not claim readiness: nothing
   * queued, no error, and no EOF lie (F1 readiness semantics). */
  int fresh = file_socket(cur, K_AF_INET, K_SOCK_STREAM, 0);
  ASSERT(fresh >= 0);
  struct socket_pcb *fpcb = file_socket_pcb(cur, fresh);
  ASSERT(fpcb != 0);
  EXPECT_EQ(net_socket_ready(fpcb, 0), 0);
  EXPECT_EQ(net_socket_ready(fpcb, 1), 0);
  EXPECT_EQ(net_socket_error(fpcb), 0);
  file_close(cur, fresh);

  /* Non-blocking TCP connect to TEST-NET-1 (192.0.2.1, never routed):
   * the handshake must start and stay pending, not fail. */
  net_socket_set_nonblock(pcb, 1);
  EXPECT_EQ(file_socket_connect(cur, fd, 0x010200C0u /* 192.0.2.1 net order */,
                                0x5000 /* port 80 in net order */),
            -EINPROGRESS);
  EXPECT_EQ(pcb->state, SOCKET_SYN_SENT);
  EXPECT_EQ(pcb->syn_retries, 1);
  EXPECT_EQ(net_socket_error(pcb), 0);
  /* Not writable yet (handshake pending), and not readable. */
  EXPECT_EQ(net_socket_ready(pcb, 1), 0);
  EXPECT_EQ(net_socket_ready(pcb, 0), 0);

  /* A due retransmit: back off 600ms with one SYN sent -> the tick sends
   * the second SYN and the counter advances (the "lost SYN" survives). */
  pcb->syn_last_ms = timer_get_ms() - 600;
  net_socket_tick(pcb);
  EXPECT_EQ(pcb->syn_retries, 2);
  EXPECT_EQ(pcb->state, SOCKET_SYN_SENT);

  /* Budget exhausted: after the final backoff the handshake fails
   * ETIMEDOUT instead of hanging forever. */
  pcb->syn_retries = 4;
  pcb->syn_last_ms = timer_get_ms() - 10000;
  net_socket_tick(pcb);
  EXPECT_EQ(pcb->state, SOCKET_CLOSED);
  EXPECT_EQ(pcb->connect_err, ETIMEDOUT);
  EXPECT_EQ(pcb->connect_started, 0);
  /* SO_ERROR reports it, writability becomes true so select() waiters wake
   * (that is how a failed non-blocking connect is observed). */
  EXPECT_EQ(net_socket_error(pcb), ETIMEDOUT);
  EXPECT_EQ(net_socket_ready(pcb, 1), 1);
  file_close(cur, fd);

  /* UDP connect completes immediately, with or without O_NONBLOCK. */
  int ufd = file_socket(cur, K_AF_INET, K_SOCK_DGRAM, 0);
  ASSERT(ufd >= 0);
  EXPECT_EQ(file_socket_connect(cur, ufd, 0x08080808u, 0x3500 /* port 53 */), 0);
  struct socket_pcb *upcb = file_socket_pcb(cur, ufd);
  ASSERT(upcb != 0);
  EXPECT_EQ(upcb->state, SOCKET_ESTABLISHED);
  EXPECT_EQ(net_socket_ready(upcb, 1), 1); /* a UDP peer is always writable */
  EXPECT_EQ(net_socket_ready(upcb, 0), 0); /* nothing queued */
  file_close(cur, ufd);

  net_test_end(pid);
}

/* F1.2: the select() engine -- pipe readiness, ready counts, timeout
 * booking, the -2 park request, and error paths. */
static void test_net_select_engine(void) {
  uart_puts("  Running test_net_select_engine...\n");
  tests_run++;

  int pid = -1;
  struct process *cur = net_test_begin(&pid);
  ASSERT(cur != 0);

  struct fd_set_k rd, wr;
  for (int i = 0; i < K_FD_SET_WORDS; i++) {
    rd.bits[i] = 0;
    wr.bits[i] = 0;
  }

  /* nfds out of range is EINVAL (frozen FD_SETSIZE 256). */
  EXPECT_EQ(file_select(cur, K_FD_SETSIZE + 1, &rd, 0, 0, 0), -EINVAL);
  EXPECT_EQ(file_select(cur, -1, &rd, 0, 0, 0), -EINVAL);

  /* An fd that is not open in the mask is EBADF. */
  rd.bits[0] = 1u << 7;
  EXPECT_EQ(file_select(cur, 8, &rd, 0, 0, 0), -EBADF);
  rd.bits[0] = 0;

  int pfd[2];
  EXPECT_EQ(file_pipe(cur, pfd), 0);
  int rfd = pfd[0], wfd = pfd[1];

  /* Empty pipe + 0 timeout: not ready, masks cleared, count 0. */
  rd.bits[rfd / 32] = 1u << (rfd % 32);
  EXPECT_EQ(file_select(cur, rfd + 1, &rd, 0, 0, 0), 0);
  EXPECT_EQ(rd.bits[rfd / 32], 0u);

  /* Write one byte: the read end becomes ready and the mask survives. */
  uint8_t byte = 0x5A;
  EXPECT_EQ(file_write(cur, wfd, &byte, 1, 0), 1);
  rd.bits[rfd / 32] = 1u << (rfd % 32);
  EXPECT_EQ(file_select(cur, rfd + 1, &rd, 0, 0, 0), 1);
  EXPECT_EQ((rd.bits[rfd / 32] & (1u << (rfd % 32))) != 0, 1);
  uint8_t got = 0;
  EXPECT_EQ(file_read(cur, rfd, &got, 1, 0), 1);
  EXPECT_EQ(got, 0x5A);

  /* Write mask on a pipe with space is ready; two pipes ready count 2. */
  int pfd2[2];
  EXPECT_EQ(file_pipe(cur, pfd2), 0);
  EXPECT_EQ(file_write(cur, wfd, &byte, 1, 0), 1);
  EXPECT_EQ(file_write(cur, pfd2[1], &byte, 1, 0), 1);
  for (int i = 0; i < K_FD_SET_WORDS; i++) rd.bits[i] = 0;
  rd.bits[rfd / 32] |= 1u << (rfd % 32);
  rd.bits[pfd2[0] / 32] |= 1u << (pfd2[0] % 32);
  int nfds = (rfd > pfd2[0] ? rfd : pfd2[0]) + 1;
  EXPECT_EQ(file_select(cur, nfds, &rd, 0, 0, 0), 2);

  /* Drain both pipes again so the next check really has nothing ready. */
  uint8_t got2 = 0;
  EXPECT_EQ(file_read(cur, rfd, &got2, 1, 0), 1);
  EXPECT_EQ(file_read(cur, pfd2[0], &got2, 1, 0), 1);

  /* Nothing ready with a positive timeout asks for the syscall restart
   * (-2) after parking the process; the deadline is still pending. */
  for (int i = 0; i < K_FD_SET_WORDS; i++) rd.bits[i] = 0;
  rd.bits[rfd / 32] = 1u << (rfd % 32);
  int r = file_select(cur, rfd + 1, &rd, 0, 0, 100);
  EXPECT_EQ(r, -2);
  EXPECT_EQ(cur->state, PROC_STATE_BLOCKED);
  EXPECT_EQ((cur->wake_ms > 0), 1);
  cur->state = PROC_STATE_READY;
  cur->wake_ms = 0;

  file_close(cur, rfd);
  file_close(cur, wfd);
  file_close(cur, pfd2[0]);
  file_close(cur, pfd2[1]);
  net_test_end(pid);
}

/* F1.4: entropy sanity -- consecutive draws differ and a page is never all
 * zero. */
static void test_net_getrandom(void) {
  uart_puts("  Running test_net_getrandom...\n");
  tests_run++;

  uint64_t draws[16];
  static uint8_t page[4096];
  int all_zero = 1;
  int any_zero_run = 1;

  for (int i = 0; i < 16; i++) {
    EXPECT_EQ(net_get_random_bytes(&draws[i], sizeof(uint64_t)), 8);
    if (i > 0) {
      EXPECT_EQ((draws[i] != draws[i - 1]), 1);
    }
  }
  EXPECT_EQ(net_get_random_bytes(page, sizeof(page)), (int)sizeof(page));
  for (unsigned i = 0; i < sizeof(page); i++) {
    if (page[i] != 0) all_zero = 0;
  }
  EXPECT_EQ(all_zero, 0);
  /* A full zero 8-byte window has probability ~2^-64; catching it here
   * means the mixer collapsed. */
  for (unsigned i = 0; i + 8 <= sizeof(page); i++) {
    uint64_t w = 0;
    for (int b = 0; b < 8; b++) w |= (uint64_t)page[i + b] << (8 * b);
    if (w != 0) any_zero_run = 0;
  }
  EXPECT_EQ(any_zero_run, 0);
}

/* l8-netfix (WK-4): build an Ethernet+IPv4+TCP frame for the RX-layer
 * regression tests below.  `frame_len` is the FULL padded frame length the
 * driver hands net_rx_packet(); `datagram_len` is the IPv4 total-length
 * field as it appears on the wire (Ethernet minimum-frame padding must not
 * be counted as IP payload).  No checksums are validated by the L4
 * handlers, so none are filled in here. */
static void netfix_build_tcp_frame(uint8_t* f, uint32_t frame_len,
                                   uint32_t datagram_len, uint16_t src_port,
                                   uint16_t dst_port, uint32_t seq,
                                   uint32_t ack, const uint8_t* payload,
                                   uint32_t plen) {
  struct eth_hdr* eth = (struct eth_hdr*)f;
  struct ipv4_hdr* ip = (struct ipv4_hdr*)(f + sizeof(struct eth_hdr));
  struct tcp_hdr* tcp = (struct tcp_hdr*)(f + sizeof(struct eth_hdr) +
                                          sizeof(struct ipv4_hdr));
  uint8_t* p = f + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) +
               sizeof(struct tcp_hdr);
  int i;
  for (i = 0; i < 6; i++) eth->dst_mac[i] = 0x52;
  for (i = 0; i < 6; i++) eth->src_mac[i] = 0x53;
  eth->type = htons(ETH_TYPE_IPV4);

  ip->version = 4;
  ip->ihl = 5;
  ip->tos = 0;
  ip->total_len = htons((uint16_t)datagram_len);
  ip->id = 0;
  ip->frag_off = 0;
  ip->ttl = 64;
  ip->protocol = IP_PROTO_TCP;
  ip->checksum = 0;
  ip->src_ip = 0x0202000Au; /* 10.0.2.2 (wire order) */
  ip->dst_ip = 0x0F02000Au; /* 10.0.2.15 (wire order) */

  tcp->src_port = htons(src_port);
  tcp->dst_port = htons(dst_port);
  tcp->seq = htonl(seq);
  tcp->ack = htonl(ack);
  tcp->data_offset = 5;
  tcp->reserved = 0;
  tcp->ns = 0;
  tcp->fin = 0;
  tcp->syn = 0;
  tcp->rst = 0;
  tcp->psh = 0;
  tcp->ack_flag = 1;
  tcp->urg = 0;
  tcp->ece = 0;
  tcp->cwr = 0;
  tcp->window_size = 0;
  tcp->checksum = 0;
  tcp->urgent_ptr = 0;

  for (i = 0; i < (int)plen; i++) p[i] = payload[i];
  for (i = (int)(sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) +
                 sizeof(struct tcp_hdr) + plen);
       i < (int)frame_len; i++)
    f[i] = 0; /* Ethernet minimum-frame padding */
}

/* l8-netfix bug #2 (WK-4): a TCP connection must not deliver Ethernet
 * minimum-frame padding as payload.  QEMU slirp pads every 54-byte
 * header-only segment (ACK/FIN/SYN-ACK) to 60 bytes with zeros; the kernel
 * must derive the L4 length from the IPv4 total-length field, never from
 * the padded frame length.  Regression: an ACK padded to 60 bytes before
 * the data segment used to prepend six 0x00 bytes to recv() (the WK-4
 * "stray NULs before the HTTP response"). */
static void test_net_ether_padding(void) {
  uart_puts("  Running test_net_ether_padding...\n");
  tests_run++;

  int pid = -1;
  struct process* cur = net_test_begin(&pid);
  ASSERT(cur != 0);

  /* 10.0.2.15/24, gw 10.0.2.2 — slirp's user-network layout. */
  net_set_ip(0x0F02000Au, 0x00FFFFFFu, 0x0202000Au);
  net_refresh_mac();

  int fd = file_socket(cur, K_AF_INET, K_SOCK_STREAM, 0);
  ASSERT(fd >= 0);
  struct socket_pcb* pcb = file_socket_pcb(cur, fd);
  ASSERT(pcb != 0);

  /* Established against the host echo server. */
  pcb->state = SOCKET_ESTABLISHED;
  pcb->remote_ip = 0x0202000Au; /* 10.0.2.2 */
  pcb->remote_port = 8765;
  pcb->seq = 1000;
  pcb->ack = 100;

  /* 1) Header-only ACK, padded on the wire to the 60-byte Ethernet
        minimum: must contribute ZERO payload bytes. */
  uint8_t ack_frame[60];
  netfix_build_tcp_frame(ack_frame, sizeof(ack_frame), 40, /* ip len */
                         pcb->remote_port, pcb->local_port, pcb->ack, pcb->seq,
                         0, 0);
  net_rx_packet(ack_frame, (uint32_t)sizeof(ack_frame));
  EXPECT_EQ(net_socket_available(pcb), 0);

  /* 2) A real data segment (8 payload bytes, frame > 60 so no pad):
        recv must return exactly the payload with no leading NULs. */
  uint8_t data_frame[sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) +
                     sizeof(struct tcp_hdr) + 8];
  static const uint8_t payload[8] = {'A', 'B', 'C', 'D',
                                     'E', 'F', 'G', 'H'};
  netfix_build_tcp_frame(data_frame, (uint32_t)sizeof(data_frame),
                         40 + 8, /* ip len */
                         pcb->remote_port, pcb->local_port, pcb->ack, pcb->seq,
                         payload, 8);
  net_rx_packet(data_frame, (uint32_t)sizeof(data_frame));
  EXPECT_EQ(net_socket_available(pcb), 8);

  uint8_t got[16];
  for (int i = 0; i < 16; i++) got[i] = 0xEE;
  int n = net_socket_recv(pcb, got, 16);
  EXPECT_EQ(n, 8);
  int match = 1;
  for (int i = 0; i < 8; i++) {
    if (got[i] != payload[i]) match = 0;
  }
  EXPECT_EQ(match, 1);
  EXPECT_EQ(net_socket_available(pcb), 0);

  /* 3) Defensive clamp: a corrupt total_len larger than the frame must not
        push the L4 parse past the buffer (no overflow past 60 bytes). */
  uint8_t ack2[60];
  netfix_build_tcp_frame(ack2, sizeof(ack2), 4000, /* absurd ip len */
                         pcb->remote_port, pcb->local_port, pcb->ack, pcb->seq,
                         0, 0);
  net_rx_packet(ack2, (uint32_t)sizeof(ack2));
  EXPECT_EQ(net_socket_available(pcb), 0);

  file_close(cur, fd);
  net_test_end(pid);
}

/* cp/nfs: IPv4 receive-side reassembly.  A 3000-byte UDP payload arrives as
 * three fragments, out of order and with a duplicate, as slirp sends a large
 * NFS READ reply; the socket must see ONE datagram with exactly those bytes.
 * A lone fragment of another datagram delivers nothing, and an MF fragment
 * whose length is not a multiple of 8 is refused. */
static void reass_frag(uint8_t *f, uint16_t id, const uint8_t *dgram,
                       uint32_t off, uint32_t len, int mf) {
  struct eth_hdr *eth = (struct eth_hdr *)f;
  struct ipv4_hdr *ip = (struct ipv4_hdr *)(f + sizeof(struct eth_hdr));
  for (int i = 0; i < 6; i++) { eth->dst_mac[i] = 0x52; eth->src_mac[i] = 0x53; }
  eth->type = htons(ETH_TYPE_IPV4);
  ip->version = 4;
  ip->ihl = 5;
  ip->tos = 0;
  ip->total_len = htons((uint16_t)(sizeof(struct ipv4_hdr) + len));
  ip->id = htons(id);
  ip->frag_off = htons((uint16_t)((mf ? 0x2000 : 0) | (off / 8)));
  ip->ttl = 64;
  ip->protocol = IP_PROTO_UDP;
  ip->checksum = 0;
  ip->src_ip = 0x0202000Au;
  ip->dst_ip = 0x0F02000Au;
  uint8_t *p = f + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr);
  for (uint32_t i = 0; i < len; i++) p[i] = dgram[off + i];
}

static void test_net_ipv4_reassembly(void) {
  uart_puts("  Running test_net_ipv4_reassembly...\n");
  tests_run++;
  net_set_ip(0x0F02000Au, 0x00FFFFFFu, 0x0202000Au);
  net_refresh_mac();
  struct socket_pcb *pcb = net_socket_create(IP_PROTO_UDP);
  ASSERT(pcb != 0);

  enum { PAY = 3000, DG = 8 + PAY };
  static uint8_t dgram[DG];
  struct udp_hdr *u = (struct udp_hdr *)dgram;
  u->src_port = htons(2049);
  u->dst_port = htons(pcb->local_port);
  u->length = htons(DG);
  u->checksum = 0;
  for (int i = 0; i < PAY; i++) dgram[8 + i] = (uint8_t)(i * 7 + 1);

  static uint8_t fr[3][sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + 1480];
  reass_frag(fr[0], 0x4242, dgram, 0, 1480, 1);
  reass_frag(fr[1], 0x4242, dgram, 1480, 1480, 1);
  reass_frag(fr[2], 0x4242, dgram, 2960, DG - 2960, 0);
  uint32_t l0 = sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + 1480;
  uint32_t l2 = sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + (DG - 2960);

  /* last first, then a duplicate middle, then the middle again, then the head */
  net_rx_packet(fr[2], l2);
  EXPECT_EQ(net_socket_available(pcb), 0);
  net_rx_packet(fr[1], l0);
  net_rx_packet(fr[1], l0);
  EXPECT_EQ(net_socket_available(pcb), 0);
  /* an orphan fragment of a different datagram (id 0x4343): no delivery */
  static uint8_t orphan[sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + 1480];
  reass_frag(orphan, 0x4343, dgram, 1480, 1480, 1);
  net_rx_packet(orphan, l0);
  /* an MF fragment whose length is not a multiple of 8 is refused */
  static uint8_t odd[sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + 100];
  reass_frag(odd, 0x4444, dgram, 0, 100 - 3, 1);
  net_rx_packet(odd, sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + 97);
  EXPECT_EQ(net_socket_available(pcb), 0);

  net_rx_packet(fr[0], l0);
  EXPECT_EQ(net_socket_available(pcb), PAY);
  static uint8_t got[PAY + 16];
  int n = net_socket_recv_timeout(pcb, got, sizeof got, 100);
  EXPECT_EQ(n, PAY);
  int match = (n == PAY);
  for (int i = 0; match && i < PAY; i++)
    if (got[i] != (uint8_t)(i * 7 + 1)) match = 0;
  EXPECT_EQ(match, 1);
  EXPECT_EQ(net_socket_available(pcb), 0);
  net_socket_close(pcb);
}

static void build_arp_frame(uint8_t *buf, uint16_t opcode,
                            uint32_t sender_ip, const uint8_t *sender_mac,
                            uint32_t target_ip) {
  struct eth_hdr *eth = (struct eth_hdr *)buf;
  struct arp_hdr *arp = (struct arp_hdr *)(buf + sizeof(struct eth_hdr));
  for (int i = 0; i < 6; i++) {
    eth->dst_mac[i] = 0xFF;
    eth->src_mac[i] = sender_mac[i];
    arp->sender_mac[i] = sender_mac[i];
    arp->target_mac[i] = 0x00;
  }
  eth->type = htons(ETH_TYPE_ARP);
  arp->hw_type = htons(1);
  arp->proto_type = htons(ETH_TYPE_IPV4);
  arp->hw_len = 6;
  arp->proto_len = 4;
  arp->opcode = htons(opcode);
  arp->sender_ip = sender_ip;
  arp->target_ip = target_ip;
}

static void test_net_arp_cache_lru(void) {
  extern void arp_cache_update(uint32_t ip, const uint8_t *mac);
  extern int arp_cache_lookup(uint32_t ip, uint8_t *mac_out);

  uart_puts("  Running test_net_arp_cache_lru...\n");
  tests_run++;

  uint32_t my_ip = 0x140AA8C0u;    /* 192.168.10.20 */
  uint32_t mask  = 0x00FFFFFFu;    /* 255.255.255.0 */
  uint32_t gw    = 0x010AA8C0u;    /* 192.168.10.1 */
  uint32_t nfs_ip = 0xDC0AA8C0u;   /* 192.168.10.220 */
  uint32_t other_src = 0x330AA8C0u; /* 192.168.10.51 */
  uint32_t other_dst = 0x340AA8C0u; /* 192.168.10.52 */
  net_set_ip(my_ip, mask, gw);

  uint8_t frame[sizeof(struct eth_hdr) + sizeof(struct arp_hdr)];
  uint8_t got[6];

  /* Unrelated broadcast ARP request on busy /24 must NOT pollute cache. */
  uint8_t mac_other[6] = {0x02, 0x00, 0x00, 0x00, 0x10, 0x51};
  build_arp_frame(frame, 1, other_src, mac_other, other_dst);
  net_rx_packet(frame, (uint32_t)sizeof(frame));
  EXPECT_EQ(arp_cache_lookup(other_src, got), 0);

  /* ARP reply for our NFS server MUST insert into cache. */
  uint8_t mac_nfs[6] = {0xBC, 0x24, 0x11, 0x84, 0xC5, 0x6C};
  build_arp_frame(frame, 2, nfs_ip, mac_nfs, my_ip);
  net_rx_packet(frame, (uint32_t)sizeof(frame));
  EXPECT_EQ(arp_cache_lookup(nfs_ip, got), 1);
  EXPECT_EQ(got[5], 0x6C);

  /* Unrelated broadcast ARP from an already-cached peer refreshes its MAC. */
  uint8_t mac_nfs_v2[6] = {0xBC, 0x24, 0x11, 0x84, 0xC5, 0x6D};
  build_arp_frame(frame, 1, nfs_ip, mac_nfs_v2, other_dst);
  net_rx_packet(frame, (uint32_t)sizeof(frame));
  EXPECT_EQ(arp_cache_lookup(nfs_ip, got), 1);
  EXPECT_EQ(got[5], 0x6D);

  /* Insert 150 distinct entries (> 128) while periodically touching nfs_ip;
   * LRU eviction must retain both nfs_ip and the newest entry, and evict
   * the oldest cold entry instead of dropping new inserts. */
  uint32_t cold0 = 0x010BA8C0u; /* 192.168.11.1 */
  uint32_t newest = 0;
  for (uint32_t i = 0; i < 150; i++) {
    uint32_t ip = 0x000BA8C0u | ((i + 1U) << 24);
    uint8_t mac[6] = {0x02, 0x11, 0x22, 0x33, (uint8_t)(i >> 8), (uint8_t)i};
    arp_cache_update(ip, mac);
    newest = ip;
    if ((i & 31U) == 31U)
      (void)arp_cache_lookup(nfs_ip, got);
  }
  EXPECT_EQ(arp_cache_lookup(nfs_ip, got), 1);
  EXPECT_EQ(got[5], 0x6D);
  EXPECT_EQ(arp_cache_lookup(newest, got), 1);
  EXPECT_EQ(got[5], (uint8_t)149);
  EXPECT_EQ(arp_cache_lookup(cold0, got), 0);

  net_set_ip(0x0F02000Au, 0x00FFFFFFu, 0x0202000Au);
}

static void build_remote_tcp_pkt(uint8_t *f, uint32_t src_ip, uint32_t dst_ip,
                                 uint16_t src_port, uint16_t dst_port,
                                 uint32_t seq, uint32_t ack, uint8_t flags,
                                 uint16_t win, const uint8_t *opts,
                                 uint8_t opt_len, const uint8_t *payload,
                                 uint32_t plen, uint32_t *out_len) {
  struct eth_hdr *eth = (struct eth_hdr *)f;
  struct ipv4_hdr *ip = (struct ipv4_hdr *)(f + sizeof(struct eth_hdr));
  struct tcp_hdr *tcp = (struct tcp_hdr *)(f + sizeof(struct eth_hdr) +
                                           sizeof(struct ipv4_hdr));
  uint8_t *op = (uint8_t *)tcp + sizeof(struct tcp_hdr);
  uint8_t *p = op + opt_len;
  for (int i = 0; i < 6; i++) {
    eth->dst_mac[i] = 0x52;
    eth->src_mac[i] = (uint8_t)(0xA0 + i);
  }
  eth->type = htons(ETH_TYPE_IPV4);

  uint16_t tcp_hlen = (uint16_t)(sizeof(struct tcp_hdr) + opt_len);
  ip->version = 4;
  ip->ihl = 5;
  ip->tos = 0;
  ip->total_len = htons((uint16_t)(sizeof(struct ipv4_hdr) + tcp_hlen + plen));
  ip->id = 0;
  ip->frag_off = 0;
  ip->ttl = 64;
  ip->protocol = IP_PROTO_TCP;
  ip->checksum = 0;
  ip->src_ip = src_ip;
  ip->dst_ip = dst_ip;

  tcp->src_port = htons(src_port);
  tcp->dst_port = htons(dst_port);
  tcp->seq = htonl(seq);
  tcp->ack = htonl(ack);
  tcp->data_offset = (uint8_t)(tcp_hlen / 4u);
  tcp->reserved = 0;
  tcp->ns = 0;
  tcp->fin = (flags & 0x01) ? 1 : 0;
  tcp->syn = (flags & 0x02) ? 1 : 0;
  tcp->rst = (flags & 0x04) ? 1 : 0;
  tcp->psh = (flags & 0x08) ? 1 : 0;
  tcp->ack_flag = (flags & 0x10) ? 1 : 0;
  tcp->urg = 0;
  tcp->ece = 0;
  tcp->cwr = 0;
  tcp->window_size = htons(win);
  tcp->checksum = 0;
  tcp->urgent_ptr = 0;

  for (uint8_t i = 0; i < opt_len; i++) op[i] = opts[i];
  for (uint32_t i = 0; i < plen; i++) p[i] = payload[i];
  *out_len = sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + tcp_hlen + plen;
}

static void test_net_remote_bind_listen_accept(void) {
  extern uint32_t net_test_syn_rcvd_seq(uint16_t local_port, uint16_t remote_port);
  extern int net_sockets_in_use(void);
  extern void net_test_set_tx_suppress(int on);
  uart_puts("  Running test_net_remote_bind_listen_accept...\n");
  tests_run++;
  net_test_set_tx_suppress(1);

  int base_in_use = net_sockets_in_use();
  uint32_t local = 0x0F32A8C0u;  /* 192.168.50.15 (isolated from slirp 10.0.2.2 RSTs) */
  uint32_t peer = 0x0232A8C0u;   /* 192.168.50.2 */
  uint32_t lo_be = htonl(0x7F000001u);
  net_set_ip(local, 0x00FFFFFFu, peer);

  struct socket_pcb *lp = net_socket_create(IP_PROTO_TCP);
  struct socket_pcb *dup = net_socket_create(IP_PROTO_TCP);
  struct socket_pcb *lo_only = net_socket_create(IP_PROTO_TCP);
  struct socket_pcb *ip_only = net_socket_create(IP_PROTO_TCP);
  ASSERT(lp != 0 && dup != 0 && lo_only != 0 && ip_only != 0);

  /* Invalid IP refused with EADDRNOTAVAIL; wildcard bind + conflict -> EADDRINUSE */
  EXPECT_EQ(net_socket_bind(dup, 0x01020304u, 8080), -EADDRNOTAVAIL);
  EXPECT_EQ(net_socket_bind(lp, 0, 8080), 0);
  EXPECT_EQ(net_socket_bind(dup, 0, 8080), -EADDRINUSE);
  EXPECT_EQ(net_socket_bind(dup, local, 8080), -EADDRINUSE);

  /* Distinct non-overlapping IPs on same port succeed; wildcard conflicts */
  EXPECT_EQ(net_socket_bind(lo_only, lo_be, 8081), 0);
  EXPECT_EQ(net_socket_bind(ip_only, local, 8081), 0);
  EXPECT_EQ(net_socket_bind(dup, 0, 8081), -EADDRINUSE);
  net_socket_close(dup);

  /* Socket options: SO_REUSEADDR, TCP_NODELAY, SO_ACCEPTCONN, SO_DOMAIN */
  int one = 1, zero = 0, val = 0, vlen = (int)sizeof(int);
  EXPECT_EQ(net_socket_setsockopt(lp, K_SOL_SOCKET, K_SO_REUSEADDR, &one, 4), 0);
  EXPECT_EQ(net_socket_getsockopt(lp, K_SOL_SOCKET, K_SO_REUSEADDR, &val, &vlen), 0);
  EXPECT_EQ(val, 1);
  EXPECT_EQ(net_socket_setsockopt(lp, K_IPPROTO_TCP, K_TCP_NODELAY, &zero, 4), 0);
  EXPECT_EQ(net_socket_getsockopt(lp, K_IPPROTO_TCP, K_TCP_NODELAY, &val, &vlen), 0);
  EXPECT_EQ(val, 0);
  EXPECT_EQ(net_socket_setsockopt(lp, K_IPPROTO_TCP, K_TCP_NODELAY, &one, 4), 0);
  EXPECT_EQ(net_socket_getsockopt(lp, K_SOL_SOCKET, K_SO_DOMAIN, &val, &vlen), 0);
  EXPECT_EQ(val, K_AF_INET);

  /* Steam/CEF/dbus sockopts: SO_PRIORITY, SO_RCVBUFFORCE, IP_RECVERR, SO_ATTACH_FILTER */
  int prio = 6;
  EXPECT_EQ(net_socket_setsockopt(lp, K_SOL_SOCKET, K_SO_PRIORITY, &prio, 4), 0);
  EXPECT_EQ(net_socket_getsockopt(lp, K_SOL_SOCKET, K_SO_PRIORITY, &val, &vlen), 0);
  EXPECT_EQ(val, 6);
  int rbuf_force = 134217728;
  EXPECT_EQ(net_socket_setsockopt(lp, K_SOL_SOCKET, K_SO_RCVBUFFORCE, &rbuf_force, 4), 0);
  EXPECT_EQ(net_socket_getsockopt(lp, K_SOL_SOCKET, K_SO_RCVBUF, &val, &vlen), 0);
  EXPECT_EQ(val, (int)NET_MAX_SOCK_BUF);
  EXPECT_EQ(net_socket_setsockopt(lp, K_IPPROTO_IP, K_IP_RECVERR, &one, 4), 0);
  EXPECT_EQ(net_socket_getsockopt(lp, K_IPPROTO_IP, K_IP_RECVERR, &val, &vlen), 0);
  EXPECT_EQ(val, 1);
  uint8_t bpf_fprog[16] = {11, 0};
  EXPECT_EQ(net_socket_setsockopt(lp, K_SOL_SOCKET, K_SO_ATTACH_FILTER, bpf_fprog, 16), 0);
  EXPECT_EQ(net_socket_setsockopt(lp, K_SOL_SOCKET, K_SO_ATTACH_FILTER, bpf_fprog, 4), -EINVAL);
  EXPECT_EQ(net_socket_setsockopt(lp, K_SOL_SOCKET, K_SO_DETACH_FILTER, NULL, 0), 0);

  EXPECT_EQ(net_socket_listen(lp, 4), 0);
  EXPECT_EQ(net_socket_getsockopt(lp, K_SOL_SOCKET, K_SO_ACCEPTCONN, &val, &vlen), 0);
  EXPECT_EQ(val, 1);
  EXPECT_EQ(net_socket_ready(lp, 0), 0);
  EXPECT_EQ(net_socket_ready(lp, 1), 0);

  /* getpeername on listener -> -ENOTCONN */
  uint8_t sa[16];
  EXPECT_EQ(net_socket_getname(lp, 1, sa), -ENOTCONN);
  EXPECT_EQ(net_socket_getname(lp, 0, sa), 0);
  EXPECT_EQ((uint16_t)(((uint16_t)sa[2] << 8) | sa[3]), 8080);

  /* 3-way handshake with MSS=1460 + WindowScale=7 options */
  uint8_t syn_opts[8] = {2, 4, 0x05, 0xB4, 1, 3, 3, 7};
  uint8_t pkt[256];
  uint32_t plen = 0;
  build_remote_tcp_pkt(pkt, peer, local, 40001, 8080, 50000, 0, 0x02,
                       64240, syn_opts, 8, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  uint32_t srv_seq = net_test_syn_rcvd_seq(8080, 40001);
  EXPECT_EQ((srv_seq != 0), 1);
  EXPECT_EQ(net_socket_ready(lp, 0), 0); /* still in SYN_RCVD */

  /* 3rd ACK completes handshake and wakes accept / POLLIN */
  build_remote_tcp_pkt(pkt, peer, local, 40001, 8080, 50001, srv_seq, 0x10,
                       512, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  EXPECT_EQ(net_socket_ready(lp, 0), 1); /* POLLIN on listener */

  struct socket_pcb *child = NULL;
  EXPECT_EQ(net_socket_accept(lp, &child), 0);
  ASSERT(child != NULL);
  EXPECT_EQ(child->state, SOCKET_ESTABLISHED);
  EXPECT_EQ(child->remote_ip, peer);
  EXPECT_EQ(child->remote_port, 40001);
  EXPECT_EQ(child->peer_mss, 1446);
  EXPECT_EQ(child->snd_wscale, 7);
  EXPECT_EQ(child->rcv_wscale, 6);
  EXPECT_EQ(child->tx_wnd, 512u << 7);
  EXPECT_EQ(net_socket_ready(child, 1), 1); /* POLLOUT */
  EXPECT_EQ(net_socket_ready(lp, 0), 0);    /* accept queue drained */

  /* getpeername / getsockname on accepted child */
  EXPECT_EQ(net_socket_getname(child, 1, sa), 0);
  EXPECT_EQ((uint16_t)(((uint16_t)sa[2] << 8) | sa[3]), 40001);
  EXPECT_EQ(sa[4], 192);
  EXPECT_EQ(sa[7], 2);

  /* Loopback 127.0.0.1 connect to 0.0.0.0:8080 still works */
  struct socket_pcb *lo_cli = net_socket_create(IP_PROTO_TCP);
  ASSERT(lo_cli != NULL);
  EXPECT_EQ(net_socket_connect_lo(lo_cli, lo_be, htons(8080)), 1);
  EXPECT_EQ(net_socket_ready(lp, 0), 1);
  struct socket_pcb *lo_srv = NULL;
  EXPECT_EQ(net_socket_accept(lp, &lo_srv), 0);
  ASSERT(lo_srv != NULL);
  EXPECT_EQ(net_socket_lo_send(lo_cli, "hi", 2), 2);
  char lbuf[4] = {0};
  EXPECT_EQ(net_socket_recv(lo_srv, lbuf, 4), 2);
  EXPECT_EQ(lbuf[0], 'h');
  EXPECT_EQ(lbuf[1], 'i');

  /* Remote SYN to 127.0.0.1-only listener on 8081 is NOT accepted */
  EXPECT_EQ(net_socket_listen(lo_only, 2), 0);
  build_remote_tcp_pkt(pkt, peer, local, 40002, 8081, 70000, 0, 0x02,
                       64240, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  EXPECT_EQ(net_test_syn_rcvd_seq(8081, 40002), 0u);

  /* Clean close of all sockets leaves zero leaked PCB slots */
  net_socket_close(lo_cli);
  net_socket_close(lo_srv);
  net_socket_close(child);
  net_socket_close(lp);
  net_socket_close(lo_only);
  net_socket_close(ip_only);
  EXPECT_EQ(net_sockets_in_use(), base_in_use);
  net_test_set_tx_suppress(0);
  net_set_ip(0x0F02000Au, 0x00FFFFFFu, 0x0202000Au);
}

static void test_net_windowed_tx_and_teardown(void) {
  extern uint32_t net_test_syn_rcvd_seq(uint16_t local_port, uint16_t remote_port);
  extern int net_sockets_in_use(void);
  extern void net_test_set_tx_suppress(int on);
  uart_puts("  Running test_net_windowed_tx_and_teardown...\n");
  tests_run++;
  net_test_set_tx_suppress(1);

  int base_in_use = net_sockets_in_use();
  uint32_t local = 0x0F32A8C0u;  /* 192.168.50.15 */
  uint32_t peer = 0x0232A8C0u;   /* 192.168.50.2 */
  net_set_ip(local, 0x00FFFFFFu, peer);

  struct socket_pcb *lp = net_socket_create(IP_PROTO_TCP);
  ASSERT(lp != NULL);
  EXPECT_EQ(net_socket_bind(lp, 0, 8443), 0);
  EXPECT_EQ(net_socket_listen(lp, 4), 0);

  uint8_t pkt[256];
  uint32_t plen = 0;
  build_remote_tcp_pkt(pkt, peer, local, 51001, 8443, 1000, 0, 0x02,
                       2892, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  uint32_t srv_seq = net_test_syn_rcvd_seq(8443, 51001);
  ASSERT(srv_seq != 0);

  /* Peer advertises window = 2892 (exactly 2 MSS of 1446) */
  build_remote_tcp_pkt(pkt, peer, local, 51001, 8443, 1001, srv_seq, 0x10,
                       2892, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);

  struct socket_pcb *sp = NULL;
  EXPECT_EQ(net_socket_accept(lp, &sp), 0);
  ASSERT(sp != NULL);
  EXPECT_EQ(sp->tx_wnd, 2892u);

  /* Send 5000 bytes: only 2892 bytes transmitted initially, 2108 queued */
  static uint8_t tx_data[5000];
  for (int i = 0; i < 5000; i++) tx_data[i] = (uint8_t)(i & 0xFF);
  EXPECT_EQ(net_socket_send(sp, tx_data, 5000), 5000);
  EXPECT_EQ(sp->tx_una, srv_seq);
  EXPECT_EQ(sp->tx_nxt - sp->tx_una, 2892u);
  EXPECT_EQ(sp->tx_write_seq - sp->tx_nxt, 2108u);

  /* ACK first 1446 bytes -> tx_una advances and next 1446 bytes pump out */
  build_remote_tcp_pkt(pkt, peer, local, 51001, 8443, 1001, srv_seq + 1446u,
                       0x10, 2892, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  EXPECT_EQ(sp->tx_una, srv_seq + 1446u);
  EXPECT_EQ(sp->tx_nxt, srv_seq + 2892u + 1446u);

  /* 3 duplicate ACKs -> fast retransmit */
  for (int d = 0; d < 3; d++) {
    build_remote_tcp_pkt(pkt, peer, local, 51001, 8443, 1001, srv_seq + 1446u,
                         0x10, 2892, NULL, 0, NULL, 0, &plen);
    net_rx_packet(pkt, plen);
  }
  EXPECT_EQ(sp->tx_dup_acks, 3u);

  /* RTO backoff check */
  sp->tx_last_sent_ms = timer_get_ms() - 200u;
  net_socket_tick(sp);
  EXPECT_EQ(sp->tx_rto_retries, 1u);
  EXPECT_EQ(sp->tx_rto_ms, 200u);

  /* ACK transmitted window (4338 bytes) & widen window so final 662B send */
  build_remote_tcp_pkt(pkt, peer, local, 51001, 8443, 1001, srv_seq + 4338u,
                       0x10, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  EXPECT_EQ(sp->tx_una, srv_seq + 4338u);
  EXPECT_EQ(sp->tx_nxt, srv_seq + 5000u);

  /* Cumulative ACK for all 5000 bytes resets dup_acks and clears unacked */
  build_remote_tcp_pkt(pkt, peer, local, 51001, 8443, 1001, srv_seq + 5000u,
                       0x10, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  EXPECT_EQ(sp->tx_una, srv_seq + 5000u);
  EXPECT_EQ(sp->tx_dup_acks, 0u);
  EXPECT_EQ(sp->tx_rto_retries, 0u);

  /* Clean FIN teardown + shutdown(SHUT_WR) */
  EXPECT_EQ(net_socket_shutdown(sp, 1), 0);
  EXPECT_EQ(sp->state, SOCKET_FIN_WAIT);
  EXPECT_EQ(net_socket_send(sp, "x", 1), -EPIPE);

  build_remote_tcp_pkt(pkt, peer, local, 51001, 8443, 1001, sp->seq, 0x11,
                       65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  EXPECT_EQ(sp->state, SOCKET_CLOSED);

  /* Test closing listener with queued unaccepted child doesn't leak PCBs */
  build_remote_tcp_pkt(pkt, peer, local, 51002, 8443, 2000, 0, 0x02,
                       65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  uint32_t seq2 = net_test_syn_rcvd_seq(8443, 51002);
  ASSERT(seq2 != 0);
  build_remote_tcp_pkt(pkt, peer, local, 51002, 8443, 2001, seq2, 0x10,
                       65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  EXPECT_EQ(net_socket_ready(lp, 0), 1);

  net_socket_close(sp);
  net_socket_close(lp);
  EXPECT_EQ(net_sockets_in_use(), base_in_use);
  net_test_set_tx_suppress(0);
  net_set_ip(0x0F02000Au, 0x00FFFFFFu, 0x0202000Au);
}

static void test_net_dynamic_slab_and_zero_leak(void) {
  extern void net_test_set_tx_suppress(int on);
  uart_puts("  Running test_net_dynamic_slab_and_zero_leak...\n");
  tests_run++;
  net_test_set_tx_suppress(1);

  int base_in_use = net_sockets_in_use();
  int base_free = frame_free_count();
  int cap = MAX_SOCKETS - base_in_use;
#ifdef __x86_64__
  /* Gate C2: exercise > 512 concurrent sockets (> 32 slabs, crossing
   * word boundaries of net_slab_nonempty_mask). */
  EXPECT_EQ((MAX_SOCKETS >= 2048), 1);
  if (cap > 600) cap = 600;
  ASSERT(cap >= 550);
#else
  if (cap > 64) cap = 64;
  ASSERT(cap >= 60);
#endif

  static struct socket_pcb *pcbs[MAX_SOCKETS];
  int created = 0;
  for (int i = 0; i < cap; i++) {
    int proto = (i & 1) ? IP_PROTO_UDP : IP_PROTO_TCP;
    pcbs[i] = net_socket_create(proto);
    ASSERT(pcbs[i] != 0);
    created++;
    if (proto == IP_PROTO_UDP) {
      EXPECT_EQ((pcbs[i]->tx_buf == 0), 1);
      EXPECT_EQ(pcbs[i]->tx_buf_size, 0u);
    }
    EXPECT_EQ(pcbs[i]->rx_buf_size, (uint32_t)NET_DEFAULT_RX_BUF);
  }
  EXPECT_EQ(net_sockets_in_use(), base_in_use + created);

  /* Listener skips tx_buf and frees rx_buf */
  EXPECT_EQ(net_socket_bind(pcbs[0], 0, 9300), 0);
  EXPECT_EQ(net_socket_listen(pcbs[0], 4), 0);
  EXPECT_EQ((pcbs[0]->tx_buf == 0), 1);
  EXPECT_EQ((pcbs[0]->rx_buf == 0), 1);

  /* SO_RCVBUF / SO_SNDBUF clamp [4096, 4 MiB] */
  int v = 512, vlen = (int)sizeof(v);
  EXPECT_EQ(net_socket_setsockopt(pcbs[2], 1 /* SOL_SOCKET */, 8 /* SO_RCVBUF */, &v, 4), 0);
  EXPECT_EQ(net_socket_getsockopt(pcbs[2], 1, 8, &v, &vlen), 0);
  EXPECT_EQ(v, 4096);
  v = 16 * 1024 * 1024;
  EXPECT_EQ(net_socket_setsockopt(pcbs[2], 1, 8, &v, 4), 0);
  EXPECT_EQ(net_socket_getsockopt(pcbs[2], 1, 8, &v, &vlen), 0);
  EXPECT_EQ(v, (int)NET_MAX_SOCK_BUF);

  /* RDMA 7777 & NFS 2049 auto-preserve 4 MiB RX ring */
  EXPECT_EQ(net_socket_connect_start(pcbs[1], htonl(0x0A000202u), 2049), 0);
  EXPECT_EQ(pcbs[1]->rx_buf_size, (uint32_t)SOCKET_RX_BUF_SIZE);
  EXPECT_EQ(net_socket_set_bufsize(pcbs[3], 64 * 1024, 0), 0);
  EXPECT_EQ(pcbs[3]->rx_buf_size, 65536u);
  EXPECT_EQ(net_socket_connect_start(pcbs[3], htonl(0x0A000210u), 7777), 0);
  EXPECT_EQ(pcbs[3]->rx_buf_size, (uint32_t)SOCKET_RX_BUF_SIZE);

  for (int i = 0; i < created; i++) {
    net_socket_close(pcbs[i]);
  }
  EXPECT_EQ(net_sockets_in_use(), base_in_use);
  EXPECT_EQ(frame_free_count(), base_free);
  net_test_set_tx_suppress(0);
}

static void test_net_cc_reno_cubic_and_ooo(void) {
  extern uint32_t net_test_syn_rcvd_seq(uint16_t local_port, uint16_t remote_port);
  extern void net_test_set_tx_suppress(int on);
  uart_puts("  Running test_net_cc_reno_cubic_and_ooo...\n");
  tests_run++;
  net_test_set_tx_suppress(1);

  int base_free = frame_free_count();
  uint32_t local = 0x0F32A8C0u;
  uint32_t peer = 0x0232A8C0u;
  net_set_ip(local, 0x00FFFFFFu, peer);

  struct socket_pcb *lp = net_socket_create(IP_PROTO_TCP);
  ASSERT(lp != 0);
  EXPECT_EQ(net_socket_bind(lp, 0, 9301), 0);
  EXPECT_EQ(net_socket_listen(lp, 4), 0);

  char algo[16] = {0};
  int alen = (int)sizeof(algo);
  EXPECT_EQ(net_socket_getsockopt(lp, K_IPPROTO_TCP, 13 /* TCP_CONGESTION */, algo, &alen), 0);
  EXPECT_EQ(algo[0], 'c');
  EXPECT_EQ(net_socket_setsockopt(lp, K_IPPROTO_TCP, 13, "reno", 4), 0);
  alen = (int)sizeof(algo);
  EXPECT_EQ(net_socket_getsockopt(lp, K_IPPROTO_TCP, 13, algo, &alen), 0);
  EXPECT_EQ(algo[0], 'r');
  EXPECT_EQ(net_socket_setsockopt(lp, K_IPPROTO_TCP, 13, "nope", 4), -ENOENT);

  uint8_t pkt[256];
  uint32_t plen = 0;
  build_remote_tcp_pkt(pkt, peer, local, 52001, 9301, 1000, 0, 0x02, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  uint32_t srv_seq = net_test_syn_rcvd_seq(9301, 52001);
  ASSERT(srv_seq != 0);
  build_remote_tcp_pkt(pkt, peer, local, 52001, 9301, 1001, srv_seq, 0x10, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);

  struct socket_pcb *sp = NULL;
  EXPECT_EQ(net_socket_accept(lp, &sp), 0);
  ASSERT(sp != NULL);
  EXPECT_EQ(sp->cwnd, 10u * TCP_MAX_PAYLOAD);
  EXPECT_EQ(sp->cc_algo, (uint8_t)TCP_CC_RENO);

  static uint8_t data[20480];
  for (int i = 0; i < 20480; i++) data[i] = (uint8_t)(i & 0xFF);
  EXPECT_EQ(net_socket_send(sp, data, sizeof(data)), (int)sizeof(data));
  EXPECT_EQ(sp->tx_nxt - sp->tx_una, 10u * TCP_MAX_PAYLOAD);

  /* 3 dup ACKs -> TCP_CA_RECOVERY */
  for (int d = 0; d < 3; d++) {
    build_remote_tcp_pkt(pkt, peer, local, 52001, 9301, 1001, srv_seq, 0x10, 65535, NULL, 0, NULL, 0, &plen);
    net_rx_packet(pkt, plen);
  }
  EXPECT_EQ(sp->cc_state, (uint8_t)TCP_CA_RECOVERY);
  EXPECT_EQ(sp->ssthresh, 5u * TCP_MAX_PAYLOAD);

  /* Partial ACK stays in RECOVERY */
  build_remote_tcp_pkt(pkt, peer, local, 52001, 9301, 1001, srv_seq + TCP_MAX_PAYLOAD,
                       0x10, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  EXPECT_EQ(sp->cc_state, (uint8_t)TCP_CA_RECOVERY);

  /* Full ACK exits RECOVERY */
  build_remote_tcp_pkt(pkt, peer, local, 52001, 9301, 1001, sp->recover_seq,
                       0x10, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  EXPECT_EQ(sp->cc_state, (uint8_t)TCP_CA_OPEN);

  /* RTO -> TCP_CA_LOSS */
  sp->tx_last_sent_ms = timer_get_ms() - 500u;
  net_socket_tick(sp);
  EXPECT_EQ(sp->cc_state, (uint8_t)TCP_CA_LOSS);
  EXPECT_EQ(sp->cwnd, (uint32_t)TCP_MAX_PAYLOAD);

  /* OOO TCP RX reassembly */
  uint8_t s1[40], s2[40];
  for (int i = 0; i < 40; i++) { s1[i] = (uint8_t)('A' + (i % 26)); s2[i] = (uint8_t)('0' + (i % 10)); }
  build_remote_tcp_pkt(pkt, peer, local, 52001, 9301, 1041, sp->seq, 0x18, 65535, NULL, 0, s2, 40, &plen);
  net_rx_packet(pkt, plen);
  EXPECT_EQ(net_socket_available(sp), 0);
  build_remote_tcp_pkt(pkt, peer, local, 52001, 9301, 1001, sp->seq, 0x18, 65535, NULL, 0, s1, 40, &plen);
  net_rx_packet(pkt, plen);
  EXPECT_EQ(net_socket_available(sp), 80);
  uint8_t rbuf[80];
  EXPECT_EQ(net_socket_recv(sp, rbuf, 80), 80);
  EXPECT_EQ(rbuf[0], 'A');
  EXPECT_EQ(rbuf[40], '0');

  net_socket_close(sp);
  /* sp still has 6020 unsent bytes queued: peer RST frees orphaned PCB */
  build_remote_tcp_pkt(pkt, peer, local, 52001, 9301, 1081, sp->tx_una, 0x04, 0, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  net_socket_close(lp);
  EXPECT_EQ(frame_free_count(), base_free);
  net_test_set_tx_suppress(0);
  net_set_ip(0x0F02000Au, 0x00FFFFFFu, 0x0202000Au);
}

static void build_kernel_icmpv6_pkt(uint8_t *f, const uint8_t src[16], const uint8_t dst[16],
                                    const uint8_t *l4, uint16_t l4_len, uint32_t *out_len) {
  struct eth_hdr *eth = (struct eth_hdr *)f;
  struct ipv6_hdr *ip6 = (struct ipv6_hdr *)(f + sizeof(struct eth_hdr));
  for (int i = 0; i < 6; i++) { eth->dst_mac[i] = 0x52; eth->src_mac[i] = (uint8_t)(0xB0 + i); }
  eth->type = htons(ETH_TYPE_IPV6);
  ip6->vtc_flow = htonl(0x60000000u);
  ip6->payload_len = htons(l4_len);
  ip6->next_hdr = IP_PROTO_ICMPV6;
  ip6->hop_limit = 255;
  for (int i = 0; i < 16; i++) { ip6->src_ip[i] = src[i]; ip6->dst_ip[i] = dst[i]; }
  uint8_t *dst_l4 = f + sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr);
  for (uint16_t i = 0; i < l4_len; i++) dst_l4[i] = l4[i];
  struct icmpv6_hdr *ic = (struct icmpv6_hdr *)dst_l4;
  ic->checksum = 0;
  ic->checksum = ipv6_checksum(src, dst, IP_PROTO_ICMPV6, ic, l4_len);
  *out_len = (uint32_t)(sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr) + l4_len);
}

static void test_net_ipv6_ndp_icmpv6_dualstack(void) {
  extern void net_test_set_tx_suppress(int on);
  uart_puts("  Running test_net_ipv6_ndp_icmpv6_dualstack...\n");
  tests_run++;
  net_test_set_tx_suppress(1);

  int base_free = frame_free_count();
  uint8_t ll[16] = {0};
  EXPECT_EQ(net_get_ipv6_ll(ll), 0);
  EXPECT_EQ(ll[0], 0xFE);
  EXPECT_EQ(ll[1], 0x80);

  uint8_t lo6[16] = {0};
  lo6[15] = 1;
  EXPECT_EQ((net_ping6(lo6, 1, 1, 50) >= 0), 1);

  /* RA SLAAC */
  uint8_t rtr_ll[16] = {0xFE,0x80,0,0,0,0,0,0, 0x02,0,0,0xFF,0xFE,0,0,1};
  uint8_t all_nodes[16] = {0xFF,0x02,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
  uint8_t ra[16 + 8 + 32];
  for (unsigned i = 0; i < sizeof(ra); i++) ra[i] = 0;
  struct icmpv6_hdr *ric = (struct icmpv6_hdr *)ra;
  ric->type = ICMPV6_RA;
  ric->ra.cur_hop_limit = 64;
  ric->ra.router_lifetime = htons(1800);
  ra[16] = NDP_OPT_SRC_LLADDR; ra[17] = 1;
  ra[18] = 0x02; ra[19] = 0x10; ra[20] = 0x20; ra[21] = 0x30; ra[22] = 0x40; ra[23] = 0x01;
  struct ndp_opt_prefix_info *popt = (struct ndp_opt_prefix_info *)(ra + 24);
  popt->type = NDP_OPT_PREFIX_INFO;
  popt->len = 4;
  popt->prefix_len = 64;
  popt->flags = 0xC0;
  popt->valid_lifetime = htonl(86400);
  popt->prefix[0] = 0x20; popt->prefix[1] = 0x01; popt->prefix[2] = 0x0D; popt->prefix[3] = 0xB8;
  uint8_t pkt[256];
  uint32_t plen = 0;
  build_kernel_icmpv6_pkt(pkt, rtr_ll, all_nodes, ra, sizeof(ra), &plen);
  net_rx_packet(pkt, plen);
  uint8_t g6[16] = {0};
  EXPECT_EQ(net_get_ipv6(g6), 0);
  EXPECT_EQ(g6[0], 0x20);
  EXPECT_EQ(g6[3], 0xB8);

  /* NDP cache LRU eviction > 128 */
  uint8_t mac_got[6] = {0};
  EXPECT_EQ(ndp_cache_lookup(rtr_ll, mac_got), 1);
  uint8_t cold0[16] = {0xFE,0x80,0,0,0,0,0,0, 0,0,0,0,0,0,2,1};
  for (int i = 0; i < 150; i++) {
    uint8_t ip[16] = {0xFE,0x80,0,0,0,0,0,0, 0,0,0,0,0,0,2,(uint8_t)(i + 1)};
    uint8_t mac[6] = {0x02,0x44,0x55,0x66,(uint8_t)(i >> 8),(uint8_t)i};
    ndp_cache_update(ip, mac);
    if ((i & 31) == 31) (void)ndp_cache_lookup(rtr_ll, mac_got);
  }
  EXPECT_EQ(ndp_cache_lookup(rtr_ll, mac_got), 1);
  EXPECT_EQ(ndp_cache_lookup(cold0, mac_got), 0);

  /* ::1 TCPv6 & dual-stack ::ffff:127.0.0.1 */
  uint8_t any6[16] = {0};
  struct socket_pcb *lp = net_socket_create_family(NET_AF_INET6, IP_PROTO_TCP);
  ASSERT(lp != NULL);
  EXPECT_EQ(net_socket_bind6(lp, any6, 9302), 0);
  EXPECT_EQ(net_socket_listen(lp, 4), 0);

  struct socket_pcb *c6 = net_socket_create_family(NET_AF_INET6, IP_PROTO_TCP);
  EXPECT_EQ(net_socket_connect6(c6, lo6, 9302), 0);
  struct socket_pcb *s6 = NULL;
  EXPECT_EQ(net_socket_accept(lp, &s6), 0);
  ASSERT(s6 != NULL);
  EXPECT_EQ(net_socket_send(c6, "v6", 2), 2);
  char b6[4] = {0};
  EXPECT_EQ(net_socket_recv(s6, b6, 4), 2);
  EXPECT_EQ(b6[0], 'v');
  EXPECT_EQ(b6[1], '6');

  struct socket_pcb *c4 = net_socket_create_family(NET_AF_INET, IP_PROTO_TCP);
  EXPECT_EQ(net_socket_connect_lo(c4, htonl(0x7F000001u), htons(9302)), 1);
  struct socket_pcb *s4 = NULL;
  EXPECT_EQ(net_socket_accept(lp, &s4), 0);
  ASSERT(s4 != NULL);
  uint8_t sa6[28];
  EXPECT_EQ(net_socket_getname6(s4, 1, sa6), 0);
  EXPECT_EQ(sa6[18], 0xFF);
  EXPECT_EQ(sa6[20], 127);

  net_socket_close(c6);
  net_socket_close(s6);
  net_socket_close(c4);
  net_socket_close(s4);
  net_socket_close(lp);
  EXPECT_EQ(frame_free_count(), base_free);
  net_test_set_tx_suppress(0);
}

static void test_net_nonblock_close_drain(void) {
  extern uint32_t net_test_syn_rcvd_seq(uint16_t local_port, uint16_t remote_port);
  extern int net_sockets_in_use(void);
  extern void net_test_set_tx_suppress(int on);
  uart_puts("  Running test_net_nonblock_close_drain...\n");
  tests_run++;
  net_test_set_tx_suppress(1);

  int base_in_use = net_sockets_in_use();
  int base_free = frame_free_count();
  uint32_t local = 0x0F32A8C0u;
  uint32_t peer = 0x0232A8C0u;
  net_set_ip(local, 0x00FFFFFFu, peer);

  struct socket_pcb *lp = net_socket_create(IP_PROTO_TCP);
  ASSERT(lp != 0);
  EXPECT_EQ(net_socket_bind(lp, 0, 9303), 0);
  EXPECT_EQ(net_socket_listen(lp, 4), 0);

  uint8_t pkt[256];
  uint32_t plen = 0;
  build_remote_tcp_pkt(pkt, peer, local, 52101, 9303, 2000, 0, 0x02, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  uint32_t srv_seq = net_test_syn_rcvd_seq(9303, 52101);
  ASSERT(srv_seq != 0);
  build_remote_tcp_pkt(pkt, peer, local, 52101, 9303, 2001, srv_seq, 0x10, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);

  struct socket_pcb *sp = NULL;
  EXPECT_EQ(net_socket_accept(lp, &sp), 0);
  ASSERT(sp != NULL);

  int sndbuf = 128 * 1024;
  EXPECT_EQ(net_socket_setsockopt(sp, K_SOL_SOCKET, 7 /* SO_SNDBUF */, &sndbuf, 4), 0);
  net_socket_set_nonblock(sp, 1);

  /* Queue 80 KiB (>64 KiB, >>10*MSS) on a non-blocking TCP socket and close immediately */
  static uint8_t payload[80 * 1024];
  for (uint32_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)((i * 31u) & 0xFF);
  EXPECT_EQ(net_socket_send(sp, payload, sizeof(payload)), (int)sizeof(payload));
  EXPECT_EQ(sp->tx_nxt - sp->tx_una, 10u * TCP_MAX_PAYLOAD);

  net_socket_close(sp);
  EXPECT_EQ(sp->app_closed, 1);
  EXPECT_EQ(sp->state, SOCKET_FIN_WAIT);
  EXPECT_EQ(sp->fin_sent, 0);
  EXPECT_EQ((sp->rx_buf == 0), 1);
  EXPECT_EQ(net_sockets_in_use(), base_in_use + 2);

  /* Feed peer ACKs until all 80 KiB are pumped and FIN is emitted at exact end */
  for (int step = 0; step < 64 && !sp->fin_sent; step++) {
    uint32_t ack_now = sp->tx_nxt;
    build_remote_tcp_pkt(pkt, peer, local, 52101, 9303, 2001, ack_now,
                         0x10, 65535, NULL, 0, NULL, 0, &plen);
    net_rx_packet(pkt, plen);
  }
  EXPECT_EQ(sp->fin_sent, 1);
  EXPECT_EQ(sp->tx_nxt, srv_seq + (uint32_t)sizeof(payload));
  EXPECT_EQ(sp->seq, srv_seq + (uint32_t)sizeof(payload) + 1u);

  /* Peer ACKs final data + FIN -> orphan reclaims immediately */
  build_remote_tcp_pkt(pkt, peer, local, 52101, 9303, 2001,
                       srv_seq + (uint32_t)sizeof(payload) + 1u,
                       0x11, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  EXPECT_EQ(net_sockets_in_use(), base_in_use + 1);

  /* Dead peer orphan timeout reclamation */
  build_remote_tcp_pkt(pkt, peer, local, 52102, 9303, 3000, 0, 0x02, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  uint32_t srv_seq2 = net_test_syn_rcvd_seq(9303, 52102);
  ASSERT(srv_seq2 != 0);
  build_remote_tcp_pkt(pkt, peer, local, 52102, 9303, 3001, srv_seq2, 0x10, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  struct socket_pcb *sp2 = NULL;
  EXPECT_EQ(net_socket_accept(lp, &sp2), 0);
  ASSERT(sp2 != NULL);
  net_socket_set_nonblock(sp2, 1);
  EXPECT_EQ(net_socket_send(sp2, payload, 20480), 20480);
  net_socket_close(sp2);
  EXPECT_EQ(net_sockets_in_use(), base_in_use + 2);
  sp2->close_ms = timer_get_ms() - 15000u;
  net_socket_tick_all();
  EXPECT_EQ(net_sockets_in_use(), base_in_use + 1);

  net_socket_close(lp);
  EXPECT_EQ(net_sockets_in_use(), base_in_use);
  EXPECT_EQ(frame_free_count(), base_free);
  net_test_set_tx_suppress(0);
  net_set_ip(0x0F02000Au, 0x00FFFFFFu, 0x0202000Au);
}

static void build_test_dhcp_reply(uint8_t *buf, uint32_t *out_len,
                                  uint32_t srv_ip, uint32_t yiaddr,
                                  uint32_t xid, const uint8_t chaddr[6],
                                  const uint8_t *opts, uint32_t opts_len) {
  uint32_t dhcp_len = 240u + opts_len;
  uint32_t udp_len = (uint32_t)sizeof(struct udp_hdr) + dhcp_len;
  uint32_t ip_len = (uint32_t)sizeof(struct ipv4_hdr) + udp_len;
  for (uint32_t i = 0; i < ip_len; i++) buf[i] = 0;

  struct ipv4_hdr *ip = (struct ipv4_hdr *)buf;
  ip->version = 4;
  ip->ihl = 5;
  ip->total_len = htons((uint16_t)ip_len);
  ip->ttl = 64;
  ip->protocol = IP_PROTO_UDP;
  ip->src_ip = srv_ip;
  ip->dst_ip = 0xFFFFFFFFu;
  ip->checksum = net_checksum(ip, sizeof(struct ipv4_hdr));

  struct udp_hdr *udp = (struct udp_hdr *)(buf + sizeof(struct ipv4_hdr));
  udp->src_port = htons(67);
  udp->dst_port = htons(68);
  udp->length = htons((uint16_t)udp_len);
  udp->checksum = 0;

  uint8_t *d = buf + sizeof(struct ipv4_hdr) + sizeof(struct udp_hdr);
  d[0] = 2; /* BootReply */
  d[1] = 1; /* Ethernet */
  d[2] = 6; /* MAC len */
  uint32_t xbe = htonl(xid);
  d[4] = (uint8_t)(xbe & 0xFFu);
  d[5] = (uint8_t)((xbe >> 8) & 0xFFu);
  d[6] = (uint8_t)((xbe >> 16) & 0xFFu);
  d[7] = (uint8_t)((xbe >> 24) & 0xFFu);
  d[16] = (uint8_t)(yiaddr & 0xFFu);
  d[17] = (uint8_t)((yiaddr >> 8) & 0xFFu);
  d[18] = (uint8_t)((yiaddr >> 16) & 0xFFu);
  d[19] = (uint8_t)((yiaddr >> 24) & 0xFFu);
  for (int i = 0; i < 6; i++) d[28 + i] = chaddr[i];
  d[236] = 0x63; d[237] = 0x82; d[238] = 0x53; d[239] = 0x63;
  for (uint32_t i = 0; i < opts_len; i++) d[240u + i] = opts[i];
  *out_len = ip_len;
}

static void test_net_long_uptime_standby_slab_fallback_dhcp(void) {
  extern uint32_t net_test_syn_rcvd_seq(uint16_t local_port, uint16_t remote_port);
  extern int net_test_rx_standby_count(void);
  extern int net_test_free_slab_slots(void);
  extern void net_test_expire_syn_rcvd(uint16_t local_port, uint64_t age_ms);
  extern void net_test_set_tx_suppress(int on);
  extern void net_test_set_max_contig_frames(uint32_t max_frames);
  extern void dhcp_rx(uint8_t *packet, uint32_t len);
  extern void dhcp_test_tick(uint64_t now_ms);
  extern void dhcp_test_reset(int state, uint32_t xid, uint32_t cur_ip,
                              uint32_t srv_ip, uint64_t lease_ms);
  extern int dhcp_test_get_state(void);
  extern uint64_t dhcp_test_get_lease_ms(void);
  extern uint64_t dhcp_test_get_t1_ms(void);
  extern uint64_t dhcp_test_get_t2_ms(void);

  uart_puts("  Running test_net_long_uptime_standby_slab_fallback_dhcp...\n");
  tests_run++;
  net_test_set_tx_suppress(1);

  int base_in_use = net_sockets_in_use();
  int base_free = frame_free_count();
  uint32_t local = 0x0F32A8C0u; /* 192.168.50.15 */
  uint32_t peer  = 0x0232A8C0u; /* 192.168.50.2 */
  net_set_ip(local, 0x00FFFFFFu, peer);

  /* 1. rx_standby recycling across >24 aborted (RST) + timed-out SYN_RCVD PCBs */
  struct socket_pcb *lp = net_socket_create(IP_PROTO_TCP);
  ASSERT(lp != NULL);
  EXPECT_EQ(net_socket_bind(lp, 0, 9310), 0);
  EXPECT_EQ(net_socket_listen(lp, 4), 0);
  int standby_init = net_test_rx_standby_count();
  ASSERT(standby_init >= 4);

  uint8_t pkt[256];
  uint32_t plen = 0;
  for (uint16_t i = 0; i < 12; i++) {
    uint16_t sport = (uint16_t)(53000u + i);
    build_remote_tcp_pkt(pkt, peer, local, sport, 9310, 1000u + i, 0,
                         0x02, 65535, NULL, 0, NULL, 0, &plen);
    net_rx_packet(pkt, plen);
    uint32_t sseq = net_test_syn_rcvd_seq(9310, sport);
    ASSERT(sseq != 0);
    build_remote_tcp_pkt(pkt, peer, local, sport, 9310, 1001u + i, sseq,
                         0x04, 0, NULL, 0, NULL, 0, &plen);
    net_rx_packet(pkt, plen);
  }
  EXPECT_EQ(net_test_rx_standby_count(), standby_init);

  for (uint16_t i = 0; i < 12; i++) {
    uint16_t sport = (uint16_t)(53100u + i);
    build_remote_tcp_pkt(pkt, peer, local, sport, 9310, 2000u + i, 0,
                         0x02, 65535, NULL, 0, NULL, 0, &plen);
    net_rx_packet(pkt, plen);
    ASSERT(net_test_syn_rcvd_seq(9310, sport) != 0);
    net_test_expire_syn_rcvd(9310, 10000u);
    net_socket_tick_all();
    EXPECT_EQ(net_test_syn_rcvd_seq(9310, sport), 0u);
  }
  EXPECT_EQ(net_test_rx_standby_count(), standby_init);

  /* 25th inbound connection after 24 aborted/timed-out SYNs must still succeed */
  build_remote_tcp_pkt(pkt, peer, local, 53200, 9310, 3000, 0,
                       0x02, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  uint32_t ok_seq = net_test_syn_rcvd_seq(9310, 53200);
  ASSERT(ok_seq != 0);
  build_remote_tcp_pkt(pkt, peer, local, 53200, 9310, 3001, ok_seq,
                       0x10, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  struct socket_pcb *acc = NULL;
  EXPECT_EQ(net_socket_accept(lp, &acc), 0);
  ASSERT(acc != NULL);

  /* TCP keepalive sockopts + idle probe + timeout */
  int one = 1, kidle = 2, kintvl = 1, kcnt = 2, vgot = 0, vlen = (int)sizeof(int);
  EXPECT_EQ(net_socket_setsockopt(acc, K_SOL_SOCKET, 9 /* SO_KEEPALIVE */, &one, 4), 0);
  EXPECT_EQ(net_socket_setsockopt(acc, K_IPPROTO_TCP, 4 /* TCP_KEEPIDLE */, &kidle, 4), 0);
  EXPECT_EQ(net_socket_setsockopt(acc, K_IPPROTO_TCP, 5 /* TCP_KEEPINTVL */, &kintvl, 4), 0);
  EXPECT_EQ(net_socket_setsockopt(acc, K_IPPROTO_TCP, 6 /* TCP_KEEPCNT */, &kcnt, 4), 0);
  EXPECT_EQ(net_socket_getsockopt(acc, K_IPPROTO_TCP, 4, &vgot, &vlen), 0);
  EXPECT_EQ(vgot, 2);
  acc->tcp_last_rx_ms = timer_get_ms() - 3000u;
  net_socket_tick(acc);
  EXPECT_EQ(acc->tcp_ka_probes, 1u);
  acc->tcp_ka_last_ms = timer_get_ms() - 1500u;
  net_socket_tick(acc);
  EXPECT_EQ(acc->tcp_ka_probes, 2u);
  acc->tcp_ka_last_ms = timer_get_ms() - 1500u;
  net_socket_tick(acc);
  EXPECT_EQ(acc->state, SOCKET_CLOSED);
  EXPECT_EQ(acc->connect_err, ETIMEDOUT);
  net_socket_close(acc);
  net_socket_close(lp);
  EXPECT_EQ(net_sockets_in_use(), base_in_use);
  EXPECT_EQ(frame_free_count(), base_free);

  /* 2. ISR PCB slab reservation when exactly 16 live PCBs fill slab 0 */
  int need_fill = 16 - ((base_in_use + 1) % 16);
  if (need_fill == 16) need_fill = 0;
  struct socket_pcb *fillers[16];
  int nfill = 0;
  for (int i = 0; i < need_fill; i++) {
    fillers[i] = net_socket_create(IP_PROTO_UDP);
    ASSERT(fillers[i] != NULL);
    nfill++;
  }
  struct socket_pcb *lp2 = net_socket_create(IP_PROTO_TCP);
  ASSERT(lp2 != NULL);
  EXPECT_EQ(net_socket_bind(lp2, 0, 9311), 0);
  EXPECT_EQ(net_socket_listen(lp2, 8), 0);
  ASSERT(net_test_free_slab_slots() >= 16);

  /* Two back-to-back remote handshakes succeed even while slab 0 is 16/16 full */
  for (int r = 0; r < 2; r++) {
    uint16_t sport = (uint16_t)(53300u + r);
    build_remote_tcp_pkt(pkt, peer, local, sport, 9311, 4000u + (uint32_t)r, 0,
                         0x02, 65535, NULL, 0, NULL, 0, &plen);
    net_rx_packet(pkt, plen);
    uint32_t sseq = net_test_syn_rcvd_seq(9311, sport);
    ASSERT(sseq != 0);
    build_remote_tcp_pkt(pkt, peer, local, sport, 9311, 4001u + (uint32_t)r, sseq,
                         0x10, 65535, NULL, 0, NULL, 0, &plen);
    net_rx_packet(pkt, plen);
    struct socket_pcb *ch = NULL;
    EXPECT_EQ(net_socket_accept(lp2, &ch), 0);
    ASSERT(ch != NULL);
    net_socket_close(ch);
    /* Spare slab stays reserved while listener is active */
    ASSERT(net_test_free_slab_slots() >= 16);
  }
  net_socket_close(lp2);
  for (int i = 0; i < nfill; i++) net_socket_close(fillers[i]);
  EXPECT_EQ(net_sockets_in_use(), base_in_use);
  EXPECT_EQ(frame_free_count(), base_free);

  /* 3. Contiguous buffer allocation fallback (hbrdpd 1 MiB SO_SNDBUF under fragmentation) */
  net_test_set_max_contig_frames(4); /* max 16 KiB contiguous */
  struct socket_pcb *lp3 = net_socket_create(IP_PROTO_TCP);
  ASSERT(lp3 != NULL);
  EXPECT_EQ(lp3->rx_buf_size, 16384u);
  int big_snd = 1024 * 1024;
  int big_rcv = 256 * 1024;
  EXPECT_EQ(net_socket_setsockopt(lp3, K_SOL_SOCKET, 7 /* SO_SNDBUF */, &big_snd, 4), 0);
  EXPECT_EQ(net_socket_setsockopt(lp3, K_SOL_SOCKET, 8 /* SO_RCVBUF */, &big_rcv, 4), 0);
  EXPECT_EQ(net_socket_bind(lp3, 0, 9312), 0);
  EXPECT_EQ(net_socket_listen(lp3, 4), 0);
  ASSERT(net_test_rx_standby_count() >= 4);

  build_remote_tcp_pkt(pkt, peer, local, 53400, 9312, 5000, 0,
                       0x02, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  uint32_t fseq = net_test_syn_rcvd_seq(9312, 53400);
  ASSERT(fseq != 0);
  build_remote_tcp_pkt(pkt, peer, local, 53400, 9312, 5001, fseq,
                       0x10, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  struct socket_pcb *fsp = NULL;
  EXPECT_EQ(net_socket_accept(lp3, &fsp), 0);
  ASSERT(fsp != NULL);
  ASSERT(fsp->tx_buf != NULL);
  EXPECT_EQ(fsp->tx_buf_size, 16384u);
  EXPECT_EQ(net_socket_send(fsp, "hello", 5), 5);
  build_remote_tcp_pkt(pkt, peer, local, 53400, 9312, 5001, fseq + 5u,
                       0x10, 65535, NULL, 0, NULL, 0, &plen);
  net_rx_packet(pkt, plen);
  net_socket_close(fsp);
  net_socket_close(lp3);
  net_test_set_max_contig_frames(0);
  EXPECT_EQ(net_sockets_in_use(), base_in_use);
  EXPECT_EQ(frame_free_count(), base_free);

  /* 4. DHCP hijack rejection (chaddr + BOUND state) & Option 51/58/59 + T1/T2 */
  uint8_t my_mac[6], other_mac[6];
  virtio_net_get_mac(my_mac);
  for (int i = 0; i < 6; i++) other_mac[i] = my_mac[i];
  other_mac[5] ^= 0x5Au;

  uint8_t dhcp_pkt[600];
  uint32_t dlen = 0;
  uint32_t orig_ip = 0x0F02000Au;  /* 10.0.2.15 */
  uint32_t srv_ip  = 0x0202000Au;  /* 10.0.2.2 */
  uint32_t evil_ip = 0x6302000Au;  /* 10.0.2.99 */
  uint32_t good_ip = 0x1402000Au;  /* 10.0.2.20 */
  net_set_ip(orig_ip, 0x00FFFFFFu, srv_ip);

  /* Mismatched chaddr must be ignored even in SELECTING with matching XID */
  dhcp_test_reset(1 /* SELECTING */, 0xCAFEBABEu, orig_ip, srv_ip, 3600000ULL);
  uint8_t offer_opts[] = { 53, 1, 2, 54, 4, 10, 0, 2, 2, 255 };
  build_test_dhcp_reply(dhcp_pkt, &dlen, srv_ip, evil_ip, 0xCAFEBABEu,
                        other_mac, offer_opts, sizeof(offer_opts));
  dhcp_rx(dhcp_pkt, dlen);
  EXPECT_EQ(dhcp_test_get_state(), 1);
  EXPECT_EQ(net_get_ip(), orig_ip);

  /* Unsolicited ACK/OFFER while BOUND must be ignored even with matching MAC+XID */
  dhcp_test_reset(3 /* BOUND */, 0xCAFEBABEu, orig_ip, srv_ip, 3600000ULL);
  uint8_t ack_evil_opts[] = { 53, 1, 5, 1, 4, 255, 255, 255, 0, 3, 4, 10, 0, 2, 2, 255 };
  build_test_dhcp_reply(dhcp_pkt, &dlen, srv_ip, evil_ip, 0xCAFEBABEu,
                        my_mac, ack_evil_opts, sizeof(ack_evil_opts));
  dhcp_rx(dhcp_pkt, dlen);
  EXPECT_EQ(dhcp_test_get_state(), 3);
  EXPECT_EQ(net_get_ip(), orig_ip);

  /* Valid ACK in REQUESTING parses Option 51/58/59 (3600s / 1800s / 3150s) */
  dhcp_test_reset(2 /* REQUESTING */, 0x13572468u, orig_ip, srv_ip, 86400000ULL);
  uint8_t ack_good_opts[] = {
    53, 1, 5,
    1, 4, 255, 255, 255, 0,
    3, 4, 10, 0, 2, 2,
    54, 4, 10, 0, 2, 2,
    51, 4, 0, 0, 0x0E, 0x10, /* 3600s */
    58, 4, 0, 0, 0x07, 0x08, /* 1800s */
    59, 4, 0, 0, 0x0C, 0x4E, /* 3150s */
    255
  };
  build_test_dhcp_reply(dhcp_pkt, &dlen, srv_ip, good_ip, 0x13572468u,
                        my_mac, ack_good_opts, sizeof(ack_good_opts));
  dhcp_rx(dhcp_pkt, dlen);
  EXPECT_EQ(dhcp_test_get_state(), 3);
  EXPECT_EQ(net_get_ip(), good_ip);
  EXPECT_EQ(dhcp_test_get_lease_ms(), 3600000ULL);
  EXPECT_EQ(dhcp_test_get_t1_ms(), 1800000ULL);
  EXPECT_EQ(dhcp_test_get_t2_ms(), 3150000ULL);

  /* Short lease (<60s) clamps to 60s and derives T1=30s, T2=52s; truncated opt safe */
  dhcp_test_reset(4 /* RENEWING */, 0x24681357u, good_ip, srv_ip, 3600000ULL);
  uint8_t ack_short_opts[] = {
    53, 1, 5,
    51, 4, 0, 0, 0, 10, /* 10s -> clamped to 60s */
    99, 200             /* intentionally truncated option */
  };
  build_test_dhcp_reply(dhcp_pkt, &dlen, srv_ip, good_ip, 0x24681357u,
                        my_mac, ack_short_opts, sizeof(ack_short_opts));
  dhcp_rx(dhcp_pkt, dlen);
  EXPECT_EQ(dhcp_test_get_state(), 3);
  EXPECT_EQ(dhcp_test_get_lease_ms(), 60000ULL);
  EXPECT_EQ(dhcp_test_get_t1_ms(), 30000ULL);
  EXPECT_EQ(dhcp_test_get_t2_ms(), 52000ULL);

  /* T1 -> RENEWING -> T2 -> REBINDING -> Expiry -> SELECTING transitions */
  uint64_t t_base = timer_get_ms();
  dhcp_test_tick(t_base + 31000ULL);
  EXPECT_EQ(dhcp_test_get_state(), 4 /* RENEWING */);
  dhcp_test_tick(t_base + 53000ULL);
  EXPECT_EQ(dhcp_test_get_state(), 5 /* REBINDING */);
  dhcp_test_tick(t_base + 61000ULL);
  EXPECT_EQ(dhcp_test_get_state(), 1 /* SELECTING */);

  EXPECT_EQ(frame_free_count(), base_free);
  net_test_set_tx_suppress(0);
  net_set_ip(0x0F02000Au, 0x00FFFFFFu, 0x0202000Au);
}

void net_test_suite(void) {
  uart_puts("Running net stack tests...\n");
  net_test();
  test_net_socket_fd_table();
  test_net_connect_state();
  test_net_select_engine();
  test_net_getrandom();
  test_net_ether_padding();
  test_net_ipv4_reassembly();
  test_net_arp_cache_lru();
  test_net_remote_bind_listen_accept();
  test_net_windowed_tx_and_teardown();
  test_net_dynamic_slab_and_zero_leak();
  test_net_cc_reno_cubic_and_ooo();
  test_net_ipv6_ndp_icmpv6_dualstack();
  test_net_nonblock_close_drain();
  test_net_long_uptime_standby_slab_fallback_dhcp();
}

#endif
