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

/* WK-real-site (draft 0009): handle_tcp (below) ACKs received data, so the
 * segment builder needs a forward declaration. */
static void send_tcp_segment(struct socket_pcb* pcb, uint8_t flags, const void* data, uint16_t data_len);

/* KD (2026-10-16): on-wire payload budgets for the 1500-byte packet buffer
 * used by the segment/datagram builders.  A single send larger than these
 * used to overrun the stack buffer (the cookie-bearing HTTP-request #GP —
 * ret popped a smashed frame).  Callers must segment/reject first. */
#define TCP_MAX_PAYLOAD 1446 /* 1500 - eth_hdr(14) - ipv4_hdr(20) - tcp_hdr(20) */
#define UDP_MAX_PAYLOAD 1472 /* 1500 - eth_hdr(14) - ipv4_hdr(20) - udp_hdr(8)  */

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
#ifdef __x86_64__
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
      /* Zero each PCB's control fields, NOT the 4 MiB RX ring: the ring is
         only ever read between rx_head and rx_tail (both zeroed below), so
         its stale pool contents are unreachable.  A 64 MiB memset here runs
         inside an IRQ-off window -- it measured 57 ms on the CI runner and
         tripped the unit tier's [LOCKHEALTH-IRQOFF] 50 ms gate (worst_lock=-
         because this lock is not registered).  16 x ~1 KiB instead. */
      for (int i = 0; i < MAX_SOCKETS; i++) {
        const size_t ring = offsetof(struct socket_pcb, rx_buf);
        uint8_t *pcb = (uint8_t *)&tab[i];
        memset(pcb, 0, ring);
        memset(pcb + ring + SOCKET_RX_BUF_SIZE, 0,
               sizeof(tab[i]) - (ring + SOCKET_RX_BUF_SIZE));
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

static void handle_tcp(struct ipv4_hdr* ip, uint8_t* packet, uint32_t len) {
  if (len < sizeof(struct tcp_hdr)) return;
  struct tcp_hdr* tcp = (struct tcp_hdr*)packet;

  // Lock the socket table to securely process the incoming TCP segment
  uint64_t flags = spinlock_acquire_irqsave(&net_lock);
  if (!sockets) { /* no table reserved yet: nothing can match */
    spinlock_release_irqrestore(&net_lock, flags);
    return;
  }
  for (int i = 0; i < MAX_SOCKETS; i++) {
    if (sockets[i].in_use && sockets[i].protocol == IP_PROTO_TCP &&
        sockets[i].local_port == ntohs(tcp->dst_port) &&
        sockets[i].remote_port == ntohs(tcp->src_port) &&
        sockets[i].remote_ip == ip->src_ip) {

      // Advance TCP state machine
      if (tcp->rst) {
        /* RST: the peer refused the port or tore the connection down.
           During a handshake that is ECONNREFUSED (a closed port); after
           it, ECONNRESET.  Either way the socket ends CLOSED so readers
           see EOF and select() reports writable+error (F1.3). */
        sockets[i].connect_err =
            (sockets[i].state == SOCKET_SYN_SENT) ? ECONNREFUSED : ECONNRESET;
        sockets[i].state = SOCKET_CLOSED;
        sockets[i].connect_started = 0;
      } else if (sockets[i].state == SOCKET_SYN_SENT && tcp->syn && tcp->ack_flag) {
        // Connection established, acknowledge the server's SYN
        sockets[i].state = SOCKET_ESTABLISHED;
        sockets[i].ack = ntohl(tcp->seq) + 1;
        sockets[i].seq = ntohl(tcp->ack);
        sockets[i].connect_err = 0;
        sockets[i].connect_started = 1;
      } else if (sockets[i].state == SOCKET_ESTABLISHED) {
        /* N3: TCP RX flow control — the per-socket RX ring is a fixed
         * SOCKET_RX_BUF_SIZE (4 MiB) circular buffer written in ISR context
         * and drained by the app's read() path.  The v1 code copied every
         * segment into the ring unconditionally: as soon as unread bytes
         * reached the ring size (a single-response body >= ~4 MiB flooding
         * in ahead of the app's drain), the write wrapped and silently
         * overwrote unread data, corrupting the byte stream and aborting the
         * fetch with open-fail 'Unsupported protocol', bytes=0 — at exactly
         * the ring-size threshold, independent of server/port/content.
         * The fix is producer flow control, not a bigger buffer: store ONLY
         * the contiguous expected bytes that fit, ACK only what was stored,
         * and advertise the true free space (window 0 when full).  The peer
         * then parks on the zero window and resumes on the window-update ACK
         * net_socket_recv() sends after every drain.  The ring can never
         * wrap and the stream can never reorder, at ANY body size.
         * A modest ring raise would only move the cliff (16 x 4 MiB static
         * buffers = 64 MiB already), so this stays the streaming-drain
         * design: ring size is latency slack, not the correctness bound. */
        uint32_t data_offset = tcp->data_offset * 4;
        uint32_t data_len = (data_offset < len) ? (len - data_offset) : 0;
        uint32_t seg_seq = ntohl(tcp->seq);
        uint32_t stored = 0;
        if (data_len > 0 && seg_seq == sockets[i].ack) {
          /* In-order payload: store only what fits in the free ring. */
          uint32_t free_space =
              SOCKET_RX_BUF_SIZE - (sockets[i].rx_tail - sockets[i].rx_head);
          uint32_t to_store = data_len < free_space ? data_len : free_space;
          uint8_t* data = packet + data_offset;
          for (uint32_t j = 0; j < to_store; j++) {
            sockets[i].rx_buf[(sockets[i].rx_tail + j) % SOCKET_RX_BUF_SIZE] = data[j];
          }
          if (to_store) {
            extern void arch_memory_barrier(void);
            arch_memory_barrier();
            sockets[i].rx_tail += to_store;
            sockets[i].ack += to_store;
            stored = to_store;
          }
        } else if (data_len > 0) {
          /* Out-of-order / beyond-window payload (a segment ahead of a
           * retransmission hole, or one that would overflow the ring):
           * never store it — appending it would reorder the byte stream.
           * The peer retransmits from ack once a window update reopens the
           * flow.  Counted + printed once so the serial log proves the
           * guard engaged. */
          sockets[i].rx_drops += data_len;
          sockets[i].rx_drop_segments++;
          if (sockets[i].rx_drop_segments == 1) {
            extern void uart_puts(const char* s);
            extern void print_int(int val);
            uart_puts("[NET] rx flow-control drop: ring full / out-of-order, "
                      "seq_off=");
            print_int((int)(sockets[i].ack - seg_seq));
            uart_puts("\n");
          }
        }
        /* Immediate per-segment ACK (WK-real-site draft 0009): reports the
         * contiguous ack number and the true free window.  With the
         * contiguous-only store above, a full ring advertises window 0 and
         * the peer parks with zero-window probes instead of overflowing. */
        if (sockets[i].mac_cached)
          send_tcp_segment(&sockets[i], 0x10, NULL, 0);

        /* Handle remote FIN segment indicating connection closure — only
         * honored when it sits exactly at the end of the contiguous stored
         * stream (all of this segment's payload stored, nothing refused
         * ahead of it); otherwise an un-retransmitted tail would be
         * silently discarded along with the FIN. */
        if (tcp->fin && seg_seq + data_len == sockets[i].ack) {
          sockets[i].ack++;
          sockets[i].state = SOCKET_CLOSED;
          sockets[i].connect_err = 0; // clean EOF, not an error
        }
      }
      break;
    }
  }
  spinlock_release_irqrestore(&net_lock, flags);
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
      handle_tcp(ip, packet + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr), l4len);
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
  for (int i = 0; i < MAX_SOCKETS; i++) {
    if (!sockets[i].in_use) {
      sockets[i].in_use = 1;
      sockets[i].protocol = protocol;
      sockets[i].local_ip = local_ip;

      /* L57: the ephemeral port used to be a bare 16-bit counter starting at
       * 49152, so after 16,384 socket creations it wrapped straight onto
       * ports LIVE sockets still held.  UDP demux is first-match on
       * local_port (handle_udp's loop breaks on the first in_use match), so
       * two live sockets with one port share a receive queue: one of them
       * waits out NFS_RPC_TIMEOUT_MS for a reply the other consumed, the NFS
       * READ returns -1, and trap.c's `-1 -> -EBADF` turned that into Mono's
       * "Invalid handle to path".  Allocate a port no live socket holds and
       * count the skips, so the log can prove whether the wrap was reached. */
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
          if (j != i && sockets[j].in_use && sockets[j].local_port == port) {
            clash = 1;
            break;
          }
        }
        if (!clash) break;
        port_skips++;
      }
      sockets[i].local_port = port;
      net_sock_created++;
      if (port_skips) net_port_dup += (uint32_t)port_skips;

      sockets[i].state = SOCKET_CLOSED;
      sockets[i].rx_head = 0;
      sockets[i].rx_tail = 0;
      sockets[i].rx_dgram_head = 0;
      sockets[i].rx_dgram_tail = 0;
      sockets[i].seq = 1000; // Random ISN
      sockets[i].ack = 0;
      // CRITICAL: Clear remote address fields to prevent stale values
      // from previously-closed sockets (e.g., DHCP) being inherited.
      sockets[i].remote_ip = 0;
      sockets[i].remote_port = 0;
      sockets[i].mac_cached = 0;
      // F1 state: a fresh socket is not connected, has no error, and is
      // (like every HobbyOS fd today) blocking until fcntl says otherwise.
      sockets[i].nonblock = 0;
      sockets[i].connect_err = 0;
      sockets[i].connect_started = 0;
      sockets[i].syn_retries = 0;
      sockets[i].syn_last_ms = 0;
      spinlock_release_irqrestore(&net_lock, flags);
      /* L57: name a skipped (would-have-collided) port outside the lock, and
       * summarise the allocation stream every 4096 sockets so one run says
       * whether the counter ever reached the wrap at all. */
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
      return &sockets[i];
    }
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

static void send_tcp_segment(struct socket_pcb* pcb, uint8_t flags, const void* data, uint16_t data_len) {
  uint8_t packet[1500];
  if (data_len > TCP_MAX_PAYLOAD) {
    /* KD guard: scream once and clamp rather than smash the stack frame;
       net_socket_send() segments, so this should never fire. */
    static int payload_clamp_warned = 0;
    if (!payload_clamp_warned) {
      payload_clamp_warned = 1;
      uart_puts("[NET] Error: send_tcp_segment payload clamp (caller must segment)\n");
    }
    data_len = TCP_MAX_PAYLOAD;
  }
  uint32_t total_len = sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + sizeof(struct tcp_hdr) + data_len;

  struct eth_hdr* eth = (struct eth_hdr*)packet;
  struct ipv4_hdr* ip = (struct ipv4_hdr*)(packet + sizeof(struct eth_hdr));
  struct tcp_hdr* tcp = (struct tcp_hdr*)(packet + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr));
  uint8_t* payload = packet + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + sizeof(struct tcp_hdr);

  uint8_t dest_mac[6];
  if (pcb->mac_cached) {
    /* Reuse the resolved destination MAC.  A SYN retransmit (or any later
       segment) must not pay another up-to-250ms ARP wait inside a poll
       path; the cache is keyed to remote_ip, which connect() fixes before
       the first segment is built. */
    for (int i = 0; i < 6; i++) dest_mac[i] = pcb->cached_mac[i];
  } else if (!arp_resolve(pcb->remote_ip, dest_mac)) {
    // Here we could send an ARP request and wait, but for simple stack:
    // Let's assume gateway MAC if outside subnet, or send broadcast ARP and fail this packet.
    // For simplicity, we just broadcast if unknown, or rely on a ping first.
    for(int i=0; i<6; i++) dest_mac[i] = 0xFF; // Broadcast fallback
  } else {
    for (int i = 0; i < 6; i++) pcb->cached_mac[i] = dest_mac[i];
    pcb->mac_cached = 1;
  }

  for (int i=0; i<6; i++) {
    eth->dst_mac[i] = dest_mac[i];
    eth->src_mac[i] = local_mac[i];
  }
  eth->type = htons(ETH_TYPE_IPV4);

  ip->version = 4; // IPv4
  ip->ihl = 5; // Internet Header Length: 5 32-bit words (20 bytes, no options)
  ip->tos = 0; // Type of Service: routine traffic
  ip->total_len = htons(sizeof(struct ipv4_hdr) + sizeof(struct tcp_hdr) + data_len);
  ip->id = 0; // Identification: 0 since we don't fragment
  ip->frag_off = 0; // Fragment Offset: 0 (no fragmentation)
  ip->ttl = 64; // Time to Live: standard default value
  ip->protocol = IP_PROTO_TCP; // Next level protocol: TCP
  ip->checksum = 0; // Initial checksum is 0 for calculation
  ip->src_ip = pcb->local_ip;
  ip->dst_ip = pcb->remote_ip;
  ip->checksum = net_checksum(ip, sizeof(struct ipv4_hdr));

  tcp->src_port = htons(pcb->local_port);
  tcp->dst_port = htons(pcb->remote_port);
  tcp->seq = htonl(pcb->seq);
  tcp->ack = htonl(pcb->ack);
  tcp->data_offset = 5; // TCP header size: 5 32-bit words (20 bytes, no options)
  tcp->reserved = 0;
  tcp->ns = 0; // Nonce Sum flag (ECN)
  tcp->fin = (flags & 0x01) ? 1 : 0;
  tcp->syn = (flags & 0x02) ? 1 : 0;
  tcp->rst = (flags & 0x04) ? 1 : 0;
  tcp->psh = (flags & 0x08) ? 1 : 0;
  tcp->ack_flag = (flags & 0x10) ? 1 : 0;
  tcp->urg = 0; // Urgent pointer not used
  tcp->ece = 0; // ECN-Echo not used
  tcp->cwr = 0; // Congestion Window Reduced not used
  /* WK-real-site (draft 0009): advertise real free rx_buf space (capped at
   * 65535, the 16-bit window field) instead of a fixed 2048.  With a fixed
   * tiny window the peer could never push more than ~2 KiB before needing an
   * ACK/window-update even once we learn to ACK.
   * N3: the v1 "min 2048" floor below lied once the ring approached full —
   * a peer could keep pushing segments past the true free space and the RX
   * ISR would wrap/overwrite the ring.  Advertise the TRUE free space (0
   * when full): handle_tcp refuses out-of-window payload, the peer parks on
   * window 0, and net_socket_recv()'s post-drain window-update ACK reopens
   * the flow.  Ring size is now latency slack, not a correctness bound. */
  {
    uint32_t rx_free = SOCKET_RX_BUF_SIZE - (pcb->rx_tail - pcb->rx_head);
    uint32_t win = rx_free > 0xFFFF ? 0xFFFF : rx_free;
    tcp->window_size = htons((uint16_t)win);
  }
  tcp->checksum = 0; // Initial checksum is 0 for calculation
  tcp->urgent_ptr = 0;

  if (data_len > 0) {
    for (int i=0; i<data_len; i++) payload[i] = ((const uint8_t*)data)[i];
  }

  tcp->checksum = tcp_udp_checksum(pcb->local_ip, pcb->remote_ip, IP_PROTO_TCP, (uint8_t*)tcp, sizeof(struct tcp_hdr) + data_len);

  virtio_net_send(packet, total_len);

  if (flags & 0x02) pcb->seq++; // SYN consumes sequence
  if (flags & 0x01) pcb->seq++; // FIN consumes sequence
  pcb->seq += data_len;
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

void net_socket_tick(struct socket_pcb* pcb) {
  if (!pcb || pcb->protocol != IP_PROTO_TCP) return;
  if (pcb->state != SOCKET_SYN_SENT || !pcb->connect_started) return;

  uint64_t now = timer_get_ms();
  if (pcb->syn_retries >= TCP_SYN_MAX_RETRIES) {
    /* Every retry has been sent: after one more backoff interval the
       handshake has no chance left. */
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

int net_socket_ready(struct socket_pcb* pcb, int for_write) {
  if (!pcb) return 0;
  if (pcb->protocol == IP_PROTO_TCP) {
    /* Poll paths drive the handshake: a program sitting in select() waiting
       for writability is what keeps a non-blocking connect's SYNs alive. */
    net_socket_tick(pcb);
    if (for_write) {
      /* POLLOUT semantics (F1.3): ESTABLISHED is writable; a FAILED
         handshake also reports writable so the waiter observes the error
         through getsockopt(SO_ERROR).  The v1 stack has no send queue, so
         "writable" never promises that a large write cannot stall. */
      if (pcb->state == SOCKET_ESTABLISHED) return 1;
      if (pcb->connect_err != 0) return 1;
      return 0;
    }
    if (pcb->rx_head != pcb->rx_tail) return 1;             /* data pending */
    if (pcb->connect_err != 0) return 1;                    /* error pending */
    /* EOF: a socket that was connected and has since been closed reads as
       readable (read() then returns 0), but a fresh socket does not. */
    if (pcb->connect_started && pcb->state == SOCKET_CLOSED) return 1;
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

int net_socket_send(struct socket_pcb* pcb, const void* buf, uint32_t len) {
  if (!pcb) return -1;
  /* GB-308: a loopback peer's transport is this ring, not the wire. */
  if (pcb->peer) return net_socket_lo_send(pcb, buf, len);
  pcb->local_ip = local_ip;
  if (pcb->protocol == IP_PROTO_TCP) {
    if (pcb->state != SOCKET_ESTABLISHED) return -1;
    /* KD fix (2026-10-16): segment to the on-wire payload budget.  A single
       write() larger than TCP_MAX_PAYLOAD used to overrun the 1500-byte
       stack packet buffer inside send_tcp_segment (the ~1.5 KB
       cookie-bearing HTTP request crashed with a #GP at its ret).  No send
       queue in v1: segments go out back-to-back; the peer ACKs
       asynchronously like any pipelined sender. */
    const uint8_t* send_ptr = (const uint8_t*)buf;
    uint32_t off = 0;
    while (off < len) {
      uint32_t chunk = len - off;
      if (chunk > TCP_MAX_PAYLOAD) chunk = TCP_MAX_PAYLOAD;
      send_tcp_segment(pcb, 0x18, send_ptr + off, (uint16_t)chunk); // PSH | ACK
      off += chunk;
    }
    return len;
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

int net_socket_recv(struct socket_pcb* pcb, void* buf, uint32_t len) {
  if (!pcb) return -1;

  /* GB-308: a loopback reader blocks until the peer writes or closes.  The
   * 5 s wire timeout below would turn an idle-but-open connection into -1
   * (EIO) for a Java socket read, so skip it: a peer close sets
   * SOCKET_CLOSED and the ring loop then finishes with 0 bytes = EOF. */
  if (pcb->peer) {
    while (pcb->rx_head == pcb->rx_tail && pcb->state != SOCKET_CLOSED)
      safe_wfi();
  }

  // Suspend execution until data arrives in the socket's internal ring buffer
  uint64_t start = timer_get_ms();
  while (pcb->rx_head == pcb->rx_tail && pcb->state != SOCKET_CLOSED) {
    if (timer_get_ms() - start > 5000) {
      uart_puts("[NET] Error: Recv timeout. No data received.\n");
      return -1;
    }
    net_rx_pump();
    if (pcb->rx_head != pcb->rx_tail) break;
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

  uint32_t to_read = len < avail ? len : avail;
  uint8_t* out = (uint8_t*)buf;
  for (uint32_t i = 0; i < to_read; i++) {
    out[i] = pcb->rx_buf[pcb->rx_head % SOCKET_RX_BUF_SIZE];
    pcb->rx_head++;
  }
  if (have_dgram) {
    if (to_read == avail) pcb->rx_dgram_head++;
    else pcb->rx_dgram_len[pcb->rx_dgram_head % SOCKET_RX_DGRAM_MAX] =
             avail - to_read;
  }
  spinlock_release_irqrestore(&net_lock, flags);
  /* WK-real-site (draft 0009): window-update ACK after the app drains
   * rx_buf, so a peer whose window was consumed learns the buffer re-opened. */
  if (to_read > 0 && pcb->state == SOCKET_ESTABLISHED && pcb->mac_cached)
    send_tcp_segment(pcb, 0x10, NULL, 0);
  return to_read;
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

  /* Like net_socket_recv() but with a caller-provided timeout: the NFS RPC
   * client must not wait the fixed 5s per attempt.  Returns bytes received,
   * 0 when the socket closed with no data, -1 on timeout.
   *
  /* L35: poll the NIC ring for the WHOLE wait instead of sleeping until the
   * IRQ or the next timer tick.  Measured (bench, [NFSRTT]): a READ reply's
   * true round trip through slirp+nfsd is 130-300 us, but a waiter that
   * sleeps is woken by the 100 Hz timer, so the same RPC costs 6-9 ms and a
   * pipeline of 16 stalls behind it.  A 200 us window caught only the
   * fastest replies; the first 2 ms window fixed the idle case but the
   * tick still bounded a loaded guest.  Spinning removes the timer from the
   * data path entirely.  The cost is one busy core while an RPC is
   * outstanding — the same trade a polled network driver makes, and this is
   * a read-mostly client with 8 CPUs.
   *
   * safe_wfi() stays in net_socket_recv() (the 5 s variant other callers
   * use) so a wedged peer still parks instead of burning a core. */
  uint64_t start = timer_get_ms();
  uint64_t prev_us = st ? timer_get_us() : 0;
  uint32_t rx0 = st ? net_rx_frames() : 0;
  if (st) st->iters = st->gap_max_us = st->pend = st->rxpk = 0;
  while (pcb->rx_head == pcb->rx_tail && pcb->state != SOCKET_CLOSED) {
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
  uint32_t to_read = len < avail ? len : avail;
  uint8_t* out = (uint8_t*)buf;
  for (uint32_t i = 0; i < to_read; i++) {
    out[i] = pcb->rx_buf[pcb->rx_head % SOCKET_RX_BUF_SIZE];
    pcb->rx_head++;
  }
  if (have_dgram) {
    if (to_read == avail) pcb->rx_dgram_head++;
    else pcb->rx_dgram_len[pcb->rx_dgram_head % SOCKET_RX_DGRAM_MAX] =
             avail - to_read;
  }
  spinlock_release_irqrestore(&net_lock, flags);
  if (to_read > 0 && pcb->state == SOCKET_ESTABLISHED && pcb->mac_cached)
    send_tcp_segment(pcb, 0x10, NULL, 0);
  return (int)to_read;
}

void net_socket_close(struct socket_pcb* pcb) {
  if (!pcb) return;
  /* GB-308: unlink a loopback pair.  The survivor keeps its data (FIN, not
   * RST) and reads EOF once the ring drains, which is what a Java socket
   * expects after the peer closes. */
  if (pcb->peer) {
    uint64_t fl = spinlock_acquire_irqsave(&net_lock);
    struct socket_pcb *p = pcb->peer;
    pcb->peer = 0;
    if (p->peer == pcb) p->peer = 0;
    p->state = SOCKET_CLOSED;
    spinlock_release_irqrestore(&net_lock, fl);
  }
  pcb->listening = 0;
  if (pcb->protocol == IP_PROTO_TCP && pcb->state == SOCKET_ESTABLISHED) {
    pcb->state = SOCKET_FIN_WAIT;
    send_tcp_segment(pcb, 0x11, NULL, 0); // FIN | ACK
    // Wait for close... simple stack just clears it after a while or immediately
  }

  uint64_t flags = spinlock_acquire_irqsave(&net_lock);
  pcb->in_use = 0;
  spinlock_release_irqrestore(&net_lock, flags);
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
  for (int i = 0; i < MAX_SOCKETS; i++) {
    if (!sockets[i].in_use) continue;
    if (sockets[i].listening && sockets[i].bound_port == port_host) {
      lp = &sockets[i];
      break;
    }
  }
  spinlock_release_irqrestore(&net_lock, fl);
  return lp;
}

int net_socket_bind_lo(struct socket_pcb *pcb, uint16_t port_host) {
  if (!pcb) return -1;
  if (port_host != 0) {
    if (lo_find_listener(port_host) && lo_find_listener(port_host) != pcb)
      return -EADDRINUSE;
    pcb->bound_port = port_host;
    pcb->local_port = port_host;
  } else {
    /* Port 0: keep the ephemeral port net_socket_create() already chose, so
     * getsockname() reports the one bind() actually got. */
    pcb->bound_port = pcb->local_port;
  }
  return 0;
}

int net_socket_listen_lo(struct socket_pcb *pcb, int backlog) {
  if (!pcb) return -1;
  if (!pcb->bound_port) return -EINVAL;
  if (backlog < 1) backlog = 1;
  if (backlog > 16) backlog = 16;
  pcb->listening = 1;
  pcb->lo_backlog = backlog;
  pcb->lo_waiter = 0;
  return 0;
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

  struct socket_pcb *lp = 0;
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  for (int i = 0; i < MAX_SOCKETS; i++) {
    if (!sockets[i].in_use) continue;
    if (sockets[i].listening && sockets[i].bound_port == port_host) {
      lp = &sockets[i];
      break;
    }
  }
  spinlock_release_irqrestore(&net_lock, fl);
  if (!lp) return -ECONNREFUSED;

  struct socket_pcb *sp = net_socket_create(IP_PROTO_TCP);
  if (!sp) return -ENFILE;

  sp->remote_ip = pcb->local_ip ? pcb->local_ip : ip_be;
  sp->remote_port = pcb->local_port;   /* host order, as the stack keeps it */
  sp->local_ip = ip_be;
  sp->local_port = port_host;
  sp->state = SOCKET_ESTABLISHED;
  pcb->state = SOCKET_ESTABLISHED;
  pcb->remote_ip = ip_be;
  pcb->remote_port = port_host;
  sp->peer = pcb;
  pcb->peer = sp;

  fl = spinlock_acquire_irqsave(&net_lock);
  int used = lp->lo_tail - lp->lo_head;
  if (used >= (lp->lo_backlog ? lp->lo_backlog : 16) || used >= 16) {
    /* Backlog full: drop the pairing and report it, as a real stack would
     * refuse the handshake rather than queue without bound. */
    sp->peer = 0;
    pcb->peer = 0;
    sp->state = SOCKET_CLOSED;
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
  if (!lp || !lp->listening) return -EINVAL;
  if (!out) return -EINVAL;
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  if (lp->lo_head == lp->lo_tail) {
    spinlock_release_irqrestore(&net_lock, fl);
    if (lp->nonblock) return -EAGAIN;
    /* H4-kglitch round 2 (K11): park for real.  This returned the park -2
       without marking the caller BLOCKED, so a blocking accept on a loopback
       listener was rewound and rescheduled while RUNNING: a CPU-burning
       yield loop (linux_probe_loaccept A1).  Now it sleeps until
       net_socket_connect_lo queues a connection (lo_waiter), or 10 ms at
       most.  The queue is re-read under proc_lock after lo_waiter is
       published, and the connector wakes under proc_lock after queueing,
       so no connection is slept through. */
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
    return -2;                               /* nothing pending: caller parks */
  }
  struct socket_pcb *sp = lp->lo_q[lp->lo_head % 16];
  lp->lo_head++;
  spinlock_release_irqrestore(&net_lock, fl);
  *out = sp;
  return 0;
}

int net_socket_lo_send(struct socket_pcb *pcb, const void *buf, uint32_t len) {
  struct socket_pcb *p = pcb ? pcb->peer : 0;
  if (!p) return -1;
  const uint8_t *s = (const uint8_t *)buf;
  uint32_t done = 0;
  while (done < len) {
    uint64_t fl = spinlock_acquire_irqsave(&net_lock);
    uint32_t used = p->rx_tail - p->rx_head;
    uint32_t room = used < SOCKET_RX_BUF_SIZE ? SOCKET_RX_BUF_SIZE - used : 0;
    if (room == 0) {
      spinlock_release_irqrestore(&net_lock, fl);
      if (p->state == SOCKET_CLOSED) return done ? (int)done : -1;
      /* Backpressure: the peer's reader drains the ring; nothing here may
       * hold net_lock while it spins. */
      safe_wfi();
      continue;
    }
    uint32_t n = (len - done) < room ? (len - done) : room;
    for (uint32_t i = 0; i < n; i++)
      p->rx_buf[(p->rx_tail + i) % SOCKET_RX_BUF_SIZE] = s[done + i];
    p->rx_tail += n;
    spinlock_release_irqrestore(&net_lock, fl);
    done += n;
  }
  return (int)done;
}
