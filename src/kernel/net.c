#include "net.h"
#include "frame.h" /* net_sockets_reserve(): the PCB table is frame-backed */
#include "kmem.h"  /* phys_to_virt(): AArch64 identity, x86_64 DMAP */
#include "kline.h"
#include "virtio_net.h"
#include "lock.h"
#include "timer.h"
#include "process.h"
#include "net_rdma.h"
#include "arch/cpu.h"
#include "errno.h"

extern void uart_puts(const char* s);
extern void uart_print_hex(uint64_t val);
extern void print_int(int val);

/* Forward declarations for TCP segment emission & sliding-window TX. */
static void send_tcp_segment(struct socket_pcb* pcb, uint8_t flags, const void* data, uint16_t data_len);
static void send_tcp_segment_at(struct socket_pcb* pcb, uint8_t flags, uint32_t seq_num, const void* data, uint16_t data_len);
static int tcp_tx_pump_locked(struct socket_pcb* pcb, int max_segs);
static void tcp_tx_retransmit_locked(struct socket_pcb* pcb);

/* KD (2026-10-16): on-wire payload budgets for the 1500-byte packet buffer
 * used by the segment/datagram builders.  A single send larger than these
 * used to overrun the stack buffer (the cookie-bearing HTTP-request #GP —
 * ret popped a smashed frame).  Callers must segment/reject first. */
#define TCP_MAX_PAYLOAD 1446 /* 1500 - eth_hdr(14) - ipv4_hdr(20) - tcp_hdr(20) */
#define UDP_MAX_PAYLOAD 1472 /* 1500 - eth_hdr(14) - ipv4_hdr(20) - udp_hdr(8)  */
#define TCP_RTO_INIT_MS 100u
#define TCP_RTO_MAX_MS  2000u
#define TCP_ZWP_MS      200u
#define TCP_SYN_RCVD_TIMEOUT_MS 5000u

/* Linux-ABI socket option & family constants (mirrored from fs.h so net.c
 * remains self-contained for host-side unit tests). */
#define NET_AF_INET        2
#define NET_SOCK_STREAM    1
#define NET_SOCK_DGRAM     2
#define NET_SOL_SOCKET     1
#define NET_SO_REUSEADDR   2
#define NET_SO_TYPE        3
#define NET_SO_ERROR       4
#define NET_SO_SNDBUF      7
#define NET_SO_RCVBUF      8
#define NET_SO_KEEPALIVE   9
#define NET_SO_LINGER      13
#define NET_SO_REUSEPORT   15
#define NET_SO_ACCEPTCONN  30
#define NET_SO_DOMAIN      39
#define NET_IPPROTO_IP     0
#define NET_IPPROTO_TCP    6
#define NET_TCP_NODELAY    1
#define NET_TCP_MAXSEG     2
#define NET_TCP_KEEPIDLE   4
#define NET_TCP_KEEPINTVL  5
#define NET_TCP_KEEPCNT    6
#define NET_TCP_USER_TIMEOUT 18

static void net_memcpy(void *dst, const void *src, uint32_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint8_t *s = (const uint8_t *)src;
  while (n >= 8 && (((uintptr_t)d & 7u) == 0) && (((uintptr_t)s & 7u) == 0)) {
    *(uint64_t *)d = *(const uint64_t *)s;
    d += 8;
    s += 8;
    n -= 8;
  }
  while (n--) *d++ = *s++;
}

static uint32_t local_ip = 0;
static uint32_t local_netmask = 0;
static uint32_t local_gateway = 0;
static uint8_t local_mac[6];

/* F1.7: primary DNS server learned from DHCP (network byte order). */
static uint32_t dns_server = 0;

/* F1.4 entropy pool backing SYS_GETRANDOM.  There is no virtio-rng device
 * on either machine (grep src/kernel/virtio_ finds blk/gpu/input/net only),
 * so the source is a mixed one: a xorshift64* generator reseeded on every
 * call from the arch cycle counter (CNTPCT_EL0 / TSC), loop-timing jitter,
 * the RTC and a startup seed, with the counter folded into every output
 * word.  Not crypto-grade, but the v1 bar: consecutive draws differ and no
 * all-zero pages. */
static uint64_t entropy_state = 0;
static uint32_t entropy_draws = 0;

/* The PCB table is MAX_SOCKETS x (4 MiB RX ring + bookkeeping) = 64 MiB.
 * It used to be a static array, i.e. 64 MiB of kernel .bss -- three
 * quarters of the whole ARM limine placement window
 * (docs/blk-cache.md section 11).  With the unit-test image's static
 * footprint already at ~85 MiB, a 156 KiB .text growth (Nov 2026 merge)
 * pushed __bss_start over a 2 MiB alignment boundary, the framebuffer's
 * 2 MiB alignment then rounded it up twice, and `make ARCH=arm
 * MODE=unit_tests` stopped linking ("kernel .bss exceeds the limine
 * placement window").
 *
 * It is a frame-backed table now, allocated on first use: kernel pool
 * frames are identity-mapped, so `sockets[i].rx_buf` is still a plain
 * address, and every `sockets[i].field` in this file is unchanged.  The
 * allocation is NOT done in net_init() because the unit tier's
 * frame_test_suite() asserts against a pristine pool (same rule as
 * blk_cache_init(), see main.c); in unit-test mode the first
 * net_socket_create() -- which runs after that suite -- reserves it. */
static struct socket_pcb *sockets; /* frame-backed; NULL until reserved */
static spinlock_t sockets_reserve_lock;
volatile uint32_t rdma_ring_dbg = 0;
static spinlock_t net_lock;
static spinlock_t ipr_lock; /* cp/nfs: IPv4 reassembly (ipr_*, below) */

// LRU ARP cache sized for busy /24 LANs (avoids dropping NFS server replies)
struct arp_entry {
  uint32_t ip;
  uint8_t mac[6];
  int valid;
  uint64_t last_used;
};
#define ARP_CACHE_SIZE 128
static struct arp_entry arp_cache[ARP_CACHE_SIZE];
static uint64_t arp_lru_tick = 0;

uint16_t htons(uint16_t v) {
  return (v >> 8) | (v << 8);
}
uint16_t ntohs(uint16_t v) {
  return htons(v);
}
uint32_t htonl(uint32_t v) {
  return ((v & 0xff) << 24) |
         ((v & 0xff00) << 8) |
         ((v & 0xff0000) >> 8) |
         ((v & 0xff000000) >> 24);
}
uint32_t ntohl(uint32_t v) {
  return htonl(v);
}

uint16_t net_checksum(const void *buf, uint32_t len) {
  const uint16_t *ptr = buf;
  uint32_t sum = 0;
  while (len > 1) {
    sum += *ptr++;
    len -= 2;
  }
  if (len == 1) {
    sum += *(const uint8_t *)ptr;
  }
  while (sum >> 16) {
    sum = (sum & 0xffff) + (sum >> 16);
  }
  return ~sum;
}

/* --- F1.4: entropy (SYS_GETRANDOM backing) --------------------------- */

/* Arch cycle counter: free-running, high resolution, and — crucially —
   readable with interrupts disabled (it is a counter, not an interrupt). */
static uint64_t entropy_hw_counter(void) {
#ifdef NET_HOST_TEST
  return timer_get_us();
#elif defined(__x86_64__)
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | lo;
#else
  uint64_t c;
  __asm__ volatile("mrs %0, cntpct_el0" : "=r"(c));
  return c;
#endif
}

/* Loop-timing jitter: the spread between back-to-back counter reads is
   noise that a deterministic simulator cannot reproduce bit-for-bit. */
static uint64_t entropy_jitter(void) {
  uint64_t acc = 0x243F6A8885A308D3ULL;
  for (int i = 0; i < 8; i++) {
    uint64_t t1 = entropy_hw_counter();
    for (volatile int spin = 0; spin < 16; spin++) {
    }
    uint64_t t2 = entropy_hw_counter();
    acc = acc * 1099511628211ULL + (t2 - t1);
  }
  return acc;
}

/* Startup seed: uptime, counter, jitter, MAC, IP, CPU and the RTC.  Called
   from net_init(), before DHCP has a lease (IP is still 0 there), which is
   fine: every draw reseeds from the live sources anyway. */
static void entropy_seed(void) {
  uint64_t seed = 0x9E3779B97F4A7C15ULL;
  seed ^= timer_get_ms() * 0x2545F4914F6CDD1DULL;
  seed ^= entropy_hw_counter();
  seed ^= entropy_jitter();
  for (int i = 0; i < 6; i++) {
    seed = seed * 131 + local_mac[i];
  }
  seed ^= (uint64_t)local_ip << 32;
  seed ^= (uint64_t)get_cpuid() << 24;
  extern uint64_t rtc_read_epoch(void);
  seed ^= rtc_read_epoch() << 17;
  entropy_state = seed ? seed : 0x853C49E6748FEA9BULL;
  entropy_draws = 0;
}

void net_set_dns(uint32_t dns) {
  dns_server = dns;
}

uint32_t net_get_dns(void) {
  return dns_server;
}

int net_get_random_bytes(void* buf, uint32_t len) {
  uint8_t* out = (uint8_t*)buf;
  /* Reseed per call: fresh counter + jitter + uptime, so two consecutive
     calls can never return the same stream even if entropy_state was
     never advanced. */
  uint64_t x = entropy_state ^ entropy_hw_counter() ^ entropy_jitter();
  x ^= timer_get_ms() * 0x2545F4914F6CDD1DULL;
  x ^= (uint64_t)get_cpuid() << 56;
  x += 0x9E3779B97F4A7C15ULL * (uint64_t)(++entropy_draws);
  if (x == 0) x = 0x9E3779B97F4A7C15ULL;

  uint32_t i = 0;
  while (i < len) {
    /* xorshift64* */
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    uint64_t v = x * 2685821657736338717ULL;
    v += entropy_hw_counter() + (uint64_t)i;
    for (int b = 0; b < 8 && i < len; b++) {
      out[i++] = (uint8_t)(v >> (8 * b));
    }
  }
  entropy_state = x;
  return (int)len;
}

/* Reserve the socket-PCB table from the frame pool (idempotent).  Returns 0
 * on success, -1 when the pool has no contiguous run for it (then
 * net_socket_create() fails, and socket() reports ENFILE rather than the
 * kernel taking a data abort on a NULL table).  Called from net_init() on
 * normal boots and from the first net_socket_create() in unit-test mode --
 * never from the IRQ receive path. */
static int net_sockets_reserve(void) {
  if (sockets) return 0;
  uint64_t flags = spinlock_acquire_irqsave(&sockets_reserve_lock);
  if (!sockets) {
    uint64_t bytes = (uint64_t)sizeof(struct socket_pcb) * MAX_SOCKETS;
    int nframes = (int)((bytes + FRAME_SIZE - 1) / FRAME_SIZE);
    uint64_t base = frame_alloc_contig(nframes);
    if (base) {
      extern void *memset(void *dst, int c, size_t n);
      /* phys_to_virt, not a cast: pool frames are identity-mapped only on
         AArch64; on x86_64 the direct map lives at DMAP_BASE and the only
         identity window is the image itself, [KIMG_BASE, CP_KHOLE_HI) =
         [0x70000000, 0x78000000) (src/include/kmem.h) -- and the pool may
         not hand out frames there (they are reserved for the image).  Every
         other frame_alloc_contig() caller in the tree converts the same way
         (blk_cache, elf_loader, nfs).  Measured: without this the x86_64
         unit tier hangs at the first net_socket_create()
         (test_net_socket_fd_table); with it, 561 tests / 0 failed. */
      struct socket_pcb *tab = (struct socket_pcb *)phys_to_virt(base);
      /* Zero each PCB's control fields, NOT the 4 MiB RX + 256 KiB TX rings:
         those rings are only ever read within [rx_head, rx_tail) and
         [tx_una, tx_write_seq), so stale pool bytes are unreachable and we
         stay far below the [LOCKHEALTH-IRQOFF] 50 ms gate. */
      _Static_assert(offsetof(struct socket_pcb, tx_buf) ==
                         offsetof(struct socket_pcb, rx_buf) + SOCKET_RX_BUF_SIZE,
                     "rx_buf and tx_buf must sit back-to-back");
      _Static_assert(sizeof(struct socket_pcb) ==
                         offsetof(struct socket_pcb, tx_buf) + SOCKET_TX_BUF_SIZE,
                     "no control fields may follow tx_buf");
      for (int i = 0; i < MAX_SOCKETS; i++) {
        memset(&tab[i], 0, offsetof(struct socket_pcb, rx_buf));
      }
      sockets = tab;
    }
  }
  spinlock_release_irqrestore(&sockets_reserve_lock, flags);
  return sockets ? 0 : -1;
}

void net_init(void) {
  // Initialize global network spinlock to serialize accesses to the socket table
  spinlock_init(&net_lock);
  spinlock_init(&sockets_reserve_lock);
  spinlock_init(&ipr_lock); /* cp/nfs: IPv4 reassembly */
/* IRQ class: the receive path runs from the device interrupt. */
  lock_register(&net_lock, "net_lock", LOCK_RANK_BACKEND, LOCK_CLASS_IRQ);

  /* Reserve + zero the socket-PCB table (64 MiB, frame-backed; see the
     declaration).  Normal boots do it here, while the pool is still one
     unfragmented run; the unit tier defers it to the first socket because
     frame_test_suite() asserts against a pristine pool. */
#ifndef KERNEL_MODE_UNIT_TEST
  if (net_sockets_reserve() != 0)
    uart_puts("[net] no socket table -- every socket() will fail\n");
#endif

  // Invalidate the ARP cache entries
  for (int i = 0; i < ARP_CACHE_SIZE; i++) {
    arp_cache[i].valid = 0;
    arp_cache[i].last_used = 0;
  }
  arp_lru_tick = 0;

  // Cache the device's hardware MAC address
  virtio_net_get_mac(local_mac);

  // F1.4: seed the entropy pool while we have a fresh boot environment.
  entropy_seed();
}

void net_refresh_mac(void) {
  virtio_net_get_mac(local_mac);
}

void net_set_ip(uint32_t ip, uint32_t netmask, uint32_t gateway) {
  local_ip = ip;
  local_netmask = netmask;
  local_gateway = gateway;
  uart_puts("Network configured: IP ");

  uint32_t nip = ntohl(ip);
  print_int((nip >> 24) & 0xFF); uart_puts(".");
  print_int((nip >> 16) & 0xFF); uart_puts(".");
  print_int((nip >> 8) & 0xFF); uart_puts(".");
  print_int(nip & 0xFF);

  uart_puts(" mask=");
  extern void uart_print_hex(uint64_t val);
  uart_print_hex(netmask);
  uart_puts(" gw=");
  uart_print_hex(gateway);
  uart_puts("\n");
}

uint32_t net_get_ip(void) {
  return local_ip;
}

static int arp_mac_is_unicast(const uint8_t *mac) {
  if (!mac)
    return 0;
  /* Reject multicast/broadcast Ethernet addresses (LSB of octet 0 set) and all-zero MACs. */
  if (mac[0] & 0x01U)
    return 0;
  uint8_t any = 0;
  for (int i = 0; i < 6; i++)
    any |= mac[i];
  return any != 0;
}

static uint64_t arp_next_tick(void) {
  return __atomic_add_fetch(&arp_lru_tick, 1ULL, __ATOMIC_RELAXED);
}

/* Refresh an already-cached IP's MAC and LRU timestamp without allocating a slot. */
static int arp_cache_refresh_existing(uint32_t ip, const uint8_t *mac) {
  if (ip == 0U || ip == 0xFFFFFFFFU || !arp_mac_is_unicast(mac))
    return 0;
  for (int i = 0; i < ARP_CACHE_SIZE; i++) {
    if (__atomic_load_n(&arp_cache[i].valid, __ATOMIC_ACQUIRE) &&
        arp_cache[i].ip == ip) {
      for (int j = 0; j < 6; j++)
        arp_cache[i].mac[j] = mac[j];
      arp_cache[i].last_used = arp_next_tick();
      return 1;
    }
  }
  return 0;
}

int arp_cache_lookup(uint32_t ip, uint8_t *mac_out) {
  for (int i = 0; i < ARP_CACHE_SIZE; i++) {
    if (__atomic_load_n(&arp_cache[i].valid, __ATOMIC_ACQUIRE) &&
        arp_cache[i].ip == ip) {
      if (mac_out) {
        for (int j = 0; j < 6; j++)
          mac_out[j] = arp_cache[i].mac[j];
      }
      arp_cache[i].last_used = arp_next_tick();
      return 1;
    }
  }
  return 0;
}

void arp_cache_update(uint32_t ip, const uint8_t* mac) {
  if (ip == 0U || ip == 0xFFFFFFFFU || !arp_mac_is_unicast(mac))
    return;
  if (arp_cache_refresh_existing(ip, mac))
    return;

  int victim = -1;
  uint64_t oldest_tick = ~0ULL;
  for (int i = 0; i < ARP_CACHE_SIZE; i++) {
    if (!__atomic_load_n(&arp_cache[i].valid, __ATOMIC_ACQUIRE)) {
      victim = i;
      break;
    }
    if (arp_cache[i].last_used < oldest_tick) {
      oldest_tick = arp_cache[i].last_used;
      victim = i;
    }
  }
  if (victim < 0)
    victim = 0;

  /* Clear valid before mutating ip/mac so lockless readers never observe a torn entry. */
  __atomic_store_n(&arp_cache[victim].valid, 0, __ATOMIC_RELEASE);
  arp_cache[victim].ip = ip;
  for (int j = 0; j < 6; j++)
    arp_cache[victim].mac[j] = mac[j];
  arp_cache[victim].last_used = arp_next_tick();
  __atomic_store_n(&arp_cache[victim].valid, 1, __ATOMIC_RELEASE);
}

void net_arp_request(uint32_t target_ip);

static int arp_resolve(uint32_t ip, uint8_t* mac_out) {
  if (ip == 0xFFFFFFFF) {
    for (int i=0; i<6; i++) mac_out[i] = 0xFF;
    return 1;
  }

  // Route off-subnet traffic to the gateway
  if (local_ip != 0 && local_netmask != 0 && local_gateway != 0) {
    if ((ip & local_netmask) != (local_ip & local_netmask)) {
      static int route_dbg_count = 0;
      if (route_dbg_count < 10) {
        extern void uart_puts(const char* s);
        /* GB-082: ONE uart_puts for the whole record.  This was seven calls, so a
           peer CPU's uart_puts landed between them and fused two records on one
           line -- measured as the LAST two-record line in the ARM tier after the
           userland buffering and the sys_fork fix landed:
             [ARP] routing off-subnet: target=[ARRIVED] SH.BIN rc>0
           uart_puts holds uart_lock for the whole string, so build the line and
           emit it once. */
        char lb[160];
        int li = 0;
        const char *pre = "[ARP] routing off-subnet: target=0x";
        while (*pre && li < 50) lb[li++] = *pre++;
        static const char hx[] = "0123456789ABCDEF";
        uint64_t v = ip;
        for (int sh = 60; sh >= 0 && li < 66; sh -= 4)
          lb[li++] = hx[(v >> sh) & 0xF];
        const char *mid1 = " local_ip=0x";
        while (*mid1 && li < 82) lb[li++] = *mid1++;
        v = local_ip;
        for (int sh = 60; sh >= 0 && li < 98; sh -= 4)
          lb[li++] = hx[(v >> sh) & 0xF];
        const char *mid2 = " mask=0x";
        while (*mid2 && li < 110) lb[li++] = *mid2++;
        v = local_netmask;
        for (int sh = 60; sh >= 0 && li < 126; sh -= 4)
          lb[li++] = hx[(v >> sh) & 0xF];
        const char *mid3 = " gateway=0x";
        while (*mid3 && li < 140) lb[li++] = *mid3++;
        v = local_gateway;
        for (int sh = 60; sh >= 0 && li < 156; sh -= 4)
          lb[li++] = hx[(v >> sh) & 0xF];
        lb[li++] = '\n';
        lb[li] = 0;
        uart_puts(lb);
        route_dbg_count++;
      }
      ip = local_gateway;
    }
  }

  // Fast path: check if already in cache (also refreshes LRU timestamp)
  if (arp_cache_lookup(ip, mac_out))
    return 1;

  // Slow path: send ARP request and wait for reply.
  // NOTE: We cannot call virtio_net_poll_rx() here because it would cause
  // recursive re-entrancy (poll_rx → net_rx_packet → handle_icmp → arp_resolve
  // → poll_rx → ...) which overflows the stack. Instead, we rely on the
  // hardware IRQ handler or the provider_loop to process the ARP reply.
  if (local_ip != 0) {
    for (int retry = 0; retry < 50; retry++) {
      net_arp_request(ip);

      // Busy-wait on the hardware clock.  timer_get_ms() is TSC/counter
      // derived, so it advances even with interrupts disabled; that
      // matters because this path runs during a syscall, which enters
      // through an interrupt gate with IF=0.  The reply is processed by
      // the NIC IRQ handler or the RDMA provider loop (test mode: the
      // IRQ path on the boot core).  Do NOT re-enable interrupts here:
      // lock-up due to IRQ re-entry into an irqsave lock held by the
      // interrupted syscall context.
      uint64_t start_wait = timer_get_ms();
      while (timer_get_ms() - start_wait < 5) {
        cpu_relax();
      }

      // Check cache again
      if (arp_cache_lookup(ip, mac_out))
        return 1;
    }
  }

  return 0;
}

static void handle_arp(uint8_t* packet, uint32_t len) {
  if (len < sizeof(struct eth_hdr) + sizeof(struct arp_hdr)) return;
  struct arp_hdr* arp = (struct arp_hdr*)(packet + sizeof(struct eth_hdr));

  /*
  uart_puts("[NET ARP] handle_arp: opcode=");
  print_int(ntohs(arp->opcode));
  uart_puts(" sender_ip=");
  uart_print_hex(arp->sender_ip);
  uart_puts(" target_ip=");
  uart_print_hex(arp->target_ip);
  uart_puts(" local_ip=");
  uart_print_hex(local_ip);
  uart_puts("\n");
  */

  if (ntohs(arp->hw_type) == 1 && ntohs(arp->proto_type) == ETH_TYPE_IPV4) {
    uint16_t opcode = ntohs(arp->opcode);
    int is_for_us = (local_ip != 0U && arp->target_ip == local_ip);
    /*
     * RFC 826 cache hygiene: always refresh existing cached peers on any valid
     * ARP frame, but only insert new entries for ARP replies (opcode=2) or ARP
     * requests explicitly targeting our local_ip so unrelated broadcast ARP
     * chatter on busy /24 LANs never pollutes or thrashes the cache.
     */
    if (opcode == 2 || is_for_us) {
      arp_cache_update(arp->sender_ip, arp->sender_mac);
    } else {
      (void)arp_cache_refresh_existing(arp->sender_ip, arp->sender_mac);
    }

    if (opcode == 1 && is_for_us) { // Request for us
      uint8_t reply[sizeof(struct eth_hdr) + sizeof(struct arp_hdr)];
      struct eth_hdr* eth_out = (struct eth_hdr*)reply;
      struct arp_hdr* arp_out = (struct arp_hdr*)(reply + sizeof(struct eth_hdr));

      for (int i=0; i<6; i++) {
        eth_out->dst_mac[i] = arp->sender_mac[i];
        eth_out->src_mac[i] = local_mac[i];
        arp_out->target_mac[i] = arp->sender_mac[i];
        arp_out->sender_mac[i] = local_mac[i];
      }
      eth_out->type = htons(ETH_TYPE_ARP);

      arp_out->hw_type = htons(1); // Hardware Type: 1 for Ethernet
      arp_out->proto_type = htons(ETH_TYPE_IPV4); // Protocol Type: IPv4
      arp_out->hw_len = 6; // Hardware Address Length: 6 bytes (MAC)
      arp_out->proto_len = 4; // Protocol Address Length: 4 bytes (IPv4)
      arp_out->opcode = htons(2); // Opcode: 2 for ARP Reply
      arp_out->sender_ip = local_ip;
      arp_out->target_ip = arp->sender_ip;

      virtio_net_send(reply, sizeof(reply));
    }
  }
}

// Forward decl for DHCP
extern void dhcp_rx(uint8_t* packet, uint32_t len);

/* cp/nfs2: complete UDP datagrams that no socket took (no socket on the
 * port; the socket's datagram FIFO full). */
volatile uint32_t udp_nosock, udp_dgram_full;

static void handle_udp(struct ipv4_hdr* ip, uint8_t* packet, uint32_t len) {
  if (len < sizeof(struct udp_hdr)) return;
  struct udp_hdr* udp = (struct udp_hdr*)packet;

  /*
  if (ntohs(udp->dst_port) == 7777) {
      uint32_t data_len = ntohs(udp->length) - sizeof(struct udp_hdr);
      uart_puts("[NET UDP] handle_udp: dst_port=7777 data_len=");
      print_int(data_len);
      uart_puts(" len=");
      print_int(len);
      uart_puts("\n");
  }
  */

  if (ntohs(udp->dst_port) == 68) { // DHCP Client
    dhcp_rx((uint8_t*)ip, len + sizeof(struct ipv4_hdr));
    return;
  }

  // DEBUG: Count port-7777 packets seen
  if (ntohs(udp->dst_port) == 7777) {
    static volatile uint32_t rdma_rx_seen = 0;
    static volatile uint32_t rdma_rx_bad_size = 0;
    rdma_rx_seen++;
    uint32_t data_len_chk = ntohs(udp->length) - sizeof(struct udp_hdr);
    if (data_len_chk != sizeof(struct rdma_packet)) {
      rdma_rx_bad_size++;
    }
    // Log every 100 packets for diagnostics
    if (rdma_rx_seen % 100 == 1) {
      extern void uart_puts(const char* s);
      extern void print_int(int val);
      uart_puts("[NET DEBUG] rdma_rx_seen=");
      print_int(rdma_rx_seen);
      uart_puts(" bad_size=");
      print_int(rdma_rx_bad_size);
      uart_puts(" len=");
      print_int(data_len_chk);
      uart_puts("\n");
    }
  }

  uint64_t flags = spinlock_acquire_irqsave(&net_lock);
  /* No table yet (unit-test tier, before the first socket -- the earlier
     code always had a .bss table) means no socket can match. */
  if (!sockets) {
    spinlock_release_irqrestore(&net_lock, flags);
    return;
  }
  int rdma_socket_found = 0;
  for (int i = 0; i < MAX_SOCKETS; i++) {
    if (sockets[i].in_use && sockets[i].protocol == IP_PROTO_UDP && sockets[i].local_port == ntohs(udp->dst_port)) {
      // Append to socket rx buffer
      uint32_t data_len = ntohs(udp->length) - sizeof(struct udp_hdr);
      if (sockets[i].local_port == 7777) {
        rdma_socket_found = 1;
        extern volatile uint32_t rdma_ring_dbg;
        rdma_ring_dbg++;
        if (rdma_ring_dbg <= 5 || rdma_ring_dbg % 100 == 1) {
          extern void uart_puts(const char* s);
          extern void print_int(int val);
          extern void uart_print_hex(uint64_t val);
          uart_puts("[RDMA RX] pkt#");
          print_int(rdma_ring_dbg);
          uart_puts(" data_len=");
          print_int(data_len);
          uart_puts(" need=");
          print_int((int)sizeof(struct rdma_packet));
          uart_puts(" rport=");
          print_int(sockets[i].remote_port);
          uart_puts(" tail=");
          uart_print_hex(sockets[i].rx_tail);
          uart_puts("\n");
        }
        if (data_len != sizeof(struct rdma_packet)) {
          break; // Ignore invalid / partial / non-RDMA packets WITHOUT updating routing
        }
      }
      // Update remote IP and port dynamically for UDP reply routing.
      // ONLY update if:
      //   (a) remote_port is not yet set (first packet from this peer), OR
      //   (b) the packet comes from the SAME port as the established connection.
      // This prevents fire-and-forget blast packets sent from a different
      // ephemeral socket (e.g., blast_sock_fd with a different src port)
      // from clobbering the remote_port that READ_RESP replies must use.
      uint16_t pkt_src_port = ntohs(udp->src_port);
      if (sockets[i].remote_port == 0 || sockets[i].remote_port == pkt_src_port) {
        sockets[i].remote_ip = ip->src_ip;
        sockets[i].remote_port = pkt_src_port;
      }

      // Fast-path: handle BAR WRITE_REQ packets inline in ISR context.
      // The rx_buf (4MB) wraps ~25 times during a 100MB blast sync,
      // silently overwriting any BAR write packets before net_rdma_poll()
      // can consume them. By handling writes here, they execute on the
      // physical hardware immediately and reliably.
      uint8_t* data = packet + sizeof(struct udp_hdr);
      if (sockets[i].local_port == 7777 && data_len == sizeof(struct rdma_packet)) {
        const struct rdma_packet *rdma_pkt = (const struct rdma_packet*)data;
        if (rdma_pkt->op == RDMA_OP_WRITE_REQ) {
          net_rdma_fast_write(rdma_pkt);
          break;  // Handled — skip rx_buf entirely
        }
      }

      for (uint32_t j = 0; j < data_len; j++) {
        sockets[i].rx_buf[(sockets[i].rx_tail + j) % SOCKET_RX_BUF_SIZE] = data[j];
      }
      extern void arch_memory_barrier(void);
      arch_memory_barrier();
      sockets[i].rx_tail += data_len;
      /* L35: record the datagram boundary so a recv() never splices two
       * replies.  Drop the record (not the bytes) when the FIFO is full —
       * a client that far behind has already lost the framing. */
      {
        uint32_t dt = sockets[i].rx_dgram_tail;
        if (dt - sockets[i].rx_dgram_head < SOCKET_RX_DGRAM_MAX) {
          sockets[i].rx_dgram_len[dt % SOCKET_RX_DGRAM_MAX] = data_len;
          arch_memory_barrier();
          sockets[i].rx_dgram_tail = dt + 1;
        } else {
          udp_dgram_full++;
        }
      }
      break;
    }
    if (i == MAX_SOCKETS - 1) udp_nosock++; /* cp/nfs2: no socket on that port */
  }
  if (ntohs(udp->dst_port) == 7777 && !rdma_socket_found) {
    extern void uart_puts(const char* s);
    uart_puts("[RDMA RX] WARN: no socket matched port 7777!\n");
  }
  spinlock_release_irqrestore(&net_lock, flags);
}

static uint16_t tcp_udp_checksum(uint32_t src_ip, uint32_t dst_ip, uint8_t proto, const uint8_t* payload, uint16_t len);
extern void *memset(void *dst, int c, size_t n);

static uint32_t next_tcp_isn(void) {
  static uint32_t isn_seq = 0x10203041u;
  uint32_t t = (uint32_t)timer_get_us();
  isn_seq += 64001u + (t & 0x3FFFu);
  return isn_seq ? isn_seq : 1001u;
}

static void pcb_reset_locked(struct socket_pcb *pcb, int protocol) {
  memset(pcb, 0, offsetof(struct socket_pcb, rx_buf));
  pcb->in_use = 1;
  pcb->protocol = protocol;
  pcb->local_ip = local_ip;
  pcb->state = SOCKET_CLOSED;
  pcb->seq = 1000;
  pcb->tx_una = 1000;
  pcb->tx_nxt = 1000;
  pcb->tx_write_seq = 1000;
  pcb->tx_wnd = 65535;
  pcb->tx_rto_ms = TCP_RTO_INIT_MS;
  pcb->peer_mss = TCP_MAX_PAYLOAD;
  pcb->tcp_nodelay = 1;
}

static void reap_stale_pcbs_locked(uint64_t now_ms) {
  if (!sockets) return;
  for (int i = 0; i < MAX_SOCKETS; i++) {
    if (!sockets[i].in_use) continue;
    if (sockets[i].app_closed) {
      sockets[i].in_use = 0;
      sockets[i].state = SOCKET_CLOSED;
    } else if (sockets[i].protocol == IP_PROTO_TCP &&
               sockets[i].state == SOCKET_SYN_RCVD &&
               now_ms - sockets[i].syn_last_ms > TCP_SYN_RCVD_TIMEOUT_MS) {
      sockets[i].in_use = 0;
      sockets[i].state = SOCKET_CLOSED;
      sockets[i].parent = 0;
    }
  }
}

static struct socket_pcb *pcb_alloc_locked(int protocol) {
  if (!sockets) return NULL;
  for (int i = 0; i < MAX_SOCKETS; i++) {
    if (!sockets[i].in_use) {
      pcb_reset_locked(&sockets[i], protocol);
      return &sockets[i];
    }
  }
  reap_stale_pcbs_locked(timer_get_ms());
  for (int i = 0; i < MAX_SOCKETS; i++) {
    if (!sockets[i].in_use) {
      pcb_reset_locked(&sockets[i], protocol);
      return &sockets[i];
    }
  }
  return NULL;
}

static struct socket_pcb *remote_find_listener_locked(uint32_t dst_ip_be, uint16_t port_host) {
  if (!sockets) return NULL;
  struct socket_pcb *wild = NULL;
  for (int i = 0; i < MAX_SOCKETS; i++) {
    if (!sockets[i].in_use || sockets[i].protocol != IP_PROTO_TCP) continue;
    if (!sockets[i].listening || sockets[i].bound_port != port_host) continue;
    if (sockets[i].bind_ip == dst_ip_be) return &sockets[i];
    if (sockets[i].bind_ip == 0 && !wild) wild = &sockets[i];
  }
  return wild;
}

#if defined(KERNEL_MODE_UNIT_TEST) || defined(NET_HOST_TEST)
static int net_test_tx_suppress = 0;

void net_test_set_tx_suppress(int on) {
  net_test_tx_suppress = on;
}
#endif

static void send_raw_tcp_frame(uint32_t src_ip, uint32_t dst_ip,
                               uint16_t src_port, uint16_t dst_port,
                               const uint8_t dst_mac[6],
                               uint32_t seq_num, uint32_t ack_num,
                               uint8_t flags, uint16_t window,
                               const uint8_t *opts, uint8_t opt_len,
                               const void *data, uint16_t data_len) {
  uint8_t packet[1500];
  uint16_t tcp_hdr_len = (uint16_t)(sizeof(struct tcp_hdr) + opt_len);
  uint16_t max_data = (uint16_t)(1500u - sizeof(struct eth_hdr) - sizeof(struct ipv4_hdr) - tcp_hdr_len);
  if (data_len > max_data) data_len = max_data;
  uint32_t total_len = sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + tcp_hdr_len + data_len;

  struct eth_hdr* eth = (struct eth_hdr*)packet;
  struct ipv4_hdr* ip = (struct ipv4_hdr*)(packet + sizeof(struct eth_hdr));
  struct tcp_hdr* tcp = (struct tcp_hdr*)(packet + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr));
  uint8_t* opt_dst = (uint8_t*)tcp + sizeof(struct tcp_hdr);
  uint8_t* payload = opt_dst + opt_len;

  for (int i = 0; i < 6; i++) {
    eth->dst_mac[i] = dst_mac[i];
    eth->src_mac[i] = local_mac[i];
  }
  eth->type = htons(ETH_TYPE_IPV4);

  ip->version = 4;
  ip->ihl = 5;
  ip->tos = 0;
  ip->total_len = htons((uint16_t)(sizeof(struct ipv4_hdr) + tcp_hdr_len + data_len));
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
  tcp->seq = htonl(seq_num);
  tcp->ack = htonl(ack_num);
  tcp->data_offset = (uint8_t)(tcp_hdr_len / 4u);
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
  tcp->window_size = htons(window);
  tcp->checksum = 0;
  tcp->urgent_ptr = 0;

  if (opt_len > 0 && opts) {
    net_memcpy(opt_dst, opts, opt_len);
  }
  if (data_len > 0 && data) {
    net_memcpy(payload, data, data_len);
  }

  tcp->checksum = tcp_udp_checksum(src_ip, dst_ip, IP_PROTO_TCP,
                                   (const uint8_t*)tcp,
                                   (uint16_t)(tcp_hdr_len + data_len));
#if defined(KERNEL_MODE_UNIT_TEST) || defined(NET_HOST_TEST)
  if (!net_test_tx_suppress)
#endif
  virtio_net_send(packet, total_len);
}

static void send_synack_segment(struct socket_pcb *sp, uint32_t syn_seq) {
  uint8_t opts[8];
  uint8_t opt_len = 0;
  if (sp->rcv_wscale > 0) {
    /* MSS (1446) + NOP + Window Scale */
    opts[0] = 2;
    opts[1] = 4;
    opts[2] = (uint8_t)(TCP_MAX_PAYLOAD >> 8);
    opts[3] = (uint8_t)(TCP_MAX_PAYLOAD & 0xFF);
    opts[4] = 1; /* NOP */
    opts[5] = 3;
    opts[6] = 3;
    opts[7] = sp->rcv_wscale;
    opt_len = 8;
  }
  uint32_t rx_free = SOCKET_RX_BUF_SIZE - (sp->rx_tail - sp->rx_head);
  uint16_t win = (uint16_t)(rx_free > 0xFFFFu ? 0xFFFFu : rx_free); /* SYN window is unscaled */
  send_raw_tcp_frame(sp->local_ip, sp->remote_ip, sp->local_port, sp->remote_port,
                     sp->cached_mac, syn_seq, sp->ack, 0x12, win, opts, opt_len, NULL, 0);
}

static void parse_tcp_syn_options(const uint8_t *opts, uint32_t opt_len,
                                  uint16_t *mss_out, int *wscale_out) {
  uint32_t idx = 0;
  while (idx < opt_len) {
    uint8_t kind = opts[idx];
    if (kind == 0) break;       /* EOL */
    if (kind == 1) { idx++; continue; } /* NOP */
    if (idx + 1 >= opt_len) break;
    uint8_t olen = opts[idx + 1];
    if (olen < 2 || idx + olen > opt_len) break;
    if (kind == 2 && olen == 4) {
      uint16_t mss = (uint16_t)(((uint16_t)opts[idx + 2] << 8) | opts[idx + 3]);
      if (mss < 536) mss = 536;
      if (mss > TCP_MAX_PAYLOAD) mss = TCP_MAX_PAYLOAD;
      *mss_out = mss;
    } else if (kind == 3 && olen == 3 && wscale_out) {
      uint8_t ws = opts[idx + 2];
      if (ws > 14) ws = 14;
      *wscale_out = (int)ws;
    }
    idx += olen;
  }
}

static uint32_t pcb_rx_store_locked(struct socket_pcb *pcb, const uint8_t *data,
                                    uint32_t avail_len) {
  uint32_t free_space = SOCKET_RX_BUF_SIZE - (pcb->rx_tail - pcb->rx_head);
  uint32_t to_store = avail_len < free_space ? avail_len : free_space;
  if (to_store == 0) return 0;
  uint32_t tail_idx = pcb->rx_tail % SOCKET_RX_BUF_SIZE;
  uint32_t first = SOCKET_RX_BUF_SIZE - tail_idx;
  if (first >= to_store) {
    net_memcpy((void *)&pcb->rx_buf[tail_idx], data, to_store);
  } else {
    net_memcpy((void *)&pcb->rx_buf[tail_idx], data, first);
    net_memcpy((void *)&pcb->rx_buf[0], data + first, to_store - first);
  }
  extern void arch_memory_barrier(void);
  arch_memory_barrier();
  pcb->rx_tail += to_store;
  pcb->ack += to_store;
  return to_store;
}

static void handle_tcp(struct ipv4_hdr* ip, uint8_t* packet, uint32_t len, const uint8_t* src_mac) {
  if (len < sizeof(struct tcp_hdr)) return;
  struct tcp_hdr* tcp = (struct tcp_hdr*)packet;
  uint32_t data_offset = (uint32_t)tcp->data_offset * 4u;
  if (data_offset < sizeof(struct tcp_hdr) || data_offset > len) return;
  if (ip->dst_ip == 0xFFFFFFFFu) return;

  uint32_t data_len = len - data_offset;
  uint16_t dst_port = ntohs(tcp->dst_port);
  uint16_t src_port = ntohs(tcp->src_port);
  uint32_t seg_seq = ntohl(tcp->seq);
  uint32_t seg_ack = ntohl(tcp->ack);

  int waiter = 0;
  int need_wake = 0;

  uint64_t flags = spinlock_acquire_irqsave(&net_lock);
  if (!sockets) { /* no table reserved yet: nothing can match */
    spinlock_release_irqrestore(&net_lock, flags);
    return;
  }

  struct socket_pcb *matched = NULL;
  for (int i = 0; i < MAX_SOCKETS; i++) {
    if (sockets[i].in_use && sockets[i].protocol == IP_PROTO_TCP &&
        !sockets[i].listening && sockets[i].state != SOCKET_CLOSED &&
        sockets[i].local_port == dst_port &&
        sockets[i].remote_port == src_port &&
        sockets[i].remote_ip == ip->src_ip) {
      matched = &sockets[i];
      break;
    }
  }

  if (matched) {
    if (src_mac && !matched->mac_cached) {
      for (int m = 0; m < 6; m++) matched->cached_mac[m] = src_mac[m];
      matched->mac_cached = 1;
    }

    if (tcp->rst) {
      if (matched->state == SOCKET_SYN_RCVD) {
        matched->in_use = 0;
        matched->state = SOCKET_CLOSED;
        matched->parent = 0;
      } else {
        matched->connect_err =
            (matched->state == SOCKET_SYN_SENT) ? ECONNREFUSED : ECONNRESET;
        matched->state = SOCKET_CLOSED;
        matched->connect_started = 0;
        if (matched->app_closed) matched->in_use = 0;
        need_wake = 1;
      }
    } else if (matched->state == SOCKET_SYN_SENT) {
      if (tcp->syn && tcp->ack_flag) {
        uint16_t peer_mss = TCP_MAX_PAYLOAD;
        if (data_offset > sizeof(struct tcp_hdr)) {
          parse_tcp_syn_options(packet + sizeof(struct tcp_hdr),
                                data_offset - sizeof(struct tcp_hdr),
                                &peer_mss, NULL);
        }
        matched->peer_mss = peer_mss;
        matched->state = SOCKET_ESTABLISHED;
        matched->ack = seg_seq + 1u;
        matched->seq = seg_ack;
        matched->tx_una = seg_ack;
        matched->tx_nxt = seg_ack;
        matched->tx_write_seq = seg_ack;
        matched->tx_wnd = ntohs(tcp->window_size);
        matched->tx_rto_ms = TCP_RTO_INIT_MS;
        matched->connect_err = 0;
        matched->connect_started = 1;
        if (matched->mac_cached) {
          send_tcp_segment(matched, 0x10, NULL, 0);
        }
        need_wake = 1;
      }
    } else if (matched->state == SOCKET_SYN_RCVD) {
      if (tcp->syn && !tcp->ack_flag) {
        /* Client retransmitted SYN (our SYN|ACK was lost). */
        if (matched->mac_cached) {
          send_synack_segment(matched, matched->tx_una);
        }
      } else if (tcp->ack_flag) {
        if (seg_ack == matched->seq) {
          matched->tx_una = matched->seq;
          matched->tx_nxt = matched->seq;
          matched->tx_write_seq = matched->seq;
          matched->tx_wnd = (uint32_t)ntohs(tcp->window_size) << matched->snd_wscale;
          matched->tx_rto_ms = TCP_RTO_INIT_MS;
          matched->accepted = 1;
          matched->state = SOCKET_ESTABLISHED;
          struct socket_pcb *lp = matched->parent;
          matched->parent = 0;
          int queued = 0;
          if (lp && lp->in_use && lp->listening) {
            int used = lp->lo_tail - lp->lo_head;
            int backlog = lp->lo_backlog ? lp->lo_backlog : 16;
            if (used < backlog && used < 16) {
              lp->lo_q[lp->lo_tail % 16] = matched;
              lp->lo_tail++;
              waiter = lp->lo_waiter;
              lp->lo_waiter = 0;
              need_wake = 1;
              queued = 1;
            }
          }
          if (!queued) {
            if (matched->mac_cached) {
              send_raw_tcp_frame(matched->local_ip, matched->remote_ip,
                                 matched->local_port, matched->remote_port,
                                 matched->cached_mac, matched->seq, 0,
                                 0x04, 0, NULL, 0, NULL, 0);
            }
            matched->in_use = 0;
            matched->state = SOCKET_CLOSED;
          } else {
            int send_ack = 0;
            if (data_len > 0 && seg_seq == matched->ack) {
              pcb_rx_store_locked(matched, packet + data_offset, data_len);
              send_ack = 1;
            }
            if (tcp->fin && seg_seq + data_len == matched->ack) {
              matched->ack++;
              matched->state = SOCKET_CLOSE_WAIT;
              matched->connect_err = 0;
              send_ack = 1;
            }
            if (send_ack && matched->mac_cached) {
              send_tcp_segment(matched, 0x10, NULL, 0);
            }
          }
        } else {
          if (matched->mac_cached) {
            send_raw_tcp_frame(matched->local_ip, matched->remote_ip,
                               matched->local_port, matched->remote_port,
                               matched->cached_mac, seg_ack, 0,
                               0x04, 0, NULL, 0, NULL, 0);
          }
          matched->in_use = 0;
          matched->state = SOCKET_CLOSED;
          matched->parent = 0;
        }
      }
    } else {
      /* ESTABLISHED, CLOSE_WAIT, FIN_WAIT, LAST_ACK */
      int send_ack = 0;
      if (tcp->ack_flag) {
        uint32_t new_wnd = (uint32_t)ntohs(tcp->window_size) << matched->snd_wscale;
        if ((int32_t)(seg_ack - matched->tx_una) > 0 &&
            (int32_t)(seg_ack - matched->tx_nxt) <= 0) {
          matched->tx_una = seg_ack;
          matched->tx_wnd = new_wnd;
          matched->tx_dup_acks = 0;
          matched->tx_rto_retries = 0;
          matched->tx_rto_ms = TCP_RTO_INIT_MS;
          if (matched->tx_una != matched->tx_nxt) {
            matched->tx_last_sent_ms = timer_get_ms();
          }
          need_wake = 1;
          if (matched->state == SOCKET_LAST_ACK && seg_ack == matched->seq) {
            matched->state = SOCKET_CLOSED;
            if (matched->app_closed) matched->in_use = 0;
          } else if (matched->state == SOCKET_FIN_WAIT && seg_ack == matched->seq) {
            matched->fin_acked = 1;
          }
          if ((matched->state == SOCKET_ESTABLISHED || matched->state == SOCKET_CLOSE_WAIT) &&
              (int32_t)(matched->tx_write_seq - matched->tx_nxt) > 0 &&
              new_wnd > 0) {
            tcp_tx_pump_locked(matched, 8);
          }
        } else if (seg_ack == matched->tx_una) {
          if (new_wnd != matched->tx_wnd) {
            matched->tx_wnd = new_wnd;
            matched->tx_dup_acks = 0;
            need_wake = 1;
            if ((matched->state == SOCKET_ESTABLISHED || matched->state == SOCKET_CLOSE_WAIT) &&
                (int32_t)(matched->tx_write_seq - matched->tx_nxt) > 0 &&
                new_wnd > 0) {
              tcp_tx_pump_locked(matched, 8);
            }
          } else if (data_len == 0 && !tcp->fin && !tcp->syn &&
                     (int32_t)(matched->tx_nxt - matched->tx_una) > 0) {
            matched->tx_dup_acks++;
            if (matched->tx_dup_acks == 3) {
              tcp_tx_retransmit_locked(matched);
            }
          }
        }
      }

      if (matched->in_use && data_len > 0 &&
          (matched->state == SOCKET_ESTABLISHED || matched->state == SOCKET_FIN_WAIT)) {
        if (seg_seq == matched->ack) {
          uint32_t stored = 0;
          if (!matched->rx_shutdown) {
            stored = pcb_rx_store_locked(matched, packet + data_offset, data_len);
            if (stored < data_len) {
              matched->rx_drops += (data_len - stored);
              matched->rx_drop_segments++;
            }
          } else {
            matched->ack += data_len;
          }
          if (stored > 0) need_wake = 1;
          send_ack = 1;
        } else if ((int32_t)(seg_seq - matched->ack) < 0 &&
                   (int32_t)((seg_seq + data_len) - matched->ack) > 0) {
          uint32_t skip = matched->ack - seg_seq;
          uint32_t rem = data_len - skip;
          uint32_t stored = 0;
          if (!matched->rx_shutdown) {
            stored = pcb_rx_store_locked(matched, packet + data_offset + skip, rem);
          } else {
            matched->ack += rem;
          }
          if (stored > 0) need_wake = 1;
          send_ack = 1;
        } else {
          if ((int32_t)(seg_seq - matched->ack) > 0) {
            matched->rx_drops += data_len;
            matched->rx_drop_segments++;
            if (matched->rx_drop_segments == 1) {
              uart_puts("[NET] rx flow-control drop: ring full / out-of-order, seq_off=");
              print_int((int)(matched->ack - seg_seq));
              uart_puts("\n");
            }
          }
          send_ack = 1;
        }
      }

      if (matched->in_use && tcp->fin && (seg_seq + data_len == matched->ack)) {
        matched->ack++;
        send_ack = 1;
        need_wake = 1;
        if (matched->state == SOCKET_ESTABLISHED) {
          matched->state = SOCKET_CLOSE_WAIT;
          matched->connect_err = 0;
        } else if (matched->state == SOCKET_FIN_WAIT) {
          matched->state = SOCKET_CLOSED;
          if (matched->app_closed) matched->in_use = 0;
        }
      }

      if (send_ack && matched->in_use && matched->mac_cached) {
        send_tcp_segment(matched, 0x10, NULL, 0);
      }
    }
  } else if (local_ip != 0 && ip->dst_ip == local_ip) {
    if (tcp->syn && !tcp->ack_flag && !tcp->rst) {
      struct socket_pcb *lp = remote_find_listener_locked(ip->dst_ip, dst_port);
      if (lp) {
        int q_used = lp->lo_tail - lp->lo_head;
        int half_open = 0;
        for (int i = 0; i < MAX_SOCKETS; i++) {
          if (sockets[i].in_use && sockets[i].state == SOCKET_SYN_RCVD &&
              sockets[i].parent == lp) {
            half_open++;
          }
        }
        int backlog = lp->lo_backlog ? lp->lo_backlog : 16;
        if (q_used + half_open < backlog && q_used < 16) {
          struct socket_pcb *sp = pcb_alloc_locked(IP_PROTO_TCP);
          if (sp) {
            uint16_t peer_mss = TCP_MAX_PAYLOAD;
            int peer_wscale = -1;
            if (data_offset > sizeof(struct tcp_hdr)) {
              parse_tcp_syn_options(packet + sizeof(struct tcp_hdr),
                                    data_offset - sizeof(struct tcp_hdr),
                                    &peer_mss, &peer_wscale);
            }
            uint32_t isn = next_tcp_isn();
            sp->local_ip = ip->dst_ip;
            sp->local_port = lp->bound_port;
            sp->remote_ip = ip->src_ip;
            sp->remote_port = src_port;
            sp->state = SOCKET_SYN_RCVD;
            sp->parent = lp;
            sp->connect_started = 1;
            sp->so_reuseaddr = lp->so_reuseaddr;
            sp->so_reuseport = lp->so_reuseport;
            sp->tcp_nodelay = lp->tcp_nodelay;
            sp->peer_mss = peer_mss;
            if (peer_wscale >= 0) {
              sp->snd_wscale = (uint8_t)peer_wscale;
              sp->rcv_wscale = 6; /* 4 MiB >> 6 = 65536 */
            }
            sp->ack = seg_seq + 1u;
            sp->seq = isn + 1u;
            sp->tx_una = isn;
            sp->tx_nxt = isn + 1u;
            sp->tx_write_seq = isn + 1u;
            sp->tx_wnd = ntohs(tcp->window_size); /* SYN window is unscaled */
            sp->syn_last_ms = timer_get_ms();
            sp->syn_retries = 1;
            if (src_mac) {
              for (int m = 0; m < 6; m++) sp->cached_mac[m] = src_mac[m];
              sp->mac_cached = 1;
            }
            if (sp->mac_cached) {
              send_synack_segment(sp, isn);
            }
          }
        }
      } else if (src_mac) {
        /* No listener on dst_port: reply RST|ACK immediately. */
        send_raw_tcp_frame(ip->dst_ip, ip->src_ip, dst_port, src_port,
                           src_mac, 0, seg_seq + 1u, 0x14, 0, NULL, 0, NULL, 0);
      }
    } else if (tcp->fin && !tcp->rst && src_mac) {
      /* Peer retransmitted FIN after we freed our PCB: stateless ACK. */
      send_raw_tcp_frame(ip->dst_ip, ip->src_ip, dst_port, src_port,
                         src_mac, seg_ack, seg_seq + data_len + 1u,
                         0x10, 0, NULL, 0, NULL, 0);
    } else if (!tcp->rst && data_len > 0 && src_mac) {
      send_raw_tcp_frame(ip->dst_ip, ip->src_ip, dst_port, src_port,
                         src_mac, seg_ack, 0, 0x04, 0, NULL, 0, NULL, 0);
    }
  }

  spinlock_release_irqrestore(&net_lock, flags);
  if (waiter > 0) process_wakeup(waiter - 1);
  if (need_wake) poll_notify();
}

static void handle_icmp(struct ipv4_hdr* ip, uint8_t* packet, uint32_t len) {
  if (len < sizeof(struct icmp_hdr)) return;
  struct icmp_hdr* icmp = (struct icmp_hdr*)packet;

  if (icmp->type == 8 && icmp->code == 0) { // Echo request
    // Send Echo reply
    uint8_t reply[1500];
    uint32_t reply_len = sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + len;

    struct eth_hdr* eth_out = (struct eth_hdr*)reply;
    struct ipv4_hdr* ip_out = (struct ipv4_hdr*)(reply + sizeof(struct eth_hdr));
    struct icmp_hdr* icmp_out = (struct icmp_hdr*)(reply + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr));

    uint8_t dest_mac[6];
    if (!arp_resolve(ip->src_ip, dest_mac)) return; // Don't reply if we don't know MAC

    for(int i=0; i<6; i++) {
      eth_out->dst_mac[i] = dest_mac[i];
      eth_out->src_mac[i] = local_mac[i];
    }
    eth_out->type = htons(ETH_TYPE_IPV4);

    ip_out->version = 4; // IPv4
    ip_out->ihl = 5; // Internet Header Length: 5 32-bit words (20 bytes, no options)
    ip_out->tos = 0; // Type of Service: routine traffic
    ip_out->total_len = htons(sizeof(struct ipv4_hdr) + len);
    ip_out->id = 0; // Identification: 0 since we don't fragment
    ip_out->frag_off = 0; // Fragment Offset: 0 (no fragmentation)
    ip_out->ttl = 64; // Time to Live: standard default value
    ip_out->protocol = IP_PROTO_ICMP; // Next level protocol: ICMP
    ip_out->checksum = 0; // Initial checksum is 0 for calculation
    ip_out->src_ip = local_ip;
    ip_out->dst_ip = ip->src_ip;
    ip_out->checksum = net_checksum(ip_out, sizeof(struct ipv4_hdr));

    for (uint32_t i = 0; i < len; i++) {
      ((uint8_t*)icmp_out)[i] = packet[i];
    }
    icmp_out->type = 0; // Echo reply
    icmp_out->checksum = 0;
    icmp_out->checksum = net_checksum(icmp_out, len);

    virtio_net_send(reply, reply_len);
  }
}

__attribute__((noinline)) static void safe_print_int(int val) {
  extern void uart_putc(char c);
  if (val < 0) {
    uart_putc('-');
    val = -val;
  }
  if (val == 0) {
    uart_putc('0');
    return;
  }
  char buf[16];
  int idx = 0;
  while (val > 0) {
    buf[idx++] = (char)('0' + (val % 10));
    val /= 10;
  }
  while (idx > 0)
    uart_putc(buf[--idx]);
}

/* ---- cp/nfs: IPv4 receive-side reassembly -------------------------------
 * The stack never EMITS a fragment (every request is under one frame), but a
 * large UDP reply -- an NFS READ of 32 KiB -- arrives from slirp as ~23 IP
 * fragments.  Without reassembly the client had to cap READ at 1344 bytes so
 * that a reply always fit one frame (~1.7 ms per 1.3 KiB RPC through slirp).
 *
 * Slots are keyed by (src, dst, id, proto) as RFC 791 prescribes.  Received
 * bytes are tracked in 8-byte units (the fragment-offset granularity), so a
 * duplicate fragment never counts twice and completion is "every unit up to
 * the last fragment's end is present".  A slot that has not completed within
 * IPR_TIMEOUT_MS, or the oldest one when all are busy, is dropped: a lost
 * fragment costs that one datagram, and the RPC layer retries.  Delivery runs
 * with ipr_lock RELEASED (the slot is detached first), so the UDP handler's
 * net_lock never nests inside it. */
#define IPR_SLOTS 8
#define IPR_MAX 65535u
#define IPR_UNITS ((IPR_MAX + 7u) / 8u)
#define IPR_TIMEOUT_MS 1000
struct ipr_slot {
  int state;               /* 0 free, 1 collecting, 2 delivering */
  uint32_t src, dst;
  uint16_t id;
  uint8_t proto;
  uint32_t total;          /* payload length once the last fragment is in, else 0 */
  uint32_t have;           /* payload bytes present */
  uint64_t t_ms;
  struct ipv4_hdr hdr;     /* the first fragment's header */
  uint8_t units[(IPR_UNITS + 7u) / 8u];
  uint8_t data[IPR_MAX];
};
static struct ipr_slot ipr[IPR_SLOTS];
volatile uint32_t ipr_done, ipr_dropped, ipr_frags;
/* cp/nfs2: why incomplete datagrams were dropped (ipr_dropped is the sum),
 * and complete UDP datagrams no socket took: a lost 32 KiB NFS READ reply
 * (~23 fragments) is a 500 ms stall, and these say where it was lost. */
volatile uint32_t ipr_drop_bad, ipr_drop_timeout, ipr_drop_evict, ipr_drop_full;

static void ipr_free_locked(struct ipr_slot *sl) {
  sl->state = 0;
  sl->total = 0;
  sl->have = 0;
  for (uint32_t i = 0; i < sizeof sl->units; i++) sl->units[i] = 0;
}

/* Returns the slot holding a complete datagram (state 2, owned by the
 * caller until ipr_release), or 0 while it is still incomplete / dropped. */
static struct ipr_slot *ipr_add(struct ipv4_hdr *ip, const uint8_t *payload,
                                uint32_t plen, uint32_t off, int mf) {
  if (off + plen > IPR_MAX || (mf && (plen & 7u))) {
    ipr_dropped++;
    ipr_drop_bad++;
    return 0;
  }
  uint64_t now = timer_get_ms();
  uint64_t fl = spinlock_acquire_irqsave(&ipr_lock);
  ipr_frags++;
  struct ipr_slot *sl = 0, *freeslot = 0, *oldest = 0;
  for (int i = 0; i < IPR_SLOTS; i++) {
    struct ipr_slot *c = &ipr[i];
    if (c->state == 1 && now - c->t_ms > IPR_TIMEOUT_MS) {
      ipr_free_locked(c);
      ipr_dropped++;
      ipr_drop_timeout++;
    }
    if (c->state == 1 && c->src == ip->src_ip && c->dst == ip->dst_ip &&
        c->id == ip->id && c->proto == ip->protocol) {
      sl = c;
      break;
    }
    if (c->state == 0 && !freeslot) freeslot = c;
    if (c->state == 1 && (!oldest || c->t_ms < oldest->t_ms)) oldest = c;
  }
  if (!sl) {
    sl = freeslot;
    if (!sl) {
      if (!oldest) {
        spinlock_release_irqrestore(&ipr_lock, fl);
        ipr_dropped++;
        ipr_drop_full++;
        return 0;
      }
      ipr_free_locked(oldest); /* evict the stalest incomplete datagram */
      ipr_dropped++;
      ipr_drop_evict++;
      sl = oldest;
    }
    sl->state = 1;
    sl->src = ip->src_ip;
    sl->dst = ip->dst_ip;
    sl->id = ip->id;
    sl->proto = ip->protocol;
    sl->t_ms = now;
  }
  for (uint32_t i = 0; i < plen; i++) sl->data[off + i] = payload[i];
  if (off == 0) sl->hdr = *ip;
  uint32_t u0 = off / 8u, u1 = (off + plen + 7u) / 8u;
  for (uint32_t u = u0; u < u1; u++) {
    uint8_t bit = (uint8_t)(1u << (u & 7u));
    if (sl->units[u >> 3] & bit) continue;
    sl->units[u >> 3] |= bit;
    uint32_t ub = u * 8u, ue = ub + 8u;
    if (ue > off + plen) ue = off + plen;
    sl->have += ue - ub;
  }
  if (!mf) sl->total = off + plen;
  struct ipr_slot *done = 0;
  if (sl->total && sl->have >= sl->total) {
    sl->state = 2;
    ipr_done++;
    done = sl;
  }
  spinlock_release_irqrestore(&ipr_lock, fl);
  return done;
}

/* H7-fault (docs/cp-fault.md §3): reassembly slots still collecting, and the
   payload bytes / age of the fullest one -- read at an NFS stall to tell "a
   reply arrived in part" from "nothing of it arrived".  A racy peek. */
void net_ipr_peek(uint32_t *collecting, uint32_t *have, uint32_t *age_ms) {
  uint32_t n = 0, h = 0, age = 0;
  uint64_t now = timer_get_ms();
  for (int i = 0; i < IPR_SLOTS; i++) {
    if (ipr[i].state != 1) continue;
    n++;
    if (ipr[i].have >= h) {
      h = ipr[i].have;
      age = (uint32_t)(now - ipr[i].t_ms);
    }
  }
  *collecting = n;
  *have = h;
  *age_ms = age;
}

/* H7-fault: the last frame net_rx_packet saw: ethertype, IP protocol,
   fragment field, IP total length, and the uptime (ms). */
volatile uint32_t net_rx_last_type, net_rx_last_frag, net_rx_last_len;
volatile uint64_t net_rx_last_ms;

static void ipr_release(struct ipr_slot *sl) {
  uint64_t fl = spinlock_acquire_irqsave(&ipr_lock);
  ipr_free_locked(sl);
  spinlock_release_irqrestore(&ipr_lock, fl);
}

void net_rx_packet(uint8_t* packet, uint32_t len) {
  if (len < sizeof(struct eth_hdr)) return;
  struct eth_hdr* eth = (struct eth_hdr*)packet;
  net_rx_last_type = (uint32_t)ntohs(eth->type) << 8;
  net_rx_last_frag = 0;
  net_rx_last_len = len;
  net_rx_last_ms = timer_get_ms();
  if (ntohs(eth->type) == ETH_TYPE_IPV4 && len >= sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr)) {
    const struct ipv4_hdr *lip = (const struct ipv4_hdr *)(packet + sizeof(struct eth_hdr));
    net_rx_last_type |= lip->protocol;
    net_rx_last_frag = ntohs(lip->frag_off);
    net_rx_last_len = ntohs(lip->total_len);
  }

  /*
  if (ntohs(eth->type) == ETH_TYPE_ARP) {
      uart_puts("[NET RX] ARP Packet received, len=");
      safe_print_int(len);
      uart_puts("\n");
  }
  */

  /*
  uart_puts("[NET RX] Packet received, len=");
  print_int(len);
  uart_puts(" type=");
  uart_print_hex(ntohs(eth->type));
  uart_puts("\n");
  */

  // Demultiplex incoming Ethernet frames based on EtherType
  if (ntohs(eth->type) == ETH_TYPE_ARP) {
    handle_arp(packet, len);
  } else if (ntohs(eth->type) == ETH_TYPE_IPV4) {
    if (len < sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr)) return;
    struct ipv4_hdr* ip = (struct ipv4_hdr*)(packet + sizeof(struct eth_hdr));
    /* Only learn new ARP entries from IPv4 frames addressed to us from our own
     * subnet; refresh existing peers otherwise so LAN multicast/broadcast
     * chatter (mDNS/SSDP/NetBIOS) and off-subnet traffic never pollute ARP. */
    if ((local_ip == 0U || ip->dst_ip == local_ip) &&
        (local_ip == 0U || local_netmask == 0U ||
         (ip->src_ip & local_netmask) == (local_ip & local_netmask))) {
      arp_cache_update(ip->src_ip, eth->src_mac);
    } else {
      (void)arp_cache_refresh_existing(ip->src_ip, eth->src_mac);
    }

    /* Ethernet frames shorter than the 60-byte IEEE minimum are padded
     * with zeroes by the producer (QEMU slirp pads every 54-byte header
     * only TCP segment to 60 bytes).  The L4 length MUST come from the
     * IPv4 total-length field, never from the received frame length, or
     * the trailing pad is parsed as TCP payload and prepended to the
     * socket stream as stray NULs (WK-4: six 0x00 before the HTTP
     * response on accepted connections).  A total-length smaller than the
     * IPv4 header or larger than the delivered frame is a malformed /
     * truncated datagram — drop it rather than hand the L4 handler
     * garbage (which could include the same pad bytes). */
    uint32_t iplen = (uint32_t)ntohs(ip->total_len);
    uint32_t framed_ip = len - sizeof(struct eth_hdr);
    if (iplen < sizeof(struct ipv4_hdr) || iplen > framed_ip) return;
    uint32_t l4len = iplen - sizeof(struct ipv4_hdr);

    /*
    if (ip->protocol == IP_PROTO_UDP || ip->protocol == IP_PROTO_ICMP) {
        uart_puts("[NET RX] IP Packet: proto=");
        safe_print_int(ip->protocol);
        uart_puts(" src=");
        uart_print_hex(ip->src_ip);
        uart_puts(" dst=");
        uart_print_hex(ip->dst_ip);
        uart_puts(" len=");
        safe_print_int(len);
        uart_puts("\n");
    }
    */

    /*
    uart_puts("  IPv4 packet: proto=");
    print_int(ip->protocol);
    uart_puts(" dst=");
    uart_print_hex(ip->dst_ip);
    uart_puts(" local=");
    uart_print_hex(local_ip);
    uart_puts("\n");
    */

    // Discard packets not destined for us or broadcast
    if (ip->dst_ip != local_ip && ip->dst_ip != 0xFFFFFFFF) return;

    /* cp/nfs: a fragment (MF set or a non-zero offset) goes to reassembly;
       the whole datagram is demultiplexed once its last byte is in. */
    {
      uint16_t fo = ntohs(ip->frag_off);
      uint32_t ihl = (uint32_t)ip->ihl * 4u;
      if ((fo & 0x3FFF) && ihl >= sizeof(struct ipv4_hdr) && ihl <= iplen) {
        const uint8_t *pl = packet + sizeof(struct eth_hdr) + ihl;
        struct ipr_slot *sl = ipr_add(ip, pl, iplen - ihl,
                                      (uint32_t)(fo & 0x1FFF) * 8u, (fo & 0x2000) != 0);
        if (!sl) return;
        if (sl->proto == IP_PROTO_UDP)
          handle_udp(&sl->hdr, sl->data, sl->total);
        else if (sl->proto == IP_PROTO_ICMP)
          handle_icmp(&sl->hdr, sl->data, sl->total);
        ipr_release(sl); /* TCP never fragments here (MSS-sized segments) */
        return;
      }
    }

    // Demultiplex incoming IPv4 datagrams by protocol
    if (ip->protocol == IP_PROTO_ICMP) {
      handle_icmp(ip, packet + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr), l4len);
    } else if (ip->protocol == IP_PROTO_UDP) {
      handle_udp(ip, packet + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr), l4len);
    } else if (ip->protocol == IP_PROTO_TCP) {
      handle_tcp(ip, packet + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr), l4len, eth->src_mac);
    }
  }
}

/* L57: socket-allocation telemetry (see the port comment inside). */
volatile uint32_t net_sock_created;
volatile uint32_t net_port_dup;
int net_sockets_in_use(void);

struct socket_pcb* net_socket_create(int protocol) {
  /* The table is frame-backed (see the declaration): reserve it before
     taking net_lock (frame_alloc_contig takes frame_lock, which must never
     nest under net_lock). */
  if (net_sockets_reserve() != 0) return NULL;
  uint64_t flags = spinlock_acquire_irqsave(&net_lock);
  struct socket_pcb *pcb = pcb_alloc_locked(protocol);
  if (pcb) {
    int i = (int)(pcb - sockets);
    /* L57: allocate an ephemeral port no live socket holds and count skips. */
    static uint32_t next_port = 49152;
    uint16_t port = 0;
    int port_skips = 0;
    for (int guard = 0; guard < 16384; guard++) {
      uint32_t cand = next_port++;
      if (next_port > 65535u) next_port = 49152u;
      if (cand < 49152u) cand = 49152u;
      port = (uint16_t)cand;
      int clash = 0;
      for (int j = 0; j < MAX_SOCKETS; j++) {
        if (j != i && sockets[j].in_use &&
            (sockets[j].local_port == port || sockets[j].bound_port == port)) {
          clash = 1;
          break;
        }
      }
      if (!clash) break;
      port_skips++;
    }
    pcb->local_port = port;
    net_sock_created++;
    if (port_skips) net_port_dup += (uint32_t)port_skips;
    spinlock_release_irqrestore(&net_lock, flags);
    if (port_skips) {
      static int skip_rows;
      if (skip_rows < 16) {
        skip_rows++;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[NSPORT] skipped=");
        kl_i(&kl, port_skips);
        kl_s(&kl, " for port=");
        kl_i(&kl, (long)port);
        kl_s(&kl, " created=");
        kl_i(&kl, (long)net_sock_created);
        kl_c(&kl, '\n');
        kl_emit(&kl);
      }
    }
    if ((net_sock_created & 4095u) == 0) {
      struct kline ks;
      kl_init(&ks);
      kl_s(&ks, "[NSOCK] created=");
      kl_i(&ks, (long)net_sock_created);
      kl_s(&ks, " port_dups_skipped=");
      kl_i(&ks, (long)net_port_dup);
      kl_s(&ks, " inuse=");
      kl_i(&ks, (long)net_sockets_in_use());
      kl_c(&ks, '\n');
      kl_emit(&ks);
    }
    return pcb;
  }
  spinlock_release_irqrestore(&net_lock, flags);
  return NULL;
}

/* L57: how many socket PCBs are live right now.  MAX_SOCKETS is 16 and the
 * NFS READ path needs one socket per concurrent reader (one cached plus a
 * temporary per extra thread), so "the reply never came" and "there was no
 * socket to ask on" must be distinguishable from the log. */
int net_sockets_in_use(void) {
  uint64_t flags = spinlock_acquire_irqsave(&net_lock);
  int n = 0;
  if (sockets)
    for (int i = 0; i < MAX_SOCKETS; i++)
      if (sockets[i].in_use) n++;
  spinlock_release_irqrestore(&net_lock, flags);
  return n;
}

// Pseudo header for TCP/UDP checksum
struct pseudo_hdr {
  uint32_t src_ip;
  uint32_t dst_ip;
  uint8_t zero;
  uint8_t protocol;
  uint16_t length;
} __attribute__((packed));

static uint16_t tcp_udp_checksum(uint32_t src_ip, uint32_t dst_ip, uint8_t proto, const uint8_t* payload, uint16_t len) {
  struct pseudo_hdr phdr;
  phdr.src_ip = src_ip;
  phdr.dst_ip = dst_ip;
  phdr.zero = 0;
  phdr.protocol = proto;
  phdr.length = htons(len);

  uint32_t sum = 0;
  const uint16_t* ptr = (const uint16_t*)&phdr;
  for (int i = 0; i < sizeof(struct pseudo_hdr)/2; i++) {
    sum += ptr[i];
  }
  ptr = (const uint16_t*)payload;
  int remaining = len;
  while (remaining > 1) {
    sum += *ptr++;
    remaining -= 2;
  }
  if (remaining == 1) {
    sum += *(const uint8_t*)ptr;
  }
  while (sum >> 16) {
    sum = (sum & 0xffff) + (sum >> 16);
  }
  return ~sum;
}

static void send_tcp_segment_at(struct socket_pcb* pcb, uint8_t flags,
                                uint32_t seq_num, const void* data,
                                uint16_t data_len) {
  if (data_len > TCP_MAX_PAYLOAD) {
    static int payload_clamp_warned = 0;
    if (!payload_clamp_warned) {
      payload_clamp_warned = 1;
      uart_puts("[NET] Error: send_tcp_segment payload clamp (caller must segment)\n");
    }
    data_len = TCP_MAX_PAYLOAD;
  }

  uint8_t dest_mac[6];
  if (pcb->mac_cached) {
    for (int i = 0; i < 6; i++) dest_mac[i] = pcb->cached_mac[i];
  } else if (!arp_resolve(pcb->remote_ip, dest_mac)) {
    for (int i = 0; i < 6; i++) dest_mac[i] = 0xFF;
  } else {
    for (int i = 0; i < 6; i++) pcb->cached_mac[i] = dest_mac[i];
    pcb->mac_cached = 1;
  }

  uint32_t rx_free = SOCKET_RX_BUF_SIZE - (pcb->rx_tail - pcb->rx_head);
  if (!(flags & 0x02)) rx_free >>= pcb->rcv_wscale;
  uint16_t win = (uint16_t)(rx_free > 0xFFFFu ? 0xFFFFu : rx_free);

  send_raw_tcp_frame(pcb->local_ip, pcb->remote_ip, pcb->local_port,
                     pcb->remote_port, dest_mac, seq_num, pcb->ack, flags,
                     win, NULL, 0, data, data_len);
}

static void send_tcp_segment(struct socket_pcb* pcb, uint8_t flags, const void* data, uint16_t data_len) {
  send_tcp_segment_at(pcb, flags, pcb->seq, data, data_len);
  if (flags & 0x02) pcb->seq++; // SYN consumes sequence
  if (flags & 0x01) pcb->seq++; // FIN consumes sequence
  pcb->seq += data_len;
}

static void send_tcp_txbuf_segment(struct socket_pcb* pcb, uint8_t flags,
                                   uint32_t seq_num, uint16_t seg_len) {
  uint32_t idx = seq_num & (SOCKET_TX_BUF_SIZE - 1u);
  uint32_t first = SOCKET_TX_BUF_SIZE - idx;
  if (first >= seg_len) {
    send_tcp_segment_at(pcb, flags, seq_num, &pcb->tx_buf[idx], seg_len);
  } else {
    uint8_t tmp[TCP_MAX_PAYLOAD];
    net_memcpy(tmp, &pcb->tx_buf[idx], first);
    net_memcpy(tmp + first, &pcb->tx_buf[0], seg_len - first);
    send_tcp_segment_at(pcb, flags, seq_num, tmp, seg_len);
  }
}

static void tcp_tx_retransmit_locked(struct socket_pcb* pcb) {
  int32_t unacked = (int32_t)(pcb->tx_nxt - pcb->tx_una);
  if (unacked <= 0 || !pcb->mac_cached) return;
  uint16_t mss = pcb->peer_mss ? pcb->peer_mss : TCP_MAX_PAYLOAD;
  uint16_t rlen = (uint32_t)unacked > mss ? mss : (uint16_t)unacked;
  send_tcp_txbuf_segment(pcb, 0x18, pcb->tx_una, rlen);
}

static int tcp_tx_pump_locked(struct socket_pcb* pcb, int max_segs) {
  int sent_segs = 0;
  uint16_t mss = pcb->peer_mss ? pcb->peer_mss : TCP_MAX_PAYLOAD;
#if defined(__x86_64__)
  extern int virtio_net_tx_free(void);
#endif
  while (sent_segs < max_segs) {
    int32_t unsent = (int32_t)(pcb->tx_write_seq - pcb->tx_nxt);
    if (unsent <= 0) break;
    int32_t wnd_rem = (int32_t)((pcb->tx_una + pcb->tx_wnd) - pcb->tx_nxt);
    if (wnd_rem <= 0) break;
#if defined(__x86_64__)
    if (virtio_net_tx_free() <= 0) break;
#endif
    uint32_t chunk = (uint32_t)unsent;
    if (chunk > (uint32_t)wnd_rem) chunk = (uint32_t)wnd_rem;
    if (chunk > mss) chunk = mss;
    if (!pcb->tcp_nodelay && chunk < mss &&
        (int32_t)(pcb->tx_nxt - pcb->tx_una) > 0 && chunk == (uint32_t)unsent) {
      break;
    }
    uint8_t fl = (chunk == (uint32_t)unsent) ? 0x18 : 0x10;
    if (pcb->tx_una == pcb->tx_nxt) {
      pcb->tx_last_sent_ms = timer_get_ms();
    }
    send_tcp_txbuf_segment(pcb, fl, pcb->tx_nxt, (uint16_t)chunk);
    pcb->tx_nxt += chunk;
    pcb->seq = pcb->tx_nxt;
    sent_segs++;
  }
  return sent_segs;
}

static void tcp_tx_check_rto_locked(struct socket_pcb* pcb) {
  if (pcb->state != SOCKET_ESTABLISHED && pcb->state != SOCKET_CLOSE_WAIT &&
      pcb->state != SOCKET_FIN_WAIT && pcb->state != SOCKET_LAST_ACK) {
    return;
  }
  uint64_t now = timer_get_ms();
  if ((int32_t)(pcb->tx_nxt - pcb->tx_una) > 0) {
    uint32_t rto = pcb->tx_rto_ms ? pcb->tx_rto_ms : TCP_RTO_INIT_MS;
    if (now - pcb->tx_last_sent_ms >= (uint64_t)rto) {
      /* Go-back-N from tx_una on RTO so an unbuffered peer recovers in 1 RTT. */
      if (pcb->tx_wnd > 0 && pcb->mac_cached) {
        pcb->tx_nxt = pcb->tx_una;
        pcb->seq = pcb->tx_una;
        tcp_tx_pump_locked(pcb, 8);
      } else {
        tcp_tx_retransmit_locked(pcb);
      }
      pcb->tx_last_sent_ms = now;
      pcb->tx_rto_ms = rto * 2u;
      if (pcb->tx_rto_ms > TCP_RTO_MAX_MS) pcb->tx_rto_ms = TCP_RTO_MAX_MS;
      pcb->tx_rto_retries++;
      if (pcb->tx_rto_retries > 12) {
        pcb->connect_err = ETIMEDOUT;
        pcb->state = SOCKET_CLOSED;
        pcb->connect_started = 0;
      }
    }
  } else if (pcb->tx_wnd == 0 &&
             (int32_t)(pcb->tx_write_seq - pcb->tx_una) > 0 &&
             pcb->mac_cached) {
    if (now - pcb->tx_last_sent_ms >= TCP_ZWP_MS) {
      uint8_t b = pcb->tx_buf[pcb->tx_una & (SOCKET_TX_BUF_SIZE - 1u)];
      send_tcp_segment_at(pcb, 0x10, pcb->tx_una, &b, 1);
      pcb->tx_nxt = pcb->tx_una + 1u;
      pcb->seq = pcb->tx_nxt;
      pcb->tx_last_sent_ms = now;
    }
  }
}

/* F1.3 TCP hardening: SYN retransmission schedule.  A lost SYN (or a lost
 * SYN-ACK) must not hang a non-blocking connect: the handshake is retried
 * with exponential backoff and, once the budget is spent, failed with
 * ETIMEDOUT.  Total worst case for the default budget: 500+1000+2000+4000
 * ms after the first SYN. */
#define TCP_SYN_MAX_RETRIES 4

static uint32_t syn_backoff_ms(int retry) {
  /* retry = number of SYNs already sent (1 for the initial one). */
  uint32_t ms = 500;
  for (int i = 1; i < retry && ms < 4000; i++) {
    ms *= 2;
  }
  return ms;
}

static void net_socket_tick_locked(struct socket_pcb* pcb) {
  if (!pcb || !pcb->in_use || pcb->protocol != IP_PROTO_TCP) return;
  uint64_t now = timer_get_ms();
  if (pcb->state == SOCKET_SYN_SENT && pcb->connect_started) {
    if (pcb->syn_retries >= TCP_SYN_MAX_RETRIES) {
      if (now - pcb->syn_last_ms >= syn_backoff_ms(TCP_SYN_MAX_RETRIES)) {
        pcb->state = SOCKET_CLOSED;
        pcb->connect_err = ETIMEDOUT;
        pcb->connect_started = 0;
      }
      return;
    }
    if (now - pcb->syn_last_ms >= syn_backoff_ms(pcb->syn_retries)) {
      send_tcp_segment(pcb, 0x02, NULL, 0);
      pcb->syn_retries++;
      pcb->syn_last_ms = now;
    }
  } else if (pcb->state == SOCKET_SYN_RCVD) {
    if (now - pcb->syn_last_ms > TCP_SYN_RCVD_TIMEOUT_MS) {
      pcb->in_use = 0;
      pcb->state = SOCKET_CLOSED;
      pcb->parent = 0;
    } else if (pcb->mac_cached && pcb->syn_retries < 4 &&
               now - pcb->syn_last_ms >= syn_backoff_ms(pcb->syn_retries)) {
      send_synack_segment(pcb, pcb->tx_una);
      pcb->syn_retries++;
      pcb->syn_last_ms = now;
    }
  } else if (!pcb->peer) {
    tcp_tx_check_rto_locked(pcb);
    if (pcb->state == SOCKET_ESTABLISHED || pcb->state == SOCKET_CLOSE_WAIT) {
      tcp_tx_pump_locked(pcb, 8);
    }
  }
}

void net_socket_tick(struct socket_pcb* pcb) {
  if (!pcb || pcb->protocol != IP_PROTO_TCP) return;
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  net_socket_tick_locked(pcb);
  spinlock_release_irqrestore(&net_lock, fl);
}

void net_socket_tick_all(void) {
  if (!sockets) return;
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  for (int i = 0; i < MAX_SOCKETS; i++) {
    if (sockets[i].in_use && sockets[i].protocol == IP_PROTO_TCP) {
      net_socket_tick_locked(&sockets[i]);
    }
  }
  spinlock_release_irqrestore(&net_lock, fl);
}

int net_socket_connect_start(struct socket_pcb* pcb, uint32_t ip, uint16_t port) {
  if (!pcb) return -1;
  pcb->remote_ip = ip;
  pcb->remote_port = port;
  pcb->connect_err = 0;
  pcb->connect_started = 1;

  if (pcb->protocol == IP_PROTO_UDP) {
    /* A UDP "connect" just records the peer and completes immediately. */
    pcb->state = SOCKET_ESTABLISHED;
    return 0;
  }
  if (pcb->protocol != IP_PROTO_TCP) return -1;

  pcb->state = SOCKET_SYN_SENT;
  pcb->syn_retries = 0;
  pcb->syn_last_ms = timer_get_ms();
  send_tcp_segment(pcb, 0x02, NULL, 0);
  pcb->syn_retries = 1;
  return 0;
}

int net_socket_connect(struct socket_pcb* pcb, uint32_t ip, uint16_t port) {
  if (!pcb) return -1;
  if (net_socket_connect_start(pcb, ip, port) != 0) return -1;
  if (pcb->protocol == IP_PROTO_UDP) return 0;

  /* Block the calling process until the server acknowledges with SYN-ACK.
     net_socket_tick() retransmits the SYN with bounded backoff and records
     ETIMEDOUT when the retry budget runs out; a RST handled by handle_tcp
     records ECONNREFUSED.  Either ends the wait without a full timeout. */
  uint64_t start = timer_get_ms();
  while (pcb->state == SOCKET_SYN_SENT && pcb->connect_err == 0) {
    if (timer_get_ms() - start > 10000) {
      uart_puts("[NET] Error: Connection timeout to IP ");
      uint32_t nip = ntohl(ip);
      print_int((nip >> 24) & 0xFF); uart_puts(".");
      print_int((nip >> 16) & 0xFF); uart_puts(".");
      print_int((nip >> 8) & 0xFF); uart_puts(".");
      print_int(nip & 0xFF);
      uart_puts(" port "); print_int(port); uart_puts("\n");

      pcb->state = SOCKET_CLOSED;
      pcb->connect_err = ETIMEDOUT;
      pcb->connect_started = 0;
      return -1;
    }
    net_socket_tick(pcb);
    safe_wfi();
  }

  if (pcb->state == SOCKET_ESTABLISHED) {
    // Complete the handshake by sending an ACK segment
    send_tcp_segment(pcb, 0x10, NULL, 0);
    return 0;
  }
  return -1;
}

static void net_rx_pump(void);

int net_socket_ready(struct socket_pcb* pcb, int for_write) {
  if (!pcb || !pcb->in_use) return 0;
  if (pcb->protocol == IP_PROTO_TCP) {
#if defined(__x86_64__)
    extern uint32_t virtio_net_rx_pending(void);
    if (virtio_net_rx_pending() > 0) net_rx_pump();
#endif
    net_socket_tick(pcb);
    if (pcb->listening) {
      if (for_write) return 0;
      return (pcb->lo_head != pcb->lo_tail) ? 1 : 0;
    }
    if (for_write) {
      if (pcb->peer) {
        if (pcb->state == SOCKET_ESTABLISHED) {
          uint32_t used = pcb->peer->rx_tail - pcb->peer->rx_head;
          return (used < SOCKET_RX_BUF_SIZE) ? 1 : 0;
        }
        if (pcb->connect_err != 0) return 1;
        if (pcb->connect_started && pcb->state == SOCKET_CLOSED) return 1;
        return 0;
      }
      if (pcb->state == SOCKET_ESTABLISHED || pcb->state == SOCKET_CLOSE_WAIT) {
        if (pcb->tx_shutdown) return 1;
        uint32_t tx_used = pcb->tx_write_seq - pcb->tx_una;
        return (tx_used < SOCKET_TX_BUF_SIZE) ? 1 : 0;
      }
      if (pcb->connect_err != 0) return 1;
      if (pcb->connect_started && pcb->state == SOCKET_CLOSED) return 1;
      return 0;
    }
    if (pcb->rx_head != pcb->rx_tail) return 1;             /* data pending */
    if (pcb->connect_err != 0) return 1;                    /* error pending */
    if (pcb->rx_shutdown) return 1;
    /* EOF: a socket that was connected and has since been closed reads as
       readable (read() then returns 0), but a fresh socket does not. */
    if (pcb->connect_started &&
        (pcb->state == SOCKET_CLOSED || pcb->state == SOCKET_CLOSE_WAIT)) {
      return 1;
    }
    return 0;
  }
  /* UDP: a socket with a peer recorded is always writable; readable when a
     datagram is queued. */
  if (for_write) return pcb->remote_port != 0 ? 1 : 0;
  return pcb->rx_head != pcb->rx_tail;
}

int net_socket_error(struct socket_pcb* pcb) {
  if (!pcb) return EBADF;
  net_socket_tick(pcb);
  return pcb->connect_err;
}

void net_socket_set_nonblock(struct socket_pcb* pcb, int on) {
  if (pcb) pcb->nonblock = on ? 1 : 0;
}

int net_socket_get_nonblock(struct socket_pcb* pcb) {
  return pcb ? pcb->nonblock : 0;
}

int net_socket_available(struct socket_pcb* pcb) {
  if (!pcb) return 0;
  return (int)(pcb->rx_tail - pcb->rx_head);
}

static void tx_buf_write_locked(struct socket_pcb *pcb, const uint8_t *src,
                                uint32_t count) {
  uint32_t idx = pcb->tx_write_seq & (SOCKET_TX_BUF_SIZE - 1u);
  uint32_t first = SOCKET_TX_BUF_SIZE - idx;
  if (first >= count) {
    net_memcpy(&pcb->tx_buf[idx], src, count);
  } else {
    net_memcpy(&pcb->tx_buf[idx], src, first);
    net_memcpy(&pcb->tx_buf[0], src + first, count - first);
  }
  pcb->tx_write_seq += count;
}

int net_socket_send(struct socket_pcb* pcb, const void* buf, uint32_t len) {
  if (!pcb) return -1;
  /* GB-308: a loopback peer's transport is this ring, not the wire. */
  if (pcb->peer) return net_socket_lo_send(pcb, buf, len);
  if (pcb->local_ip == 0) pcb->local_ip = local_ip;
  if (pcb->protocol == IP_PROTO_TCP) {
    if (len == 0) {
      if (pcb->state != SOCKET_ESTABLISHED && pcb->state != SOCKET_CLOSE_WAIT)
        return -EPIPE;
      return 0;
    }
    const uint8_t* send_ptr = (const uint8_t*)buf;
    uint32_t done = 0;
    uint32_t stall_spins = 0;
    while (done < len) {
      uint64_t fl = spinlock_acquire_irqsave(&net_lock);
      if (!pcb->in_use || pcb->tx_shutdown ||
          (pcb->state != SOCKET_ESTABLISHED && pcb->state != SOCKET_CLOSE_WAIT)) {
        int err = (pcb->connect_err == ECONNRESET) ? -ECONNRESET : -EPIPE;
        spinlock_release_irqrestore(&net_lock, fl);
        return done > 0 ? (int)done : err;
      }

      uint32_t used = pcb->tx_write_seq - pcb->tx_una;
      uint32_t room = (used < SOCKET_TX_BUF_SIZE) ? (SOCKET_TX_BUF_SIZE - used) : 0;
      if (room > 0) {
        uint32_t chunk = len - done;
        if (chunk > room) chunk = room;
        tx_buf_write_locked(pcb, send_ptr + done, chunk);
        done += chunk;
        stall_spins = 0;
      }

      tcp_tx_check_rto_locked(pcb);
      int pushed = tcp_tx_pump_locked(pcb, 16);
      spinlock_release_irqrestore(&net_lock, fl);

      if (done >= len) break;

      /* More bytes remain because tx_buf is full. */
      net_rx_pump();

      if (pcb->nonblock) {
        fl = spinlock_acquire_irqsave(&net_lock);
        uint32_t used2 = pcb->tx_write_seq - pcb->tx_una;
        if (used2 < SOCKET_TX_BUF_SIZE &&
            (pcb->state == SOCKET_ESTABLISHED || pcb->state == SOCKET_CLOSE_WAIT) &&
            !pcb->tx_shutdown) {
          uint32_t room2 = SOCKET_TX_BUF_SIZE - used2;
          uint32_t chunk2 = len - done;
          if (chunk2 > room2) chunk2 = room2;
          tx_buf_write_locked(pcb, send_ptr + done, chunk2);
          done += chunk2;
          tcp_tx_pump_locked(pcb, 16);
          spinlock_release_irqrestore(&net_lock, fl);
          continue;
        }
        spinlock_release_irqrestore(&net_lock, fl);
        return done > 0 ? (int)done : -EAGAIN;
      }

      if (pushed == 0) {
        if (stall_spins < 32) {
          stall_spins++;
          cpu_relax();
        } else {
          stall_spins = 0;
          safe_wfi();
        }
      }
    }
    return (int)done;
  } else if (pcb->protocol == IP_PROTO_UDP) {
    /* KD (2026-10-16): no IP fragmentation in v1 — reject oversized
       datagrams instead of overrunning the 1500-byte stack buffer. */
    if (len > UDP_MAX_PAYLOAD) return -1;
    // Construct a raw UDP datagram for connectionless transmission
    uint8_t packet[1500];
    uint32_t total_len = sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + sizeof(struct udp_hdr) + len;

    struct eth_hdr* eth = (struct eth_hdr*)packet;
    struct ipv4_hdr* ip = (struct ipv4_hdr*)(packet + sizeof(struct eth_hdr));
    struct udp_hdr* udp = (struct udp_hdr*)(packet + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr));
    uint8_t* payload = packet + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + sizeof(struct udp_hdr);

    uint8_t dest_mac[6];
    if (pcb->mac_cached) {
      // Fast path: use cached MAC (no ARP lookup)
      for (int i=0; i<6; i++) dest_mac[i] = pcb->cached_mac[i];
    } else {
      int arp_status = arp_resolve(pcb->remote_ip, dest_mac);
      if (!arp_status) {
        for(int i=0; i<6; i++) dest_mac[i] = 0xFF;
      } else {
        // Cache for future sends
        for (int i=0; i<6; i++) pcb->cached_mac[i] = dest_mac[i];
        pcb->mac_cached = 1;
      }
    }

    for (int i=0; i<6; i++) {
      eth->dst_mac[i] = dest_mac[i];
      eth->src_mac[i] = local_mac[i];
    }
    eth->type = htons(ETH_TYPE_IPV4);

    ip->version = 4; // IPv4
    ip->ihl = 5; // Internet Header Length: 5 32-bit words (20 bytes, no options)
    ip->tos = 0; // Type of Service: routine traffic
    ip->total_len = htons(sizeof(struct ipv4_hdr) + sizeof(struct udp_hdr) + len);
    ip->id = 0; // Identification: 0 since we don't fragment
    ip->frag_off = 0; // Fragment Offset: 0 (no fragmentation)
    ip->ttl = 64; // Time to Live: standard default value
    ip->protocol = IP_PROTO_UDP; // Next level protocol: UDP
    ip->checksum = 0; // Initial checksum is 0 for calculation
    ip->src_ip = pcb->local_ip;
    ip->dst_ip = pcb->remote_ip;
    ip->checksum = net_checksum(ip, sizeof(struct ipv4_hdr));

    udp->src_port = htons(pcb->local_port);
    udp->dst_port = htons(pcb->remote_port);
    udp->length = htons(sizeof(struct udp_hdr) + len);
    udp->checksum = 0;

    for (uint32_t i=0; i<len; i++) payload[i] = ((const uint8_t*)buf)[i];

    // Compute the UDP pseudo-header checksum required by IPv4 standards
    udp->checksum = tcp_udp_checksum(pcb->local_ip, pcb->remote_ip, IP_PROTO_UDP, (uint8_t*)udp, sizeof(struct udp_hdr) + len);
    if (udp->checksum == 0) udp->checksum = 0xFFFF;

    virtio_net_send(packet, total_len);
    return len;
  }
  return -1;
}

/* L35: drain the NIC's RX used ring from a blocking socket wait.  Without
 * this the only thing that can move a reply from the virtio ring into the
 * socket is the device interrupt, so a missed/late IRQ costs a whole timer
 * tick (10 ms) — measured as the 20-30 ms per-READ-RPC wall.  poll_rx()
 * itself returns immediately when the ring is empty and does not poke the
 * device in that case (its idle notify is throttled to 100 Hz), so calling
 * it in a spin loop costs a memory read, not a VM exit.
 *
 * Skipped while the RDMA provider loop owns the ring (it polls in its own
 * thread; two pollers would race on rx_ack_used_idx). */
static void net_rx_pump(void) {
#if defined(__x86_64__)
  extern void virtio_net_poll_rx(void);
  extern volatile int virtio_net_provider_active;
  extern volatile uint32_t nfs_perf_pump_calls, nfs_perf_pump_hits;
  extern volatile uint32_t dbg_poll_rx_pkts;
  extern volatile int nfs_perf_legacy;   /* L35 A/B switch (nfs.c) */
  if (nfs_perf_legacy) return;
  if (virtio_net_provider_active) return;
  nfs_perf_pump_calls++;
  uint32_t before = dbg_poll_rx_pkts;
  virtio_net_poll_rx();
  if (dbg_poll_rx_pkts != before) nfs_perf_pump_hits++;
#endif
}

static int pcb_rx_eof(struct socket_pcb *pcb) {
  return !pcb->in_use || pcb->rx_shutdown ||
         pcb->state == SOCKET_CLOSED || pcb->state == SOCKET_CLOSE_WAIT;
}

static uint32_t rx_buf_read_locked(struct socket_pcb *pcb, uint8_t *out,
                                   uint32_t avail, int have_dgram,
                                   uint32_t len) {
  uint32_t to_read = len < avail ? len : avail;
  uint32_t head_idx = pcb->rx_head % SOCKET_RX_BUF_SIZE;
  uint32_t first = SOCKET_RX_BUF_SIZE - head_idx;
  if (first >= to_read) {
    net_memcpy(out, (const void *)&pcb->rx_buf[head_idx], to_read);
  } else {
    net_memcpy(out, (const void *)&pcb->rx_buf[head_idx], first);
    net_memcpy(out + first, (const void *)&pcb->rx_buf[0], to_read - first);
  }
  pcb->rx_head += to_read;
  if (have_dgram) {
    if (to_read == avail) pcb->rx_dgram_head++;
    else pcb->rx_dgram_len[pcb->rx_dgram_head % SOCKET_RX_DGRAM_MAX] =
             avail - to_read;
  }
  return to_read;
}

int net_socket_recv(struct socket_pcb* pcb, void* buf, uint32_t len) {
  if (!pcb) return -1;

  if (pcb->rx_head == pcb->rx_tail && !pcb_rx_eof(pcb)) {
    if (!pcb->peer) net_rx_pump();
    if (pcb->nonblock && pcb->rx_head == pcb->rx_tail && !pcb_rx_eof(pcb)) {
      return -EAGAIN;
    }
  }

  // Suspend execution until data arrives in the socket's internal ring buffer
  uint64_t start = timer_get_ms();
  while (pcb->rx_head == pcb->rx_tail && !pcb_rx_eof(pcb)) {
    if (!pcb->peer && !pcb->accepted && timer_get_ms() - start > 5000) {
      uart_puts("[NET] Error: Recv timeout. No data received.\n");
      return -1;
    }
    if (!pcb->peer) {
      net_rx_pump();
      if (pcb->rx_head != pcb->rx_tail || pcb_rx_eof(pcb)) break;
    }
    safe_wfi();
  }

  // Atomically read the available payload to prevent race conditions during interrupt delivery
  uint64_t flags = spinlock_acquire_irqsave(&net_lock);
  int have_dgram = (pcb->protocol == IP_PROTO_UDP &&
                    pcb->rx_dgram_head != pcb->rx_dgram_tail);
  uint32_t avail = have_dgram
      ? pcb->rx_dgram_len[pcb->rx_dgram_head % SOCKET_RX_DGRAM_MAX]
      : pcb->rx_tail - pcb->rx_head;
  if (avail == 0) {
    spinlock_release_irqrestore(&net_lock, flags);
    return 0; // EOF
  }

  uint32_t to_read = rx_buf_read_locked(pcb, (uint8_t*)buf, avail, have_dgram, len);
  if (to_read > 0 && !pcb->peer && pcb->protocol == IP_PROTO_TCP &&
      (pcb->state == SOCKET_ESTABLISHED || pcb->state == SOCKET_CLOSE_WAIT) &&
      pcb->mac_cached) {
    send_tcp_segment(pcb, 0x10, NULL, 0);
  }
  spinlock_release_irqrestore(&net_lock, flags);
  return (int)to_read;
}

int net_socket_recv_timeout(struct socket_pcb* pcb, void* buf, uint32_t len, int timeout_ms) {
  return net_socket_recv_timeout_st(pcb, buf, len, timeout_ms, 0);
}

/* H7-fault: RX frames processed by either path (virtio_net.c), and the used
   ring's unprocessed entries, for net_wait_st. */
static uint32_t net_rx_frames(void) {
#if defined(__x86_64__)
  extern volatile uint32_t dbg_poll_rx_pkts, dbg_handle_irq_pkts;
  return dbg_poll_rx_pkts + dbg_handle_irq_pkts;
#else
  return 0;
#endif
}

int net_socket_recv_timeout_st(struct socket_pcb* pcb, void* buf, uint32_t len,
                               int timeout_ms, struct net_wait_st *st) {
  if (!pcb) return -1;

  uint64_t start = timer_get_ms();
  uint64_t prev_us = st ? timer_get_us() : 0;
  uint32_t rx0 = st ? net_rx_frames() : 0;
  if (st) st->iters = st->gap_max_us = st->pend = st->rxpk = 0;
  while (pcb->rx_head == pcb->rx_tail && !pcb_rx_eof(pcb)) {
    if (st) {
      uint64_t now_us = timer_get_us();
      if (now_us - prev_us > st->gap_max_us) st->gap_max_us = (uint32_t)(now_us - prev_us);
      prev_us = now_us;
      st->iters++;
    }
#if defined(__x86_64__)
    /* H7-fault round 2 (H7-07): an NFS wait inside a page fault spins with
       interrupts off; settle any TLB shootdown this CPU owes meanwhile */
    {
      extern void vm_arch_tlb_poll(void);
      vm_arch_tlb_poll();
    }
#endif
    if ((int)(timer_get_ms() - start) > timeout_ms) {
      if (st) {
#if defined(__x86_64__)
        extern uint32_t virtio_net_rx_pending(void);
        st->pend = virtio_net_rx_pending();
#endif
        st->rxpk = net_rx_frames() - rx0;
      }
      return -1;
    }
    net_rx_pump();
    cpu_relax();
  }
  if (st) st->rxpk = net_rx_frames() - rx0;

  uint64_t flags = spinlock_acquire_irqsave(&net_lock);
  int have_dgram = (pcb->protocol == IP_PROTO_UDP &&
                    pcb->rx_dgram_head != pcb->rx_dgram_tail);
  uint32_t avail = have_dgram
      ? pcb->rx_dgram_len[pcb->rx_dgram_head % SOCKET_RX_DGRAM_MAX]
      : pcb->rx_tail - pcb->rx_head;
  if (avail == 0) {
    spinlock_release_irqrestore(&net_lock, flags);
    return 0; // EOF
  }
  uint32_t to_read = rx_buf_read_locked(pcb, (uint8_t*)buf, avail, have_dgram, len);
  if (to_read > 0 && !pcb->peer && pcb->protocol == IP_PROTO_TCP &&
      (pcb->state == SOCKET_ESTABLISHED || pcb->state == SOCKET_CLOSE_WAIT) &&
      pcb->mac_cached) {
    send_tcp_segment(pcb, 0x10, NULL, 0);
  }
  spinlock_release_irqrestore(&net_lock, flags);
  return (int)to_read;
}

static void tcp_drain_before_fin(struct socket_pcb *pcb, uint32_t max_ms) {
  if (!pcb || pcb->protocol != IP_PROTO_TCP || pcb->peer || !pcb->mac_cached)
    return;
  uint64_t t0 = timer_get_ms();
  while (timer_get_ms() - t0 < max_ms) {
    uint64_t fl = spinlock_acquire_irqsave(&net_lock);
    int pending = (pcb->state == SOCKET_ESTABLISHED || pcb->state == SOCKET_CLOSE_WAIT) &&
                  ((int32_t)(pcb->tx_write_seq - pcb->tx_una) > 0);
    if (pending) {
      tcp_tx_check_rto_locked(pcb);
      tcp_tx_pump_locked(pcb, 16);
    }
    spinlock_release_irqrestore(&net_lock, fl);
    if (!pending) break;
    net_rx_pump();
    safe_wfi();
  }
}

void net_socket_close(struct socket_pcb* pcb) {
  if (!pcb) return;
  int waiter = 0;

  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  if (!pcb->in_use) {
    spinlock_release_irqrestore(&net_lock, fl);
    return;
  }

  if (pcb->listening) {
    pcb->listening = 0;
    pcb->state = SOCKET_CLOSED;
    while (pcb->lo_head != pcb->lo_tail) {
      struct socket_pcb *sp = pcb->lo_q[pcb->lo_head % 16];
      pcb->lo_head++;
      if (sp && sp->in_use) {
        if (sp->peer) {
          struct socket_pcb *cp = sp->peer;
          sp->peer = 0;
          if (cp->peer == sp) cp->peer = 0;
          cp->state = SOCKET_CLOSED;
        }
        if (sp->protocol == IP_PROTO_TCP && sp->mac_cached &&
            sp->state == SOCKET_ESTABLISHED) {
          send_raw_tcp_frame(sp->local_ip, sp->remote_ip, sp->local_port,
                             sp->remote_port, sp->cached_mac, sp->seq, 0,
                             0x04, 0, NULL, 0, NULL, 0);
        }
        sp->state = SOCKET_CLOSED;
        sp->in_use = 0;
      }
    }
    for (int i = 0; i < MAX_SOCKETS; i++) {
      if (sockets && sockets[i].in_use && sockets[i].state == SOCKET_SYN_RCVD &&
          sockets[i].parent == pcb) {
        sockets[i].parent = 0;
        sockets[i].state = SOCKET_CLOSED;
        sockets[i].in_use = 0;
      }
    }
    waiter = pcb->lo_waiter;
    pcb->lo_waiter = 0;
    pcb->in_use = 0;
    spinlock_release_irqrestore(&net_lock, fl);
    if (waiter > 0) process_wakeup(waiter - 1);
    poll_notify();
    return;
  }

  /* GB-308: unlink a loopback pair. */
  if (pcb->peer) {
    struct socket_pcb *p = pcb->peer;
    pcb->peer = 0;
    if (p->peer == pcb) p->peer = 0;
    p->state = SOCKET_CLOSED;
    pcb->state = SOCKET_CLOSED;
    pcb->in_use = 0;
    spinlock_release_irqrestore(&net_lock, fl);
    poll_notify();
    return;
  }

  int need_drain = (pcb->protocol == IP_PROTO_TCP && !pcb->nonblock &&
                    pcb->mac_cached &&
                    (pcb->state == SOCKET_ESTABLISHED || pcb->state == SOCKET_CLOSE_WAIT) &&
                    (int32_t)(pcb->tx_write_seq - pcb->tx_una) > 0);
  spinlock_release_irqrestore(&net_lock, fl);

  if (need_drain) {
    tcp_drain_before_fin(pcb, 500);
  }

  fl = spinlock_acquire_irqsave(&net_lock);
  if (pcb->in_use && pcb->protocol == IP_PROTO_TCP && pcb->mac_cached &&
      (pcb->state == SOCKET_ESTABLISHED || pcb->state == SOCKET_CLOSE_WAIT)) {
    pcb->state = (pcb->state == SOCKET_CLOSE_WAIT) ? SOCKET_LAST_ACK : SOCKET_FIN_WAIT;
    if (!pcb->tx_shutdown) {
      pcb->tx_shutdown = 1;
      send_tcp_segment(pcb, 0x11, NULL, 0); /* FIN | ACK */
    }
  }
  pcb->listening = 0;
  pcb->state = SOCKET_CLOSED;
  pcb->in_use = 0;
  spinlock_release_irqrestore(&net_lock, fl);
  poll_notify();
}

// Simple ARP broadcast request helper for DHCP
void net_arp_request(uint32_t target_ip) {
  uint8_t packet[sizeof(struct eth_hdr) + sizeof(struct arp_hdr)];
  struct eth_hdr* eth = (struct eth_hdr*)packet;
  struct arp_hdr* arp = (struct arp_hdr*)(packet + sizeof(struct eth_hdr));

  for (int i=0; i<6; i++) {
    eth->dst_mac[i] = 0xFF;
    eth->src_mac[i] = local_mac[i];
  }
  eth->type = htons(ETH_TYPE_ARP);

  arp->hw_type = htons(1); // Hardware Type: 1 for Ethernet
  arp->proto_type = htons(ETH_TYPE_IPV4); // Protocol Type: IPv4
  arp->hw_len = 6; // Hardware Address Length: 6 bytes (MAC)
  arp->proto_len = 4; // Protocol Address Length: 4 bytes (IPv4)
  arp->opcode = htons(1); // Opcode: 1 for ARP Request
  for (int i=0; i<6; i++) {
    arp->sender_mac[i] = local_mac[i];
    arp->target_mac[i] = 0;
  }
  arp->sender_ip = local_ip;
  arp->target_ip = target_ip;

  virtio_net_send(packet, sizeof(packet));
}

uint32_t net_get_netmask(void) {
  return local_netmask;
}

uint32_t net_get_gateway(void) {
  return local_gateway;
}

void net_get_mac(uint8_t mac[6]) {
  for (int i = 0; i < 6; i++) {
    mac[i] = local_mac[i];
  }
}


/* ======================= GB-308: loopback peers ==========================
 * HobbyOS has no TCP stack, so an AF_INET socket could not be connected at
 * all: fs.c answered -EOPNOTSUPP and every Java ServerSocket/Socket pair died
 * with "Operation not supported".  This is not a TCP implementation -- it is
 * the smallest honest transport that makes stream sockets work inside one
 * machine: the listener and the client are paired pcb to pcb, and bytes move
 * through the same rx ring the wire path uses.
 *
 * Deliberately NOT modelled: segment boundaries, retransmission, windows,
 * half-close state machine, TIME_WAIT.  None are observable on loopback where
 * both ends are this kernel, and pretending otherwise would only add states
 * that nothing exercises.
 */

/* 127.0.0.1 in network byte order, independent of host endianness. */
#define LO_IP_WIRE 0x7F000001u

static struct socket_pcb *lo_find_listener(uint16_t port_host) {
  struct socket_pcb *lp = 0;
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  if (sockets) {
    uint32_t lo_be = htonl(LO_IP_WIRE);
    for (int i = 0; i < MAX_SOCKETS; i++) {
      if (!sockets[i].in_use) continue;
      if (sockets[i].listening && sockets[i].bound_port == port_host &&
          (sockets[i].bind_ip == 0 || sockets[i].bind_ip == lo_be)) {
        lp = &sockets[i];
        break;
      }
    }
  }
  spinlock_release_irqrestore(&net_lock, fl);
  return lp;
}

int net_socket_bind(struct socket_pcb *pcb, uint32_t ip_be, uint16_t port_host) {
  if (!pcb || !pcb->in_use) return -EBADF;
  if (pcb->listening || pcb->bind_ip_set || pcb->bound_port != 0) return -EINVAL;

  uint32_t lo_be = htonl(LO_IP_WIRE);
  if (ip_be != 0 && ip_be != lo_be && (local_ip == 0 || ip_be != local_ip)) {
    return -EADDRNOTAVAIL;
  }

  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  if (port_host != 0 && sockets) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
      if (!sockets[i].in_use || &sockets[i] == pcb) continue;
      if (sockets[i].protocol != pcb->protocol) continue;
      if (sockets[i].bound_port == port_host) {
        if (ip_be == 0 || sockets[i].bind_ip == 0 ||
            ip_be == sockets[i].bind_ip) {
          spinlock_release_irqrestore(&net_lock, fl);
          return -EADDRINUSE;
        }
      } else if (!pcb->so_reuseaddr && sockets[i].bound_port == 0 &&
                 sockets[i].local_port == port_host &&
                 sockets[i].state != SOCKET_CLOSED) {
        if (ip_be == 0 || sockets[i].local_ip == 0 ||
            ip_be == sockets[i].local_ip) {
          spinlock_release_irqrestore(&net_lock, fl);
          return -EADDRINUSE;
        }
      }
    }
    pcb->bound_port = port_host;
    pcb->local_port = port_host;
  } else {
    pcb->bound_port = pcb->local_port;
  }
  pcb->bind_ip = ip_be;
  pcb->bind_ip_set = 1;
  if (ip_be != 0 && ip_be != lo_be) {
    pcb->local_ip = ip_be;
  }
  spinlock_release_irqrestore(&net_lock, fl);
  return 0;
}

int net_socket_listen(struct socket_pcb *pcb, int backlog) {
  if (!pcb || !pcb->in_use) return -EBADF;
  if (pcb->protocol != IP_PROTO_TCP) return -EOPNOTSUPP;
  if (!pcb->bound_port) return -EINVAL;
  if (backlog < 1) backlog = 1;
  if (backlog > 16) backlog = 16;
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  pcb->lo_backlog = backlog;
  if (!pcb->listening) {
    pcb->listening = 1;
    pcb->state = SOCKET_LISTEN;
    pcb->lo_waiter = 0;
  }
  spinlock_release_irqrestore(&net_lock, fl);
  return 0;
}

int net_socket_accept(struct socket_pcb *lp, struct socket_pcb **out) {
  if (!lp || !lp->listening) return -EINVAL;
  if (!out) return -EINVAL;

  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  if (lp->lo_head == lp->lo_tail) {
    spinlock_release_irqrestore(&net_lock, fl);
    net_rx_pump();
    fl = spinlock_acquire_irqsave(&net_lock);
  }
  if (lp->lo_head == lp->lo_tail) {
    spinlock_release_irqrestore(&net_lock, fl);
    if (lp->nonblock) return -EAGAIN;
    struct process *cur = current_process();
    if (cur) {
      uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
      lp->lo_waiter = cur->pid + 1;
      if (__atomic_load_n(&lp->lo_head, __ATOMIC_SEQ_CST) ==
              __atomic_load_n(&lp->lo_tail, __ATOMIC_SEQ_CST) &&
          process_park_ok_locked(cur)) {
        proc_set_deadline_us(cur, timer_get_us() + 10000);
        cur->state = PROC_STATE_BLOCKED;
      }
      spinlock_release_irqrestore(&proc_lock, pf);
    }
    return -2;
  }
  struct socket_pcb *sp = lp->lo_q[lp->lo_head % 16];
  lp->lo_head++;
  spinlock_release_irqrestore(&net_lock, fl);
  *out = sp;
  return 0;
}

int net_socket_getname(struct socket_pcb *pcb, int peer, uint8_t sa_out[16]) {
  if (!pcb || !pcb->in_use) return -EBADF;
  if (!sa_out) return -EFAULT;
  for (int i = 0; i < 16; i++) sa_out[i] = 0;
  sa_out[0] = NET_AF_INET;
  sa_out[1] = 0;

  uint32_t ip_be = 0;
  uint16_t port_host = 0;
  if (peer) {
    if (!pcb->peer && pcb->state != SOCKET_ESTABLISHED &&
        pcb->state != SOCKET_CLOSE_WAIT && pcb->state != SOCKET_FIN_WAIT &&
        pcb->state != SOCKET_LAST_ACK) {
      return -ENOTCONN;
    }
    ip_be = pcb->peer ? htonl(LO_IP_WIRE) : pcb->remote_ip;
    port_host = pcb->remote_port;
  } else {
    port_host = pcb->bound_port ? pcb->bound_port : pcb->local_port;
    if (pcb->peer) {
      ip_be = htonl(LO_IP_WIRE);
    } else if (pcb->bind_ip_set) {
      ip_be = pcb->bind_ip;
    } else if (pcb->state == SOCKET_ESTABLISHED ||
               pcb->state == SOCKET_CLOSE_WAIT ||
               pcb->state == SOCKET_FIN_WAIT) {
      ip_be = pcb->local_ip ? pcb->local_ip : local_ip;
    } else {
      ip_be = 0;
      if (!pcb->bound_port) port_host = 0;
    }
  }
  sa_out[2] = (uint8_t)(port_host >> 8);
  sa_out[3] = (uint8_t)(port_host & 0xFF);
  sa_out[4] = (uint8_t)(ip_be & 0xFF);
  sa_out[5] = (uint8_t)((ip_be >> 8) & 0xFF);
  sa_out[6] = (uint8_t)((ip_be >> 16) & 0xFF);
  sa_out[7] = (uint8_t)((ip_be >> 24) & 0xFF);
  return 0;
}

int net_socket_setsockopt(struct socket_pcb *pcb, int level, int optname,
                          const void *val, int len) {
  if (!pcb || !pcb->in_use) return -EBADF;
  if (level == NET_IPPROTO_TCP) {
    if (pcb->protocol != IP_PROTO_TCP) return -ENOPROTOOPT;
    int v = 0;
    if (val && len >= (int)sizeof(int)) {
      net_memcpy(&v, val, sizeof(int));
    }
    switch (optname) {
    case NET_TCP_NODELAY:
      if (!val || len < (int)sizeof(int)) return -EINVAL;
      pcb->tcp_nodelay = (v != 0) ? 1 : 0;
      return 0;
    case NET_TCP_MAXSEG:
    case NET_TCP_KEEPIDLE:
    case NET_TCP_KEEPINTVL:
    case NET_TCP_KEEPCNT:
    case NET_TCP_USER_TIMEOUT:
      return 0;
    default:
      return -ENOPROTOOPT;
    }
  }
  if (level == NET_IPPROTO_IP) {
    return 0;
  }
  if (level != NET_SOL_SOCKET) return -ENOPROTOOPT;

  if (optname == NET_SO_LINGER) {
    if (len < 8) return -EINVAL;
    return 0;
  }
  if (!val || len < (int)sizeof(int)) {
    if (optname == NET_SO_SNDBUF || optname == NET_SO_RCVBUF ||
        optname == NET_SO_KEEPALIVE || optname == NET_SO_REUSEADDR ||
        optname == NET_SO_REUSEPORT) {
      return -EINVAL;
    }
    return -ENOPROTOOPT;
  }
  int v = 0;
  net_memcpy(&v, val, sizeof(int));
  switch (optname) {
  case NET_SO_REUSEADDR:
    pcb->so_reuseaddr = (v != 0) ? 1 : 0;
    return 0;
  case NET_SO_REUSEPORT:
    pcb->so_reuseport = (v != 0) ? 1 : 0;
    return 0;
  case NET_SO_KEEPALIVE:
    pcb->so_keepalive = (v != 0) ? 1 : 0;
    return 0;
  case NET_SO_SNDBUF:
  case NET_SO_RCVBUF:
    return 0;
  default:
    return -ENOPROTOOPT;
  }
}

int net_socket_getsockopt(struct socket_pcb *pcb, int level, int optname,
                          void *val, int *len) {
  if (!pcb || !pcb->in_use) return -EBADF;
  if (!val || !len) return -EFAULT;
  if (*len < (int)sizeof(int)) return -EINVAL;

  int v = 0;
  if (level == NET_IPPROTO_TCP) {
    if (pcb->protocol != IP_PROTO_TCP) return -ENOPROTOOPT;
    switch (optname) {
    case NET_TCP_NODELAY:
      v = pcb->tcp_nodelay ? 1 : 0;
      break;
    case NET_TCP_MAXSEG:
      v = pcb->peer_mss ? (int)pcb->peer_mss : TCP_MAX_PAYLOAD;
      break;
    default:
      return -ENOPROTOOPT;
    }
    net_memcpy(val, &v, sizeof(int));
    *len = (int)sizeof(int);
    return 0;
  }
  if (level != NET_SOL_SOCKET) return -ENOPROTOOPT;

  switch (optname) {
  case NET_SO_ERROR:
    v = net_socket_error(pcb);
    pcb->connect_err = 0;
    break;
  case NET_SO_TYPE:
    v = (pcb->protocol == IP_PROTO_TCP) ? NET_SOCK_STREAM : NET_SOCK_DGRAM;
    break;
  case NET_SO_DOMAIN:
    v = NET_AF_INET;
    break;
  case NET_SO_REUSEADDR:
    v = pcb->so_reuseaddr ? 1 : 0;
    break;
  case NET_SO_REUSEPORT:
    v = pcb->so_reuseport ? 1 : 0;
    break;
  case NET_SO_KEEPALIVE:
    v = pcb->so_keepalive ? 1 : 0;
    break;
  case NET_SO_ACCEPTCONN:
    v = pcb->listening ? 1 : 0;
    break;
  case NET_SO_SNDBUF:
    v = SOCKET_TX_BUF_SIZE;
    break;
  case NET_SO_RCVBUF:
    v = SOCKET_RX_BUF_SIZE;
    break;
  default:
    return -ENOPROTOOPT;
  }
  net_memcpy(val, &v, sizeof(int));
  *len = (int)sizeof(int);
  return 0;
}

int net_socket_shutdown(struct socket_pcb *pcb, int how) {
  if (!pcb || !pcb->in_use) return -EBADF;
  if (how < 0 || how > 2) return -EINVAL;

  int waiter = 0;
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  if (pcb->listening) {
    if (how == 0 || how == 2) {
      pcb->listening = 0;
      pcb->state = SOCKET_CLOSED;
      waiter = pcb->lo_waiter;
      pcb->lo_waiter = 0;
      spinlock_release_irqrestore(&net_lock, fl);
      if (waiter > 0) process_wakeup(waiter - 1);
      poll_notify();
      return 0;
    }
    spinlock_release_irqrestore(&net_lock, fl);
    return -ENOTCONN;
  }

  if (pcb->state != SOCKET_ESTABLISHED && pcb->state != SOCKET_CLOSE_WAIT &&
      pcb->state != SOCKET_FIN_WAIT) {
    spinlock_release_irqrestore(&net_lock, fl);
    return -ENOTCONN;
  }

  if (how == 0 || how == 2) {
    pcb->rx_shutdown = 1;
    if (pcb->peer) {
      pcb->peer->tx_shutdown = 1;
    }
  }
  int need_drain = 0;
  if (how == 1 || how == 2) {
    if (!pcb->tx_shutdown) {
      pcb->tx_shutdown = 1;
      if (pcb->peer) {
        pcb->peer->rx_shutdown = 1;
        pcb->peer->state = SOCKET_CLOSED;
      } else if (pcb->protocol == IP_PROTO_TCP && pcb->mac_cached) {
        need_drain = ((int32_t)(pcb->tx_write_seq - pcb->tx_una) > 0);
      }
    }
  }
  spinlock_release_irqrestore(&net_lock, fl);

  if (need_drain && !pcb->nonblock) {
    tcp_drain_before_fin(pcb, 250);
  }

  if ((how == 1 || how == 2) && !pcb->peer && pcb->protocol == IP_PROTO_TCP) {
    fl = spinlock_acquire_irqsave(&net_lock);
    if (pcb->in_use &&
        (pcb->state == SOCKET_ESTABLISHED || pcb->state == SOCKET_CLOSE_WAIT)) {
      pcb->state = (pcb->state == SOCKET_CLOSE_WAIT) ? SOCKET_LAST_ACK : SOCKET_FIN_WAIT;
      if (pcb->mac_cached) {
        send_tcp_segment(pcb, 0x11, NULL, 0);
      }
    }
    spinlock_release_irqrestore(&net_lock, fl);
  }

  poll_notify();
  return 0;
}

int net_socket_bind_lo(struct socket_pcb *pcb, uint16_t port_host) {
  return net_socket_bind(pcb, 0, port_host);
}

int net_socket_listen_lo(struct socket_pcb *pcb, int backlog) {
  return net_socket_listen(pcb, backlog);
}

int net_socket_is_listening_lo(struct socket_pcb *pcb) {
  return pcb && pcb->listening;
}

int net_socket_connect_lo(struct socket_pcb *pcb, uint32_t ip_be,
                          uint16_t port_be) {
  if (!pcb) return -1;
  uint32_t ip_host = ntohl(ip_be);
  if (ip_host != LO_IP_WIRE) return 0;      /* not loopback: the caller uses the wire */
  uint16_t port_host = (uint16_t)((port_be >> 8) | (port_be << 8));

  struct socket_pcb *lp = lo_find_listener(port_host);
  if (!lp) return -ECONNREFUSED;

  struct socket_pcb *sp = net_socket_create(IP_PROTO_TCP);
  if (!sp) return -ENFILE;

  sp->remote_ip = pcb->local_ip ? pcb->local_ip : ip_be;
  sp->remote_port = pcb->local_port;   /* host order, as the stack keeps it */
  sp->local_ip = ip_be;
  sp->local_port = port_host;
  sp->state = SOCKET_ESTABLISHED;
  sp->connect_started = 1;
  sp->accepted = 1;
  pcb->state = SOCKET_ESTABLISHED;
  pcb->connect_started = 1;
  pcb->remote_ip = ip_be;
  pcb->remote_port = port_host;
  sp->peer = pcb;
  pcb->peer = sp;

  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  int used = lp->lo_tail - lp->lo_head;
  if (!lp->in_use || !lp->listening ||
      used >= (lp->lo_backlog ? lp->lo_backlog : 16) || used >= 16) {
    /* Backlog full: drop the pairing and report it, as a real stack would
     * refuse the handshake rather than queue without bound. */
    sp->peer = 0;
    pcb->peer = 0;
    sp->state = SOCKET_CLOSED;
    sp->in_use = 0;
    pcb->state = SOCKET_CLOSED;
    spinlock_release_irqrestore(&net_lock, fl);
    return -ECONNREFUSED;
  }
  lp->lo_q[lp->lo_tail % 16] = sp;
  lp->lo_tail++;
  int waiter = lp->lo_waiter;
  lp->lo_waiter = 0;
  spinlock_release_irqrestore(&net_lock, fl);
  if (waiter > 0)
    process_wakeup(waiter - 1); /* K11: the accept() parked on this listener */
  poll_notify();                /* and any poller watching it */
  return 1;                                  /* paired on loopback */
}

int net_socket_accept_lo(struct socket_pcb *lp, struct socket_pcb **out) {
  return net_socket_accept(lp, out);
}

int net_socket_lo_send(struct socket_pcb *pcb, const void *buf, uint32_t len) {
  struct socket_pcb *p = pcb ? pcb->peer : 0;
  if (!p) return -1;
  if (pcb->tx_shutdown) return -EPIPE;
  const uint8_t *s = (const uint8_t *)buf;
  uint32_t done = 0;
  while (done < len) {
    uint64_t fl = spinlock_acquire_irqsave(&net_lock);
    if (!pcb->peer || p->state == SOCKET_CLOSED || p->rx_shutdown) {
      spinlock_release_irqrestore(&net_lock, fl);
      return done ? (int)done : -1;
    }
    uint32_t used = p->rx_tail - p->rx_head;
    uint32_t room = used < SOCKET_RX_BUF_SIZE ? SOCKET_RX_BUF_SIZE - used : 0;
    if (room == 0) {
      spinlock_release_irqrestore(&net_lock, fl);
      if (pcb->nonblock) return done ? (int)done : -EAGAIN;
      /* Backpressure: the peer's reader drains the ring; nothing here may
       * hold net_lock while it spins. */
      safe_wfi();
      continue;
    }
    uint32_t n = (len - done) < room ? (len - done) : room;
    uint32_t tail_idx = p->rx_tail % SOCKET_RX_BUF_SIZE;
    uint32_t first = SOCKET_RX_BUF_SIZE - tail_idx;
    if (first >= n) {
      net_memcpy((void *)&p->rx_buf[tail_idx], s + done, n);
    } else {
      net_memcpy((void *)&p->rx_buf[tail_idx], s + done, first);
      net_memcpy((void *)&p->rx_buf[0], s + done + first, n - first);
    }
    p->rx_tail += n;
    spinlock_release_irqrestore(&net_lock, fl);
    poll_notify();
    done += n;
  }
  return (int)done;
}

#if defined(KERNEL_MODE_UNIT_TEST) || defined(NET_HOST_TEST)
uint32_t net_test_syn_rcvd_seq(uint16_t local_port, uint16_t remote_port) {
  if (!sockets) return 0;
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  uint32_t seq = 0;
  for (int i = 0; i < MAX_SOCKETS; i++) {
    if (sockets[i].in_use && sockets[i].state == SOCKET_SYN_RCVD &&
        sockets[i].local_port == local_port &&
        sockets[i].remote_port == remote_port) {
      seq = sockets[i].seq;
      break;
    }
  }
  spinlock_release_irqrestore(&net_lock, fl);
  return seq;
}
#endif
