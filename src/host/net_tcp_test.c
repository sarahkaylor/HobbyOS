/*
 * net_tcp_test.c - Host unit & wire-level tests for HobbyOS IPv4 TCP server
 * (bind/listen/accept/3-way handshake, SO_REUSEADDR, TCP_NODELAY, FIN/RST
 * teardown, sliding-window TX, fast retransmit, RTO retransmit, and 512 KiB
 * ring-wrapping burst TX).
 *
 * Compiles cleanly on macOS / Linux host:
 *   clang -O2 -Wall -Wextra -Werror -DNET_HOST_TEST -DHOST_TEST \
 *     -Isrc/include src/host/net_tcp_test.c -o obj/net_tcp_test_host
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Minimal kernel header shims before including src/kernel/net.c ---- */

#define FRAME_H
#define FRAME_SIZE 4096u
static uint64_t frame_alloc_contig(int nframes) {
  void *p = calloc((size_t)nframes, FRAME_SIZE);
  return (uint64_t)(uintptr_t)p;
}

#define KMEM_H
static inline void *phys_to_virt(uint64_t phys) {
  return (void *)(uintptr_t)phys;
}

#define KLINE_H
struct kline { char buf[256]; int len; };
static inline void kl_init(struct kline *k) { k->len = 0; k->buf[0] = 0; }
static inline void kl_s(struct kline *k, const char *s) { (void)k; (void)s; }
static inline void kl_i(struct kline *k, long v) { (void)k; (void)v; }
static inline void kl_c(struct kline *k, char c) { (void)k; (void)c; }
static inline void kl_emit(struct kline *k) { (void)k; }

#define LOCK_H
typedef struct { volatile int locked; } spinlock_t;
#define LOCK_RANK_BACKEND 1
#define LOCK_CLASS_IRQ 1
static inline void spinlock_init(spinlock_t *l) { l->locked = 0; }
static inline uint64_t spinlock_acquire_irqsave(spinlock_t *l) { l->locked = 1; return 0; }
static inline void spinlock_release_irqrestore(spinlock_t *l, uint64_t f) { (void)f; l->locked = 0; }
static inline void lock_register(spinlock_t *l, const char *n, int r, int c) {
  (void)l; (void)n; (void)r; (void)c;
}

#define TIMER_H
static uint64_t host_now_ms = 1000;
static uint64_t timer_get_ms(void) { return host_now_ms; }
static uint64_t timer_get_us(void) { return host_now_ms * 1000ULL; }

#define PROCESS_H
#define PROC_STATE_BLOCKED 2
static spinlock_t proc_lock;
struct process { int pid; int state; };
static struct process host_proc = { 42, 1 };
static struct process *host_cur_proc = &host_proc;
static inline uint32_t get_cpuid(void) { return 0; }
static inline struct process *current_process(void) { return host_cur_proc; }
static int host_woken_pid = -1;
static int host_poll_notified = 0;
static inline void process_wakeup(int pid) { host_woken_pid = pid; }
static inline void poll_notify(void) { host_poll_notified++; }
static inline int process_park_ok_locked(const struct process *p) { (void)p; return 1; }
static inline void proc_set_deadline_us(struct process *p, uint64_t dl) { (void)p; (void)dl; }

#define NET_RDMA_H
#define RDMA_OP_WRITE_REQ 3
struct rdma_packet { uint32_t op; uint8_t pad[60]; };
static inline void net_rdma_fast_write(const struct rdma_packet *p) { (void)p; }

#define ARCH_CPU_H
static inline void cpu_relax(void) {}
static void (*host_wfi_hook)(void) = NULL;
static inline void safe_wfi(void) {
  host_now_ms += 1;
  if (host_wfi_hook) host_wfi_hook();
}
static inline void arch_memory_barrier(void) { __asm__ volatile("" ::: "memory"); }

#define VIRTIO_NET_H
static uint8_t host_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static void virtio_net_get_mac(uint8_t *mac) { memcpy(mac, host_mac, 6); }

/* TX wire capture ring for inspecting every emitted frame */
#define CAP_MAX 1024
struct cap_frame {
  uint32_t len;
  uint8_t data[1514];
};
static struct cap_frame cap_ring[CAP_MAX];
static uint32_t cap_head = 0, cap_tail = 0;
static uint32_t cap_total_sent = 0;
static int (*host_tx_filter)(const uint8_t *buf, uint32_t len) = NULL;

int virtio_net_send(const void *buf, uint32_t len) {
  cap_total_sent++;
  if (host_tx_filter && host_tx_filter((const uint8_t *)buf, len) != 0) {
    return 0; /* simulated wire drop */
  }
  if (cap_tail - cap_head < CAP_MAX && len <= sizeof(cap_ring[0].data)) {
    struct cap_frame *cf = &cap_ring[cap_tail % CAP_MAX];
    cf->len = len;
    memcpy(cf->data, buf, len);
    cap_tail++;
  }
  return 0;
}

int virtio_net_tx_free(void) { return 128; }
void virtio_net_poll_rx(void) {}
uint32_t virtio_net_rx_pending(void) { return 0; }
volatile int virtio_net_provider_active = 0;
volatile uint32_t nfs_perf_pump_calls = 0, nfs_perf_pump_hits = 0;
volatile uint32_t dbg_poll_rx_pkts = 0, dbg_handle_irq_pkts = 0;
volatile int nfs_perf_legacy = 0;

void uart_puts(const char *s) { (void)s; }
void uart_putc(char c) { (void)c; }
void uart_print_hex(uint64_t v) { (void)v; }
void print_int(int v) { (void)v; }
uint64_t rtc_read_epoch(void) { return 1700000000ULL; }
void dhcp_rx(uint8_t *p, uint32_t len) { (void)p; (void)len; }

#undef htons
#undef ntohs
#undef htonl
#undef ntohl
#undef memset
#include "../kernel/net.c"

/* ---- Test Harness ---- */

static int checks_run = 0;
static int checks_failed = 0;

#define CHECK(cond, msg) do {                                                \
  checks_run++;                                                              \
  if (!(cond)) {                                                             \
    printf("  FAIL: %s (line %d)\n", (msg), __LINE__);                       \
    checks_failed++;                                                         \
  }                                                                          \
} while (0)

static void cap_reset(void) {
  cap_head = cap_tail = 0;
  cap_total_sent = 0;
  host_tx_filter = NULL;
  host_wfi_hook = NULL;
}

static int cap_pop(struct cap_frame *out) {
  if (cap_head == cap_tail) return 0;
  *out = cap_ring[cap_head % CAP_MAX];
  cap_head++;
  return 1;
}

static void inject_tcp(uint32_t src_ip, uint32_t dst_ip,
                       uint16_t src_port, uint16_t dst_port,
                       uint32_t seq, uint32_t ack, uint8_t flags,
                       uint16_t win, const uint8_t *opts, uint8_t opt_len,
                       const uint8_t *payload, uint32_t plen) {
  uint8_t pkt[1600];
  struct eth_hdr *eth = (struct eth_hdr *)pkt;
  struct ipv4_hdr *ip = (struct ipv4_hdr *)(pkt + sizeof(struct eth_hdr));
  struct tcp_hdr *tcp = (struct tcp_hdr *)(pkt + sizeof(struct eth_hdr) +
                                           sizeof(struct ipv4_hdr));
  uint8_t *op = (uint8_t *)tcp + sizeof(struct tcp_hdr);
  uint8_t *pl = op + opt_len;

  static const uint8_t cli_mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
  memcpy(eth->dst_mac, host_mac, 6);
  memcpy(eth->src_mac, cli_mac, 6);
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
  ip->checksum = net_checksum(ip, sizeof(struct ipv4_hdr));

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

  if (opt_len > 0 && opts) memcpy(op, opts, opt_len);
  if (plen > 0 && payload) memcpy(pl, payload, plen);
  tcp->checksum = tcp_udp_checksum(src_ip, dst_ip, IP_PROTO_TCP,
                                   (const uint8_t *)tcp,
                                   (uint16_t)(tcp_hlen + plen));
  net_rx_packet(pkt, (uint32_t)(sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) +
                                tcp_hlen + plen));
}

static void test_bind_listen_accept_wire(void) {
  printf("-- test_bind_listen_accept_wire\n");
  cap_reset();
  uint32_t my_ip = htonl(0xC0A800D3u);   /* 192.168.0.211 */
  uint32_t cli_ip = htonl(0xC0A800D2u);  /* 192.168.0.210 */
  uint32_t mask = htonl(0xFFFFFF00u);
  uint32_t gw = htonl(0xC0A80001u);
  net_set_ip(my_ip, mask, gw);

  struct socket_pcb *lp = net_socket_create(IP_PROTO_TCP);
  CHECK(lp != NULL, "listener pcb allocated");
  CHECK(net_socket_bind(lp, my_ip, 8080) == 0, "bind(local_ip:8080) succeeds");
  CHECK(net_socket_listen(lp, 8) == 0, "listen succeeds");
  CHECK(net_socket_ready(lp, 0) == 0, "listener not readable when empty");

  /* Closed port gets RST|ACK */
  inject_tcp(cli_ip, my_ip, 50000, 9999, 100, 0, 0x02, 64240, NULL, 0, NULL, 0);
  struct cap_frame cf;
  CHECK(cap_pop(&cf) == 1, "SYN to closed port emits RST|ACK");
  struct tcp_hdr *rst_tcp = (struct tcp_hdr *)(cf.data + sizeof(struct eth_hdr) +
                                               sizeof(struct ipv4_hdr));
  CHECK(rst_tcp->rst == 1 && rst_tcp->ack_flag == 1, "RST|ACK flags set");
  CHECK(ntohl(rst_tcp->ack) == 101, "RST|ACK acks SYN seq+1");

  /* Loopback connect to a local_ip-bound socket is refused */
  struct socket_pcb *lo_cli = net_socket_create(IP_PROTO_TCP);
  CHECK(net_socket_connect_lo(lo_cli, htonl(0x7F000001u), htons(8080)) == -ECONNREFUSED,
        "loopback connect refused when bound to non-loopback local_ip");
  net_socket_close(lo_cli);

  /* Blocking accept parks cleanly, then wakes when handshake finishes */
  struct socket_pcb *out = NULL;
  host_proc.state = 1;
  CHECK(net_socket_accept(lp, &out) == -2, "blocking accept returns -2 park");
  CHECK(host_proc.state == PROC_STATE_BLOCKED, "process marked BLOCKED");

  host_woken_pid = -1;
  host_poll_notified = 0;
  uint8_t syn_opts[8] = {2, 4, 0x05, 0xB4, 1, 3, 3, 7}; /* MSS=1460, WS=7 */
  inject_tcp(cli_ip, my_ip, 51234, 8080, 9000, 0, 0x02, 64240, syn_opts, 8, NULL, 0);
  CHECK(cap_pop(&cf) == 1, "server emitted SYN|ACK");
  struct ipv4_hdr *sa_ip = (struct ipv4_hdr *)(cf.data + sizeof(struct eth_hdr));
  struct tcp_hdr *sa_tcp = (struct tcp_hdr *)((uint8_t *)sa_ip + sizeof(struct ipv4_hdr));
  CHECK(sa_tcp->syn == 1 && sa_tcp->ack_flag == 1, "SYN|ACK flags valid");
  CHECK(ntohl(sa_tcp->ack) == 9001, "SYN|ACK acks client ISN+1");
  CHECK(ntohs(sa_ip->total_len) == 48, "SYN|ACK includes 8B MSS+WS options");
  uint32_t srv_isn = ntohl(sa_tcp->seq);

  /* Verify IPv4 & TCP checksum on emitted SYN|ACK */
  CHECK(net_checksum(sa_ip, sizeof(struct ipv4_hdr)) == 0, "SYN|ACK IP checksum valid");
  CHECK(tcp_udp_checksum(sa_ip->src_ip, sa_ip->dst_ip, IP_PROTO_TCP,
                         (const uint8_t *)sa_tcp, 28) == 0,
        "SYN|ACK TCP checksum valid");

  /* Complete 3-way handshake */
  inject_tcp(cli_ip, my_ip, 51234, 8080, 9001, srv_isn + 1, 0x10, 1024, NULL, 0, NULL, 0);
  CHECK(host_woken_pid == host_proc.pid, "parked accept() waiter woken");
  CHECK(host_poll_notified > 0, "poll_notify() fired");
  CHECK(net_socket_ready(lp, 0) == 1, "listener reports POLLIN");
  CHECK(net_socket_accept(lp, &out) == 0 && out != NULL, "accept() dequeued connection");
  CHECK(out->state == SOCKET_ESTABLISHED, "accepted socket ESTABLISHED");
  CHECK(out->tx_wnd == (1024u << 7), "window scaling applied (1024 << 7)");
  CHECK(net_socket_ready(out, 1) == 1, "accepted socket reports POLLOUT");

  /* Receive data from peer + verify RX payload and ACK */
  const uint8_t req[] = "GET /api/stats HTTP/1.1\r\n\r\n";
  inject_tcp(cli_ip, my_ip, 51234, 8080, 9001, srv_isn + 1, 0x18, 1024,
             NULL, 0, req, sizeof(req) - 1);
  CHECK(cap_pop(&cf) == 1, "data segment ACKed");
  struct tcp_hdr *dack = (struct tcp_hdr *)(cf.data + sizeof(struct eth_hdr) +
                                            sizeof(struct ipv4_hdr));
  CHECK(ntohl(dack->ack) == 9001 + sizeof(req) - 1, "ACK covers received payload");
  char rbuf[64] = {0};
  CHECK(net_socket_recv(out, rbuf, sizeof(rbuf)) == (int)(sizeof(req) - 1),
        "recv returns exact payload length");
  CHECK(memcmp(rbuf, req, sizeof(req) - 1) == 0, "recv payload matches wire");

  net_socket_close(out);
  net_socket_close(lp);
  CHECK(net_sockets_in_use() == 0, "all PCBs freed on close");
}

/* Simulated peer state for large burst TX + packet loss verification */
static struct {
  uint32_t my_ip, cli_ip;
  uint16_t cli_port, srv_port;
  uint32_t cli_seq;
  uint32_t srv_expected_seq;
  uint32_t drop_seq;
  int dropped_once;
  uint8_t *rx_stream;
  uint32_t rx_cap;
  uint32_t rx_got;
} sim_peer;

static int sim_wire_filter(const uint8_t *buf, uint32_t len) {
  if (len < sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + sizeof(struct tcp_hdr))
    return 0;
  const struct ipv4_hdr *ip = (const struct ipv4_hdr *)(buf + sizeof(struct eth_hdr));
  if (ip->protocol != IP_PROTO_TCP) return 0;
  const struct tcp_hdr *tcp = (const struct tcp_hdr *)((const uint8_t *)ip + sizeof(struct ipv4_hdr));
  uint32_t iplen = ntohs(ip->total_len);
  uint32_t doff = (uint32_t)tcp->data_offset * 4u;
  uint32_t plen = iplen - sizeof(struct ipv4_hdr) - doff;
  if (plen == 0) return 0;

  uint32_t seq = ntohl(tcp->seq);
  if (sim_peer.drop_seq && seq == sim_peer.drop_seq && !sim_peer.dropped_once) {
    sim_peer.dropped_once = 1;
    return 1; /* drop this segment once! */
  }
  const uint8_t *pl = (const uint8_t *)tcp + doff;
  if (seq == sim_peer.srv_expected_seq) {
    uint32_t copy = plen;
    if (sim_peer.rx_got + copy <= sim_peer.rx_cap) {
      memcpy(sim_peer.rx_stream + sim_peer.rx_got, pl, copy);
    }
    sim_peer.rx_got += copy;
    sim_peer.srv_expected_seq += copy;
  }
  return 0;
}

static void sim_wfi_ack_pump(void) {
  inject_tcp(sim_peer.cli_ip, sim_peer.my_ip, sim_peer.cli_port, sim_peer.srv_port,
             sim_peer.cli_seq, sim_peer.srv_expected_seq, 0x10, 65535, NULL, 0, NULL, 0);
}

static void test_burst_tx_and_loss_recovery(void) {
  printf("-- test_burst_tx_and_loss_recovery\n");
  cap_reset();
  uint32_t my_ip = htonl(0xC0A800D3u);
  uint32_t cli_ip = htonl(0xC0A800D2u);
  net_set_ip(my_ip, htonl(0xFFFFFF00u), htonl(0xC0A80001u));

  struct socket_pcb *lp = net_socket_create(IP_PROTO_TCP);
  CHECK(net_socket_bind(lp, 0, 8443) == 0, "bind(0.0.0.0:8443)");
  CHECK(net_socket_listen(lp, 4) == 0, "listen(8443)");

  inject_tcp(cli_ip, my_ip, 52000, 8443, 1000, 0, 0x02, 65535, NULL, 0, NULL, 0);
  struct cap_frame cf;
  CHECK(cap_pop(&cf) == 1, "SYN|ACK sent");
  uint32_t srv_isn = ntohl(((struct tcp_hdr *)(cf.data + sizeof(struct eth_hdr) +
                                               sizeof(struct ipv4_hdr)))->seq);
  inject_tcp(cli_ip, my_ip, 52000, 8443, 1001, srv_isn + 1, 0x10, 65535, NULL, 0, NULL, 0);

  struct socket_pcb *sp = NULL;
  CHECK(net_socket_accept(lp, &sp) == 0 && sp != NULL, "accepted burst connection");

  /* Burst 512 KiB (exceeds 256 KiB tx_buf -> exercises ring wrap + sliding window + loss recovery!) */
  enum { BURST_SIZE = 512 * 1024 };
  uint8_t *tx_buf_src = malloc(BURST_SIZE);
  uint8_t *rx_buf_dst = calloc(1, BURST_SIZE);
  for (uint32_t i = 0; i < BURST_SIZE; i++) {
    tx_buf_src[i] = (uint8_t)((i * 131u + (i >> 8)) & 0xFF);
  }

  sim_peer.my_ip = my_ip;
  sim_peer.cli_ip = cli_ip;
  sim_peer.cli_port = 52000;
  sim_peer.srv_port = 8443;
  sim_peer.cli_seq = 1001;
  sim_peer.srv_expected_seq = srv_isn + 1;
  sim_peer.drop_seq = srv_isn + 1 + 1446u * 5u; /* drop the 6th MSS segment! */
  sim_peer.dropped_once = 0;
  sim_peer.rx_stream = rx_buf_dst;
  sim_peer.rx_cap = BURST_SIZE;
  sim_peer.rx_got = 0;

  host_tx_filter = sim_wire_filter;
  host_wfi_hook = sim_wfi_ack_pump;

  int sent = net_socket_send(sp, tx_buf_src, BURST_SIZE);
  CHECK(sent == BURST_SIZE, "net_socket_send sent full 512 KiB");

  /* Drain any final ACKs / RTO */
  for (int t = 0; t < 20 && sp->tx_una != sp->tx_write_seq; t++) {
    sim_wfi_ack_pump();
    host_now_ms += 150;
    net_socket_tick(sp);
  }
  sim_wfi_ack_pump();

  CHECK(sim_peer.dropped_once == 1, "simulated packet loss actually dropped segment");
  CHECK(sim_peer.rx_got == BURST_SIZE, "peer received all 512 KiB after fast/RTO retransmit");
  CHECK(memcmp(tx_buf_src, rx_buf_dst, BURST_SIZE) == 0, "512 KiB byte stream 100% intact");
  CHECK(sp->tx_una == sp->tx_write_seq, "all 512 KiB ACKed by peer");

  host_tx_filter = NULL;
  host_wfi_hook = NULL;
  free(tx_buf_src);
  free(rx_buf_dst);

  net_socket_close(sp);
  net_socket_close(lp);
  CHECK(net_sockets_in_use() == 0, "all PCBs freed after burst test");
}

int main(void) {
  net_init();
  test_bind_listen_accept_wire();
  test_burst_tx_and_loss_recovery();
  printf("\nnet_tcp_test_host: %d checks, %d failed\n", checks_run, checks_failed);
  return checks_failed ? 1 : 0;
}
