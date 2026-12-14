#ifndef NET_H
#define NET_H

#include <stdint.h>
#include <stddef.h>

#define ETH_TYPE_ARP  0x0806
#define ETH_TYPE_IPV4 0x0800
#define ETH_TYPE_IPV6 0x86DD

#define IP_PROTO_ICMP   1
#define IP_PROTO_TCP    6
#define IP_PROTO_UDP    17
#define IP_PROTO_ICMPV6 58

#ifndef AF_INET6
#define AF_INET6 10
#endif
#define NET_AF_INET  2
#define NET_AF_INET6 10

#ifndef MAX_SOCKETS
#define MAX_SOCKETS 2048
#endif

#define TCP_MAX_PAYLOAD  1446
#define UDP_MAX_PAYLOAD  1472
#define TCP6_MAX_PAYLOAD 1426
#define UDP6_MAX_PAYLOAD 1452

struct eth_hdr {
  uint8_t dst_mac[6];
  uint8_t src_mac[6];
  uint16_t type;
} __attribute__((packed));

struct arp_hdr {
  uint16_t hw_type;
  uint16_t proto_type;
  uint8_t hw_len;
  uint8_t proto_len;
  uint16_t opcode;
  uint8_t sender_mac[6];
  uint32_t sender_ip;
  uint8_t target_mac[6];
  uint32_t target_ip;
} __attribute__((packed));

struct ipv4_hdr {
  uint8_t ihl : 4;
  uint8_t version : 4;
  uint8_t tos;
  uint16_t total_len;
  uint16_t id;
  uint16_t frag_off;
  uint8_t ttl;
  uint8_t protocol;
  uint16_t checksum;
  uint32_t src_ip;
  uint32_t dst_ip;
} __attribute__((packed));

struct ipv6_hdr {
  uint32_t vtc_flow;
  uint16_t payload_len;
  uint8_t next_hdr;
  uint8_t hop_limit;
  uint8_t src_ip[16];
  uint8_t dst_ip[16];
} __attribute__((packed));

struct icmp_hdr {
  uint8_t type;
  uint8_t code;
  uint16_t checksum;
  uint16_t id;
  uint16_t seq;
} __attribute__((packed));

#define ICMPV6_ECHO_REQ   128
#define ICMPV6_ECHO_REPLY 129
#define ICMPV6_RS         133
#define ICMPV6_RA         134
#define ICMPV6_NS         135
#define ICMPV6_NA         136

#define NDP_OPT_SRC_LLADDR  1
#define NDP_OPT_TGT_LLADDR  2
#define NDP_OPT_PREFIX_INFO 3

struct icmpv6_hdr {
  uint8_t type;
  uint8_t code;
  uint16_t checksum;
  union {
    uint32_t data;
    struct {
      uint16_t id;
      uint16_t seq;
    } echo;
    struct {
      uint8_t cur_hop_limit;
      uint8_t flags;
      uint16_t router_lifetime;
    } ra;
  };
} __attribute__((packed));

struct ndp_opt_lladdr {
  uint8_t type;
  uint8_t len;
  uint8_t mac[6];
} __attribute__((packed));

struct ndp_opt_prefix_info {
  uint8_t type;
  uint8_t len;
  uint8_t prefix_len;
  uint8_t flags;
  uint32_t valid_lifetime;
  uint32_t preferred_lifetime;
  uint32_t reserved2;
  uint8_t prefix[16];
} __attribute__((packed));

struct udp_hdr {
  uint16_t src_port;
  uint16_t dst_port;
  uint16_t length;
  uint16_t checksum;
} __attribute__((packed));

struct tcp_hdr {
  uint16_t src_port;
  uint16_t dst_port;
  uint32_t seq;
  uint32_t ack;
  uint8_t ns : 1;
  uint8_t reserved : 3;
  uint8_t data_offset : 4;
  uint8_t fin : 1;
  uint8_t syn : 1;
  uint8_t rst : 1;
  uint8_t psh : 1;
  uint8_t ack_flag : 1;
  uint8_t urg : 1;
  uint8_t ece : 1;
  uint8_t cwr : 1;
  uint16_t window_size;
  uint16_t checksum;
  uint16_t urgent_ptr;
} __attribute__((packed));

enum socket_state {
  SOCKET_CLOSED,
  SOCKET_LISTEN,
  SOCKET_SYN_SENT,
  SOCKET_SYN_RCVD,
  SOCKET_ESTABLISHED,
  SOCKET_FIN_WAIT,
  SOCKET_CLOSE_WAIT,
  SOCKET_LAST_ACK
};

enum tcp_ca_state {
  TCP_CA_OPEN = 0,
  TCP_CA_RECOVERY = 1,
  TCP_CA_LOSS = 2
};

enum tcp_cc_algo {
  TCP_CC_CUBIC = 0,
  TCP_CC_RENO = 1
};

#define SOCKET_RX_BUF_SIZE (4 * 1048576)  /* 4 MiB max — RDMA/NFS large ring */
#define SOCKET_TX_BUF_SIZE (256 * 1024)   /* Legacy constant kept for compat */
#define NET_DEFAULT_RX_BUF (64 * 1024)    /* 64 KiB default RX ring */
#define NET_DEFAULT_TX_BUF (64 * 1024)    /* 64 KiB default TX ring */
#define NET_MIN_SOCK_BUF   4096u
#define NET_MAX_SOCK_BUF   (4u * 1024u * 1024u)

/* Datagram boundary records per UDP socket.  256 covers a 256-deep NFS
 * read-ahead window and every burst the stack has ever been asked for. */
#define SOCKET_RX_DGRAM_MAX 256
#define TCP_OOO_SLOTS       8

struct tcp_ooo_seg {
  uint32_t seq;
  uint32_t len;
  uint8_t valid;
};

struct socket_pcb {
  int in_use;
  int protocol; /* IP_PROTO_TCP or IP_PROTO_UDP */
  uint8_t family; /* NET_AF_INET or NET_AF_INET6 */
  uint32_t local_ip;
  uint16_t local_port;
  uint32_t remote_ip;
  uint16_t remote_port;
  enum socket_state state;

  /* Dual-stack IPv6 endpoints */
  uint8_t local_ip6[16];
  uint8_t remote_ip6[16];
  uint8_t bind_ip6[16];
  uint8_t ipv6_v6only;
  uint8_t is_ipv6_wire; /* 1 when wire transport uses IPv6 headers */

  /* TCP State */
  uint32_t seq;
  uint32_t ack;

  /* Cached destination MAC */
  uint8_t cached_mac[6];
  int mac_cached;

  /* Receive ring pointers & UDP datagram boundaries */
  volatile uint32_t rx_head;
  volatile uint32_t rx_tail;
  volatile uint32_t rx_dgram_len[SOCKET_RX_DGRAM_MAX];
  volatile uint32_t rx_dgram_head;
  volatile uint32_t rx_dgram_tail;
  volatile uint32_t rx_drops;
  volatile uint32_t rx_drop_segments;

  /* Last UDP peer address for recvfrom() */
  uint32_t last_rx_ip;
  uint8_t last_rx_ip6[16];
  uint16_t last_rx_port;
  uint8_t last_rx_family;

  /* Phase F1 state */
  int nonblock;
  int connect_err;
  int connect_started;
  int syn_retries;
  uint64_t syn_last_ms;

  /* GB-308: loopback peers & server listener state */
  struct socket_pcb *peer;
  int listening;
  uint16_t bound_port;
  int lo_backlog;
  struct socket_pcb *lo_q[16];
  int lo_head, lo_tail;
  int lo_waiter;
  int rx_waiter; /* blocking recv/recv_peek waiter (pid + 1, 0 = none) */

  /* Remote TCP server & sliding-window TX state */
  uint32_t bind_ip;
  int bind_ip_set;
  int so_reuseaddr;
  int so_reuseport;
  int so_keepalive;
  int tcp_nodelay;
  int accepted;
  int rx_shutdown;
  int tx_shutdown;
  int app_closed;
  int fin_pending;
  int fin_sent;
  int fin_acked;
  uint64_t close_ms;
  struct socket_pcb *parent;
  uint16_t peer_mss;
  uint8_t snd_wscale;
  uint8_t rcv_wscale;

  uint32_t tx_una;
  uint32_t tx_nxt;
  uint32_t tx_write_seq;
  uint32_t tx_base_seq;
  uint32_t tx_high_seq;
  uint32_t tx_wnd;
  uint32_t tx_dup_acks;
  uint32_t tx_rto_ms;
  uint32_t tx_rto_retries;
  uint64_t tx_last_sent_ms;

  /* Congestion Control (NewReno + CUBIC) & RFC 6298 RTT/RTO */
  uint32_t cwnd;
  uint32_t ssthresh;
  uint32_t cwnd_acc;
  uint32_t srtt_us;
  uint32_t rttvar_us;
  uint8_t rtt_valid;
  uint32_t rtt_seq;
  uint64_t rtt_ts_us;
  uint8_t rtt_measuring;
  uint32_t recover_seq;
  uint8_t cc_state;
  uint8_t cc_algo;

  /* CUBIC fixed-point state (integer only) */
  uint32_t cubic_w_max;
  uint32_t cubic_w_last_max;
  uint32_t cubic_origin_point;
  uint64_t cubic_epoch_start_us;
  uint64_t cubic_k_ms;
  uint32_t cubic_w_tcp;
  uint32_t cubic_min_rtt_us;

  /* Out-of-order TCP RX reassembly metadata (payload lives in rx_buf) */
  struct tcp_ooo_seg ooo[TCP_OOO_SLOTS];

  /* Slab tracking */
  int slab_idx;
  int slab_slot;

  /* Dynamic frame-backed ring buffers */
  volatile uint8_t *rx_buf;
  uint32_t rx_buf_size;
  uint32_t rx_buf_want;
  uint32_t rx_buf_frames;
  uint64_t rx_buf_phys;

  uint8_t *tx_buf;
  uint32_t tx_buf_size;
  uint32_t tx_buf_want;
  uint32_t tx_buf_frames;
  uint64_t tx_buf_phys;

  /* Gate C2: EPOLLET edge generation counters + TX full latch */
  volatile uint32_t poll_rx_gen;
  volatile uint32_t poll_tx_gen;
  volatile uint8_t tx_full;

  /* TCP keepalive & TCP_USER_TIMEOUT state */
  uint32_t tcp_keepidle_s;
  uint32_t tcp_keepintvl_s;
  uint32_t tcp_keepcnt;
  uint32_t tcp_user_timeout_ms;
  uint64_t tcp_last_rx_ms;
  uint64_t tcp_ka_last_ms;
  uint32_t tcp_ka_probes;
  uint64_t tx_stall_start_ms;
  int so_priority;
  uint8_t ip_recverr;
  uint64_t sock_ino;
  uint32_t owner_uid;
};

/* Snapshot entry for /proc/net/{tcp,tcp6,udp,udp6,sockstat,sockstat6}. */
struct net_proc_inet_entry {
  uint64_t sock_ino;
  uint32_t owner_uid;
  uint8_t family;      /* NET_AF_INET or NET_AF_INET6 */
  uint8_t protocol;    /* IP_PROTO_TCP or IP_PROTO_UDP */
  uint8_t state;       /* enum socket_state */
  uint8_t is_loopback; /* 1 if loopback (pcb->peer != NULL) */
  uint8_t listening;
  uint32_t local_ip;   /* network byte order (IPv4) */
  uint32_t remote_ip;  /* network byte order (IPv4) */
  uint8_t local_ip6[16];
  uint8_t remote_ip6[16];
  uint16_t local_port; /* host byte order */
  uint16_t remote_port;/* host byte order */
  uint32_t tx_queue;
  uint32_t rx_queue;
  int ref_count;
  uint64_t sk_addr;
};

struct net_proc_counts {
  int tcp4_inuse;
  int udp4_inuse;
  int tcp6_inuse;
  int udp6_inuse;
};

uint64_t net_socket_ino(const struct socket_pcb *pcb);
uint32_t net_socket_uid(const struct socket_pcb *pcb);
int net_proc_snapshot_inet(int family, int protocol, int skip,
                           struct net_proc_inet_entry *out, int cap,
                           int *total_out);
void net_proc_get_counts(struct net_proc_counts *out);

/* Loopback & dual-stack socket APIs */
int net_socket_bind_lo(struct socket_pcb *pcb, uint16_t port);
int net_socket_listen_lo(struct socket_pcb *pcb, int backlog);
int net_socket_connect_lo(struct socket_pcb *pcb, uint32_t ip_be, uint16_t port_be);
int net_socket_accept_lo(struct socket_pcb *pcb, struct socket_pcb **out);
int net_socket_lo_send(struct socket_pcb *pcb, const void *buf, uint32_t len);
int net_socket_is_listening_lo(struct socket_pcb *pcb);

int net_socket_bind(struct socket_pcb *pcb, uint32_t ip_be, uint16_t port_host);
int net_socket_bind6(struct socket_pcb *pcb, const uint8_t ip6[16], uint16_t port_host);
int net_socket_listen(struct socket_pcb *pcb, int backlog);
int net_socket_accept(struct socket_pcb *pcb, struct socket_pcb **out);
int net_socket_getname(struct socket_pcb *pcb, int peer, uint8_t sa_out[16]);
int net_socket_getname6(struct socket_pcb *pcb, int peer, uint8_t sa6_out[28]);
int net_socket_setsockopt(struct socket_pcb *pcb, int level, int optname,
                          const void *val, int len);
int net_socket_getsockopt(struct socket_pcb *pcb, int level, int optname,
                          void *val, int *len);
int net_socket_shutdown(struct socket_pcb *pcb, int how);
int net_socket_peer_shut_wr(struct socket_pcb *pcb);
void net_socket_edge_gen(struct socket_pcb *pcb, uint32_t *rx_gen,
                         uint32_t *tx_gen);
void net_socket_tick_all(void);
void net_timer_tick(void);

int net_socket_set_bufsize(struct socket_pcb *pcb, uint32_t rx_size, uint32_t tx_size);

void net_init(void);
void net_refresh_mac(void);

void net_set_ip(uint32_t ip, uint32_t netmask, uint32_t gateway);
uint32_t net_get_ip(void);
void net_arp_request(uint32_t target_ip);
void net_send_gratuitous_arp(uint32_t ip);
int arp_cache_lookup(uint32_t ip, uint8_t *mac_out);
void net_send_raw_udp4(uint32_t src_ip, uint16_t src_port,
                       uint32_t dst_ip, uint16_t dst_port,
                       const uint8_t dst_mac[6],
                       const void *payload, uint16_t len);

void net_set_ipv6(const uint8_t ip[16], uint8_t prefix_len, const uint8_t gw[16]);
int net_get_ipv6(uint8_t ip_out[16]);
int net_get_ipv6_ll(uint8_t ip_out[16]);
void net_send_rs(void);
int net_ping6(const uint8_t dst_ip6[16], uint16_t id, uint16_t seq, uint32_t timeout_ms);
int ndp_cache_lookup(const uint8_t ip6[16], uint8_t mac_out[6]);
void ndp_cache_update(const uint8_t ip6[16], const uint8_t mac[6]);

void net_rx_packet(uint8_t* packet, uint32_t len);

/* Helpers */
uint16_t net_checksum(const void *buf, uint32_t len);
uint16_t ipv6_checksum(const uint8_t src[16], const uint8_t dst[16],
                       uint8_t next_hdr, const void *payload, uint32_t len);
uint16_t htons(uint16_t v);
uint16_t ntohs(uint16_t v);
uint32_t htonl(uint32_t v);
uint32_t ntohl(uint32_t v);

/* Socket API */
struct socket_pcb* net_socket_create(int protocol);
struct socket_pcb* net_socket_create_family(int family, int protocol);
int net_socket_connect(struct socket_pcb* pcb, uint32_t ip, uint16_t port);
int net_socket_connect_start(struct socket_pcb* pcb, uint32_t ip,
                             uint16_t port);
int net_socket_connect6(struct socket_pcb* pcb, const uint8_t ip6[16], uint16_t port);
int net_socket_connect6_start(struct socket_pcb* pcb, const uint8_t ip6[16],
                              uint16_t port);
void net_socket_tick(struct socket_pcb* pcb);
int net_socket_ready(struct socket_pcb* pcb, int for_write);
int net_socket_error(struct socket_pcb* pcb);
void net_socket_set_nonblock(struct socket_pcb* pcb, int on);
int net_socket_get_nonblock(struct socket_pcb* pcb);
int net_socket_available(struct socket_pcb* pcb);
int net_socket_send(struct socket_pcb* pcb, const void* buf, uint32_t len);
int net_socket_sendto(struct socket_pcb* pcb, const void* buf, uint32_t len,
                      uint32_t ip_be, uint16_t port_host);
int net_socket_sendto6(struct socket_pcb* pcb, const void* buf, uint32_t len,
                       const uint8_t ip6[16], uint16_t port_host);
int net_socket_recv(struct socket_pcb* pcb, void* buf, uint32_t len);
int net_socket_recv_peek(struct socket_pcb* pcb, void* buf, uint32_t len, int nonblock);
int net_socket_recv_timeout(struct socket_pcb* pcb, void* buf, uint32_t len, int timeout_ms);

struct net_wait_st {
  uint32_t iters;
  uint32_t gap_max_us;
  uint32_t pend;
  uint32_t rxpk;
};
int net_socket_recv_timeout_st(struct socket_pcb* pcb, void* buf, uint32_t len,
                               int timeout_ms, struct net_wait_st *st);
void net_socket_close(struct socket_pcb* pcb);

uint32_t net_get_netmask(void);
uint32_t net_get_gateway(void);
void net_get_mac(uint8_t mac[6]);

void net_set_dns(uint32_t dns);
uint32_t net_get_dns(void);
int net_get_random_bytes(void* buf, uint32_t len);
int net_sockets_in_use(void);

#endif // NET_H
