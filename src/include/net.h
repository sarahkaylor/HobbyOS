#ifndef NET_H
#define NET_H

#include <stdint.h>
#include <stddef.h>

#define ETH_TYPE_ARP  0x0806
#define ETH_TYPE_IPV4 0x0800

#define IP_PROTO_ICMP 1
#define IP_PROTO_TCP  6
#define IP_PROTO_UDP  17

#define MAX_SOCKETS 16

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

struct icmp_hdr {
  uint8_t type;
  uint8_t code;
  uint16_t checksum;
  uint16_t id;
  uint16_t seq;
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

#define SOCKET_RX_BUF_SIZE (4 * 1048576)  // 4MB — absorbs burst fire-and-forget DMA sync
#define SOCKET_TX_BUF_SIZE (256 * 1024)   // 256KB — sliding-window TX retransmit ring
/* Datagram boundary records per UDP socket.  256 covers a 256-deep NFS
 * read-ahead window and every burst the stack has ever been asked for. */
#define SOCKET_RX_DGRAM_MAX 256

struct socket_pcb {
  int in_use;
  int protocol; // IP_PROTO_TCP or IP_PROTO_UDP
  uint32_t local_ip;
  uint16_t local_port;
  uint32_t remote_ip;
  uint16_t remote_port;
  enum socket_state state;

  // TCP State
  uint32_t seq;
  uint32_t ack;

  // Cached destination MAC — set after first successful ARP resolution.
  // Eliminates per-packet ARP lookup for the RDMA hot path.
  uint8_t cached_mac[6];
  int mac_cached;  // 1 if cached_mac is valid

  // Receive ring pointers & UDP datagram boundaries (kept before rx_buf/tx_buf
  // so net_sockets_reserve() zeroes all control state in one memset).
  volatile uint32_t rx_head;
  volatile uint32_t rx_tail;
  volatile uint32_t rx_dgram_len[SOCKET_RX_DGRAM_MAX];
  volatile uint32_t rx_dgram_head;
  volatile uint32_t rx_dgram_tail;
  volatile uint32_t rx_drops;
  volatile uint32_t rx_drop_segments;

  // --- Phase F1 (browser.md A.1a) state --------------------------------
  int nonblock;
  int connect_err;
  int connect_started;
  int syn_retries;
  uint64_t syn_last_ms;

  /* ---- GB-308: loopback peers & server listener state -------------------- */
  struct socket_pcb *peer;      /* paired end, 0 when not loopback-connected */
  int listening;                /* bound + listen: accepts into lo_q[] */
  uint16_t bound_port;          /* host order; 0 = unbound */
  int lo_backlog;
  struct socket_pcb *lo_q[16];  /* pcbs awaiting accept() */
  int lo_head, lo_tail;
  int lo_waiter;                /* H4-kglitch K11: pid + 1 parked in accept() */

  /* ---- Remote IPv4 TCP server & sliding-window TX state ------------------ */
  uint32_t bind_ip;             /* network byte order; 0 = INADDR_ANY */
  int bind_ip_set;              /* 1 once bind() succeeded */
  int so_reuseaddr;
  int so_reuseport;
  int so_keepalive;
  int tcp_nodelay;
  int accepted;                 /* 1 for server-accepted connections */
  int rx_shutdown;
  int tx_shutdown;
  int app_closed;
  int fin_acked;
  struct socket_pcb *parent;    /* listener PCB during SOCKET_SYN_RCVD */
  uint16_t peer_mss;            /* negotiated MSS (clamped <= TCP_MAX_PAYLOAD) */
  uint8_t snd_wscale;           /* peer window scale shift (for tx_wnd) */
  uint8_t rcv_wscale;           /* our window scale shift (advertised) */

  uint32_t tx_una;              /* oldest unacknowledged sequence number */
  uint32_t tx_nxt;              /* next sequence number to transmit */
  uint32_t tx_write_seq;        /* next sequence number for net_socket_send() */
  uint32_t tx_wnd;              /* peer's scaled receive window in bytes */
  uint32_t tx_dup_acks;         /* consecutive duplicate ACKs seen */
  uint32_t tx_rto_ms;           /* current retransmission timeout in ms */
  uint32_t tx_rto_retries;      /* consecutive RTO expirations */
  uint64_t tx_last_sent_ms;     /* timestamp of oldest unacked TX / ZWP */

  // Receive and transmit ring buffers (must remain last in struct socket_pcb)
  volatile uint8_t rx_buf[SOCKET_RX_BUF_SIZE];
  uint8_t tx_buf[SOCKET_TX_BUF_SIZE];
};

/**
 * Initializes the networking subsystem.
 * Sets up the internal PCB table and registers the socket subsystem.
 */
/* GB-308: loopback (AF_INET 127.0.0.1) in-kernel peers.  Each returns 0 on
 * success, a negative errno, or a sentinel the caller must honour:
 *   net_socket_connect_lo: 1 = paired on loopback (done), 0 = not loopback
 *                          (use the wire), <0 = errno.
 *   net_socket_accept_lo:   0 = dequeued into *out, -2 = nothing pending and
 *                          the caller should park, <0 = errno.
 */
int net_socket_bind_lo(struct socket_pcb *pcb, uint16_t port);
int net_socket_listen_lo(struct socket_pcb *pcb, int backlog);
int net_socket_connect_lo(struct socket_pcb *pcb, uint32_t ip_be, uint16_t port_be);
int net_socket_accept_lo(struct socket_pcb *pcb, struct socket_pcb **out);
int net_socket_lo_send(struct socket_pcb *pcb, const void *buf, uint32_t len);
int net_socket_is_listening_lo(struct socket_pcb *pcb);

/* Remote IPv4 + loopback unified server/options/shutdown APIs. */
int net_socket_bind(struct socket_pcb *pcb, uint32_t ip_be, uint16_t port_host);
int net_socket_listen(struct socket_pcb *pcb, int backlog);
int net_socket_accept(struct socket_pcb *pcb, struct socket_pcb **out);
int net_socket_getname(struct socket_pcb *pcb, int peer, uint8_t sa_out[16]);
int net_socket_setsockopt(struct socket_pcb *pcb, int level, int optname,
                          const void *val, int len);
int net_socket_getsockopt(struct socket_pcb *pcb, int level, int optname,
                          void *val, int *len);
int net_socket_shutdown(struct socket_pcb *pcb, int how);
void net_socket_tick_all(void);

void net_init(void);
void net_refresh_mac(void);

/**
 * Sets the local IP address, subnet mask, and default gateway.
 * @param ip Local IP address in network byte order.
 * @param netmask Subnet mask in network byte order.
 * @param gateway Default gateway IP in network byte order.
 */
void net_set_ip(uint32_t ip, uint32_t netmask, uint32_t gateway);

/**
 * Retrieves the currently configured local IP address.
 * @return Local IP address in network byte order.
 */
uint32_t net_get_ip(void);

/**
 * Processes an incoming ethernet packet.
 * @param packet Pointer to the raw ethernet frame.
 * @param len Length of the frame in bytes.
 */
void net_rx_packet(uint8_t* packet, uint32_t len);

// Helpers

/**
 * Computes the 16-bit internet checksum over a buffer.
 * @param buf Pointer to the data.
 * @param len Length of the data in bytes.
 * @return Computed checksum.
 */
uint16_t net_checksum(const void *buf, uint32_t len);

/**
 * Converts a 16-bit value from host to network byte order.
 * @param v 16-bit host value.
 * @return 16-bit network value.
 */
uint16_t htons(uint16_t v);

/**
 * Converts a 16-bit value from network to host byte order.
 * @param v 16-bit network value.
 * @return 16-bit host value.
 */
uint16_t ntohs(uint16_t v);

/**
 * Converts a 32-bit value from host to network byte order.
 * @param v 32-bit host value.
 * @return 32-bit network value.
 */
uint32_t htonl(uint32_t v);

/**
 * Converts a 32-bit value from network to host byte order.
 * @param v 32-bit network value.
 * @return 32-bit host value.
 */
uint32_t ntohl(uint32_t v);

// Socket API

/**
 * Creates a new socket Protocol Control Block (PCB).
 * @param protocol Protocol type (IP_PROTO_TCP or IP_PROTO_UDP).
 * @return Pointer to the allocated PCB, or NULL if no slots are available.
 */
struct socket_pcb* net_socket_create(int protocol);

/**
 * Initiates a connection on a socket to a remote host.
 * @param pcb Pointer to the socket PCB.
 * @param ip Remote IP address in network byte order.
 * @param port Remote port number in host byte order.
 * @return 0 on success, -1 on failure.
 */
int net_socket_connect(struct socket_pcb* pcb, uint32_t ip, uint16_t port);

/**
 * Starts a connection without waiting for the handshake (F1.1/F1.3).
 * Sends the initial SYN and returns immediately; for UDP it just records the
 * peer (a UDP "connect" completes at once).  Completion is observed through
 * net_socket_ready(pcb, 1) / net_socket_error(pcb).
 * @return 0 on success (handshake in progress for TCP), -1 on error.
 */
int net_socket_connect_start(struct socket_pcb* pcb, uint32_t ip,
                             uint16_t port);

/**
 * Drives a pending TCP handshake: retransmits the SYN with bounded
 * exponential backoff (500/1000/2000/4000 ms) and, once the retry budget is
 * exhausted, fails the connect with ETIMEDOUT.  Idempotent; safe to call
 * from any poll path.  A lost SYN therefore does not hang the connect — a
 * completed handshake (handle_tcp) or a RST ends it sooner.
 */
void net_socket_tick(struct socket_pcb* pcb);

/**
 * Readiness probe for select()/poll-shaped callers (F1.2).
 * @param pcb        Socket PCB.
 * @param for_write  1 to test writability (POLLOUT), 0 for readability.
 * @return 1 ready, 0 not ready.
 *
 * Writability semantics: once a TCP handshake is ESTABLISHED the socket is
 * writable; a FAILED handshake also reports writable so a select() waiter
 * observes the error (the v1 stack has no send queue, so "writable" never
 * means "some N bytes will be accepted without blocking").
 */
int net_socket_ready(struct socket_pcb* pcb, int for_write);

/**
 * SO_ERROR value for a socket: 0 while healthy, else the errno of the
 * failure.  Drives the handshake bookkeeping first, so a timeout that is
 * already due is reported without waiting for another poll.
 */
int net_socket_error(struct socket_pcb* pcb);

/** O_NONBLOCK accessors (fcntl F_GETFL/F_SETFL). */
void net_socket_set_nonblock(struct socket_pcb* pcb, int on);
int net_socket_get_nonblock(struct socket_pcb* pcb);

/**
 * Bytes waiting in a socket's receive ring (0 when empty).  Unlike
 * file_read on a socket this never blocks.
 */
int net_socket_available(struct socket_pcb* pcb);

/**
 * Sends data over an established socket connection.
 * @param pcb Pointer to the socket PCB.
 * @param buf Pointer to the data to send.
 * @param len Length of the data to send in bytes.
 * @return Number of bytes sent, or -1 on error.
 */
int net_socket_send(struct socket_pcb* pcb, const void* buf, uint32_t len);

/**
 * Receives data from an established socket connection.
 * Blocks until data is available.
 * @param pcb Pointer to the socket PCB.
 * @param buf Pointer to the buffer to store received data.
 * @param len Maximum number of bytes to receive.
 * @return Number of bytes received, or -1 on error.
 */
int net_socket_recv(struct socket_pcb* pcb, void* buf, uint32_t len);

/**
 * @brief Receive data with a caller-provided timeout in milliseconds.
 *
 * Returns bytes received, 0 when the socket closed with no data pending,
 * or -1 on timeout.  Used by the NFS RPC client so a missing server cannot
 * stall a syscall for the fixed 5s of net_socket_recv().
 */
int net_socket_recv_timeout(struct socket_pcb* pcb, void* buf, uint32_t len, int timeout_ms);

/* H7-fault (docs/cp-fault.md §3): what a timed-out wait saw.  Filled by
 * net_socket_recv_timeout_st; diagnostic only (the wait behaves exactly like
 * net_socket_recv_timeout). */
struct net_wait_st {
  uint32_t iters;      /* looks at the socket */
  uint32_t gap_max_us; /* the longest stretch between two looks (vCPU stall) */
  uint32_t pend;       /* RX used-ring entries not yet processed, at timeout */
  uint32_t rxpk;       /* RX frames processed (any CPU) during the wait */
};
int net_socket_recv_timeout_st(struct socket_pcb* pcb, void* buf, uint32_t len,
                               int timeout_ms, struct net_wait_st *st);

/**
 * Closes a socket connection and frees the PCB.
 * @param pcb Pointer to the socket PCB to close.
 */
void net_socket_close(struct socket_pcb* pcb);

uint32_t net_get_netmask(void);
uint32_t net_get_gateway(void);
void net_get_mac(uint8_t mac[6]);

/* F1.7 (DHCP → DNS hand-off): the primary DNS server learned from DHCP,
 * network byte order; 0 when unknown. */
void net_set_dns(uint32_t dns);
uint32_t net_get_dns(void);

/* F1.4 entropy backing SYS_GETRANDOM: fill `buf` with `len` bytes from the
 * mixed kernel entropy source (cycle counter/TSC + timing jitter + RTC +
 * a startup seed).  Returns `len`. */
int net_get_random_bytes(void* buf, uint32_t len);

#endif // NET_H
