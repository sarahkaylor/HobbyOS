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
struct host_frame_blk {
  uint64_t base;
  uint32_t nframes;
  uint32_t rem;
};
#define HOST_BLK_MAX 8192
static struct host_frame_blk host_blks[HOST_BLK_MAX];
static uint32_t host_frames_live = 0;

static uint64_t frame_alloc_contig(int nframes) {
  if (nframes <= 0) return 0;
  void *p = calloc((size_t)nframes, FRAME_SIZE);
  if (!p) return 0;
  uint64_t addr = (uint64_t)(uintptr_t)p;
  for (int i = 0; i < HOST_BLK_MAX; i++) {
    if (host_blks[i].rem == 0) {
      host_blks[i].base = addr;
      host_blks[i].nframes = (uint32_t)nframes;
      host_blks[i].rem = (uint32_t)nframes;
      host_frames_live += (uint32_t)nframes;
      return addr;
    }
  }
  free(p);
  return 0;
}

static void frame_free(uint64_t phys) {
  for (int i = 0; i < HOST_BLK_MAX; i++) {
    if (host_blks[i].rem > 0) {
      uint64_t lo = host_blks[i].base;
      uint64_t hi = lo + (uint64_t)host_blks[i].nframes * FRAME_SIZE;
      if (phys >= lo && phys < hi) {
        host_blks[i].rem--;
        host_frames_live--;
        if (host_blks[i].rem == 0) {
          free((void *)(uintptr_t)host_blks[i].base);
          host_blks[i].base = 0;
          host_blks[i].nframes = 0;
        }
        return;
      }
    }
  }
}

#define KMEM_H
static inline void *phys_to_virt(uint64_t phys) {
  return (void *)(uintptr_t)phys;
}

#define KLINE_H
struct kline { char buf[256]; int len; };
__attribute__((unused)) static inline void kl_init(struct kline *k) { k->len = 0; k->buf[0] = 0; }
__attribute__((unused)) static inline void kl_s(struct kline *k, const char *s) { (void)k; (void)s; }
__attribute__((unused)) static inline void kl_i(struct kline *k, long v) { (void)k; (void)v; }
__attribute__((unused)) static inline void kl_c(struct kline *k, char c) { (void)k; (void)c; }
__attribute__((unused)) static inline void kl_emit(struct kline *k) { (void)k; }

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
static const void *host_last_poll_obj = NULL;
static inline void process_wakeup(int pid) { host_woken_pid = pid; }
__attribute__((unused)) static inline void poll_notify(void) { host_last_poll_obj = NULL; host_poll_notified++; }
static inline void poll_notify_obj(const void *obj) { host_last_poll_obj = obj; host_poll_notified++; }
static inline int process_park_ok_locked(const struct process *p) { (void)p; return 1; }
static inline void proc_set_deadline_us(struct process *p, uint64_t dl) { (void)p; (void)dl; }

#define NET_RDMA_H
#define RDMA_OP_WRITE_REQ 3
struct rdma_packet { uint32_t op; uint8_t pad[60]; };
__attribute__((unused)) static int g_rdma_active = 0;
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
  host_last_poll_obj = NULL;
  inject_tcp(cli_ip, my_ip, 51234, 8080, 9001, srv_isn + 1, 0x10, 1024, NULL, 0, NULL, 0);
  CHECK(host_woken_pid == host_proc.pid, "parked accept() waiter woken");
  CHECK(host_poll_notified > 0, "poll_notify_obj() fired");
  CHECK(host_last_poll_obj == lp, "accept readiness notified listener PCB key");
  CHECK(net_socket_ready(lp, 0) == 1, "listener reports POLLIN");
  CHECK(net_socket_accept(lp, &out) == 0 && out != NULL, "accept() dequeued connection");
  CHECK(out->state == SOCKET_ESTABLISHED, "accepted socket ESTABLISHED");
  CHECK(out->tx_wnd == (1024u << 7), "window scaling applied (1024 << 7)");
  CHECK(net_socket_ready(out, 1) == 1, "accepted socket reports POLLOUT");

  /* Receive data from peer + verify RX payload and ACK */
  const uint8_t req[] = "GET /api/stats HTTP/1.1\r\n\r\n";
  host_last_poll_obj = NULL;
  inject_tcp(cli_ip, my_ip, 51234, 8080, 9001, srv_isn + 1, 0x18, 1024,
             NULL, 0, req, sizeof(req) - 1);
  CHECK(host_last_poll_obj == out, "RX data notified connection PCB key");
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

  /* Drain any final ACKs (10ms RTT ticks so spurious RTOs don't fire every ACK) */
  for (int t = 0; t < 128 && sp->tx_una != sp->tx_write_seq; t++) {
    sim_wfi_ack_pump();
    host_now_ms += 10;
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

static void test_dynamic_socket_scaling_and_zero_leak(void) {
  printf("-- test_dynamic_socket_scaling_and_zero_leak\n");
  cap_reset();
  CHECK(host_frames_live == 0, "0 frame allocations before first socket");
  CHECK(net_sockets_in_use() == 0, "0 sockets in use initially");

  /* Scale to MAX_SOCKETS (64 on arm64, 256 on x86_64) simultaneously */
  struct socket_pcb *pcbs[MAX_SOCKETS];
  for (int i = 0; i < MAX_SOCKETS; i++) {
    int proto = (i & 1) ? IP_PROTO_UDP : IP_PROTO_TCP;
    pcbs[i] = net_socket_create(proto);
    if (!pcbs[i]) {
      CHECK(0, "allocated MAX_SOCKETS pcbs");
      break;
    }
    if (proto == IP_PROTO_UDP) {
      CHECK(pcbs[i]->tx_buf == NULL && pcbs[i]->tx_buf_size == 0, "UDP skips tx_buf");
    }
    CHECK(pcbs[i]->rx_buf != NULL && pcbs[i]->rx_buf_size == NET_DEFAULT_RX_BUF,
          "default 64 KiB rx_buf");
  }
  CHECK(net_sockets_in_use() == MAX_SOCKETS, "all MAX_SOCKETS active");
  CHECK(net_socket_create(IP_PROTO_TCP) == NULL, "MAX_SOCKETS+1 returns NULL");

  /* Listeners skip tx_buf */
  CHECK(net_socket_bind(pcbs[0], 0, 9100) == 0, "bind listener 9100");
  CHECK(net_socket_listen(pcbs[0], 4) == 0, "listen 9100");
  CHECK(pcbs[0]->tx_buf == NULL && pcbs[0]->rx_buf == NULL, "listener frees rx/tx bufs");

  /* SO_RCVBUF / SO_SNDBUF clamp [4096, 4 MiB] and resize */
  int v = 512;
  int vlen = (int)sizeof(v);
  CHECK(net_socket_setsockopt(pcbs[2], NET_SOL_SOCKET, NET_SO_RCVBUF, &v, 4) == 0, "SO_RCVBUF min clamp");
  CHECK(net_socket_getsockopt(pcbs[2], NET_SOL_SOCKET, NET_SO_RCVBUF, &v, &vlen) == 0 && v == 4096,
        "SO_RCVBUF clamped to 4096");
  v = 16 * 1024 * 1024;
  CHECK(net_socket_setsockopt(pcbs[2], NET_SOL_SOCKET, NET_SO_RCVBUF, &v, 4) == 0, "SO_RCVBUF max clamp");
  CHECK(net_socket_getsockopt(pcbs[2], NET_SOL_SOCKET, NET_SO_RCVBUF, &v, &vlen) == 0 &&
        v == (int)NET_MAX_SOCK_BUF, "SO_RCVBUF clamped to 4 MiB");

  v = 128 * 1024;
  CHECK(net_socket_setsockopt(pcbs[2], NET_SOL_SOCKET, NET_SO_SNDBUF, &v, 4) == 0, "SO_SNDBUF 128K");
  CHECK(net_socket_getsockopt(pcbs[2], NET_SOL_SOCKET, NET_SO_SNDBUF, &v, &vlen) == 0 &&
        v == 128 * 1024, "SO_SNDBUF reports 128K");

  /* RDMA port 7777 & NFS port 2049 auto-preserve 4 MiB RX ring */
  CHECK(net_socket_connect_start(pcbs[1], htonl(0x0A000202u), 2049) == 0, "NFS UDP connect");
  CHECK(pcbs[1]->rx_buf_size == SOCKET_RX_BUF_SIZE, "NFS UDP auto-preserved 4 MiB RX");
  CHECK(net_socket_set_bufsize(pcbs[3], 64 * 1024, 0) == 0, "net_socket_set_bufsize 64K");
  CHECK(net_socket_sendto(pcbs[3], "rdma", 4, htonl(0x0A000210u), 7777) == 4, "RDMA UDP sendto 7777");
  CHECK(pcbs[3]->rx_buf_size == SOCKET_RX_BUF_SIZE, "RDMA port 7777 auto-preserved 4 MiB RX");

  for (int i = 0; i < MAX_SOCKETS; i++) {
    net_socket_close(pcbs[i]);
  }
  CHECK(net_sockets_in_use() == 0, "0 sockets in use after closing all");
  CHECK(host_frames_live == 0, "0 frame leaks after closing MAX_SOCKETS");

  /* Churn >64 create/close cycles */
  for (int c = 0; c < 128; c++) {
    struct socket_pcb *p = net_socket_create(IP_PROTO_TCP);
    CHECK(p != NULL, "churn socket created");
    net_socket_close(p);
  }
  CHECK(host_frames_live == 0, "0 frame leaks after 128 churn cycles");
}

static void test_congestion_control_reno_cubic_rtt(void) {
  printf("-- test_congestion_control_reno_cubic_rtt\n");
  cap_reset();
  CHECK(icbrt64(0) == 0 && icbrt64(1) == 1 && icbrt64(7) == 1 && icbrt64(8) == 2 &&
        icbrt64(27) == 3 && icbrt64(1000000000ULL) == 1000ULL &&
        icbrt64(~0ULL) == 2642245ULL,
        "icbrt64 exact across boundary values");

  uint32_t my_ip = htonl(0xC0A800D3u);
  uint32_t cli_ip = htonl(0xC0A800D2u);
  net_set_ip(my_ip, htonl(0xFFFFFF00u), htonl(0xC0A80001u));

  struct socket_pcb *lp = net_socket_create(IP_PROTO_TCP);
  CHECK(net_socket_bind(lp, 0, 9200) == 0, "bind 9200");
  CHECK(net_socket_listen(lp, 4) == 0, "listen 9200");

  /* Test TCP_CONGESTION default cubic, switch to reno, reject invalid */
  char algo[16] = {0};
  int alen = (int)sizeof(algo);
  CHECK(net_socket_getsockopt(lp, NET_IPPROTO_TCP, NET_TCP_CONGESTION, algo, &alen) == 0 &&
        strcmp(algo, "cubic") == 0, "default cc_algo is cubic");
  CHECK(net_socket_setsockopt(lp, NET_IPPROTO_TCP, NET_TCP_CONGESTION, "reno", 4) == 0,
        "set TCP_CONGESTION=reno");
  alen = (int)sizeof(algo);
  CHECK(net_socket_getsockopt(lp, NET_IPPROTO_TCP, NET_TCP_CONGESTION, algo, &alen) == 0 &&
        strcmp(algo, "reno") == 0, "getsockopt TCP_CONGESTION=reno");
  CHECK(net_socket_setsockopt(lp, NET_IPPROTO_TCP, NET_TCP_CONGESTION, "invalid", 7) == -ENOENT,
        "invalid TCP_CONGESTION rejected with ENOENT");

  /* Establish Reno connection */
  inject_tcp(cli_ip, my_ip, 53001, 9200, 1000, 0, 0x02, 65535, NULL, 0, NULL, 0);
  struct cap_frame cf;
  CHECK(cap_pop(&cf) == 1, "SYN|ACK sent");
  uint32_t isn = ntohl(((struct tcp_hdr *)(cf.data + sizeof(struct eth_hdr) +
                                           sizeof(struct ipv4_hdr)))->seq);
  inject_tcp(cli_ip, my_ip, 53001, 9200, 1001, isn + 1, 0x10, 65535, NULL, 0, NULL, 0);
  struct socket_pcb *sp = NULL;
  CHECK(net_socket_accept(lp, &sp) == 0 && sp != NULL, "accepted reno conn");
  CHECK(sp->cwnd == 10u * TCP_MAX_PAYLOAD, "RFC 6928 IW == 10*MSS (14460)");
  CHECK(sp->cc_state == TCP_CA_OPEN && sp->cc_algo == TCP_CC_RENO, "Reno OPEN state");

  /* Send 20 KiB: initial cwnd=14460 limits initial TX to 10 segments (14460 B) */
  uint8_t buf[20 * 1024];
  memset(buf, 0x5A, sizeof(buf));
  net_socket_set_nonblock(sp, 1);
  CHECK(net_socket_send(sp, buf, sizeof(buf)) == (int)sizeof(buf), "queued 20 KiB");
  CHECK(sp->tx_nxt - sp->tx_una == 14460u, "effective window clamped by cwnd (14460)");
  CHECK(sp->rtt_measuring == 1, "RTT measurement armed on new TX");

  /* Advance 25ms and ACK 2*MSS -> RFC 6298 RTT updated + Slow Start grows cwnd by 2*MSS */
  host_now_ms += 25;
  inject_tcp(cli_ip, my_ip, 53001, 9200, 1001, isn + 1 + 2u * TCP_MAX_PAYLOAD,
             0x10, 65535, NULL, 0, NULL, 0);
  CHECK(sp->rtt_valid == 1 && sp->srtt_us >= 24000u && sp->srtt_us <= 26000u,
        "RFC 6298 SRTT measured ~25ms");
  CHECK(sp->cwnd > 14460u, "Slow start grew cwnd");

  /* 3 dup ACKs -> Fast Recovery + Karn's rule clears rtt_measuring */
  uint32_t cur_una = sp->tx_una;
  uint32_t prev_srtt = sp->srtt_us;
  uint32_t pre_flight = sp->tx_nxt - sp->tx_una;
  for (int d = 0; d < 3; d++) {
    inject_tcp(cli_ip, my_ip, 53001, 9200, 1001, cur_una, 0x10, 65535, NULL, 0, NULL, 0);
  }
  CHECK(sp->cc_state == TCP_CA_RECOVERY, "3 dup ACKs entered TCP_CA_RECOVERY");
  CHECK(sp->rtt_measuring == 0, "Karn's algorithm cleared rtt_measuring on retransmit");
  uint32_t expected_ssth = pre_flight / 2u;
  if (expected_ssth < 2u * TCP_MAX_PAYLOAD) expected_ssth = 2u * TCP_MAX_PAYLOAD;
  CHECK(sp->ssthresh == expected_ssth, "Reno ssthresh = max(flight/2, 2*MSS)");
  CHECK(sp->cwnd == expected_ssth + 3u * TCP_MAX_PAYLOAD, "Reno recovery cwnd = ssthresh + 3*MSS");

  /* NewReno Partial ACK (< recover_seq): stays in RECOVERY and retransmits next unacked */
  cap_reset();
  host_now_ms += 100;
  inject_tcp(cli_ip, my_ip, 53001, 9200, 1001, cur_una + TCP_MAX_PAYLOAD,
             0x10, 65535, NULL, 0, NULL, 0);
  CHECK(sp->cc_state == TCP_CA_RECOVERY, "Partial ACK stays in TCP_CA_RECOVERY");
  CHECK(sp->srtt_us == prev_srtt, "Karn's algorithm: partial ACK did not corrupt SRTT");
  CHECK(cap_pop(&cf) == 1, "Partial ACK triggered immediate retransmit");

  /* Full ACK (>= recover_seq) exits RECOVERY */
  inject_tcp(cli_ip, my_ip, 53001, 9200, 1001, sp->recover_seq, 0x10, 65535, NULL, 0, NULL, 0);
  CHECK(sp->cc_state == TCP_CA_OPEN, "Full ACK exited TCP_CA_RECOVERY");

  /* RTO expiration -> TCP_CA_LOSS, cwnd = MSS, exponential backoff */
  uint32_t old_rto = sp->tx_rto_ms;
  sp->tx_last_sent_ms = timer_get_ms() - old_rto - 10;
  net_socket_tick(sp);
  CHECK(sp->cc_state == TCP_CA_LOSS, "RTO entered TCP_CA_LOSS");
  CHECK(sp->cwnd == TCP_MAX_PAYLOAD, "RTO reset cwnd = 1*MSS");
  CHECK(sp->tx_rto_ms >= old_rto * 2u || sp->tx_rto_ms == TCP_RTO_MAX_MS,
        "RTO doubled with exponential backoff");

  net_socket_close(sp);
  /* sp still has 6020 unsent bytes queued: stays orphaned until peer ACK/RST or timeout */
  CHECK(net_sockets_in_use() == 2, "orphaned CC socket stays alive while TX pending");
  inject_tcp(cli_ip, my_ip, 53001, 9200, 1001, sp->tx_una, 0x04, 0, NULL, 0, NULL, 0);
  CHECK(net_sockets_in_use() == 1, "orphaned CC socket freed immediately on peer RST");
  net_socket_close(lp);

  /* CUBIC test: 30% reduction + cubic growth past W_max */
  cap_reset();
  struct socket_pcb *lp2 = net_socket_create(IP_PROTO_TCP);
  CHECK(net_socket_bind(lp2, 0, 9201) == 0 && net_socket_listen(lp2, 4) == 0, "listen 9201");
  inject_tcp(cli_ip, my_ip, 53002, 9201, 2000, 0, 0x02, 65535, NULL, 0, NULL, 0);
  CHECK(cap_pop(&cf) == 1, "CUBIC SYN|ACK");
  uint32_t isn2 = ntohl(((struct tcp_hdr *)(cf.data + sizeof(struct eth_hdr) +
                                            sizeof(struct ipv4_hdr)))->seq);
  inject_tcp(cli_ip, my_ip, 53002, 9201, 2001, isn2 + 1, 0x10, 65535, NULL, 0, NULL, 0);
  struct socket_pcb *cp = NULL;
  CHECK(net_socket_accept(lp2, &cp) == 0 && cp != NULL, "accepted cubic conn");
  if (cp) {
    CHECK(cp->cc_algo == TCP_CC_CUBIC, "CUBIC is default");
    cp->cwnd = 20u * TCP_MAX_PAYLOAD;
    cp->ssthresh = 10u * TCP_MAX_PAYLOAD;
    cp->tx_nxt = cp->tx_una + 10u * TCP_MAX_PAYLOAD;
    for (int d = 0; d < 3; d++) {
      inject_tcp(cli_ip, my_ip, 53002, 9201, 2001, cp->tx_una, 0x10, 65535, NULL, 0, NULL, 0);
    }
    CHECK(cp->cc_state == TCP_CA_RECOVERY, "CUBIC entered recovery");
    CHECK(cp->ssthresh == (20u * TCP_MAX_PAYLOAD * 7u) / 10u, "CUBIC beta=0.7 reduction");
    CHECK(cp->cubic_k_ms > 0, "CUBIC K computed via icbrt64");
    net_socket_close(cp);
  }
  net_socket_close(lp2);
  CHECK(host_frames_live == 0, "0 frame leaks after CC tests");
}

static void test_tcp_ooo_reassembly(void) {
  printf("-- test_tcp_ooo_reassembly\n");
  cap_reset();
  uint32_t my_ip = htonl(0xC0A800D3u);
  uint32_t cli_ip = htonl(0xC0A800D2u);
  net_set_ip(my_ip, htonl(0xFFFFFF00u), htonl(0xC0A80001u));

  struct socket_pcb *lp = net_socket_create(IP_PROTO_TCP);
  CHECK(net_socket_bind(lp, 0, 9202) == 0 && net_socket_listen(lp, 4) == 0, "listen 9202");
  inject_tcp(cli_ip, my_ip, 53003, 9202, 10000, 0, 0x02, 65535, NULL, 0, NULL, 0);
  struct cap_frame cf;
  CHECK(cap_pop(&cf) == 1, "OOO SYN|ACK");
  uint32_t isn = ntohl(((struct tcp_hdr *)(cf.data + sizeof(struct eth_hdr) +
                                           sizeof(struct ipv4_hdr)))->seq);
  inject_tcp(cli_ip, my_ip, 53003, 9202, 10001, isn + 1, 0x10, 65535, NULL, 0, NULL, 0);
  struct socket_pcb *sp = NULL;
  CHECK(net_socket_accept(lp, &sp) == 0 && sp != NULL, "accepted OOO conn");

  uint8_t s1[100], s2[100], s3[100];
  for (int i = 0; i < 100; i++) {
    s1[i] = (uint8_t)('A' + (i % 26));
    s2[i] = (uint8_t)('a' + (i % 26));
    s3[i] = (uint8_t)('0' + (i % 10));
  }

  /* Deliver s2 and s3 out-of-order before s1 */
  inject_tcp(cli_ip, my_ip, 53003, 9202, 10101, isn + 1, 0x18, 65535, NULL, 0, s2, 100);
  inject_tcp(cli_ip, my_ip, 53003, 9202, 10201, isn + 1, 0x18, 65535, NULL, 0, s3, 100);
  CHECK(net_socket_available(sp) == 0, "OOO bytes held until gap fills");
  CHECK(sp->rx_drops == 0, "OOO segments buffered without dropping");
  CHECK(sp->ack == 10001u, "ACK stays at gap edge 10001");

  /* Deliver missing s1 -> drains s1 + s2 + s3 contiguously */
  inject_tcp(cli_ip, my_ip, 53003, 9202, 10001, isn + 1, 0x18, 65535, NULL, 0, s1, 100);
  CHECK(net_socket_available(sp) == 300, "all 300 bytes contiguous once gap closes");
  CHECK(sp->ack == 10301u, "ACK advanced across all 3 segments");

  uint8_t got[300];
  CHECK(net_socket_recv(sp, got, sizeof(got)) == 300, "recv returns 300 bytes");
  CHECK(memcmp(got, s1, 100) == 0 && memcmp(got + 100, s2, 100) == 0 &&
        memcmp(got + 200, s3, 100) == 0, "reassembled OOO payload intact");

  net_socket_close(sp);
  net_socket_close(lp);
  CHECK(host_frames_live == 0, "0 frame leaks after OOO test");
}

static void inject_icmpv6(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                          const uint8_t src_mac[6], const uint8_t *l4, uint16_t l4_len) {
  uint8_t pkt[1500];
  struct eth_hdr *eth = (struct eth_hdr *)pkt;
  struct ipv6_hdr *ip6 = (struct ipv6_hdr *)(pkt + sizeof(struct eth_hdr));
  memcpy(eth->dst_mac, host_mac, 6);
  memcpy(eth->src_mac, src_mac, 6);
  eth->type = htons(ETH_TYPE_IPV6);
  ip6->vtc_flow = htonl(0x60000000u);
  ip6->payload_len = htons(l4_len);
  ip6->next_hdr = IP_PROTO_ICMPV6;
  ip6->hop_limit = 255;
  memcpy(ip6->src_ip, src_ip6, 16);
  memcpy(ip6->dst_ip, dst_ip6, 16);
  memcpy(pkt + sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr), l4, l4_len);
  struct icmpv6_hdr *ic = (struct icmpv6_hdr *)(pkt + sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr));
  ic->checksum = 0;
  ic->checksum = ipv6_checksum(src_ip6, dst_ip6, IP_PROTO_ICMPV6, ic, l4_len);
  net_rx_packet(pkt, (uint32_t)(sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr) + l4_len));
}

static void inject_tcp6(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                        const uint8_t src_mac[6], uint16_t src_port, uint16_t dst_port,
                        uint32_t seq, uint32_t ack, uint8_t flags, uint16_t win,
                        const uint8_t *payload, uint32_t plen) {
  uint8_t pkt[1500];
  struct eth_hdr *eth = (struct eth_hdr *)pkt;
  struct ipv6_hdr *ip6 = (struct ipv6_hdr *)(pkt + sizeof(struct eth_hdr));
  struct tcp_hdr *tcp = (struct tcp_hdr *)(pkt + sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr));
  memcpy(eth->dst_mac, host_mac, 6);
  memcpy(eth->src_mac, src_mac, 6);
  eth->type = htons(ETH_TYPE_IPV6);
  uint16_t l4_len = (uint16_t)(sizeof(struct tcp_hdr) + plen);
  ip6->vtc_flow = htonl(0x60000000u);
  ip6->payload_len = htons(l4_len);
  ip6->next_hdr = IP_PROTO_TCP;
  ip6->hop_limit = 64;
  memcpy(ip6->src_ip, src_ip6, 16);
  memcpy(ip6->dst_ip, dst_ip6, 16);
  fill_tcp_header(tcp, src_port, dst_port, seq, ack, flags, win, sizeof(struct tcp_hdr));
  if (plen > 0 && payload) memcpy((uint8_t *)tcp + sizeof(struct tcp_hdr), payload, plen);
  tcp->checksum = ipv6_checksum(src_ip6, dst_ip6, IP_PROTO_TCP, tcp, l4_len);
  net_rx_packet(pkt, (uint32_t)(sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr) + l4_len));
}

static void test_ipv6_ndp_slaac_icmpv6(void) {
  printf("-- test_ipv6_ndp_slaac_icmpv6\n");
  cap_reset();

  /* Link-local fe80:: EUI-64 derived from host_mac {52,54,00,12,34,56} */
  uint8_t ll[16] = {0};
  CHECK(net_get_ipv6_ll(ll) == 0, "link-local IPv6 configured");
  CHECK(ll[0] == 0xFE && ll[1] == 0x80 && ll[8] == (0x52 ^ 0x02) &&
        ll[11] == 0xFF && ll[12] == 0xFE && ll[15] == 0x56,
        "EUI-64 interface ID matches MAC");

  /* ::1 ping6 loopback */
  uint8_t lo6[16] = {0};
  lo6[15] = 1;
  CHECK(net_ping6(lo6, 1, 1, 100) >= 0, "net_ping6(::1) succeeds");

  /* Router Solicitation emission */
  net_send_rs();
  struct cap_frame cf;
  CHECK(cap_pop(&cf) == 1, "net_send_rs emitted frame");
  struct eth_hdr *rs_eth = (struct eth_hdr *)cf.data;
  struct ipv6_hdr *rs_ip6 = (struct ipv6_hdr *)(cf.data + sizeof(struct eth_hdr));
  struct icmpv6_hdr *rs_ic = (struct icmpv6_hdr *)(cf.data + sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr));
  CHECK(ntohs(rs_eth->type) == ETH_TYPE_IPV6 && rs_eth->dst_mac[0] == 0x33 &&
        rs_eth->dst_mac[1] == 0x33 && rs_eth->dst_mac[5] == 2,
        "RS sent to ff02::2 multicast MAC 33:33:00:00:00:02");
  CHECK(rs_ip6->next_hdr == IP_PROTO_ICMPV6 && rs_ic->type == ICMPV6_RS, "RS type=133");

  /* RA SLAAC prefix 2001:db8:1::/64 */
  uint8_t rtr_ll[16] = {0xFE,0x80,0,0,0,0,0,0, 0x02,0,0,0xFF,0xFE,0,0,1};
  uint8_t rtr_mac[6] = {0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0x01};
  uint8_t ra[16 + 8 + 32];
  memset(ra, 0, sizeof(ra));
  struct icmpv6_hdr *ric = (struct icmpv6_hdr *)ra;
  ric->type = ICMPV6_RA;
  ric->ra.cur_hop_limit = 64;
  ric->ra.router_lifetime = htons(1800);
  struct ndp_opt_lladdr *sopt = (struct ndp_opt_lladdr *)(ra + 16);
  sopt->type = NDP_OPT_SRC_LLADDR;
  sopt->len = 1;
  memcpy(sopt->mac, rtr_mac, 6);
  struct ndp_opt_prefix_info *popt = (struct ndp_opt_prefix_info *)(ra + 24);
  popt->type = NDP_OPT_PREFIX_INFO;
  popt->len = 4;
  popt->prefix_len = 64;
  popt->flags = 0xC0; /* L + A */
  popt->valid_lifetime = htonl(86400);
  popt->preferred_lifetime = htonl(14400);
  popt->prefix[0] = 0x20; popt->prefix[1] = 0x01;
  popt->prefix[2] = 0x0D; popt->prefix[3] = 0xB8;
  popt->prefix[5] = 0x01;
  uint8_t all_nodes[16] = {0xFF,0x02,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
  inject_icmpv6(rtr_ll, all_nodes, rtr_mac, ra, sizeof(ra));

  uint8_t g6[16] = {0};
  CHECK(net_get_ipv6(g6) == 0 && g6[0] == 0x20 && g6[1] == 0x01 && g6[3] == 0xB8 &&
        g6[8] == ll[8] && g6[15] == ll[15], "SLAAC auto-configured global IPv6 address");

  /* NDP Neighbor Solicitation to solicited-node multicast -> NA reply */
  uint8_t peer_ll[16] = {0xFE,0x80,0,0,0,0,0,0, 0x02,0x11,0x22,0xFF,0xFE,0x33,0x44,0x55};
  uint8_t peer_mac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
  uint8_t sol_dst[16];
  ip6_make_solnode_mcast(ll, sol_dst);
  uint8_t ns[32];
  memset(ns, 0, sizeof(ns));
  ns[0] = ICMPV6_NS;
  memcpy(ns + 8, ll, 16);
  ns[24] = NDP_OPT_SRC_LLADDR;
  ns[25] = 1;
  memcpy(ns + 26, peer_mac, 6);
  inject_icmpv6(peer_ll, sol_dst, peer_mac, ns, sizeof(ns));
  CHECK(cap_pop(&cf) == 1, "NDP NS triggered NA reply");
  struct icmpv6_hdr *na_ic = (struct icmpv6_hdr *)(cf.data + sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr));
  CHECK(na_ic->type == ICMPV6_NA && memcmp((uint8_t *)na_ic + 8, ll, 16) == 0,
        "NA carries target link-local");
  uint8_t got_mac[6] = {0};
  CHECK(ndp_cache_lookup(peer_ll, got_mac) == 1 && memcmp(got_mac, peer_mac, 6) == 0,
        "NDP cache learned peer from NS SRC_LLADDR");

  /* ICMPv6 Echo Request -> Echo Reply */
  uint8_t echo[16];
  memset(echo, 0, sizeof(echo));
  struct icmpv6_hdr *eic = (struct icmpv6_hdr *)echo;
  eic->type = ICMPV6_ECHO_REQ;
  eic->echo.id = htons(0x1234);
  eic->echo.seq = htons(7);
  memcpy(echo + 8, "PING6OK!", 8);
  inject_icmpv6(peer_ll, ll, peer_mac, echo, sizeof(echo));
  CHECK(cap_pop(&cf) == 1, "ICMPv6 Echo Request emitted Echo Reply");
  struct icmpv6_hdr *eric = (struct icmpv6_hdr *)(cf.data + sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr));
  CHECK(eric->type == ICMPV6_ECHO_REPLY && ntohs(eric->echo.id) == 0x1234 &&
        ntohs(eric->echo.seq) == 7 && memcmp((uint8_t *)eric + 8, "PING6OK!", 8) == 0,
        "ICMPv6 Echo Reply matches id/seq/payload");

  /* 128-entry LRU NDP Neighbor Cache eviction */
  uint8_t cold0[16] = {0xFE,0x80,0,0,0,0,0,0, 0,0,0,0,0,0,1,1};
  for (int i = 0; i < 150; i++) {
    uint8_t ip[16] = {0xFE,0x80,0,0,0,0,0,0, 0,0,0,0,0,0,1,(uint8_t)(i + 1)};
    uint8_t mac[6] = {0x02,0x22,0x33,0x44,(uint8_t)(i >> 8),(uint8_t)i};
    ndp_cache_update(ip, mac);
    if ((i & 31) == 31) (void)ndp_cache_lookup(peer_ll, got_mac);
  }
  CHECK(ndp_cache_lookup(peer_ll, got_mac) == 1, "hot NDP entry retained");
  CHECK(ndp_cache_lookup(cold0, got_mac) == 0, "coldest NDP entry evicted past 128");
}

static void test_ipv6_tcp_udp_wire_and_dual_stack(void) {
  printf("-- test_ipv6_tcp_udp_wire_and_dual_stack\n");
  cap_reset();
  uint8_t lo6[16] = {0};
  lo6[15] = 1;
  uint8_t any6[16] = {0};

  /* ::1 TCPv6 loopback bind/listen/connect/accept/send/recv + getname6 */
  struct socket_pcb *lp = net_socket_create_family(NET_AF_INET6, IP_PROTO_TCP);
  CHECK(lp != NULL && lp->family == NET_AF_INET6, "AF_INET6 TCP socket created");
  CHECK(net_socket_bind6(lp, lo6, 7001) == 0, "bind6(::1:7001)");
  CHECK(net_socket_listen(lp, 4) == 0, "listen6(7001)");

  struct socket_pcb *cli = net_socket_create_family(NET_AF_INET6, IP_PROTO_TCP);
  CHECK(net_socket_connect6(cli, lo6, 7001) == 0, "connect6(::1:7001)");
  struct socket_pcb *srv = NULL;
  CHECK(net_socket_accept(lp, &srv) == 0 && srv != NULL, "accept6(::1)");
  uint8_t sa6[28];
  CHECK(net_socket_getname6(srv, 1, sa6) == 0 && sa6[0] == NET_AF_INET6 &&
        memcmp(sa6 + 8, lo6, 16) == 0, "getname6 peer == ::1");
  CHECK(net_socket_send(cli, "hello-v6", 8) == 8, "send over ::1 TCPv6");
  char rbuf[16] = {0};
  CHECK(net_socket_recv(srv, rbuf, sizeof(rbuf)) == 8 &&
        memcmp(rbuf, "hello-v6", 8) == 0, "recv over ::1 TCPv6");
  net_socket_close(cli);
  net_socket_close(srv);
  net_socket_close(lp);

  /* Dual-stack :: listener (IPV6_V6ONLY=0) accepts IPv4 127.0.0.1 and ::ffff:a.b.c.d */
  struct socket_pcb *ds = net_socket_create_family(NET_AF_INET6, IP_PROTO_TCP);
  int v6only = 0;
  int vlen = (int)sizeof(v6only);
  CHECK(net_socket_getsockopt(ds, NET_IPPROTO_IPV6, NET_IPV6_V6ONLY, &v6only, &vlen) == 0 &&
        v6only == 0, "default IPV6_V6ONLY == 0");
  CHECK(net_socket_bind6(ds, any6, 7002) == 0 && net_socket_listen(ds, 4) == 0,
        "dual-stack bind6(::7002) + listen");
  struct socket_pcb *c4 = net_socket_create_family(NET_AF_INET, IP_PROTO_TCP);
  CHECK(net_socket_connect_lo(c4, htonl(0x7F000001u), htons(7002)) == 1,
        "IPv4 127.0.0.1 connected to dual-stack :: listener");
  struct socket_pcb *s4 = NULL;
  CHECK(net_socket_accept(ds, &s4) == 0 && s4 != NULL, "dual-stack accepted IPv4 peer");
  CHECK(net_socket_getname6(s4, 1, sa6) == 0 && sa6[18] == 0xFF && sa6[19] == 0xFF &&
        sa6[20] == 127 && sa6[23] == 1, "getpeername returns ::ffff:127.0.0.1");
  net_socket_close(c4);
  net_socket_close(s4);
  net_socket_close(ds);

  /* IPV6_V6ONLY=1 rejects ::ffff:127.0.0.1 connect and IPv4 lo_connect */
  struct socket_pcb *v6only_lp = net_socket_create_family(NET_AF_INET6, IP_PROTO_TCP);
  v6only = 1;
  CHECK(net_socket_setsockopt(v6only_lp, NET_IPPROTO_IPV6, NET_IPV6_V6ONLY, &v6only, 4) == 0,
        "set IPV6_V6ONLY=1");
  CHECK(net_socket_bind6(v6only_lp, any6, 7003) == 0 && net_socket_listen(v6only_lp, 4) == 0,
        "v6only bind6(::7003) + listen");
  struct socket_pcb *c4_rej = net_socket_create_family(NET_AF_INET, IP_PROTO_TCP);
  CHECK(net_socket_connect_lo(c4_rej, htonl(0x7F000001u), htons(7003)) == -ECONNREFUSED,
        "IPV6_V6ONLY=1 rejects IPv4 loopback connect");
  struct socket_pcb *c6_rej = net_socket_create_family(NET_AF_INET6, IP_PROTO_TCP);
  CHECK(net_socket_setsockopt(c6_rej, NET_IPPROTO_IPV6, NET_IPV6_V6ONLY, &v6only, 4) == 0,
        "client IPV6_V6ONLY=1");
  uint8_t v4map[16] = {0,0,0,0,0,0,0,0,0,0,0xFF,0xFF,127,0,0,1};
  CHECK(net_socket_connect6(c6_rej, v4map, 7003) < 0,
        "IPV6_V6ONLY=1 client rejects ::ffff:127.0.0.1");
  net_socket_close(c6_rej);
  net_socket_close(c4_rej);
  net_socket_close(v6only_lp);

  /* Wire UDPv6 & Wire TCPv6 (TCP6_MAX_PAYLOAD = 1426) */
  uint8_t ll[16];
  net_get_ipv6_ll(ll);
  uint8_t peer_ll[16] = {0xFE,0x80,0,0,0,0,0,0, 0x02,0x11,0x22,0xFF,0xFE,0x33,0x44,0x55};
  uint8_t peer_mac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
  ndp_cache_update(peer_ll, peer_mac);

  struct socket_pcb *u6 = net_socket_create_family(NET_AF_INET6, IP_PROTO_UDP);
  CHECK(net_socket_sendto6(u6, "UDPv6!", 6, peer_ll, 9999) == 6, "wire UDPv6 sendto6");
  struct cap_frame cf;
  CHECK(cap_pop(&cf) == 1, "wire UDPv6 frame emitted");
  struct ipv6_hdr *u6_ip = (struct ipv6_hdr *)(cf.data + sizeof(struct eth_hdr));
  struct udp_hdr *u6_uh = (struct udp_hdr *)(cf.data + sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr));
  CHECK(u6_ip->next_hdr == IP_PROTO_UDP && ntohs(u6_uh->dst_port) == 9999 &&
        ipv6_checksum(u6_ip->src_ip, u6_ip->dst_ip, IP_PROTO_UDP, u6_uh, ntohs(u6_uh->length)) == 0,
        "wire UDPv6 checksum & headers valid");
  net_socket_close(u6);

  struct socket_pcb *lp6 = net_socket_create_family(NET_AF_INET6, IP_PROTO_TCP);
  CHECK(net_socket_bind6(lp6, any6, 7443) == 0 && net_socket_listen(lp6, 4) == 0,
        "wire TCPv6 listener");
  inject_tcp6(peer_ll, ll, peer_mac, 55001, 7443, 8000, 0, 0x02, 65535, NULL, 0);
  CHECK(cap_pop(&cf) == 1, "wire TCPv6 SYN|ACK emitted");
  struct ipv6_hdr *t6_ip = (struct ipv6_hdr *)(cf.data + sizeof(struct eth_hdr));
  struct tcp_hdr *t6_th = (struct tcp_hdr *)(cf.data + sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr));
  CHECK(t6_ip->next_hdr == IP_PROTO_TCP && t6_th->syn == 1 && t6_th->ack_flag == 1 &&
        ipv6_checksum(t6_ip->src_ip, t6_ip->dst_ip, IP_PROTO_TCP, t6_th, ntohs(t6_ip->payload_len)) == 0,
        "wire TCPv6 SYN|ACK checksum valid");
  uint32_t srv_isn = ntohl(t6_th->seq);
  inject_tcp6(peer_ll, ll, peer_mac, 55001, 7443, 8001, srv_isn + 1, 0x10, 65535, NULL, 0);
  struct socket_pcb *sp6 = NULL;
  CHECK(net_socket_accept(lp6, &sp6) == 0 && sp6 != NULL &&
        sp6->peer_mss == TCP6_MAX_PAYLOAD && sp6->is_ipv6_wire == 1,
        "accepted wire TCPv6 with TCP6_MAX_PAYLOAD=1426");

  const uint8_t msg6[] = "TCPv6 wire payload";
  inject_tcp6(peer_ll, ll, peer_mac, 55001, 7443, 8001, srv_isn + 1, 0x18, 65535,
              msg6, sizeof(msg6) - 1);
  char got6[32] = {0};
  CHECK(net_socket_recv(sp6, got6, sizeof(got6)) == (int)(sizeof(msg6) - 1) &&
        memcmp(got6, msg6, sizeof(msg6) - 1) == 0, "wire TCPv6 data received");
  CHECK(net_socket_send(sp6, "OK6", 3) == 3, "wire TCPv6 data sent");
  CHECK(cap_pop(&cf) == 1, "wire TCPv6 data frame captured");

  net_socket_close(sp6);
  CHECK(cap_pop(&cf) == 1, "wire TCPv6 FIN emitted on close");
  /* Peer ACKs the 3 data bytes + FIN -> orphaned IPv6 PCB reclaims cleanly */
  inject_tcp6(peer_ll, ll, peer_mac, 55001, 7443, 8001 + (uint32_t)(sizeof(msg6) - 1),
              srv_isn + 1 + 3 + 1, 0x11, 65535, NULL, 0);
  net_socket_close(lp6);
  CHECK(host_frames_live == 0, "0 frame leaks after IPv6 tests");
}

/* Wire capture peer for non-blocking close() large-TX drain verification */
static struct {
  int is_v6;
  uint32_t expected_seq;
  uint32_t drop_data_seq1;
  int dropped1;
  uint32_t drop_data_seq2;
  int dropped2;
  int drop_first_fin;
  int dropped_fin;
  int fin_seen;
  uint32_t fin_seq;
  int fin_ack_seen;
  uint32_t last_ack_seen;
  uint8_t *rx_buf;
  uint32_t rx_cap;
  uint32_t rx_got;
} nb_peer;

static int nb_wire_filter(const uint8_t *buf, uint32_t len) {
  if (len < sizeof(struct eth_hdr)) return 0;
  const struct eth_hdr *eth = (const struct eth_hdr *)buf;
  uint16_t et = ntohs(eth->type);
  const struct tcp_hdr *tcp = NULL;
  uint32_t plen = 0;

  if (!nb_peer.is_v6 && et == ETH_TYPE_IPV4) {
    if (len < sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + sizeof(struct tcp_hdr))
      return 0;
    const struct ipv4_hdr *ip = (const struct ipv4_hdr *)(buf + sizeof(struct eth_hdr));
    if (ip->protocol != IP_PROTO_TCP) return 0;
    tcp = (const struct tcp_hdr *)((const uint8_t *)ip + sizeof(struct ipv4_hdr));
    uint32_t doff = (uint32_t)tcp->data_offset * 4u;
    uint32_t iplen = ntohs(ip->total_len);
    if (iplen < sizeof(struct ipv4_hdr) + doff) return 0;
    plen = iplen - sizeof(struct ipv4_hdr) - doff;
  } else if (nb_peer.is_v6 && et == ETH_TYPE_IPV6) {
    if (len < sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr) + sizeof(struct tcp_hdr))
      return 0;
    const struct ipv6_hdr *ip6 = (const struct ipv6_hdr *)(buf + sizeof(struct eth_hdr));
    if (ip6->next_hdr != IP_PROTO_TCP) return 0;
    tcp = (const struct tcp_hdr *)((const uint8_t *)ip6 + sizeof(struct ipv6_hdr));
    uint32_t doff = (uint32_t)tcp->data_offset * 4u;
    uint32_t l4len = ntohs(ip6->payload_len);
    if (l4len < doff) return 0;
    plen = l4len - doff;
  } else {
    return 0;
  }

  uint32_t seq = ntohl(tcp->seq);
  uint32_t doff = (uint32_t)tcp->data_offset * 4u;
  if (tcp->ack_flag) nb_peer.last_ack_seen = ntohl(tcp->ack);

  if (plen > 0) {
    if (nb_peer.drop_data_seq1 && seq == nb_peer.drop_data_seq1 && !nb_peer.dropped1) {
      nb_peer.dropped1 = 1;
      return 1;
    }
    if (nb_peer.drop_data_seq2 && seq == nb_peer.drop_data_seq2 && !nb_peer.dropped2) {
      nb_peer.dropped2 = 1;
      return 1;
    }
    const uint8_t *pl = (const uint8_t *)tcp + doff;
    if (seq == nb_peer.expected_seq) {
      uint32_t copy = plen;
      if (nb_peer.rx_got + copy <= nb_peer.rx_cap) {
        memcpy(nb_peer.rx_buf + nb_peer.rx_got, pl, copy);
      }
      nb_peer.rx_got += copy;
      nb_peer.expected_seq += copy;
    }
  }
  if (tcp->fin) {
    if (nb_peer.drop_first_fin && !nb_peer.dropped_fin) {
      nb_peer.dropped_fin = 1;
      return 1;
    }
    if (seq + plen == nb_peer.expected_seq && !nb_peer.fin_seen) {
      nb_peer.fin_seen = 1;
      nb_peer.fin_seq = seq + plen;
      nb_peer.expected_seq += 1u;
    }
  }
  return 0;
}

static void test_nonblock_close_large_tx_and_orphan_reclaim(void) {
  printf("-- test_nonblock_close_large_tx_and_orphan_reclaim\n");
  cap_reset();
  uint32_t my_ip = htonl(0xC0A800D3u);
  uint32_t cli_ip = htonl(0xC0A800D2u);
  net_set_ip(my_ip, htonl(0xFFFFFF00u), htonl(0xC0A80001u));

  struct socket_pcb *lp = net_socket_create(IP_PROTO_TCP);
  CHECK(net_socket_bind(lp, 0, 8444) == 0 && net_socket_listen(lp, 16) == 0,
        "listen on :8444");

  /* ---- Subtest A: 96 KiB (>64 KiB) non-blocking TCP TX + immediate close()
   * with middle drop (fast retransmit), tail drop (RTO), and FIN drop (FIN-RTO) ---- */
  {
    enum { PAYLOAD_LEN = 96 * 1024 };
    uint8_t *src = malloc(PAYLOAD_LEN);
    uint8_t *dst = calloc(1, PAYLOAD_LEN);
    for (uint32_t i = 0; i < PAYLOAD_LEN; i++) {
      src[i] = (uint8_t)((i * 73u + (i >> 7) + 19u) & 0xFF);
    }

    struct cap_frame cf;
    inject_tcp(cli_ip, my_ip, 54001, 8444, 5000, 0, 0x02, 65535, NULL, 0, NULL, 0);
    CHECK(cap_pop(&cf) == 1, "Subtest A SYN|ACK sent");
    uint32_t isn = ntohl(((struct tcp_hdr *)(cf.data + sizeof(struct eth_hdr) +
                                             sizeof(struct ipv4_hdr)))->seq);
    inject_tcp(cli_ip, my_ip, 54001, 8444, 5001, isn + 1, 0x10, 65535, NULL, 0, NULL, 0);
    struct socket_pcb *sp = NULL;
    CHECK(net_socket_accept(lp, &sp) == 0 && sp != NULL, "Subtest A accepted");

    int sndbuf = 128 * 1024;
    CHECK(net_socket_setsockopt(sp, NET_SOL_SOCKET, NET_SO_SNDBUF, &sndbuf, 4) == 0,
          "Subtest A SO_SNDBUF=128KiB");
    net_socket_set_nonblock(sp, 1);

    memset(&nb_peer, 0, sizeof(nb_peer));
    nb_peer.expected_seq = isn + 1u;
    nb_peer.drop_data_seq1 = isn + 1u + 1446u * 20u; /* middle drop */
    nb_peer.drop_data_seq2 = isn + 1u + 1446u * 67u; /* final tail segment drop */
    nb_peer.drop_first_fin = 1;                      /* also drop first FIN */
    nb_peer.rx_buf = dst;
    nb_peer.rx_cap = PAYLOAD_LEN;
    host_tx_filter = nb_wire_filter;

    int sent = net_socket_send(sp, src, PAYLOAD_LEN);
    CHECK(sent == PAYLOAD_LEN, "Subtest A nonblock send queued all 96 KiB");
    CHECK(sp->tx_nxt - sp->tx_una == 14460u, "initial flight capped at 10*MSS (14460)");
    CHECK(nb_peer.rx_got == 14460u, "peer initially saw only 14460 B before close()");

    uint64_t t_before_close = host_now_ms;
    net_socket_close(sp);
    CHECK(host_now_ms == t_before_close, "non-blocking close() returned without blocking");
    CHECK(net_sockets_in_use() == 2, "closed socket retained as orphan while draining 96 KiB");
    CHECK(sp->app_closed == 1 && sp->rx_buf == NULL, "orphan released rx_buf immediately");
    CHECK(nb_peer.fin_seen == 0 && nb_peer.dropped_fin == 0,
          "NO premature FIN emitted ahead of remaining 83844 B");

    /* Drive peer ACKs and periodic 20ms kernel TCP ticks until all 96 KiB + FIN arrive */
    for (int step = 0; step < 300 && !nb_peer.fin_seen; step++) {
      inject_tcp(cli_ip, my_ip, 54001, 8444, 5001, nb_peer.expected_seq,
                 0x10, 65535, NULL, 0, NULL, 0);
      host_now_ms += 20;
      net_socket_tick_all();
    }

    CHECK(nb_peer.dropped1 == 1, "Subtest A middle segment drop exercised");
    CHECK(nb_peer.dropped2 == 1, "Subtest A tail segment drop exercised");
    CHECK(nb_peer.dropped_fin == 1, "Subtest A FIN drop + FIN-RTO exercised");
    CHECK(nb_peer.rx_got == PAYLOAD_LEN, "peer received all 98,304 B without truncation");
    CHECK(memcmp(src, dst, PAYLOAD_LEN) == 0, "96 KiB byte stream 100% bit-exact");
    CHECK(nb_peer.fin_seen == 1 && nb_peer.fin_seq == isn + 1u + PAYLOAD_LEN,
          "FIN arrived at exact sequence number after 96 KiB");

    /* Peer ACKs FIN + sends its own FIN -> server ACKs peer FIN and reclaims orphan PCB */
    nb_peer.last_ack_seen = 0;
    inject_tcp(cli_ip, my_ip, 54001, 8444, 5001, nb_peer.expected_seq,
               0x11, 65535, NULL, 0, NULL, 0);
    CHECK(nb_peer.last_ack_seen == 5002u, "server ACKed peer FIN before freeing orphan");
    CHECK(net_sockets_in_use() == 1, "orphan PCB reclaimed immediately on FIN-ACK");

    host_tx_filter = NULL;
    free(src);
    free(dst);
  }

  /* ---- Subtest B: /app.js-exact 41,359 B on default 64 KiB tx_buf with peer FIN mid-drain ---- */
  {
    enum { APPJS_LEN = 41359 };
    uint8_t *src = malloc(APPJS_LEN);
    uint8_t *dst = calloc(1, APPJS_LEN);
    for (uint32_t i = 0; i < APPJS_LEN; i++) src[i] = (uint8_t)((i * 29u + 7u) & 0xFF);

    cap_reset();
    struct cap_frame cf;
    inject_tcp(cli_ip, my_ip, 54002, 8444, 6000, 0, 0x02, 65535, NULL, 0, NULL, 0);
    CHECK(cap_pop(&cf) == 1, "Subtest B SYN|ACK");
    uint32_t isn = ntohl(((struct tcp_hdr *)(cf.data + sizeof(struct eth_hdr) +
                                             sizeof(struct ipv4_hdr)))->seq);
    inject_tcp(cli_ip, my_ip, 54002, 8444, 6001, isn + 1, 0x10, 65535, NULL, 0, NULL, 0);
    struct socket_pcb *sp = NULL;
    CHECK(net_socket_accept(lp, &sp) == 0 && sp != NULL, "Subtest B accepted");
    net_socket_set_nonblock(sp, 1);

    memset(&nb_peer, 0, sizeof(nb_peer));
    nb_peer.expected_seq = isn + 1u;
    nb_peer.rx_buf = dst;
    nb_peer.rx_cap = APPJS_LEN;
    host_tx_filter = nb_wire_filter;

    CHECK(net_socket_send(sp, src, APPJS_LEN) == APPJS_LEN, "Subtest B queued 41359 B");
    net_socket_close(sp);
    CHECK(net_sockets_in_use() == 2, "Subtest B orphan alive after nonblock close");

    /* Peer sends FIN|ACK half-closing early while only 14460 B have been received */
    inject_tcp(cli_ip, my_ip, 54002, 8444, 6001, nb_peer.expected_seq,
               0x11, 65535, NULL, 0, NULL, 0);
    CHECK(net_sockets_in_use() == 2, "early peer FIN did NOT prematurely free draining orphan");
    CHECK(nb_peer.last_ack_seen == 6002u, "server ACKed peer half-close FIN");

    for (int step = 0; step < 64 && !nb_peer.fin_seen; step++) {
      inject_tcp(cli_ip, my_ip, 54002, 8444, 6002, nb_peer.expected_seq,
                 0x10, 65535, NULL, 0, NULL, 0);
      host_now_ms += 20;
      net_socket_tick_all();
    }
    CHECK(nb_peer.rx_got == APPJS_LEN && memcmp(src, dst, APPJS_LEN) == 0,
          "Subtest B delivered all 41359 B despite early peer FIN");
    CHECK(nb_peer.fin_seen == 1 && nb_peer.fin_seq == isn + 1u + APPJS_LEN,
          "Subtest B FIN placed at exact end of 41359 B");

    /* Final ACK for our FIN finishes LAST_ACK and frees orphan */
    inject_tcp(cli_ip, my_ip, 54002, 8444, 6002, nb_peer.expected_seq,
               0x10, 65535, NULL, 0, NULL, 0);
    CHECK(net_sockets_in_use() == 1, "Subtest B orphan reclaimed after LAST_ACK FIN-ACK");

    host_tx_filter = NULL;
    free(src);
    free(dst);
  }

  /* ---- Subtest C: Non-blocking shutdown(SHUT_WR) with 40 KiB queued then close() ---- */
  {
    enum { SHUT_LEN = 40000 };
    uint8_t *src = malloc(SHUT_LEN);
    uint8_t *dst = calloc(1, SHUT_LEN);
    for (uint32_t i = 0; i < SHUT_LEN; i++) src[i] = (uint8_t)((i * 17u) & 0xFF);

    cap_reset();
    struct cap_frame cf;
    inject_tcp(cli_ip, my_ip, 54003, 8444, 7000, 0, 0x02, 65535, NULL, 0, NULL, 0);
    CHECK(cap_pop(&cf) == 1, "Subtest C SYN|ACK");
    uint32_t isn = ntohl(((struct tcp_hdr *)(cf.data + sizeof(struct eth_hdr) +
                                             sizeof(struct ipv4_hdr)))->seq);
    inject_tcp(cli_ip, my_ip, 54003, 8444, 7001, isn + 1, 0x10, 65535, NULL, 0, NULL, 0);
    struct socket_pcb *sp = NULL;
    CHECK(net_socket_accept(lp, &sp) == 0 && sp != NULL, "Subtest C accepted");
    net_socket_set_nonblock(sp, 1);

    memset(&nb_peer, 0, sizeof(nb_peer));
    nb_peer.expected_seq = isn + 1u;
    nb_peer.rx_buf = dst;
    nb_peer.rx_cap = SHUT_LEN;
    host_tx_filter = nb_wire_filter;

    CHECK(net_socket_send(sp, src, SHUT_LEN) == SHUT_LEN, "Subtest C queued 40000 B");
    CHECK(net_socket_shutdown(sp, 1) == 0, "Subtest C shutdown(SHUT_WR) succeeds");
    CHECK(nb_peer.fin_seen == 0, "Subtest C shutdown(SHUT_WR) did NOT emit premature FIN");
    CHECK(net_socket_send(sp, "x", 1) == -EPIPE, "send after shutdown(SHUT_WR) returns -EPIPE");
    CHECK(net_socket_ready(sp, 1) == 1, "POLLOUT set after shutdown(SHUT_WR)");

    net_socket_close(sp);
    for (int step = 0; step < 64 && !nb_peer.fin_seen; step++) {
      inject_tcp(cli_ip, my_ip, 54003, 8444, 7001, nb_peer.expected_seq,
                 0x10, 65535, NULL, 0, NULL, 0);
      host_now_ms += 20;
      net_socket_tick_all();
    }
    CHECK(nb_peer.rx_got == SHUT_LEN && memcmp(src, dst, SHUT_LEN) == 0,
          "Subtest C delivered all 40000 B after shutdown(SHUT_WR)+close()");
    inject_tcp(cli_ip, my_ip, 54003, 8444, 7001, nb_peer.expected_seq,
               0x10, 65535, NULL, 0, NULL, 0);
    CHECK(net_sockets_in_use() == 1, "Subtest C orphan reclaimed cleanly");

    host_tx_filter = NULL;
    free(src);
    free(dst);
  }

  /* ---- Subtest D: Abandoned / dead peers -> orphan timeout reclaims ALL PCBs & frames ---- */
  {
    cap_reset();
    uint8_t bulk[24 * 1024];
    memset(bulk, 0xCC, sizeof(bulk));
    enum { N_ABANDON = 14 };
    for (int i = 0; i < N_ABANDON; i++) {
      cap_reset();
      uint16_t cport = (uint16_t)(55000 + i);
      inject_tcp(cli_ip, my_ip, cport, 8444, 8000u + (uint32_t)i * 10u, 0, 0x02,
                 65535, NULL, 0, NULL, 0);
      struct cap_frame cf;
      CHECK(cap_pop(&cf) == 1, "Subtest D SYN|ACK");
      uint32_t isn = ntohl(((struct tcp_hdr *)(cf.data + sizeof(struct eth_hdr) +
                                               sizeof(struct ipv4_hdr)))->seq);
      inject_tcp(cli_ip, my_ip, cport, 8444, 8001u + (uint32_t)i * 10u, isn + 1,
                 0x10, 65535, NULL, 0, NULL, 0);
      struct socket_pcb *sp = NULL;
      CHECK(net_socket_accept(lp, &sp) == 0 && sp != NULL, "Subtest D accepted");
      net_socket_set_nonblock(sp, 1);
      CHECK(net_socket_send(sp, bulk, sizeof(bulk)) == (int)sizeof(bulk),
            "Subtest D queued 24 KiB");
      net_socket_close(sp);
    }
    CHECK(net_sockets_in_use() == 1 + N_ABANDON, "all 14 abandoned sockets orphaned");

    /* Halfway through timeout -> still draining, NOT reaped yet */
    host_now_ms += TCP_ORPHAN_TIMEOUT_MS / 2u;
    net_socket_tick_all();
    CHECK(net_sockets_in_use() == 1 + N_ABANDON, "orphans survive before timeout");

    /* Past TCP_ORPHAN_TIMEOUT_MS -> ALL 14 reaped in tick_all without leaking frames */
    host_now_ms += TCP_ORPHAN_TIMEOUT_MS;
    net_socket_tick_all();
    CHECK(net_sockets_in_use() == 1, "all 14 abandoned orphans reclaimed on timeout");
  }

  net_socket_close(lp);
  CHECK(net_sockets_in_use() == 0, "0 sockets after IPv4 nonblock-close suite");
  CHECK(host_frames_live == 0, "0 frame leaks after IPv4 nonblock-close suite");

  /* ---- Subtest E: IPv6 70 KiB non-blocking TCP close without truncation ---- */
  {
    enum { V6_LEN = 70 * 1024 };
    uint8_t *src = malloc(V6_LEN);
    uint8_t *dst = calloc(1, V6_LEN);
    for (uint32_t i = 0; i < V6_LEN; i++) src[i] = (uint8_t)((i * 53u + 3u) & 0xFF);

    cap_reset();
    uint8_t ll[16], any6[16] = {0};
    net_get_ipv6_ll(ll);
    uint8_t peer_ll[16] = {0xFE,0x80,0,0,0,0,0,0, 0x02,0x11,0x22,0xFF,0xFE,0x33,0x44,0x55};
    uint8_t peer_mac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    ndp_cache_update(peer_ll, peer_mac);

    struct socket_pcb *lp6 = net_socket_create_family(NET_AF_INET6, IP_PROTO_TCP);
    CHECK(net_socket_bind6(lp6, any6, 8445) == 0 && net_socket_listen(lp6, 4) == 0,
          "Subtest E IPv6 listener");
    inject_tcp6(peer_ll, ll, peer_mac, 56001, 8445, 9000, 0, 0x02, 65535, NULL, 0);
    struct cap_frame cf;
    CHECK(cap_pop(&cf) == 1, "Subtest E IPv6 SYN|ACK");
    uint32_t isn = ntohl(((struct tcp_hdr *)(cf.data + sizeof(struct eth_hdr) +
                                             sizeof(struct ipv6_hdr)))->seq);
    inject_tcp6(peer_ll, ll, peer_mac, 56001, 8445, 9001, isn + 1, 0x10, 65535, NULL, 0);
    struct socket_pcb *sp6 = NULL;
    CHECK(net_socket_accept(lp6, &sp6) == 0 && sp6 != NULL, "Subtest E IPv6 accepted");
    int sndbuf = 128 * 1024;
    CHECK(net_socket_setsockopt(sp6, NET_SOL_SOCKET, NET_SO_SNDBUF, &sndbuf, 4) == 0,
          "Subtest E IPv6 SO_SNDBUF=128KiB");
    net_socket_set_nonblock(sp6, 1);

    memset(&nb_peer, 0, sizeof(nb_peer));
    nb_peer.is_v6 = 1;
    nb_peer.expected_seq = isn + 1u;
    nb_peer.rx_buf = dst;
    nb_peer.rx_cap = V6_LEN;
    host_tx_filter = nb_wire_filter;

    CHECK(net_socket_send(sp6, src, V6_LEN) == V6_LEN, "Subtest E IPv6 queued 70 KiB");
    net_socket_close(sp6);
    CHECK(net_sockets_in_use() == 2, "Subtest E IPv6 socket orphaned while draining");

    for (int step = 0; step < 128 && !nb_peer.fin_seen; step++) {
      inject_tcp6(peer_ll, ll, peer_mac, 56001, 8445, 9001, nb_peer.expected_seq,
                  0x10, 65535, NULL, 0);
      host_now_ms += 20;
      net_socket_tick_all();
    }
    CHECK(nb_peer.rx_got == V6_LEN && memcmp(src, dst, V6_LEN) == 0,
          "Subtest E IPv6 delivered all 70 KiB intact");
    CHECK(nb_peer.fin_seen == 1 && nb_peer.fin_seq == isn + 1u + V6_LEN,
          "Subtest E IPv6 FIN at exact end of 70 KiB");
    inject_tcp6(peer_ll, ll, peer_mac, 56001, 8445, 9001, nb_peer.expected_seq,
                0x11, 65535, NULL, 0);
    CHECK(net_sockets_in_use() == 1, "Subtest E IPv6 orphan reclaimed");

    host_tx_filter = NULL;
    net_socket_close(lp6);
    free(src);
    free(dst);
  }
  CHECK(net_sockets_in_use() == 0, "0 sockets after full nonblock-close suite");
  CHECK(host_frames_live == 0, "0 frame leaks after full nonblock-close suite");
}

static void test_steam_sockopts(void) {
  struct socket_pcb *u4 = net_socket_create_family(NET_AF_INET, IP_PROTO_UDP);
  struct socket_pcb *u6 = net_socket_create_family(NET_AF_INET6, IP_PROTO_UDP);
  CHECK(u4 != NULL && u6 != NULL, "steam sockopts UDP sockets created");

  int prio = 6, got = -1, len = (int)sizeof(int);
  CHECK(net_socket_setsockopt(u4, NET_SOL_SOCKET, NET_SO_PRIORITY, &prio, 4) == 0,
        "SO_PRIORITY setsockopt");
  CHECK(net_socket_getsockopt(u4, NET_SOL_SOCKET, NET_SO_PRIORITY, &got, &len) == 0 && got == 6,
        "SO_PRIORITY getsockopt round-trip");

  int huge_buf = 134217728;
  CHECK(net_socket_setsockopt(u4, NET_SOL_SOCKET, NET_SO_RCVBUFFORCE, &huge_buf, 4) == 0,
        "SO_RCVBUFFORCE setsockopt");
  got = 0; len = (int)sizeof(int);
  CHECK(net_socket_getsockopt(u4, NET_SOL_SOCKET, NET_SO_RCVBUF, &got, &len) == 0 &&
            got == (int)NET_MAX_SOCK_BUF,
        "SO_RCVBUFFORCE clamped to NET_MAX_SOCK_BUF");

  int one = 1;
  CHECK(net_socket_setsockopt(u4, NET_IPPROTO_IP, NET_IP_RECVERR, &one, 4) == 0,
        "IP_RECVERR setsockopt");
  got = 0; len = (int)sizeof(int);
  CHECK(net_socket_getsockopt(u4, NET_IPPROTO_IP, NET_IP_RECVERR, &got, &len) == 0 && got == 1,
        "IP_RECVERR getsockopt");

  CHECK(net_socket_setsockopt(u6, NET_IPPROTO_IPV6, NET_IPV6_RECVERR, &one, 4) == 0,
        "IPV6_RECVERR setsockopt");
  got = 0; len = (int)sizeof(int);
  CHECK(net_socket_getsockopt(u6, NET_IPPROTO_IPV6, NET_IPV6_RECVERR, &got, &len) == 0 && got == 1,
        "IPV6_RECVERR getsockopt");

  uint8_t bpf_fprog[16] = {11, 0};
  CHECK(net_socket_setsockopt(u4, NET_SOL_SOCKET, NET_SO_ATTACH_FILTER, bpf_fprog, 16) == 0,
        "SO_ATTACH_FILTER accepted");
  CHECK(net_socket_setsockopt(u4, NET_SOL_SOCKET, NET_SO_ATTACH_FILTER, bpf_fprog, 4) == -EINVAL,
        "SO_ATTACH_FILTER rejects short len");
  CHECK(net_socket_setsockopt(u4, NET_SOL_SOCKET, NET_SO_DETACH_FILTER, NULL, 0) == 0,
        "SO_DETACH_FILTER accepted");

  net_socket_close(u4);
  net_socket_close(u6);
  CHECK(net_sockets_in_use() == 0 && host_frames_live == 0,
        "0 leaks after steam sockopts");
}

int main(void) {
  net_init();
  test_dynamic_socket_scaling_and_zero_leak();
  test_bind_listen_accept_wire();
  test_burst_tx_and_loss_recovery();
  test_congestion_control_reno_cubic_rtt();
  test_tcp_ooo_reassembly();
  test_ipv6_ndp_slaac_icmpv6();
  test_ipv6_tcp_udp_wire_and_dual_stack();
  test_nonblock_close_large_tx_and_orphan_reclaim();
  test_steam_sockopts();
  printf("\nnet_tcp_test_host: %d checks, %d failed\n", checks_run, checks_failed);
  return checks_failed ? 1 : 0;
}
