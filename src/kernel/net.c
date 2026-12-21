#include "net.h"
#include "frame.h" /* slab chunks and ring buffers are frame-backed */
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
extern void *memset(void *dst, int c, size_t n);
extern void arch_memory_barrier(void);
extern void dhcp_rx(uint8_t* packet, uint32_t len);
#ifndef NET_HOST_TEST
extern void dhcp_tick(uint64_t now_ms);
#endif

/* Linux-ABI socket option & family constants (mirrored from fs.h so net.c
 * remains self-contained for host-side unit tests). */
#define NET_SOCK_STREAM       1
#define NET_SOCK_DGRAM        2
#define NET_SOL_SOCKET        1
#define NET_SO_REUSEADDR      2
#define NET_SO_TYPE           3
#define NET_SO_ERROR          4
#define NET_SO_SNDBUF         7
#define NET_SO_RCVBUF         8
#define NET_SO_KEEPALIVE      9
#define NET_SO_LINGER         13
#define NET_SO_REUSEPORT      15
#define NET_SO_PRIORITY       12
#define NET_SO_ATTACH_FILTER  26
#define NET_SO_DETACH_FILTER  27
#define NET_SO_ACCEPTCONN     30
#define NET_SO_SNDBUFFORCE    32
#define NET_SO_RCVBUFFORCE    33
#define NET_SO_DOMAIN         39
#define NET_IPPROTO_IP        0
#define NET_IP_RECVERR        11
#define NET_IPPROTO_TCP       6
#define NET_IPPROTO_IPV6      41
#define NET_IPV6_RECVERR      25
#define NET_IPV6_V6ONLY       26
#define NET_TCP_NODELAY       1
#define NET_TCP_MAXSEG        2
#define NET_TCP_KEEPIDLE      4
#define NET_TCP_KEEPINTVL     5
#define NET_TCP_KEEPCNT       6
#define NET_TCP_CONGESTION    13
#define NET_TCP_USER_TIMEOUT  18

#define TCP_RTO_INIT_MS         100u
#define TCP_RTO_MAX_MS          2000u
#define TCP_ZWP_MS              200u
#define TCP_SYN_RCVD_TIMEOUT_MS 5000u
#define TCP_ORPHAN_TIMEOUT_MS   10000u
#define TCP_SYN_MAX_RETRIES     4
#define LO_IP_WIRE              0x7F000001u

/* Forward declarations */
static void send_tcp_segment(struct socket_pcb* pcb, uint8_t flags, const void* data, uint16_t data_len);
static void send_tcp_segment_at(struct socket_pcb* pcb, uint8_t flags, uint32_t seq_num, const void* data, uint16_t data_len);
static int tcp_tx_pump_locked(struct socket_pcb* pcb, int max_segs);
static void tcp_tx_retransmit_locked(struct socket_pcb* pcb);
static void tcp_maybe_send_fin_locked(struct socket_pcb* pcb, int force_retransmit);
static void net_rx_pump(void);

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

static int net_streq(const char *a, const char *b) {
  while (*a && *b) {
    if (*a != *b) return 0;
    a++;
    b++;
  }
  return *a == *b;
}

static uint32_t local_ip = 0;
static uint64_t g_next_sock_ino = 100000ULL;
static uint32_t local_netmask = 0;
static uint32_t local_gateway = 0;
static uint8_t local_mac[6];
static uint32_t dns_server = 0;

/* IPv6 local interface state */
static uint8_t local_ip6_ll[16];
static int local_ip6_ll_valid = 0;
static uint8_t local_ip6_global[16];
static uint8_t local_ip6_prefix_len = 0;
static int local_ip6_global_valid = 0;
static uint8_t local_ip6_gw[16];
static int local_ip6_gw_valid = 0;

/* ICMPv6 ping state */
static volatile int ping6_reply_seq_num = 0;
static volatile uint16_t ping6_reply_id = 0;
static volatile uint16_t ping6_reply_seq = 0;
static uint8_t ping6_reply_src[16];

/* CSPRNG state (ChaCha20 DRBG, see net_get_random_bytes below). */
static uint32_t rng_key[8];
static uint32_t rng_ctr[4];
static uint64_t rng_blocks;
static int rng_ready;
static spinlock_t rng_lock;

volatile uint32_t rdma_ring_dbg = 0;
static spinlock_t net_lock;
static spinlock_t ipr_lock;

#if defined(KERNEL_MODE_UNIT_TEST) || defined(NET_HOST_TEST)
static int net_test_tx_suppress = 0;
static uint32_t net_test_max_contig_frames = 0;

void net_test_set_tx_suppress(int on) {
  net_test_tx_suppress = on;
}

void net_test_set_max_contig_frames(uint32_t max_frames) {
  net_test_max_contig_frames = max_frames;
}
#endif

static void net_wire_send(const void *packet, uint32_t len) {
#if defined(KERNEL_MODE_UNIT_TEST) || defined(NET_HOST_TEST)
  if (net_test_tx_suppress) return;
#endif
  virtio_net_send(packet, len);
}

/* ============================================================================
 * Frame-Backed Slab Allocator & Dynamic Ring Buffers
 * ============================================================================ */

#define NET_SLAB_CHUNK_SLOTS 16
#define NET_MAX_SLABS        ((MAX_SOCKETS + NET_SLAB_CHUNK_SLOTS - 1) / NET_SLAB_CHUNK_SLOTS)
#define NET_SLAB_MASK_WORDS  ((NET_MAX_SLABS + 63) / 64)
#define NET_RX_STANDBY_MAX   16
#define NET_FREELIST_CAP     64

_Static_assert(NET_SLAB_CHUNK_SLOTS <= 32, "used_mask is uint32_t");
_Static_assert(NET_MAX_SLABS <= NET_SLAB_MASK_WORDS * 64, "slab mask overflow");

struct net_pcb_slab {
  struct socket_pcb *slots;
  uint64_t phys;
  uint32_t frames;
  uint32_t used_mask;
};

struct rx_standby_entry {
  volatile uint8_t *virt;
  uint64_t phys;
  uint32_t size;
  uint32_t frames;
};

struct net_freelist_item {
  uint64_t phys;
  uint32_t frames;
};

struct net_freelist {
  struct net_freelist_item items[NET_FREELIST_CAP];
  int count;
};

static struct net_pcb_slab pcb_slabs[NET_MAX_SLABS];
static struct rx_standby_entry rx_standby[NET_RX_STANDBY_MAX];
static int rx_standby_count = 0;
static int pcb_free_slots_cached = 0;
static volatile int net_initialized = 0;
static volatile uint64_t net_slab_nonempty_mask[NET_SLAB_MASK_WORDS];

static inline void net_slab_set_nonempty(int s) {
  if (s >= 0 && s < NET_MAX_SLABS)
    net_slab_nonempty_mask[s >> 6] |= (1ULL << (s & 63));
}

static inline void net_slab_clear_nonempty(int s) {
  if (s >= 0 && s < NET_MAX_SLABS)
    net_slab_nonempty_mask[s >> 6] &= ~(1ULL << (s & 63));
}

static inline int net_slab_any_nonempty(void) {
  uint64_t any = 0;
  for (int i = 0; i < NET_SLAB_MASK_WORDS; i++)
    any |= net_slab_nonempty_mask[i];
  return any != 0;
}

static inline void net_slab_clear_all(void) {
  for (int i = 0; i < NET_SLAB_MASK_WORDS; i++)
    net_slab_nonempty_mask[i] = 0;
}

static void net_free_buf_frames(uint64_t phys, uint32_t frames) {
  if (phys == 0 || frames == 0) return;
  for (uint32_t f = 0; f < frames; f++) {
    frame_free(phys + (uint64_t)f * FRAME_SIZE);
  }
}

static void net_freelist_push(struct net_freelist *fl, uint64_t phys, uint32_t frames) {
  if (!fl || phys == 0 || frames == 0) return;
  if (fl->count < NET_FREELIST_CAP) {
    fl->items[fl->count].phys = phys;
    fl->items[fl->count].frames = frames;
    fl->count++;
  } else {
    /* Safety net: never drop frames if a burst exceeds NET_FREELIST_CAP.
     * frame_lock is a leaf irqsave spinlock strictly below net_lock. */
    net_free_buf_frames(phys, frames);
  }
}

static void net_freelist_flush(struct net_freelist *fl) {
  if (!fl) return;
  for (int i = 0; i < fl->count; i++) {
    net_free_buf_frames(fl->items[i].phys, fl->items[i].frames);
  }
  fl->count = 0;
}

static int net_alloc_buf_frames(uint32_t size, volatile uint8_t **virt_out,
                                uint64_t *phys_out, uint32_t *frames_out) {
  uint32_t nframes = (size + FRAME_SIZE - 1u) / FRAME_SIZE;
  if (nframes == 0) nframes = 1;
#if defined(KERNEL_MODE_UNIT_TEST) || defined(NET_HOST_TEST)
  if (net_test_max_contig_frames > 0 && nframes > net_test_max_contig_frames) {
    return -1;
  }
#endif
  uint64_t phys = frame_alloc_contig((int)nframes);
  if (!phys) return -1;
  *virt_out = (volatile uint8_t *)phys_to_virt(phys);
  *phys_out = phys;
  *frames_out = nframes;
  return 0;
}

static uint32_t clamp_sock_buf_size(uint32_t req) {
  if (req < NET_MIN_SOCK_BUF) req = NET_MIN_SOCK_BUF;
  if (req > NET_MAX_SOCK_BUF) req = NET_MAX_SOCK_BUF;
  req = (req + FRAME_SIZE - 1u) & ~(FRAME_SIZE - 1u);
  return req;
}

/* Allocate a contiguous buffer up to req_size, stepping down by halving page
 * count down to floor_size (at least 1 page = 4 KiB) under RAM fragmentation. */
static int net_alloc_buf_frames_fallback(uint32_t req_size, uint32_t floor_size,
                                         volatile uint8_t **virt_out,
                                         uint64_t *phys_out,
                                         uint32_t *size_out,
                                         uint32_t *frames_out) {
  uint32_t sz = clamp_sock_buf_size(req_size);
  uint32_t min_sz = floor_size >= FRAME_SIZE ? clamp_sock_buf_size(floor_size) : FRAME_SIZE;
  for (;;) {
    if (net_alloc_buf_frames(sz, virt_out, phys_out, frames_out) == 0) {
      *size_out = sz;
      return 0;
    }
    if (sz <= min_sz) return -1;
    uint32_t nf = (sz + FRAME_SIZE - 1u) / FRAME_SIZE;
    nf >>= 1;
    if (nf == 0) nf = 1;
    uint32_t next_sz = nf * FRAME_SIZE;
    if (next_sz < min_sz) next_sz = min_sz;
    if (next_sz >= sz) return -1;
    sz = next_sz;
  }
}

static uint32_t slab_chunk_frames(void) {
  uint64_t bytes = (uint64_t)sizeof(struct socket_pcb) * NET_SLAB_CHUNK_SLOTS;
  return (uint32_t)((bytes + FRAME_SIZE - 1u) / FRAME_SIZE);
}

static int count_active_listeners_locked(void) {
  int n = 0;
  for (int s = 0; s < NET_MAX_SLABS; s++) {
    uint32_t m = pcb_slabs[s].used_mask;
    if (!pcb_slabs[s].slots || !m) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if ((m & (1u << k)) && pcb_slabs[s].slots[k].listening) n++;
    }
  }
  return n;
}

static int pcb_count_free_slots_locked(void) {
  int free_slots = 0;
  for (int s = 0; s < NET_MAX_SLABS; s++) {
    if (!pcb_slabs[s].slots) continue;
    uint32_t m = pcb_slabs[s].used_mask & ((1u << NET_SLAB_CHUNK_SLOTS) - 1u);
    free_slots += NET_SLAB_CHUNK_SLOTS - __builtin_popcount(m);
  }
  return free_slots;
}

static void pcb_drain_empty_slabs_locked(struct net_freelist *fl) {
  for (int s = 0; s < NET_MAX_SLABS; s++) {
    if (pcb_slabs[s].slots && pcb_slabs[s].used_mask == 0) {
      net_freelist_push(fl, pcb_slabs[s].phys, pcb_slabs[s].frames);
      pcb_slabs[s].slots = NULL;
      pcb_slabs[s].phys = 0;
      pcb_slabs[s].frames = 0;
      net_slab_clear_nonempty(s);
    }
  }
  pcb_free_slots_cached = pcb_count_free_slots_locked();
}

static void rx_standby_drain_locked(struct net_freelist *fl) {
  while (rx_standby_count > 0) {
    rx_standby_count--;
    net_freelist_push(fl, rx_standby[rx_standby_count].phys,
                      rx_standby[rx_standby_count].frames);
    rx_standby[rx_standby_count].virt = NULL;
    rx_standby[rx_standby_count].phys = 0;
    rx_standby[rx_standby_count].size = 0;
    rx_standby[rx_standby_count].frames = 0;
  }
}

static void rx_standby_replenish(int target) {
  if (target > NET_RX_STANDBY_MAX) target = NET_RX_STANDBY_MAX;
  for (;;) {
    uint64_t fl = spinlock_acquire_irqsave(&net_lock);
    int cur = rx_standby_count;
    int listeners = count_active_listeners_locked();
    spinlock_release_irqrestore(&net_lock, fl);
    if (listeners == 0 || cur >= target) break;

    volatile uint8_t *v = NULL;
    uint64_t p = 0;
    uint32_t got_sz = 0;
    uint32_t nf = 0;
    if (net_alloc_buf_frames_fallback(NET_DEFAULT_RX_BUF, FRAME_SIZE,
                                      &v, &p, &got_sz, &nf) != 0) break;

    fl = spinlock_acquire_irqsave(&net_lock);
    int pushed = 0;
    if (count_active_listeners_locked() > 0 && rx_standby_count < NET_RX_STANDBY_MAX) {
      rx_standby[rx_standby_count].virt = v;
      rx_standby[rx_standby_count].phys = p;
      rx_standby[rx_standby_count].size = got_sz;
      rx_standby[rx_standby_count].frames = nf;
      rx_standby_count++;
      pushed = 1;
    }
    spinlock_release_irqrestore(&net_lock, fl);
    if (!pushed) {
      net_free_buf_frames(p, nf);
      break;
    }
  }
}

/* Pre-allocate one spare PCB slab (process context, outside net_lock) so
 * inbound TCP SYNs arriving in ISR context never stall when all currently
 * allocated slabs happen to be 100% occupied. */
static void pcb_reserve_spare_slab(void) {
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  int need = 0;
  if (count_active_listeners_locked() > 0 &&
      pcb_count_free_slots_locked() < NET_SLAB_CHUNK_SLOTS) {
    for (int i = 0; i < NET_MAX_SLABS; i++) {
      if (!pcb_slabs[i].slots) {
        need = 1;
        break;
      }
    }
  }
  spinlock_release_irqrestore(&net_lock, fl);
  if (!need) return;

  uint32_t sf = slab_chunk_frames();
  uint64_t sp = frame_alloc_contig((int)sf);
  if (!sp) return;
  struct socket_pcb *chunk = (struct socket_pcb *)phys_to_virt(sp);
  memset(chunk, 0, (size_t)sf * FRAME_SIZE);

  fl = spinlock_acquire_irqsave(&net_lock);
  int installed = 0;
  if (count_active_listeners_locked() > 0 &&
      pcb_count_free_slots_locked() < NET_SLAB_CHUNK_SLOTS) {
    for (int i = 0; i < NET_MAX_SLABS; i++) {
      if (!pcb_slabs[i].slots) {
        pcb_slabs[i].slots = chunk;
        pcb_slabs[i].phys = sp;
        pcb_slabs[i].frames = sf;
        pcb_slabs[i].used_mask = 0;
        pcb_free_slots_cached = pcb_count_free_slots_locked();
        installed = 1;
        break;
      }
    }
  }
  spinlock_release_irqrestore(&net_lock, fl);
  if (!installed) net_free_buf_frames(sp, sf);
}

static void net_listener_ensure_reserves(int backlog) {
  int target = backlog < 4 ? 4 : backlog;
  if (target > NET_RX_STANDBY_MAX) target = NET_RX_STANDBY_MAX;
  if (__atomic_load_n(&rx_standby_count, __ATOMIC_ACQUIRE) < target) {
    rx_standby_replenish(target);
  }
  if (__atomic_load_n(&pcb_free_slots_cached, __ATOMIC_ACQUIRE) < NET_SLAB_CHUNK_SLOTS) {
    pcb_reserve_spare_slab();
  }
}

static void pcb_collect_free_locked(struct socket_pcb *pcb, struct net_freelist *fl) {
  if (!pcb || !pcb->in_use) return;
  int s = pcb->slab_idx;
  int k = pcb->slab_slot;

  /* Mark closed/not-listening BEFORE checking active listener count so closing
   * the final listener does not recycle buffers into rx_standby or pin slabs. */
  pcb->listening = 0;
  pcb->state = SOCKET_CLOSED;
  pcb->in_use = 0;
  pcb->parent = NULL;
  pcb->peer = NULL;

  int active_listeners = count_active_listeners_locked();

  if (pcb->rx_buf_phys && pcb->rx_buf_frames) {
    /* Recycle standard/fallback-sized RX buffers back into rx_standby while
     * listeners exist so timed-out/RST SYN_RCVD children never drain the pool. */
    if (active_listeners > 0 && pcb->rx_buf &&
        pcb->rx_buf_size >= FRAME_SIZE &&
        pcb->rx_buf_size <= NET_DEFAULT_RX_BUF &&
        rx_standby_count < NET_RX_STANDBY_MAX) {
      rx_standby[rx_standby_count].virt = pcb->rx_buf;
      rx_standby[rx_standby_count].phys = pcb->rx_buf_phys;
      rx_standby[rx_standby_count].size = pcb->rx_buf_size;
      rx_standby[rx_standby_count].frames = pcb->rx_buf_frames;
      rx_standby_count++;
    } else {
      net_freelist_push(fl, pcb->rx_buf_phys, pcb->rx_buf_frames);
    }
  }
  if (pcb->tx_buf_phys && pcb->tx_buf_frames) {
    net_freelist_push(fl, pcb->tx_buf_phys, pcb->tx_buf_frames);
  }
  pcb->rx_buf = NULL;
  pcb->rx_buf_phys = 0;
  pcb->rx_buf_size = 0;
  pcb->rx_buf_frames = 0;
  pcb->tx_buf = NULL;
  pcb->tx_buf_phys = 0;
  pcb->tx_buf_size = 0;
  pcb->tx_buf_frames = 0;

  if (s >= 0 && s < NET_MAX_SLABS && k >= 0 && k < NET_SLAB_CHUNK_SLOTS &&
      pcb_slabs[s].slots == pcb - k) {
    pcb_slabs[s].used_mask &= ~(1u << k);
    if (pcb_slabs[s].used_mask == 0) {
      net_slab_clear_nonempty(s);
      int keep_spare = 0;
      if (active_listeners > 0) {
        int free_after = pcb_count_free_slots_locked() - NET_SLAB_CHUNK_SLOTS;
        if (free_after < NET_SLAB_CHUNK_SLOTS) keep_spare = 1;
      }
      if (!keep_spare) {
        net_freelist_push(fl, pcb_slabs[s].phys, pcb_slabs[s].frames);
        pcb_slabs[s].slots = NULL;
        pcb_slabs[s].phys = 0;
        pcb_slabs[s].frames = 0;
      }
    }
    pcb_free_slots_cached = pcb_count_free_slots_locked();
  }
}

static void tcp_cc_init_locked(struct socket_pcb *pcb) {
  uint32_t mss = pcb->peer_mss ? pcb->peer_mss :
                 (pcb->is_ipv6_wire ? TCP6_MAX_PAYLOAD : TCP_MAX_PAYLOAD);
  uint32_t iw = 10u * mss;
  uint32_t low = 2u * mss;
  if (low < 14600u) low = 14600u;
  if (iw > low) iw = low;
  pcb->cwnd = iw;
  pcb->ssthresh = 0xFFFFFFFFu;
  pcb->cwnd_acc = 0;
  pcb->cc_state = TCP_CA_OPEN;
  pcb->cubic_w_max = 0;
  pcb->cubic_w_last_max = 0;
  pcb->cubic_origin_point = 0;
  pcb->cubic_epoch_start_us = 0;
  pcb->cubic_k_ms = 0;
  pcb->cubic_w_tcp = 0;
  pcb->cubic_min_rtt_us = 0;
}

static void pcb_reset_fields_locked(struct socket_pcb *pcb, int s, int k,
                                    int family, int protocol) {
  uint8_t saved_algo = pcb->cc_algo;
  memset(pcb, 0, sizeof(*pcb));
  pcb->in_use = 1;
  pcb->slab_idx = s;
  pcb->slab_slot = k;
  pcb->protocol = protocol;
  pcb->family = (uint8_t)family;
  pcb->local_ip = local_ip;
  pcb->state = SOCKET_CLOSED;
  pcb->seq = 1000;
  pcb->tx_una = 1000;
  pcb->tx_nxt = 1000;
  pcb->tx_write_seq = 1000;
  pcb->tx_base_seq = 1000;
  pcb->tx_high_seq = 1000;
  pcb->tx_wnd = 65535;
  pcb->tx_rto_ms = TCP_RTO_INIT_MS;
  pcb->peer_mss = (family == NET_AF_INET6) ? TCP6_MAX_PAYLOAD : TCP_MAX_PAYLOAD;
  pcb->tcp_nodelay = 1;
  pcb->cc_algo = saved_algo ? saved_algo : TCP_CC_CUBIC;
  pcb->rx_buf_want = NET_DEFAULT_RX_BUF;
  pcb->tx_buf_want = (protocol == IP_PROTO_TCP) ? NET_DEFAULT_TX_BUF : 0;
  pcb->tcp_keepidle_s = 7200u;
  pcb->tcp_keepintvl_s = 75u;
  pcb->tcp_keepcnt = 9u;
  pcb->tcp_user_timeout_ms = 0u;
  pcb->so_priority = 0;
  pcb->ip_recverr = 0;
  pcb->sock_ino = __atomic_add_fetch(&g_next_sock_ino, 1ULL, __ATOMIC_RELAXED);
  pcb->owner_uid = 0;
  tcp_cc_init_locked(pcb);
}

static void reap_stale_pcbs_locked(uint64_t now_ms, struct net_freelist *fl,
                                   int force_oldest_orphan) {
  struct socket_pcb *oldest_orphan = NULL;
  uint64_t oldest_age = 0;

  for (int s = 0; s < NET_MAX_SLABS; s++) {
    if (!pcb_slabs[s].slots || !pcb_slabs[s].used_mask) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!pcb_slabs[s].slots) break;
      if (!(pcb_slabs[s].used_mask & (1u << k))) continue;
      if (fl->count + 3 > NET_FREELIST_CAP) return;
      struct socket_pcb *p = &pcb_slabs[s].slots[k];
      int expired_orphan = p->app_closed &&
                           (p->state == SOCKET_CLOSED || p->fin_acked ||
                            (now_ms - p->close_ms >= TCP_ORPHAN_TIMEOUT_MS));
      int expired_syn = (p->protocol == IP_PROTO_TCP && p->state == SOCKET_SYN_RCVD &&
                         now_ms - p->syn_last_ms > TCP_SYN_RCVD_TIMEOUT_MS);
      if (expired_orphan || expired_syn) {
        pcb_collect_free_locked(p, fl);
      } else if (force_oldest_orphan && p->app_closed) {
        uint64_t age = now_ms - p->close_ms;
        if (!oldest_orphan || age >= oldest_age) {
          oldest_orphan = p;
          oldest_age = age;
        }
      }
    }
  }
  if (force_oldest_orphan && oldest_orphan && fl->count + 3 <= NET_FREELIST_CAP) {
    pcb_collect_free_locked(oldest_orphan, fl);
  }
}

static struct socket_pcb *pcb_find_free_slot_locked(int *out_s, int *out_k) {
  for (int s = 0; s < NET_MAX_SLABS; s++) {
    if (!pcb_slabs[s].slots) continue;
    if (pcb_slabs[s].used_mask == ((1u << NET_SLAB_CHUNK_SLOTS) - 1u)) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!(pcb_slabs[s].used_mask & (1u << k))) {
        *out_s = s;
        *out_k = k;
        return &pcb_slabs[s].slots[k];
      }
    }
  }
  return NULL;
}

static struct socket_pcb *pcb_alloc_isr_locked(int family, int protocol,
                                               struct net_freelist *fl) {
  int s = -1, k = -1;
  struct socket_pcb *pcb = pcb_find_free_slot_locked(&s, &k);
  if (!pcb) {
    reap_stale_pcbs_locked(timer_get_ms(), fl, 0);
    pcb = pcb_find_free_slot_locked(&s, &k);
  }
  if (!pcb) return NULL;
  if (rx_standby_count <= 0) return NULL;

  rx_standby_count--;
  struct rx_standby_entry rb = rx_standby[rx_standby_count];
  rx_standby[rx_standby_count].virt = NULL;
  rx_standby[rx_standby_count].phys = 0;
  rx_standby[rx_standby_count].size = 0;
  rx_standby[rx_standby_count].frames = 0;

  pcb_slabs[s].used_mask |= (1u << k);
  net_slab_set_nonempty(s);
  pcb_free_slots_cached = pcb_count_free_slots_locked();
  pcb->cc_algo = TCP_CC_CUBIC;
  pcb_reset_fields_locked(pcb, s, k, family, protocol);
  pcb->rx_buf = rb.virt;
  pcb->rx_buf_phys = rb.phys;
  pcb->rx_buf_size = rb.size;
  pcb->rx_buf_want = rb.size;
  pcb->rx_buf_frames = rb.frames;
  return pcb;
}

static uint16_t alloc_ephemeral_port_locked(const struct socket_pcb *self) {
  static uint32_t next_port = 49152;
  uint16_t port = 0;
  int port_skips = 0;
  for (int guard = 0; guard < 16384; guard++) {
    uint32_t cand = next_port++;
    if (next_port > 65535u) next_port = 49152u;
    if (cand < 49152u) cand = 49152u;
    port = (uint16_t)cand;
    int clash = 0;
    for (int s = 0; s < NET_MAX_SLABS && !clash; s++) {
      uint32_t m = pcb_slabs[s].used_mask;
      if (!pcb_slabs[s].slots || !m) continue;
      for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
        if (!(m & (1u << k))) continue;
        const struct socket_pcb *o = &pcb_slabs[s].slots[k];
        if (o != self && (o->local_port == port || o->bound_port == port)) {
          clash = 1;
          break;
        }
      }
    }
    if (!clash) break;
    port_skips++;
  }
  if (port_skips) {
    extern volatile uint32_t net_port_dup;
    net_port_dup += (uint32_t)port_skips;
  }
  return port;
}

static int ensure_tx_buf(struct socket_pcb *pcb) {
  if (!pcb || pcb->protocol != IP_PROTO_TCP || pcb->listening || pcb->peer) return 0;
  if (pcb->tx_buf && pcb->tx_buf_size > 0) return 0;

  uint32_t want = pcb->tx_buf_want ? clamp_sock_buf_size(pcb->tx_buf_want) : NET_DEFAULT_TX_BUF;
  volatile uint8_t *v = NULL;
  uint64_t p = 0;
  uint32_t got_sz = 0;
  uint32_t nf = 0;
  if (net_alloc_buf_frames_fallback(want, FRAME_SIZE, &v, &p, &got_sz, &nf) != 0) return -1;

  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  int used = 0;
  if (pcb->in_use && pcb->protocol == IP_PROTO_TCP && !pcb->listening &&
      !pcb->peer && !pcb->tx_buf) {
    pcb->tx_buf = (uint8_t *)v;
    pcb->tx_buf_phys = p;
    pcb->tx_buf_size = got_sz;
    pcb->tx_buf_want = got_sz;
    pcb->tx_buf_frames = nf;
    pcb->tx_base_seq = pcb->tx_una;
    used = 1;
  }
  spinlock_release_irqrestore(&net_lock, fl);
  if (!used) net_free_buf_frames(p, nf);
  return 0;
}

static int ensure_rx_buf(struct socket_pcb *pcb) {
  if (!pcb || pcb->listening) return 0;
  if (pcb->rx_buf && pcb->rx_buf_size > 0) return 0;

  uint32_t want = pcb->rx_buf_want ? clamp_sock_buf_size(pcb->rx_buf_want) : NET_DEFAULT_RX_BUF;
  volatile uint8_t *v = NULL;
  uint64_t p = 0;
  uint32_t got_sz = 0;
  uint32_t nf = 0;
  if (net_alloc_buf_frames_fallback(want, FRAME_SIZE, &v, &p, &got_sz, &nf) != 0) return -1;

  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  int used = 0;
  if (pcb->in_use && !pcb->listening && !pcb->rx_buf) {
    pcb->rx_buf = v;
    pcb->rx_buf_phys = p;
    pcb->rx_buf_size = got_sz;
    pcb->rx_buf_want = got_sz;
    pcb->rx_buf_frames = nf;
    used = 1;
  }
  spinlock_release_irqrestore(&net_lock, fl);
  if (!used) net_free_buf_frames(p, nf);
  return 0;
}

int net_socket_set_bufsize(struct socket_pcb *pcb, uint32_t rx_size, uint32_t tx_size) {
  if (!pcb || !pcb->in_use) return -EBADF;
  uint32_t rx_want = rx_size ? clamp_sock_buf_size(rx_size) : 0;
  uint32_t tx_want = tx_size ? clamp_sock_buf_size(tx_size) : 0;

  if (rx_want) {
    if (pcb->listening) {
      uint64_t fl = spinlock_acquire_irqsave(&net_lock);
      pcb->rx_buf_want = rx_want;
      spinlock_release_irqrestore(&net_lock, fl);
    } else if (pcb->rx_buf_size != rx_want) {
      volatile uint8_t *nv = NULL;
      uint64_t np = 0;
      uint32_t got_sz = 0;
      uint32_t nf = 0;
      uint32_t floor_sz = (pcb->rx_buf && pcb->rx_buf_size > 0 && rx_want > pcb->rx_buf_size)
                              ? (pcb->rx_buf_size + FRAME_SIZE)
                              : FRAME_SIZE;
      if (net_alloc_buf_frames_fallback(rx_want, floor_sz, &nv, &np, &got_sz, &nf) != 0) {
        if (pcb->rx_buf && pcb->rx_buf_size > 0 && rx_want > pcb->rx_buf_size) {
          /* Fragmentation prevented enlarging an already-valid RX ring; keep current buffer. */
          got_sz = 0;
        } else {
          return -ENOMEM;
        }
      }
      if (got_sz > 0) {
        struct net_freelist flist = { .count = 0 };
        uint64_t fl = spinlock_acquire_irqsave(&net_lock);
        if (!pcb->in_use) {
          spinlock_release_irqrestore(&net_lock, fl);
          net_free_buf_frames(np, nf);
          return -EBADF;
        }
        uint32_t used = pcb->rx_tail - pcb->rx_head;
        if (used > got_sz) {
          spinlock_release_irqrestore(&net_lock, fl);
          net_free_buf_frames(np, nf);
          return -ENOBUFS;
        }
        if (used > 0 && pcb->rx_buf && pcb->rx_buf_size > 0) {
          uint32_t hidx = pcb->rx_head % pcb->rx_buf_size;
          uint32_t first = pcb->rx_buf_size - hidx;
          if (first >= used) {
            net_memcpy((void *)nv, (const void *)&pcb->rx_buf[hidx], used);
          } else {
            net_memcpy((void *)nv, (const void *)&pcb->rx_buf[hidx], first);
            net_memcpy((void *)(nv + first), (const void *)&pcb->rx_buf[0], used - first);
          }
        }
        pcb->rx_head = 0;
        pcb->rx_tail = used;
        for (int o = 0; o < TCP_OOO_SLOTS; o++) pcb->ooo[o].valid = 0;
        net_freelist_push(&flist, pcb->rx_buf_phys, pcb->rx_buf_frames);
        pcb->rx_buf = nv;
        pcb->rx_buf_phys = np;
        pcb->rx_buf_size = got_sz;
        pcb->rx_buf_want = got_sz;
        pcb->rx_buf_frames = nf;
        spinlock_release_irqrestore(&net_lock, fl);
        net_freelist_flush(&flist);
      }
    }
  }

  if (tx_want) {
    if (pcb->protocol != IP_PROTO_TCP || pcb->listening || pcb->peer || !pcb->tx_buf) {
      uint64_t fl = spinlock_acquire_irqsave(&net_lock);
      pcb->tx_buf_want = tx_want;
      spinlock_release_irqrestore(&net_lock, fl);
    } else if (pcb->tx_buf_size != tx_want) {
      volatile uint8_t *nv = NULL;
      uint64_t np = 0;
      uint32_t got_sz = 0;
      uint32_t nf = 0;
      uint32_t floor_sz = (pcb->tx_buf_size > 0 && tx_want > pcb->tx_buf_size)
                              ? (pcb->tx_buf_size + FRAME_SIZE)
                              : FRAME_SIZE;
      if (net_alloc_buf_frames_fallback(tx_want, floor_sz, &nv, &np, &got_sz, &nf) != 0) {
        if (pcb->tx_buf_size > 0 && tx_want > pcb->tx_buf_size) {
          got_sz = 0;
        } else {
          return -ENOMEM;
        }
      }
      if (got_sz > 0) {
        struct net_freelist flist = { .count = 0 };
        uint64_t fl = spinlock_acquire_irqsave(&net_lock);
        if (!pcb->in_use) {
          spinlock_release_irqrestore(&net_lock, fl);
          net_free_buf_frames(np, nf);
          return -EBADF;
        }
        uint32_t used = pcb->tx_write_seq - pcb->tx_una;
        if (used > got_sz) {
          spinlock_release_irqrestore(&net_lock, fl);
          net_free_buf_frames(np, nf);
          return -ENOBUFS;
        }
        if (used > 0 && pcb->tx_buf && pcb->tx_buf_size > 0) {
          uint32_t idx = (pcb->tx_una - pcb->tx_base_seq) % pcb->tx_buf_size;
          uint32_t first = pcb->tx_buf_size - idx;
          if (first >= used) {
            net_memcpy((void *)nv, &pcb->tx_buf[idx], used);
          } else {
            net_memcpy((void *)nv, &pcb->tx_buf[idx], first);
            net_memcpy((void *)(nv + first), &pcb->tx_buf[0], used - first);
          }
        }
        pcb->tx_base_seq = pcb->tx_una;
        net_freelist_push(&flist, pcb->tx_buf_phys, pcb->tx_buf_frames);
        pcb->tx_buf = (uint8_t *)nv;
        pcb->tx_buf_phys = np;
        pcb->tx_buf_size = got_sz;
        pcb->tx_buf_want = got_sz;
        pcb->tx_buf_frames = nf;
        spinlock_release_irqrestore(&net_lock, fl);
        net_freelist_flush(&flist);
      }
    }
  }

  return 0;
}

/* ============================================================================
 * Byte Order, Checksums, and Entropy
 * ============================================================================ */

uint16_t htons(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }
uint16_t ntohs(uint16_t v) { return htons(v); }
uint32_t htonl(uint32_t v) {
  return ((v & 0xffu) << 24) | ((v & 0xff00u) << 8) |
         ((v & 0xff0000u) >> 8) | ((v & 0xff000000u) >> 24);
}
uint32_t ntohl(uint32_t v) { return htonl(v); }

uint16_t net_checksum(const void *buf, uint32_t len) {
  const uint16_t *ptr = (const uint16_t *)buf;
  uint32_t sum = 0;
  while (len > 1) {
    sum += *ptr++;
    len -= 2;
  }
  if (len == 1) sum += *(const uint8_t *)ptr;
  while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
  return (uint16_t)(~sum);
}

struct pseudo_hdr {
  uint32_t src_ip;
  uint32_t dst_ip;
  uint8_t zero;
  uint8_t protocol;
  uint16_t length;
} __attribute__((packed));

static uint16_t tcp_udp_checksum(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                                 const uint8_t *payload, uint16_t len) {
  struct pseudo_hdr phdr;
  phdr.src_ip = src_ip;
  phdr.dst_ip = dst_ip;
  phdr.zero = 0;
  phdr.protocol = proto;
  phdr.length = htons(len);

  uint32_t sum = 0;
  const uint16_t *ptr = (const uint16_t *)&phdr;
  for (size_t i = 0; i < sizeof(struct pseudo_hdr) / 2; i++) sum += ptr[i];
  ptr = (const uint16_t *)payload;
  int remaining = (int)len;
  while (remaining > 1) {
    sum += *ptr++;
    remaining -= 2;
  }
  if (remaining == 1) sum += *(const uint8_t *)ptr;
  while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
  return (uint16_t)(~sum);
}

uint16_t ipv6_checksum(const uint8_t src[16], const uint8_t dst[16],
                       uint8_t next_hdr, const void *payload, uint32_t len) {
  uint32_t sum = 0;
  for (int i = 0; i < 16; i += 2) {
    sum += (uint32_t)src[i] | ((uint32_t)src[i + 1] << 8);
    sum += (uint32_t)dst[i] | ((uint32_t)dst[i + 1] << 8);
  }
  uint32_t len_be = htonl(len);
  const uint16_t *lp = (const uint16_t *)&len_be;
  sum += lp[0];
  sum += lp[1];
  uint8_t nh[4] = { 0, 0, 0, next_hdr };
  const uint16_t *np = (const uint16_t *)nh;
  sum += np[0];
  sum += np[1];

  const uint8_t *p = (const uint8_t *)payload;
  uint32_t rem = len;
  while (rem > 1) {
    sum += (uint32_t)p[0] | ((uint32_t)p[1] << 8);
    p += 2;
    rem -= 2;
  }
  if (rem == 1) sum += (uint32_t)p[0];
  while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
  return (uint16_t)(~sum);
}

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

static uint64_t entropy_jitter(void) {
  uint64_t acc = 0x243F6A8885A308D3ULL;
  for (int i = 0; i < 8; i++) {
    uint64_t t1 = entropy_hw_counter();
    for (volatile int spin = 0; spin < 16; spin++) {}
    uint64_t t2 = entropy_hw_counter();
    acc = acc * 1099511628211ULL + (t2 - t1);
  }
  return acc;
}

/* Hardware random source: RDRAND (x86_64, CPUID.1:ECX[30]) and, when
 * available, RDSEED (CPUID.7:EBX[18]); returns 1 and *out on success. */
static int entropy_hw_u64(uint64_t *out) {
#if defined(__x86_64__) && !defined(NET_HOST_TEST)
  static int have_feature = -1; /* 0 none, 1 rdrand, 3 rdrand+rdseed */
  if (have_feature < 0) {
    uint32_t a = 1, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    int f = 0;
    if (c & (1u << 30)) f |= 1; /* RDRAND */
    a = 7; b = 0; c = 0; d = 0;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if ((f & 1) && (b & (1u << 18))) f |= 2; /* RDSEED */
    have_feature = f;
  }
  if (have_feature & 1) {
    uint64_t v = 0;
    unsigned char ok = 0;
    if (have_feature & 2) {
      __asm__ volatile("rdseed %0; setc %1" : "=r"(v), "=qm"(ok));
    }
    if (!ok) {
      __asm__ volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(ok));
    }
    if (ok) { *out = v; return 1; }
  }
#elif defined(__aarch64__) && !defined(NET_HOST_TEST)
  /* ARMv8.5 RNDR (optional): ID_AA64ISAR0_EL1.RNDR field [63:60] >= 1. */
  static int have_rndr = -1;
  if (have_rndr < 0) {
    uint64_t isar0;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    have_rndr = ((isar0 >> 60) & 0xf) >= 1;
  }
  if (have_rndr) {
    uint64_t v;
    __asm__ volatile("mrs %0, s3_3_c2_c4_0" : "=r"(v)); /* RNDR */
    *out = v;
    return 1;
  }
#endif
  (void)out;
  return 0;
}

static uint32_t rng_rotl(uint32_t v, int n) {
  return (v << n) | (v >> (32 - n));
}

static void rng_qr(uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
  *a += *b; *d ^= *a; *d = rng_rotl(*d, 16);
  *c += *d; *b ^= *c; *b = rng_rotl(*b, 12);
  *a += *b; *d ^= *a; *d = rng_rotl(*d, 8);
  *c += *d; *b ^= *c; *b = rng_rotl(*b, 7);
}

/* ChaCha20 block: constants | rng_key[8] | rng_ctr[4] -> 64-byte block. */
static void rng_chacha_block(uint8_t out[64]) {
  uint32_t st[16], x[16];
  st[0] = 0x61707865u; st[1] = 0x3320646eu;
  st[2] = 0x79622d32u; st[3] = 0x6b206574u;
  for (int i = 0; i < 8; i++) st[4 + i] = rng_key[i];
  for (int i = 0; i < 4; i++) st[12 + i] = rng_ctr[i];
  for (int i = 0; i < 16; i++) x[i] = st[i];
  for (int r = 0; r < 10; r++) {
    rng_qr(&x[0], &x[4], &x[8],  &x[12]);
    rng_qr(&x[1], &x[5], &x[9],  &x[13]);
    rng_qr(&x[2], &x[6], &x[10], &x[14]);
    rng_qr(&x[3], &x[7], &x[11], &x[15]);
    rng_qr(&x[0], &x[5], &x[10], &x[15]);
    rng_qr(&x[1], &x[6], &x[11], &x[12]);
    rng_qr(&x[2], &x[7], &x[8],  &x[13]);
    rng_qr(&x[3], &x[4], &x[9],  &x[14]);
  }
  for (int i = 0; i < 16; i++) {
    uint32_t v = x[i] + st[i];
    out[i * 4 + 0] = (uint8_t)(v);
    out[i * 4 + 1] = (uint8_t)(v >> 8);
    out[i * 4 + 2] = (uint8_t)(v >> 16);
    out[i * 4 + 3] = (uint8_t)(v >> 24);
  }
}

static void rng_ctr_add(uint64_t add) {
  uint64_t lo = (uint64_t)rng_ctr[0] | ((uint64_t)rng_ctr[1] << 32);
  uint64_t hi = (uint64_t)rng_ctr[2] | ((uint64_t)rng_ctr[3] << 32);
  lo += add;
  if (lo < add) hi++;
  rng_ctr[0] = (uint32_t)lo; rng_ctr[1] = (uint32_t)(lo >> 32);
  rng_ctr[2] = (uint32_t)hi; rng_ctr[3] = (uint32_t)(hi >> 32);
}

static uint64_t rng_splitmix(uint64_t *s) {
  uint64_t z = (*s += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

/* Seed/rekey the ChaCha20 DRBG from hardware RNG (when present) plus boot
 * timing/jitter/identity material.  Called under rng_lock. */
static void entropy_seed(void) {
  uint64_t s = 0x9E3779B97F4A7C15ULL;
  uint64_t hw = 0;
  int hw_n = 0;
  for (int i = 0; i < 12; i++) {
    uint64_t v;
    if (entropy_hw_u64(&v)) { hw ^= (v << (i & 7)) | (v >> ((8 - (i & 7)) & 7)); hw_n++; }
  }
  s ^= hw + 0x243F6A8885A308D3ULL * (uint64_t)(hw_n + 1);
  s ^= timer_get_ms() * 0x2545F4914F6CDD1DULL;
  s ^= entropy_hw_counter();
  s ^= entropy_jitter();
  for (int i = 0; i < 6; i++) s = s * 131 + local_mac[i];
  s ^= (uint64_t)local_ip << 32;
  s ^= (uint64_t)get_cpuid() << 24;
  extern uint64_t rtc_read_epoch(void);
  s ^= rtc_read_epoch() << 17;
  if (s == 0) s = 0x853C49E6748FEA9BULL;
  for (int i = 0; i < 8; i++) {
    uint64_t w = rng_splitmix(&s);
    rng_key[i] = (uint32_t)(w ^ (w >> 32));
  }
  for (int i = 0; i < 4; i++) rng_ctr[i] = (uint32_t)rng_splitmix(&s);
  rng_blocks = 0;
  rng_ready = 1;
}

void net_set_dns(uint32_t dns) { dns_server = dns; }
uint32_t net_get_dns(void) { return dns_server; }

/* Cryptographically strong kernel random bytes: ChaCha20 DRBG (RFC 8439
 * quarter-round/core) seeded from RDRAND/RDSEED (x86_64) or RNDR (arm64)
 * when the CPU exposes it, mixed with timer/jitter/RTC/MAC/CPUID material.
 * Rekeys from fresh hardware randomness every 64 blocks (4 KiB).  Linux
 * getrandom(2), /dev/urandom and OpenSSH key/session generation all use
 * this path. */
int net_get_random_bytes(void* buf, uint32_t len) {
  if (!buf || len == 0) return (int)len;
  uint8_t* out = (uint8_t*)buf;
  uint64_t fl = spinlock_acquire_irqsave(&rng_lock);
  if (!rng_ready) entropy_seed();
  uint32_t done = 0;
  while (done < len) {
    if (rng_blocks && (rng_blocks & 63u) == 0) {
      /* Forward-secret rekey: new key = next ChaCha block. */
      uint8_t kb[64];
      rng_ctr_add(1);
      rng_chacha_block(kb);
      for (int i = 0; i < 8; i++) {
        uint32_t w = (uint32_t)kb[i * 4] | ((uint32_t)kb[i * 4 + 1] << 8) |
                     ((uint32_t)kb[i * 4 + 2] << 16) | ((uint32_t)kb[i * 4 + 3] << 24);
        rng_key[i] ^= w;
      }
      for (int i = 0; i < 4; i++) rng_ctr[i] ^= (uint32_t)(kb[32 + i * 4]) |
        ((uint32_t)kb[33 + i * 4] << 8) | ((uint32_t)kb[34 + i * 4] << 16) |
        ((uint32_t)kb[35 + i * 4] << 24);
      uint64_t hv;
      if (entropy_hw_u64(&hv)) {
        for (int i = 0; i < 4; i++) rng_key[(int)(hv % 8)] ^= (uint32_t)(hv >> (i * 8));
        rng_key[0] ^= (uint32_t)(hv >> 32);
      }
    }
    uint8_t block[64];
    rng_ctr_add(1);
    rng_chacha_block(block);
    rng_blocks++;
    uint32_t chunk = len - done;
    if (chunk > sizeof block) chunk = sizeof block;
    for (uint32_t i = 0; i < chunk; i++) out[done + i] = block[i];
    done += chunk;
  }
  spinlock_release_irqrestore(&rng_lock, fl);
  return (int)len;
}

/* ============================================================================
 * IPv6 Address Helpers & Neighbor Discovery (NDP) Cache
 * ============================================================================ */

static int ip6_is_zero(const uint8_t a[16]) {
  for (int i = 0; i < 16; i++) if (a[i] != 0) return 0;
  return 1;
}

static int ip6_is_loopback(const uint8_t a[16]) {
  for (int i = 0; i < 15; i++) if (a[i] != 0) return 0;
  return a[15] == 1;
}

static int ip6_is_v4mapped(const uint8_t a[16]) {
  for (int i = 0; i < 10; i++) if (a[i] != 0) return 0;
  return a[10] == 0xFF && a[11] == 0xFF;
}

static uint32_t ip6_v4mapped_get(const uint8_t a[16]) {
  return (uint32_t)a[12] | ((uint32_t)a[13] << 8) |
         ((uint32_t)a[14] << 16) | ((uint32_t)a[15] << 24);
}

static void ip6_make_v4mapped(uint32_t ip_be, uint8_t out[16]) {
  for (int i = 0; i < 10; i++) out[i] = 0;
  out[10] = 0xFF;
  out[11] = 0xFF;
  out[12] = (uint8_t)(ip_be & 0xFF);
  out[13] = (uint8_t)((ip_be >> 8) & 0xFF);
  out[14] = (uint8_t)((ip_be >> 16) & 0xFF);
  out[15] = (uint8_t)((ip_be >> 24) & 0xFF);
}

static int ip6_is_multicast(const uint8_t a[16]) { return a[0] == 0xFF; }
static int ip6_is_linklocal(const uint8_t a[16]) {
  return a[0] == 0xFE && (a[1] & 0xC0) == 0x80;
}

static int ip6_equal(const uint8_t a[16], const uint8_t b[16]) {
  for (int i = 0; i < 16; i++) if (a[i] != b[i]) return 0;
  return 1;
}

static int ip6_same_prefix(const uint8_t a[16], const uint8_t b[16], uint8_t plen) {
  int full = (int)plen / 8;
  int rem = (int)plen % 8;
  for (int i = 0; i < full && i < 16; i++) {
    if (a[i] != b[i]) return 0;
  }
  if (rem > 0 && full < 16) {
    uint8_t mask = (uint8_t)(0xFFu << (8 - rem));
    if ((a[full] & mask) != (b[full] & mask)) return 0;
  }
  return 1;
}

static void ip6_make_solnode_mcast(const uint8_t target[16], uint8_t out[16]) {
  for (int i = 0; i < 16; i++) out[i] = 0;
  out[0] = 0xFF;
  out[1] = 0x02;
  out[11] = 0x01;
  out[12] = 0xFF;
  out[13] = target[13];
  out[14] = target[14];
  out[15] = target[15];
}

static void ip6_mcast_mac(const uint8_t ip6[16], uint8_t mac_out[6]) {
  mac_out[0] = 0x33;
  mac_out[1] = 0x33;
  mac_out[2] = ip6[12];
  mac_out[3] = ip6[13];
  mac_out[4] = ip6[14];
  mac_out[5] = ip6[15];
}

static void ipv6_compute_eui64_ll(const uint8_t mac[6], uint8_t out[16]) {
  for (int i = 0; i < 16; i++) out[i] = 0;
  out[0] = 0xFE;
  out[1] = 0x80;
  out[8] = mac[0] ^ 0x02;
  out[9] = mac[1];
  out[10] = mac[2];
  out[11] = 0xFF;
  out[12] = 0xFE;
  out[13] = mac[3];
  out[14] = mac[4];
  out[15] = mac[5];
}

static void ipv6_select_src(const uint8_t dst[16], uint8_t src_out[16]) {
  if (ip6_is_loopback(dst)) {
    for (int i = 0; i < 15; i++) src_out[i] = 0;
    src_out[15] = 1;
    return;
  }
  if (!ip6_is_linklocal(dst) && !ip6_is_multicast(dst) && local_ip6_global_valid) {
    net_memcpy(src_out, local_ip6_global, 16);
    return;
  }
  if (local_ip6_ll_valid) {
    net_memcpy(src_out, local_ip6_ll, 16);
    return;
  }
  if (local_ip6_global_valid) {
    net_memcpy(src_out, local_ip6_global, 16);
    return;
  }
  for (int i = 0; i < 16; i++) src_out[i] = 0;
}

static int ipv6_is_our_unicast(const uint8_t addr[16]) {
  if (ip6_is_loopback(addr)) return 1;
  if (local_ip6_ll_valid && ip6_equal(addr, local_ip6_ll)) return 1;
  if (local_ip6_global_valid && ip6_equal(addr, local_ip6_global)) return 1;
  return 0;
}

static int ipv6_is_our_addr(const uint8_t addr[16]) {
  if (ipv6_is_our_unicast(addr)) return 1;
  /* ff02::1 (all-nodes link-local multicast) */
  if (addr[0] == 0xFF && addr[1] == 0x02) {
    int zeros = 1;
    for (int i = 2; i < 15; i++) if (addr[i] != 0) { zeros = 0; break; }
    if (zeros && addr[15] == 1) return 1;
    /* Solicited-node multicast ff02::1:ffXX:XXXX */
    uint8_t sn[16];
    if (local_ip6_ll_valid) {
      ip6_make_solnode_mcast(local_ip6_ll, sn);
      if (ip6_equal(addr, sn)) return 1;
    }
    if (local_ip6_global_valid) {
      ip6_make_solnode_mcast(local_ip6_global, sn);
      if (ip6_equal(addr, sn)) return 1;
    }
  }
  return 0;
}

/* 128-entry LRU ARP Cache */
struct arp_entry {
  uint32_t ip;
  uint8_t mac[6];
  int valid;
  uint64_t last_used;
};
#define ARP_CACHE_SIZE 128
static struct arp_entry arp_cache[ARP_CACHE_SIZE];
static uint64_t arp_lru_tick = 0;

/* 128-entry LRU NDP Neighbor Cache */
struct ndp_entry {
  uint8_t ip6[16];
  uint8_t mac[6];
  int valid;
  uint64_t last_used;
};
#define NDP_CACHE_SIZE 128
static struct ndp_entry ndp_cache[NDP_CACHE_SIZE];
static uint64_t ndp_lru_tick = 0;

static int mac_is_unicast(const uint8_t *mac) {
  if (!mac) return 0;
  if (mac[0] & 0x01U) return 0;
  uint8_t any = 0;
  for (int i = 0; i < 6; i++) any |= mac[i];
  return any != 0;
}

static uint64_t arp_next_tick(void) {
  return __atomic_add_fetch(&arp_lru_tick, 1ULL, __ATOMIC_RELAXED);
}

static uint64_t ndp_next_tick(void) {
  return __atomic_add_fetch(&ndp_lru_tick, 1ULL, __ATOMIC_RELAXED);
}

static int arp_cache_refresh_existing(uint32_t ip, const uint8_t *mac) {
  if (ip == 0U || ip == 0xFFFFFFFFU || !mac_is_unicast(mac)) return 0;
  for (int i = 0; i < ARP_CACHE_SIZE; i++) {
    if (__atomic_load_n(&arp_cache[i].valid, __ATOMIC_ACQUIRE) &&
        arp_cache[i].ip == ip) {
      for (int j = 0; j < 6; j++) arp_cache[i].mac[j] = mac[j];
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
        for (int j = 0; j < 6; j++) mac_out[j] = arp_cache[i].mac[j];
      }
      arp_cache[i].last_used = arp_next_tick();
      return 1;
    }
  }
  return 0;
}

void arp_cache_update(uint32_t ip, const uint8_t* mac) {
  if (ip == 0U || ip == 0xFFFFFFFFU || !mac_is_unicast(mac)) return;
  if (arp_cache_refresh_existing(ip, mac)) return;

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
  if (victim < 0) victim = 0;

  __atomic_store_n(&arp_cache[victim].valid, 0, __ATOMIC_RELEASE);
  arp_cache[victim].ip = ip;
  for (int j = 0; j < 6; j++) arp_cache[victim].mac[j] = mac[j];
  arp_cache[victim].last_used = arp_next_tick();
  __atomic_store_n(&arp_cache[victim].valid, 1, __ATOMIC_RELEASE);
}

static int ndp_cache_refresh_existing(const uint8_t ip6[16], const uint8_t mac[6]) {
  if (!ip6 || ip6_is_zero(ip6) || ip6_is_multicast(ip6) || !mac_is_unicast(mac))
    return 0;
  for (int i = 0; i < NDP_CACHE_SIZE; i++) {
    if (__atomic_load_n(&ndp_cache[i].valid, __ATOMIC_ACQUIRE) &&
        ip6_equal(ndp_cache[i].ip6, ip6)) {
      for (int j = 0; j < 6; j++) ndp_cache[i].mac[j] = mac[j];
      ndp_cache[i].last_used = ndp_next_tick();
      return 1;
    }
  }
  return 0;
}

int ndp_cache_lookup(const uint8_t ip6[16], uint8_t mac_out[6]) {
  if (!ip6) return 0;
  for (int i = 0; i < NDP_CACHE_SIZE; i++) {
    if (__atomic_load_n(&ndp_cache[i].valid, __ATOMIC_ACQUIRE) &&
        ip6_equal(ndp_cache[i].ip6, ip6)) {
      if (mac_out) {
        for (int j = 0; j < 6; j++) mac_out[j] = ndp_cache[i].mac[j];
      }
      ndp_cache[i].last_used = ndp_next_tick();
      return 1;
    }
  }
  return 0;
}

void ndp_cache_update(const uint8_t ip6[16], const uint8_t mac[6]) {
  if (!ip6 || ip6_is_zero(ip6) || ip6_is_multicast(ip6) || !mac_is_unicast(mac))
    return;
  if (ndp_cache_refresh_existing(ip6, mac)) return;

  int victim = -1;
  uint64_t oldest_tick = ~0ULL;
  for (int i = 0; i < NDP_CACHE_SIZE; i++) {
    if (!__atomic_load_n(&ndp_cache[i].valid, __ATOMIC_ACQUIRE)) {
      victim = i;
      break;
    }
    if (ndp_cache[i].last_used < oldest_tick) {
      oldest_tick = ndp_cache[i].last_used;
      victim = i;
    }
  }
  if (victim < 0) victim = 0;

  __atomic_store_n(&ndp_cache[victim].valid, 0, __ATOMIC_RELEASE);
  net_memcpy(ndp_cache[victim].ip6, ip6, 16);
  for (int j = 0; j < 6; j++) ndp_cache[victim].mac[j] = mac[j];
  ndp_cache[victim].last_used = ndp_next_tick();
  __atomic_store_n(&ndp_cache[victim].valid, 1, __ATOMIC_RELEASE);
}

void net_init(void) {
  spinlock_init(&net_lock);
  spinlock_init(&ipr_lock);
  lock_register(&net_lock, "net_lock", LOCK_RANK_BACKEND, LOCK_CLASS_IRQ);

  /* Zero slab metadata ONLY (ZERO frame allocations until first net_socket_create!) */
  for (int s = 0; s < NET_MAX_SLABS; s++) {
    pcb_slabs[s].slots = NULL;
    pcb_slabs[s].phys = 0;
    pcb_slabs[s].frames = 0;
    pcb_slabs[s].used_mask = 0;
  }
  rx_standby_count = 0;
  pcb_free_slots_cached = 0;
  net_slab_clear_all();

  for (int i = 0; i < ARP_CACHE_SIZE; i++) {
    arp_cache[i].valid = 0;
    arp_cache[i].last_used = 0;
  }
  arp_lru_tick = 0;

  for (int i = 0; i < NDP_CACHE_SIZE; i++) {
    ndp_cache[i].valid = 0;
    ndp_cache[i].last_used = 0;
  }
  ndp_lru_tick = 0;

  local_ip6_global_valid = 0;
  local_ip6_gw_valid = 0;
  virtio_net_get_mac(local_mac);
  ipv6_compute_eui64_ll(local_mac, local_ip6_ll);
  local_ip6_ll_valid = 1;

  entropy_seed();
  net_initialized = 1;
}

void net_refresh_mac(void) {
  virtio_net_get_mac(local_mac);
  ipv6_compute_eui64_ll(local_mac, local_ip6_ll);
  local_ip6_ll_valid = 1;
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
  uart_print_hex(netmask);
  uart_puts(" gw=");
  uart_print_hex(gateway);
  uart_puts("\n");
}

uint32_t net_get_ip(void) { return local_ip; }
uint32_t net_get_netmask(void) { return local_netmask; }
uint32_t net_get_gateway(void) { return local_gateway; }
void net_get_mac(uint8_t mac[6]) {
  for (int i = 0; i < 6; i++) mac[i] = local_mac[i];
}

void net_set_ipv6(const uint8_t ip[16], uint8_t prefix_len, const uint8_t gw[16]) {
  if (ip && !ip6_is_zero(ip)) {
    if (ip6_is_linklocal(ip)) {
      net_memcpy(local_ip6_ll, ip, 16);
      local_ip6_ll_valid = 1;
    } else {
      net_memcpy(local_ip6_global, ip, 16);
      local_ip6_prefix_len = prefix_len ? prefix_len : 64;
      local_ip6_global_valid = 1;
    }
  } else {
    local_ip6_global_valid = 0;
    local_ip6_prefix_len = 0;
  }
  if (gw && !ip6_is_zero(gw)) {
    net_memcpy(local_ip6_gw, gw, 16);
    local_ip6_gw_valid = 1;
  } else {
    local_ip6_gw_valid = 0;
  }
}

int net_get_ipv6(uint8_t ip_out[16]) {
  if (!ip_out) return -1;
  if (local_ip6_global_valid) {
    net_memcpy(ip_out, local_ip6_global, 16);
    return 0;
  }
  if (local_ip6_ll_valid) {
    net_memcpy(ip_out, local_ip6_ll, 16);
    return 0;
  }
  return -1;
}

int net_get_ipv6_ll(uint8_t ip_out[16]) {
  if (!ip_out || !local_ip6_ll_valid) return -1;
  net_memcpy(ip_out, local_ip6_ll, 16);
  return 0;
}

/* ============================================================================
 * ARP & NDP Packet Emission / Resolution
 * ============================================================================ */

void net_arp_request(uint32_t target_ip) {
  uint8_t packet[sizeof(struct eth_hdr) + sizeof(struct arp_hdr)];
  struct eth_hdr* eth = (struct eth_hdr*)packet;
  struct arp_hdr* arp = (struct arp_hdr*)(packet + sizeof(struct eth_hdr));

  for (int i = 0; i < 6; i++) {
    eth->dst_mac[i] = 0xFF;
    eth->src_mac[i] = local_mac[i];
  }
  eth->type = htons(ETH_TYPE_ARP);

  arp->hw_type = htons(1);
  arp->proto_type = htons(ETH_TYPE_IPV4);
  arp->hw_len = 6;
  arp->proto_len = 4;
  arp->opcode = htons(1);
  for (int i = 0; i < 6; i++) {
    arp->sender_mac[i] = local_mac[i];
    arp->target_mac[i] = 0;
  }
  arp->sender_ip = local_ip;
  arp->target_ip = target_ip;

  net_wire_send(packet, sizeof(packet));
}

void net_send_gratuitous_arp(uint32_t ip) {
  if (ip == 0U || ip == 0xFFFFFFFFU) return;
  uint8_t packet[sizeof(struct eth_hdr) + sizeof(struct arp_hdr)];
  struct eth_hdr *eth = (struct eth_hdr *)packet;
  struct arp_hdr *arp = (struct arp_hdr *)(packet + sizeof(struct eth_hdr));

  for (int i = 0; i < 6; i++) {
    eth->dst_mac[i] = 0xFF;
    eth->src_mac[i] = local_mac[i];
  }
  eth->type = htons(ETH_TYPE_ARP);

  arp->hw_type = htons(1);
  arp->proto_type = htons(ETH_TYPE_IPV4);
  arp->hw_len = 6;
  arp->proto_len = 4;
  arp->opcode = htons(2); /* Gratuitous ARP Reply */
  for (int i = 0; i < 6; i++) {
    arp->sender_mac[i] = local_mac[i];
    arp->target_mac[i] = 0xFF;
  }
  arp->sender_ip = ip;
  arp->target_ip = ip;

  net_wire_send(packet, sizeof(packet));
}

void net_send_raw_udp4(uint32_t src_ip, uint16_t src_port,
                       uint32_t dst_ip, uint16_t dst_port,
                       const uint8_t dst_mac[6],
                       const void *payload, uint16_t len) {
  if (!dst_mac || len > UDP_MAX_PAYLOAD) return;
  uint8_t packet[1500];
  uint32_t total_len = (uint32_t)(sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) +
                                  sizeof(struct udp_hdr) + len);
  struct eth_hdr *eth = (struct eth_hdr *)packet;
  struct ipv4_hdr *ip = (struct ipv4_hdr *)(packet + sizeof(struct eth_hdr));
  struct udp_hdr *udp = (struct udp_hdr *)(packet + sizeof(struct eth_hdr) +
                                           sizeof(struct ipv4_hdr));
  uint8_t *pay_dst = packet + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) +
                     sizeof(struct udp_hdr);

  for (int i = 0; i < 6; i++) {
    eth->dst_mac[i] = dst_mac[i];
    eth->src_mac[i] = local_mac[i];
  }
  eth->type = htons(ETH_TYPE_IPV4);

  ip->version = 4;
  ip->ihl = 5;
  ip->tos = 0;
  ip->total_len = htons((uint16_t)(sizeof(struct ipv4_hdr) + sizeof(struct udp_hdr) + len));
  ip->id = 0;
  ip->frag_off = 0;
  ip->ttl = 64;
  ip->protocol = IP_PROTO_UDP;
  ip->checksum = 0;
  ip->src_ip = src_ip;
  ip->dst_ip = dst_ip;
  ip->checksum = net_checksum(ip, sizeof(struct ipv4_hdr));

  udp->src_port = htons(src_port);
  udp->dst_port = htons(dst_port);
  udp->length = htons((uint16_t)(sizeof(struct udp_hdr) + len));
  udp->checksum = 0;
  if (len > 0 && payload) net_memcpy(pay_dst, payload, len);
  udp->checksum = tcp_udp_checksum(src_ip, dst_ip, IP_PROTO_UDP,
                                   (const uint8_t *)udp,
                                   (uint16_t)(sizeof(struct udp_hdr) + len));
  if (udp->checksum == 0) udp->checksum = 0xFFFF;

  net_wire_send(packet, total_len);
}

static int arp_resolve(uint32_t ip, uint8_t* mac_out) {
  if (ip == 0xFFFFFFFF) {
    for (int i = 0; i < 6; i++) mac_out[i] = 0xFF;
    return 1;
  }

  if (local_ip != 0 && local_netmask != 0 && local_gateway != 0) {
    if ((ip & local_netmask) != (local_ip & local_netmask)) {
      static int route_dbg_count = 0;
      if (route_dbg_count < 10) {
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

  if (arp_cache_lookup(ip, mac_out)) return 1;

  if (local_ip != 0) {
    for (int retry = 0; retry < 50; retry++) {
      net_arp_request(ip);
      uint64_t start_wait = timer_get_ms();
      while (timer_get_ms() - start_wait < 5) {
        cpu_relax();
      }
      if (arp_cache_lookup(ip, mac_out)) return 1;
    }
  }

  return 0;
}

static void send_ipv6_raw(const uint8_t src[16], const uint8_t dst[16],
                          uint8_t next_hdr, uint8_t hop_limit,
                          const uint8_t dst_mac[6],
                          const void *l4, uint16_t l4_len) {
  if (sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr) + l4_len > 1500u) return;
  uint8_t packet[1500];
  struct eth_hdr *eth = (struct eth_hdr *)packet;
  struct ipv6_hdr *ip6 = (struct ipv6_hdr *)(packet + sizeof(struct eth_hdr));
  uint8_t *payload = packet + sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr);

  for (int i = 0; i < 6; i++) {
    eth->dst_mac[i] = dst_mac[i];
    eth->src_mac[i] = local_mac[i];
  }
  eth->type = htons(ETH_TYPE_IPV6);

  ip6->vtc_flow = htonl(0x60000000u);
  ip6->payload_len = htons(l4_len);
  ip6->next_hdr = next_hdr;
  ip6->hop_limit = hop_limit;
  net_memcpy(ip6->src_ip, src, 16);
  net_memcpy(ip6->dst_ip, dst, 16);
  if (l4_len > 0 && l4) net_memcpy(payload, l4, l4_len);

  net_wire_send(packet, (uint32_t)(sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr) + l4_len));
}

static void net_send_ns(const uint8_t target[16]) {
  uint8_t dst_ip[16];
  uint8_t dst_mac[6];
  uint8_t src_ip[16];
  ip6_make_solnode_mcast(target, dst_ip);
  ip6_mcast_mac(dst_ip, dst_mac);
  ipv6_select_src(dst_ip, src_ip);

  uint8_t msg[32]; /* icmpv6(4) + reserved(4) + target(16) + src_lladdr_opt(8) */
  memset(msg, 0, sizeof(msg));
  struct icmpv6_hdr *ic = (struct icmpv6_hdr *)msg;
  ic->type = ICMPV6_NS;
  ic->code = 0;
  ic->data = 0;
  net_memcpy(msg + 8, target, 16);
  struct ndp_opt_lladdr *opt = (struct ndp_opt_lladdr *)(msg + 24);
  opt->type = NDP_OPT_SRC_LLADDR;
  opt->len = 1;
  for (int i = 0; i < 6; i++) opt->mac[i] = local_mac[i];
  ic->checksum = ipv6_checksum(src_ip, dst_ip, IP_PROTO_ICMPV6, msg, sizeof(msg));

  send_ipv6_raw(src_ip, dst_ip, IP_PROTO_ICMPV6, 255, dst_mac, msg, sizeof(msg));
}

static void net_send_na(const uint8_t dst_ip[16], const uint8_t dst_mac[6],
                        const uint8_t target[16], int solicited) {
  uint8_t msg[32];
  memset(msg, 0, sizeof(msg));
  struct icmpv6_hdr *ic = (struct icmpv6_hdr *)msg;
  ic->type = ICMPV6_NA;
  ic->code = 0;
  uint32_t flags_host = solicited ? 0x60000000u : 0x20000000u; /* S + O or O */
  ic->data = htonl(flags_host);
  net_memcpy(msg + 8, target, 16);
  struct ndp_opt_lladdr *opt = (struct ndp_opt_lladdr *)(msg + 24);
  opt->type = NDP_OPT_TGT_LLADDR;
  opt->len = 1;
  for (int i = 0; i < 6; i++) opt->mac[i] = local_mac[i];
  ic->checksum = ipv6_checksum(target, dst_ip, IP_PROTO_ICMPV6, msg, sizeof(msg));

  send_ipv6_raw(target, dst_ip, IP_PROTO_ICMPV6, 255, dst_mac, msg, sizeof(msg));
}

void net_send_rs(void) {
  uint8_t dst_ip[16] = {0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2};
  uint8_t dst_mac[6];
  uint8_t src_ip[16];
  ip6_mcast_mac(dst_ip, dst_mac);
  if (local_ip6_ll_valid) net_memcpy(src_ip, local_ip6_ll, 16);
  else memset(src_ip, 0, 16);

  uint8_t msg[16]; /* icmpv6(4) + reserved(4) + src_lladdr(8) */
  memset(msg, 0, sizeof(msg));
  struct icmpv6_hdr *ic = (struct icmpv6_hdr *)msg;
  ic->type = ICMPV6_RS;
  ic->code = 0;
  ic->data = 0;
  struct ndp_opt_lladdr *opt = (struct ndp_opt_lladdr *)(msg + 8);
  opt->type = NDP_OPT_SRC_LLADDR;
  opt->len = 1;
  for (int i = 0; i < 6; i++) opt->mac[i] = local_mac[i];
  ic->checksum = ipv6_checksum(src_ip, dst_ip, IP_PROTO_ICMPV6, msg, sizeof(msg));

  send_ipv6_raw(src_ip, dst_ip, IP_PROTO_ICMPV6, 255, dst_mac, msg, sizeof(msg));
}

static int ip6_is_on_link(const uint8_t ip6[16]) {
  if (ip6_is_linklocal(ip6) || ip6_is_multicast(ip6)) return 1;
  if (local_ip6_global_valid && local_ip6_prefix_len > 0 &&
      ip6_same_prefix(ip6, local_ip6_global, local_ip6_prefix_len)) {
    return 1;
  }
  return 0;
}

static int ndp_resolve(const uint8_t ip6[16], uint8_t mac_out[6]) {
  if (ip6_is_multicast(ip6)) {
    ip6_mcast_mac(ip6, mac_out);
    return 1;
  }

  const uint8_t *next_hop = ip6;
  if (!ip6_is_on_link(ip6) && local_ip6_gw_valid) {
    next_hop = local_ip6_gw;
  }

  if (ndp_cache_lookup(next_hop, mac_out)) return 1;

  for (int retry = 0; retry < 20; retry++) {
    net_send_ns(next_hop);
    uint64_t start_wait = timer_get_ms();
    while (timer_get_ms() - start_wait < 5) {
      cpu_relax();
    }
    if (ndp_cache_lookup(next_hop, mac_out)) return 1;
  }
  return 0;
}

/* ============================================================================
 * ARP & ICMPv6 RX Handlers
 * ============================================================================ */

static void handle_arp(uint8_t* packet, uint32_t len) {
  if (len < sizeof(struct eth_hdr) + sizeof(struct arp_hdr)) return;
  struct arp_hdr* arp = (struct arp_hdr*)(packet + sizeof(struct eth_hdr));

  if (ntohs(arp->hw_type) == 1 && ntohs(arp->proto_type) == ETH_TYPE_IPV4) {
    uint16_t opcode = ntohs(arp->opcode);
    int is_for_us = (local_ip != 0U && arp->target_ip == local_ip);
    if (opcode == 2 || is_for_us) {
      arp_cache_update(arp->sender_ip, arp->sender_mac);
    } else {
      (void)arp_cache_refresh_existing(arp->sender_ip, arp->sender_mac);
    }

    if (opcode == 1 && is_for_us) {
      uint8_t reply[sizeof(struct eth_hdr) + sizeof(struct arp_hdr)];
      struct eth_hdr* eth_out = (struct eth_hdr*)reply;
      struct arp_hdr* arp_out = (struct arp_hdr*)(reply + sizeof(struct eth_hdr));

      for (int i = 0; i < 6; i++) {
        eth_out->dst_mac[i] = arp->sender_mac[i];
        eth_out->src_mac[i] = local_mac[i];
        arp_out->target_mac[i] = arp->sender_mac[i];
        arp_out->sender_mac[i] = local_mac[i];
      }
      eth_out->type = htons(ETH_TYPE_ARP);

      arp_out->hw_type = htons(1);
      arp_out->proto_type = htons(ETH_TYPE_IPV4);
      arp_out->hw_len = 6;
      arp_out->proto_len = 4;
      arp_out->opcode = htons(2);
      arp_out->sender_ip = local_ip;
      arp_out->target_ip = arp->sender_ip;

      net_wire_send(reply, sizeof(reply));
    }
  }
}

static void handle_icmpv6(struct ipv6_hdr *ip6, uint8_t *pkt, uint32_t len,
                          const uint8_t src_mac[6]) {
  if (len < sizeof(struct icmpv6_hdr)) return;
  if (ipv6_checksum(ip6->src_ip, ip6->dst_ip, IP_PROTO_ICMPV6, pkt, len) != 0) return;
  struct icmpv6_hdr *ic = (struct icmpv6_hdr *)pkt;

  if (ic->type == ICMPV6_ECHO_REQ && ic->code == 0) {
    if (len > 1500u - sizeof(struct eth_hdr) - sizeof(struct ipv6_hdr)) return;
    uint8_t reply_l4[1460];
    net_memcpy(reply_l4, pkt, len);
    struct icmpv6_hdr *ric = (struct icmpv6_hdr *)reply_l4;
    ric->type = ICMPV6_ECHO_REPLY;
    ric->checksum = 0;
    uint8_t src_ip[16];
    if (ipv6_is_our_unicast(ip6->dst_ip) && !ip6_is_loopback(ip6->dst_ip)) {
      net_memcpy(src_ip, ip6->dst_ip, 16);
    } else {
      ipv6_select_src(ip6->src_ip, src_ip);
    }
    ric->checksum = ipv6_checksum(src_ip, ip6->src_ip, IP_PROTO_ICMPV6, reply_l4, len);

    uint8_t dmac[6];
    const uint8_t *nh = ip6_is_on_link(ip6->src_ip) ? ip6->src_ip :
                        (local_ip6_gw_valid ? local_ip6_gw : ip6->src_ip);
    if (!ndp_cache_lookup(nh, dmac)) {
      if (src_mac && mac_is_unicast(src_mac)) {
        for (int i = 0; i < 6; i++) dmac[i] = src_mac[i];
      } else {
        return;
      }
    }
    send_ipv6_raw(src_ip, ip6->src_ip, IP_PROTO_ICMPV6, 64, dmac, reply_l4, (uint16_t)len);
  } else if (ic->type == ICMPV6_ECHO_REPLY && ic->code == 0) {
    ping6_reply_id = ntohs(ic->echo.id);
    ping6_reply_seq = ntohs(ic->echo.seq);
    net_memcpy(ping6_reply_src, ip6->src_ip, 16);
    arch_memory_barrier();
    __atomic_add_fetch(&ping6_reply_seq_num, 1, __ATOMIC_RELEASE);
  } else if (ic->type == ICMPV6_NS && ic->code == 0) {
    if (ip6->hop_limit != 255 || len < 24u) return;
    const uint8_t *target = pkt + 8;
    if (ip6_is_multicast(target)) return;

    const uint8_t *lladdr = NULL;
    uint32_t off = 24;
    while (off + 2 <= len) {
      uint8_t ot = pkt[off];
      uint8_t ol = pkt[off + 1];
      if (ol == 0 || off + (uint32_t)ol * 8u > len) break;
      if (ot == NDP_OPT_SRC_LLADDR && ol == 1) lladdr = pkt + off + 2;
      off += (uint32_t)ol * 8u;
    }
    if (lladdr && !ip6_is_zero(ip6->src_ip)) {
      ndp_cache_update(ip6->src_ip, lladdr);
    }
    if (ipv6_is_our_unicast(target) && !ip6_is_loopback(target)) {
      uint8_t dst_ip[16];
      uint8_t dst_mac[6];
      int solicited = !ip6_is_zero(ip6->src_ip);
      if (solicited) {
        net_memcpy(dst_ip, ip6->src_ip, 16);
        if (lladdr && mac_is_unicast(lladdr)) {
          for (int i = 0; i < 6; i++) dst_mac[i] = lladdr[i];
        } else if (src_mac && mac_is_unicast(src_mac)) {
          for (int i = 0; i < 6; i++) dst_mac[i] = src_mac[i];
        } else {
          return;
        }
      } else {
        /* All-nodes multicast ff02::1 */
        memset(dst_ip, 0, 16);
        dst_ip[0] = 0xFF; dst_ip[1] = 0x02; dst_ip[15] = 1;
        ip6_mcast_mac(dst_ip, dst_mac);
      }
      net_send_na(dst_ip, dst_mac, target, solicited);
    }
  } else if (ic->type == ICMPV6_NA && ic->code == 0) {
    if (ip6->hop_limit != 255 || len < 24u) return;
    const uint8_t *target = pkt + 8;
    const uint8_t *lladdr = NULL;
    uint32_t off = 24;
    while (off + 2 <= len) {
      uint8_t ot = pkt[off];
      uint8_t ol = pkt[off + 1];
      if (ol == 0 || off + (uint32_t)ol * 8u > len) break;
      if (ot == NDP_OPT_TGT_LLADDR && ol == 1) lladdr = pkt + off + 2;
      off += (uint32_t)ol * 8u;
    }
    if (lladdr) {
      ndp_cache_update(target, lladdr);
    } else if (src_mac && mac_is_unicast(src_mac)) {
      ndp_cache_update(target, src_mac);
    }
  } else if (ic->type == ICMPV6_RA && ic->code == 0) {
    if (ip6->hop_limit != 255 || len < 16u) return;
    uint16_t r_lifetime = ntohs(ic->ra.router_lifetime);
    uint32_t off = 16;
    while (off + 2 <= len) {
      uint8_t ot = pkt[off];
      uint8_t ol = pkt[off + 1];
      if (ol == 0 || off + (uint32_t)ol * 8u > len) break;
      if (ot == NDP_OPT_SRC_LLADDR && ol == 1) {
        ndp_cache_update(ip6->src_ip, pkt + off + 2);
      } else if (ot == NDP_OPT_PREFIX_INFO && ol == 4 &&
                 off + sizeof(struct ndp_opt_prefix_info) <= len) {
        const struct ndp_opt_prefix_info *pi =
            (const struct ndp_opt_prefix_info *)(pkt + off);
        uint32_t valid_lt = ntohl(pi->valid_lifetime);
        if ((pi->flags & 0x40u) && pi->prefix_len == 64 && valid_lt > 0 &&
            !ip6_is_linklocal(pi->prefix) && !ip6_is_multicast(pi->prefix) &&
            local_ip6_ll_valid) {
          net_memcpy(local_ip6_global, pi->prefix, 8);
          net_memcpy(local_ip6_global + 8, local_ip6_ll + 8, 8);
          local_ip6_prefix_len = 64;
          local_ip6_global_valid = 1;
        }
      }
      off += (uint32_t)ol * 8u;
    }
    if (r_lifetime > 0 && ip6_is_linklocal(ip6->src_ip)) {
      net_memcpy(local_ip6_gw, ip6->src_ip, 16);
      local_ip6_gw_valid = 1;
      if (src_mac && mac_is_unicast(src_mac)) {
        ndp_cache_refresh_existing(ip6->src_ip, src_mac);
      }
    }
  }
}

int net_ping6(const uint8_t dst_ip6[16], uint16_t id, uint16_t seq, uint32_t timeout_ms) {
  if (!dst_ip6) return -1;
  if (ip6_is_loopback(dst_ip6)) return 0;

  uint8_t src_ip[16];
  ipv6_select_src(dst_ip6, src_ip);

  uint8_t dst_mac[6];
  if (!ndp_resolve(dst_ip6, dst_mac)) return -1;

  uint8_t msg[16];
  memset(msg, 0, sizeof(msg));
  struct icmpv6_hdr *ic = (struct icmpv6_hdr *)msg;
  ic->type = ICMPV6_ECHO_REQ;
  ic->code = 0;
  ic->echo.id = htons(id);
  ic->echo.seq = htons(seq);
  for (int i = 8; i < 16; i++) msg[i] = (uint8_t)(0x40 + i);
  ic->checksum = ipv6_checksum(src_ip, dst_ip6, IP_PROTO_ICMPV6, msg, sizeof(msg));

  int gen0 = __atomic_load_n(&ping6_reply_seq_num, __ATOMIC_ACQUIRE);
  uint64_t t0 = timer_get_ms();
  send_ipv6_raw(src_ip, dst_ip6, IP_PROTO_ICMPV6, 64, dst_mac, msg, sizeof(msg));

  while (timer_get_ms() - t0 <= timeout_ms) {
    net_rx_pump();
    int gen1 = __atomic_load_n(&ping6_reply_seq_num, __ATOMIC_ACQUIRE);
    if (gen1 != gen0) {
      if (ping6_reply_id == id && ping6_reply_seq == seq &&
          ip6_equal(ping6_reply_src, dst_ip6)) {
        return (int)(timer_get_ms() - t0);
      }
      gen0 = gen1;
    }
    safe_wfi();
  }
  return -1;
}

/* ============================================================================
 * UDP Handlers (IPv4 & IPv6)
 * ============================================================================ */

volatile uint32_t udp_nosock, udp_dgram_full;

static void udp_deliver_to_pcb_locked(struct socket_pcb *pcb, uint32_t src_ip4,
                                      const uint8_t *src_ip6, uint16_t src_port,
                                      const uint8_t *data, uint32_t data_len) {
  if (!pcb->rx_buf || pcb->rx_buf_size == 0) return;

  if (pcb->remote_port == 0 || pcb->remote_port == src_port) {
    pcb->remote_ip = src_ip4;
    if (src_ip6) net_memcpy(pcb->remote_ip6, src_ip6, 16);
    pcb->remote_port = src_port;
  }
  pcb->last_rx_ip = src_ip4;
  if (src_ip6) {
    net_memcpy(pcb->last_rx_ip6, src_ip6, 16);
    pcb->last_rx_family = NET_AF_INET6;
  } else {
    ip6_make_v4mapped(src_ip4, pcb->last_rx_ip6);
    pcb->last_rx_family = NET_AF_INET;
  }
  pcb->last_rx_port = src_port;

  if (pcb->local_port == 7777 && data_len == sizeof(struct rdma_packet)) {
    const struct rdma_packet *rdma_pkt = (const struct rdma_packet *)data;
    if (rdma_pkt->op == RDMA_OP_WRITE_REQ) {
      net_rdma_fast_write(rdma_pkt);
      return;
    }
  }

  uint32_t sz = pcb->rx_buf_size;
  uint32_t free_space = sz - (pcb->rx_tail - pcb->rx_head);
  if (data_len > free_space) {
    pcb->rx_drops += data_len;
    pcb->rx_drop_segments++;
    return;
  }

  uint32_t tail_idx = pcb->rx_tail % sz;
  uint32_t first = sz - tail_idx;
  if (first >= data_len) {
    net_memcpy((void *)&pcb->rx_buf[tail_idx], data, data_len);
  } else {
    net_memcpy((void *)&pcb->rx_buf[tail_idx], data, first);
    net_memcpy((void *)&pcb->rx_buf[0], data + first, data_len - first);
  }
  arch_memory_barrier();
  pcb->rx_tail += data_len;

  uint32_t dt = pcb->rx_dgram_tail;
  if (dt - pcb->rx_dgram_head < SOCKET_RX_DGRAM_MAX) {
    pcb->rx_dgram_len[dt % SOCKET_RX_DGRAM_MAX] = data_len;
    arch_memory_barrier();
    pcb->rx_dgram_tail = dt + 1;
  } else {
    udp_dgram_full++;
  }
}

static void handle_udp(struct ipv4_hdr* ip, uint8_t* packet, uint32_t len) {
  if (len < sizeof(struct udp_hdr)) return;
  struct udp_hdr* udp = (struct udp_hdr*)packet;
  uint16_t ulen = ntohs(udp->length);
  if (ulen < sizeof(struct udp_hdr) || ulen > len) return;
  uint32_t data_len = ulen - sizeof(struct udp_hdr);
  uint16_t dst_port = ntohs(udp->dst_port);
  uint16_t src_port = ntohs(udp->src_port);

  if (dst_port == 68) {
    dhcp_rx((uint8_t*)ip, len + (uint32_t)(packet - (uint8_t*)ip));
    return;
  }

  uint64_t flags = spinlock_acquire_irqsave(&net_lock);
  int found = 0;
  int rx_waiter = 0;
  const void *hit_pcb = NULL;
  for (int s = 0; s < NET_MAX_SLABS && !found; s++) {
    uint32_t m = pcb_slabs[s].used_mask;
    if (!pcb_slabs[s].slots || !m) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!(m & (1u << k))) continue;
      struct socket_pcb *pcb = &pcb_slabs[s].slots[k];
      if (pcb->protocol != IP_PROTO_UDP || pcb->local_port != dst_port) continue;
      if (pcb->family == NET_AF_INET6 && pcb->ipv6_v6only) continue;

      if (pcb->local_port == 7777) {
        rdma_ring_dbg++;
        if (data_len != sizeof(struct rdma_packet)) {
          found = 1;
          break;
        }
      }
      udp_deliver_to_pcb_locked(pcb, ip->src_ip, NULL, src_port,
                                packet + sizeof(struct udp_hdr), data_len);
      rx_waiter = __atomic_exchange_n(&pcb->rx_waiter, 0, __ATOMIC_SEQ_CST);
      hit_pcb = pcb;
      found = 1;
      break;
    }
  }
  if (!found) udp_nosock++;
  spinlock_release_irqrestore(&net_lock, flags);
  if (rx_waiter > 0) process_wakeup(rx_waiter - 1);
  if (hit_pcb) poll_notify_obj(hit_pcb);
}

static void handle_udp6(struct ipv6_hdr *ip6, uint8_t *packet, uint32_t len) {
  if (len < sizeof(struct udp_hdr)) return;
  struct udp_hdr *udp = (struct udp_hdr *)packet;
  uint16_t ulen = ntohs(udp->length);
  if (ulen < sizeof(struct udp_hdr) || ulen > len) return;
  if (udp->checksum != 0) {
    if (ipv6_checksum(ip6->src_ip, ip6->dst_ip, IP_PROTO_UDP, packet, ulen) != 0)
      return;
  }
  uint32_t data_len = ulen - sizeof(struct udp_hdr);
  uint16_t dst_port = ntohs(udp->dst_port);
  uint16_t src_port = ntohs(udp->src_port);

  uint64_t flags = spinlock_acquire_irqsave(&net_lock);
  int found = 0;
  int rx_waiter = 0;
  const void *hit_pcb = NULL;
  for (int s = 0; s < NET_MAX_SLABS && !found; s++) {
    uint32_t m = pcb_slabs[s].used_mask;
    if (!pcb_slabs[s].slots || !m) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!(m & (1u << k))) continue;
      struct socket_pcb *pcb = &pcb_slabs[s].slots[k];
      if (pcb->protocol != IP_PROTO_UDP || pcb->family != NET_AF_INET6 ||
          pcb->local_port != dst_port) continue;
      if (pcb->bind_ip_set && !ip6_is_zero(pcb->bind_ip6) &&
          !ip6_equal(pcb->bind_ip6, ip6->dst_ip)) continue;

      udp_deliver_to_pcb_locked(pcb, 0, ip6->src_ip, src_port,
                                packet + sizeof(struct udp_hdr), data_len);
      rx_waiter = __atomic_exchange_n(&pcb->rx_waiter, 0, __ATOMIC_SEQ_CST);
      hit_pcb = pcb;
      found = 1;
      break;
    }
  }
  if (!found) udp_nosock++;
  spinlock_release_irqrestore(&net_lock, flags);
  if (rx_waiter > 0) process_wakeup(rx_waiter - 1);
  if (hit_pcb) poll_notify_obj(hit_pcb);
}

/* ============================================================================
 * TCP Congestion Control (NewReno + CUBIC), RFC 6298 RTT/RTO, OOO RX
 * ============================================================================ */

static uint64_t icbrt64(uint64_t x) {
  uint64_t y = 0;
  for (int s = 63; s >= 0; s -= 3) {
    y <<= 1;
    uint64_t b = 3ULL * y * (y + 1ULL) + 1ULL;
    if ((x >> s) >= b) {
      x -= b << s;
      y++;
    }
  }
  return y;
}

static uint32_t tcp_pcb_mss(const struct socket_pcb *pcb) {
  if (pcb->peer_mss) return pcb->peer_mss;
  return pcb->is_ipv6_wire ? TCP6_MAX_PAYLOAD : TCP_MAX_PAYLOAD;
}

static void tcp_rtt_sample_locked(struct socket_pcb *pcb, uint32_t rtt_us) {
  if (rtt_us == 0u) rtt_us = 1u;
  if (!pcb->rtt_valid) {
    pcb->srtt_us = rtt_us;
    pcb->rttvar_us = rtt_us / 2u;
    if (pcb->rttvar_us < 1000u) pcb->rttvar_us = 1000u;
    pcb->rtt_valid = 1;
  } else {
    uint32_t err = (pcb->srtt_us > rtt_us)
                       ? (pcb->srtt_us - rtt_us)
                       : (rtt_us - pcb->srtt_us);
    pcb->rttvar_us = (pcb->rttvar_us * 3u + err) / 4u;
    pcb->srtt_us = (pcb->srtt_us * 7u + rtt_us) / 8u;
  }
  if (pcb->cubic_min_rtt_us == 0 || rtt_us < pcb->cubic_min_rtt_us) {
    pcb->cubic_min_rtt_us = rtt_us;
  }
  uint32_t rto_us = pcb->srtt_us + 4u * pcb->rttvar_us;
  uint32_t rto_ms = (rto_us + 999u) / 1000u;
  if (rto_ms < TCP_RTO_INIT_MS) rto_ms = TCP_RTO_INIT_MS;
  if (rto_ms > TCP_RTO_MAX_MS) rto_ms = TCP_RTO_MAX_MS;
  pcb->tx_rto_ms = rto_ms;
}

static void tcp_cubic_on_loss_locked(struct socket_pcb *pcb, uint32_t mss, int is_rto) {
  uint32_t cwnd = pcb->cwnd ? pcb->cwnd : mss;
  if (cwnd < pcb->cubic_w_last_max) {
    pcb->cubic_w_last_max = cwnd;
    pcb->cubic_w_max = (cwnd * 17u) / 20u; /* fast convergence: 0.85 * cwnd */
  } else {
    pcb->cubic_w_last_max = cwnd;
    pcb->cubic_w_max = cwnd;
  }
  if (pcb->cubic_w_max < 2u * mss) pcb->cubic_w_max = 2u * mss;

  uint32_t ssth = (cwnd * 7u) / 10u;
  if (ssth < 2u * mss) ssth = 2u * mss;
  pcb->ssthresh = ssth;
  pcb->cubic_origin_point = pcb->cubic_w_max;
  pcb->cubic_epoch_start_us = 0;

  uint32_t delta = (pcb->cubic_origin_point > ssth)
                       ? (pcb->cubic_origin_point - ssth)
                       : 0u;
  uint64_t delta_mseg = ((uint64_t)delta * 1000ULL) / mss;
  pcb->cubic_k_ms = icbrt64((delta_mseg * 1024ULL * 1000000ULL) / 410ULL);
  pcb->cubic_w_tcp = ssth;
  pcb->cwnd_acc = 0;

  if (is_rto) {
    pcb->cwnd = mss;
  } else {
    pcb->cwnd = ssth + 3u * mss;
  }
}

static void tcp_cubic_ca_ack_locked(struct socket_pcb *pcb, uint32_t acked,
                                    uint32_t mss, uint64_t now_us) {
  if (pcb->cubic_epoch_start_us == 0) {
    pcb->cubic_epoch_start_us = now_us;
    if (pcb->cwnd < pcb->cubic_w_max) {
      pcb->cubic_origin_point = pcb->cubic_w_max;
      uint32_t delta = pcb->cubic_w_max - pcb->cwnd;
      uint64_t delta_mseg = ((uint64_t)delta * 1000ULL) / mss;
      pcb->cubic_k_ms = icbrt64((delta_mseg * 1024ULL * 1000000ULL) / 410ULL);
    } else {
      pcb->cubic_origin_point = pcb->cwnd;
      pcb->cubic_k_ms = 0;
    }
    pcb->cubic_w_tcp = pcb->cwnd;
  }

  uint64_t rtt_us = pcb->cubic_min_rtt_us ? pcb->cubic_min_rtt_us
                                          : (pcb->srtt_us ? pcb->srtt_us : 10000ULL);
  uint64_t t_ms = ((now_us >= pcb->cubic_epoch_start_us
                        ? (now_us - pcb->cubic_epoch_start_us)
                        : 0ULL) + rtt_us) / 1000ULL;
  int64_t dt_ms = (int64_t)t_ms - (int64_t)pcb->cubic_k_ms;
  uint64_t abs_dt = (uint64_t)(dt_ms < 0 ? -dt_ms : dt_ms);
  if (abs_dt > 30000ULL) abs_dt = 30000ULL;
  uint64_t cube = abs_dt * abs_dt * abs_dt;
  uint64_t off_mseg = (410ULL * cube) / (1024ULL * 1000000ULL);
  uint64_t off_bytes = (off_mseg * mss) / 1000ULL;

  uint64_t target;
  if (dt_ms < 0) {
    target = (pcb->cubic_origin_point > off_bytes)
                 ? (pcb->cubic_origin_point - off_bytes)
                 : 0ULL;
  } else {
    target = (uint64_t)pcb->cubic_origin_point + off_bytes;
  }

  /* TCP-friendly region */
  uint64_t tcp_num = (uint64_t)acked * 542ULL * mss;
  uint64_t tcp_den = 1024ULL * (pcb->cwnd ? pcb->cwnd : mss);
  pcb->cwnd_acc += (uint32_t)(tcp_num / (tcp_den ? tcp_den : 1ULL));
  if (pcb->cwnd_acc >= mss) {
    uint32_t add = pcb->cwnd_acc;
    pcb->cubic_w_tcp += add;
    pcb->cwnd_acc = 0;
  }
  if (pcb->cubic_w_tcp > target) target = pcb->cubic_w_tcp;

  if (target > pcb->cwnd) {
    uint64_t diff = target - pcb->cwnd;
    uint64_t inc = (diff * acked) / (pcb->cwnd ? pcb->cwnd : mss);
    if (inc == 0) inc = 1;
    pcb->cwnd += (uint32_t)inc;
  } else {
    /* Minimal growth when already above target */
    uint32_t step = (acked * mss) / (100u * (pcb->cwnd ? pcb->cwnd : mss));
    pcb->cwnd += step;
  }
  if (pcb->cwnd > NET_MAX_SOCK_BUF * 2u) pcb->cwnd = NET_MAX_SOCK_BUF * 2u;
}

static void tcp_cc_on_3dupack_locked(struct socket_pcb *pcb) {
  uint32_t mss = tcp_pcb_mss(pcb);
  if (pcb->cc_state == TCP_CA_RECOVERY) {
    pcb->cwnd += mss;
    return;
  }
  pcb->rtt_measuring = 0; /* Karn's algorithm */
  pcb->recover_seq = pcb->tx_nxt;
  pcb->cc_state = TCP_CA_RECOVERY;

  if (pcb->cc_algo == TCP_CC_CUBIC) {
    tcp_cubic_on_loss_locked(pcb, mss, 0);
  } else {
    uint32_t flight = (uint32_t)(pcb->tx_nxt - pcb->tx_una);
    uint32_t ssth = flight / 2u;
    if (ssth < 2u * mss) ssth = 2u * mss;
    pcb->ssthresh = ssth;
    pcb->cwnd = ssth + 3u * mss;
    pcb->cwnd_acc = 0;
  }
}

static void tcp_cc_on_rto_locked(struct socket_pcb *pcb) {
  uint32_t mss = tcp_pcb_mss(pcb);
  pcb->rtt_measuring = 0; /* Karn's algorithm */
  pcb->cc_state = TCP_CA_LOSS;
  pcb->recover_seq = pcb->tx_nxt;
  if (pcb->tx_rto_retries == 0) {
    if (pcb->cc_algo == TCP_CC_CUBIC) {
      tcp_cubic_on_loss_locked(pcb, mss, 1);
    } else {
      uint32_t flight = (uint32_t)(pcb->tx_nxt - pcb->tx_una);
      uint32_t ssth = flight / 2u;
      if (ssth < 2u * mss) ssth = 2u * mss;
      pcb->ssthresh = ssth;
      pcb->cwnd = mss;
      pcb->cwnd_acc = 0;
    }
  } else {
    pcb->cwnd = mss;
    pcb->cwnd_acc = 0;
    pcb->cubic_epoch_start_us = 0;
  }
}

static void tcp_cc_on_ack_locked(struct socket_pcb *pcb, uint32_t seg_ack,
                                 uint32_t acked, uint64_t now_us) {
  uint32_t mss = tcp_pcb_mss(pcb);

  if (pcb->cc_state == TCP_CA_RECOVERY) {
    if ((int32_t)(seg_ack - pcb->recover_seq) >= 0) {
      /* Full ACK: exit Fast Recovery */
      pcb->cwnd = pcb->ssthresh >= mss ? pcb->ssthresh : mss;
      pcb->cc_state = TCP_CA_OPEN;
      pcb->tx_dup_acks = 0;
    } else {
      /* NewReno Partial ACK: deflate cwnd and retransmit missing segment */
      if (pcb->cwnd > acked) pcb->cwnd -= acked;
      else pcb->cwnd = mss;
      if (acked >= mss) pcb->cwnd += mss;
      pcb->tx_dup_acks = 0;
      pcb->rtt_measuring = 0;
      tcp_tx_retransmit_locked(pcb);
    }
    return;
  }

  if (pcb->cc_state == TCP_CA_LOSS && (int32_t)(seg_ack - pcb->recover_seq) >= 0) {
    pcb->cc_state = TCP_CA_OPEN;
  }

  if (pcb->cwnd < pcb->ssthresh) {
    /* Slow Start */
    uint32_t inc = acked < mss ? acked : mss;
    pcb->cwnd += inc;
    if (pcb->cwnd >= pcb->ssthresh && pcb->cc_algo == TCP_CC_CUBIC) {
      pcb->cubic_epoch_start_us = 0;
    }
  } else {
    /* Congestion Avoidance */
    if (pcb->cc_algo == TCP_CC_CUBIC) {
      tcp_cubic_ca_ack_locked(pcb, acked, mss, now_us);
    } else {
      pcb->cwnd_acc += acked;
      while (pcb->cwnd_acc >= pcb->cwnd && pcb->cwnd > 0) {
        pcb->cwnd_acc -= pcb->cwnd;
        pcb->cwnd += mss;
      }
    }
  }
}

/* ============================================================================
 * TCP RX Storage & Out-of-Order Reassembly
 * ============================================================================ */

static uint32_t pcb_rx_store_locked(struct socket_pcb *pcb, const uint8_t *data,
                                    uint32_t avail_len) {
  if (!pcb->rx_buf || pcb->rx_buf_size == 0) return 0;
  uint32_t sz = pcb->rx_buf_size;
  uint32_t free_space = sz - (pcb->rx_tail - pcb->rx_head);
  uint32_t to_store = avail_len < free_space ? avail_len : free_space;
  if (to_store == 0) return 0;
  uint32_t tail_idx = pcb->rx_tail % sz;
  uint32_t first = sz - tail_idx;
  if (first >= to_store) {
    net_memcpy((void *)&pcb->rx_buf[tail_idx], data, to_store);
  } else {
    net_memcpy((void *)&pcb->rx_buf[tail_idx], data, first);
    net_memcpy((void *)&pcb->rx_buf[0], data + first, to_store - first);
  }
  arch_memory_barrier();
  pcb->rx_tail += to_store;
  pcb->ack += to_store;
  return to_store;
}

static int tcp_ooo_store_locked(struct socket_pcb *pcb, uint32_t seg_seq,
                                const uint8_t *data, uint32_t data_len) {
  if (!pcb->rx_buf || pcb->rx_buf_size == 0 || data_len == 0) return 0;
  int32_t off = (int32_t)(seg_seq - pcb->ack);
  if (off <= 0) return 0;
  uint32_t sz = pcb->rx_buf_size;
  uint32_t rx_free = sz - (pcb->rx_tail - pcb->rx_head);
  if ((uint32_t)off + data_len > rx_free) return 0;

  /* Check duplicate or find free slot */
  int slot = -1;
  for (int i = 0; i < TCP_OOO_SLOTS; i++) {
    if (pcb->ooo[i].valid && pcb->ooo[i].seq == seg_seq &&
        pcb->ooo[i].len >= data_len) {
      return 1; /* already buffered */
    }
    if (!pcb->ooo[i].valid && slot < 0) slot = i;
  }
  if (slot < 0) return 0;

  uint32_t dst_idx = (pcb->rx_tail + (uint32_t)off) % sz;
  uint32_t first = sz - dst_idx;
  if (first >= data_len) {
    net_memcpy((void *)&pcb->rx_buf[dst_idx], data, data_len);
  } else {
    net_memcpy((void *)&pcb->rx_buf[dst_idx], data, first);
    net_memcpy((void *)&pcb->rx_buf[0], data + first, data_len - first);
  }
  arch_memory_barrier();
  pcb->ooo[slot].seq = seg_seq;
  pcb->ooo[slot].len = data_len;
  pcb->ooo[slot].valid = 1;
  return 1;
}

static uint32_t tcp_ooo_drain_locked(struct socket_pcb *pcb) {
  uint32_t drained = 0;
  int progress = 1;
  while (progress) {
    progress = 0;
    for (int i = 0; i < TCP_OOO_SLOTS; i++) {
      if (!pcb->ooo[i].valid) continue;
      uint32_t s_seq = pcb->ooo[i].seq;
      uint32_t s_end = s_seq + pcb->ooo[i].len;
      if ((int32_t)(s_end - pcb->ack) <= 0) {
        pcb->ooo[i].valid = 0;
        progress = 1;
      } else if ((int32_t)(s_seq - pcb->ack) <= 0) {
        uint32_t adv = s_end - pcb->ack;
        uint32_t rx_free = pcb->rx_buf_size - (pcb->rx_tail - pcb->rx_head);
        if (adv > rx_free) adv = rx_free;
        pcb->rx_tail += adv;
        pcb->ack += adv;
        drained += adv;
        pcb->ooo[i].valid = 0;
        progress = 1;
      }
    }
  }
  return drained;
}

/* ============================================================================
 * TCP Segment Framing (IPv4 & IPv6) & TX Engine
 * ============================================================================ */

static uint32_t next_tcp_isn(void) {
  static uint32_t isn_seq = 0x10203041u;
  uint32_t t = (uint32_t)timer_get_us();
  isn_seq += 64001u + (t & 0x3FFFu);
  return isn_seq ? isn_seq : 1001u;
}

static void fill_tcp_header(struct tcp_hdr *tcp, uint16_t src_port, uint16_t dst_port,
                            uint32_t seq_num, uint32_t ack_num, uint8_t flags,
                            uint16_t window, uint16_t tcp_hdr_len) {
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
}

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

  fill_tcp_header(tcp, src_port, dst_port, seq_num, ack_num, flags, window, tcp_hdr_len);
  if (opt_len > 0 && opts) net_memcpy(opt_dst, opts, opt_len);
  if (data_len > 0 && data) net_memcpy(payload, data, data_len);

  tcp->checksum = tcp_udp_checksum(src_ip, dst_ip, IP_PROTO_TCP,
                                   (const uint8_t*)tcp,
                                   (uint16_t)(tcp_hdr_len + data_len));
  net_wire_send(packet, total_len);
}

static void send_raw_tcp6_frame(const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                                uint16_t src_port, uint16_t dst_port,
                                const uint8_t dst_mac[6],
                                uint32_t seq_num, uint32_t ack_num,
                                uint8_t flags, uint16_t window,
                                const uint8_t *opts, uint8_t opt_len,
                                const void *data, uint16_t data_len) {
  uint8_t l4[1446];
  uint16_t tcp_hdr_len = (uint16_t)(sizeof(struct tcp_hdr) + opt_len);
  uint16_t max_data = (uint16_t)(1500u - sizeof(struct eth_hdr) - sizeof(struct ipv6_hdr) - tcp_hdr_len);
  if (data_len > max_data) data_len = max_data;

  struct tcp_hdr *tcp = (struct tcp_hdr *)l4;
  uint8_t *opt_dst = l4 + sizeof(struct tcp_hdr);
  uint8_t *payload = opt_dst + opt_len;
  fill_tcp_header(tcp, src_port, dst_port, seq_num, ack_num, flags, window, tcp_hdr_len);
  if (opt_len > 0 && opts) net_memcpy(opt_dst, opts, opt_len);
  if (data_len > 0 && data) net_memcpy(payload, data, data_len);

  uint16_t l4_len = (uint16_t)(tcp_hdr_len + data_len);
  tcp->checksum = ipv6_checksum(src_ip6, dst_ip6, IP_PROTO_TCP, l4, l4_len);
  send_ipv6_raw(src_ip6, dst_ip6, IP_PROTO_TCP, 64, dst_mac, l4, l4_len);
}

static void send_synack_segment(struct socket_pcb *sp, uint32_t syn_seq) {
  uint8_t opts[8];
  uint8_t opt_len = 0;
  uint16_t adv_mss = sp->is_ipv6_wire ? TCP6_MAX_PAYLOAD : TCP_MAX_PAYLOAD;
  if (sp->rcv_wscale > 0) {
    opts[0] = 2;
    opts[1] = 4;
    opts[2] = (uint8_t)(adv_mss >> 8);
    opts[3] = (uint8_t)(adv_mss & 0xFF);
    opts[4] = 1;
    opts[5] = 3;
    opts[6] = 3;
    opts[7] = sp->rcv_wscale;
    opt_len = 8;
  }
  uint32_t rx_free = (sp->rx_buf_size > 0)
                         ? (sp->rx_buf_size - (sp->rx_tail - sp->rx_head))
                         : 0u;
  uint16_t win = (uint16_t)(rx_free > 0xFFFFu ? 0xFFFFu : rx_free);
  if (sp->is_ipv6_wire) {
    send_raw_tcp6_frame(sp->local_ip6, sp->remote_ip6, sp->local_port, sp->remote_port,
                        sp->cached_mac, syn_seq, sp->ack, 0x12, win, opts, opt_len, NULL, 0);
  } else {
    send_raw_tcp_frame(sp->local_ip, sp->remote_ip, sp->local_port, sp->remote_port,
                       sp->cached_mac, syn_seq, sp->ack, 0x12, win, opts, opt_len, NULL, 0);
  }
}

static void parse_tcp_syn_options(const uint8_t *opts, uint32_t opt_len,
                                  uint16_t max_mss,
                                  uint16_t *mss_out, int *wscale_out) {
  uint32_t idx = 0;
  while (idx < opt_len) {
    uint8_t kind = opts[idx];
    if (kind == 0) break;
    if (kind == 1) { idx++; continue; }
    if (idx + 1 >= opt_len) break;
    uint8_t olen = opts[idx + 1];
    if (olen < 2 || idx + olen > opt_len) break;
    if (kind == 2 && olen == 4) {
      uint16_t mss = (uint16_t)(((uint16_t)opts[idx + 2] << 8) | opts[idx + 3]);
      if (mss < 536) mss = 536;
      if (mss > max_mss) mss = max_mss;
      *mss_out = mss;
    } else if (kind == 3 && olen == 3 && wscale_out) {
      uint8_t ws = opts[idx + 2];
      if (ws > 14) ws = 14;
      *wscale_out = (int)ws;
    }
    idx += olen;
  }
}

static void send_tcp_segment_at(struct socket_pcb* pcb, uint8_t flags,
                                uint32_t seq_num, const void* data,
                                uint16_t data_len) {
  uint16_t max_pay = pcb->is_ipv6_wire ? TCP6_MAX_PAYLOAD : TCP_MAX_PAYLOAD;
  if (data_len > max_pay) data_len = max_pay;

  uint8_t dest_mac[6];
  if (pcb->mac_cached) {
    for (int i = 0; i < 6; i++) dest_mac[i] = pcb->cached_mac[i];
  } else {
    int ok = pcb->is_ipv6_wire ? ndp_resolve(pcb->remote_ip6, dest_mac)
                               : arp_resolve(pcb->remote_ip, dest_mac);
    if (!ok) {
      for (int i = 0; i < 6; i++) dest_mac[i] = 0xFF;
    } else {
      for (int i = 0; i < 6; i++) pcb->cached_mac[i] = dest_mac[i];
      pcb->mac_cached = 1;
    }
  }

  uint32_t rx_free = (pcb->rx_buf_size > 0)
                         ? (pcb->rx_buf_size - (pcb->rx_tail - pcb->rx_head))
                         : 0u;
  if (!(flags & 0x02)) rx_free >>= pcb->rcv_wscale;
  uint16_t win = (uint16_t)(rx_free > 0xFFFFu ? 0xFFFFu : rx_free);

  if (pcb->is_ipv6_wire) {
    send_raw_tcp6_frame(pcb->local_ip6, pcb->remote_ip6, pcb->local_port,
                        pcb->remote_port, dest_mac, seq_num, pcb->ack, flags,
                        win, NULL, 0, data, data_len);
  } else {
    send_raw_tcp_frame(pcb->local_ip, pcb->remote_ip, pcb->local_port,
                       pcb->remote_port, dest_mac, seq_num, pcb->ack, flags,
                       win, NULL, 0, data, data_len);
  }
}

static void send_tcp_segment(struct socket_pcb* pcb, uint8_t flags,
                             const void* data, uint16_t data_len) {
  send_tcp_segment_at(pcb, flags, pcb->seq, data, data_len);
  if (flags & 0x02) pcb->seq++;
  if (flags & 0x01) pcb->seq++;
  pcb->seq += data_len;
}

static void send_tcp_txbuf_segment(struct socket_pcb* pcb, uint8_t flags,
                                   uint32_t seq_num, uint16_t seg_len) {
  if (!pcb->tx_buf || pcb->tx_buf_size == 0) return;
  uint32_t idx = (seq_num - pcb->tx_base_seq) % pcb->tx_buf_size;
  uint32_t first = pcb->tx_buf_size - idx;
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
  uint16_t mss = (uint16_t)tcp_pcb_mss(pcb);
  uint16_t rlen = (uint32_t)unacked > mss ? mss : (uint16_t)unacked;
  send_tcp_txbuf_segment(pcb, 0x18, pcb->tx_una, rlen);
}

static int tcp_tx_pump_locked(struct socket_pcb* pcb, int max_segs) {
  int sent_segs = 0;
  uint16_t mss = (uint16_t)tcp_pcb_mss(pcb);
  uint32_t eff_wnd = pcb->tx_wnd;
  if (pcb->cwnd > 0 && pcb->cwnd < eff_wnd) eff_wnd = pcb->cwnd;
#if defined(__x86_64__) && !defined(NET_HOST_TEST)
  extern int virtio_net_tx_free(void);
#endif
  while (sent_segs < max_segs) {
    int32_t unsent = (int32_t)(pcb->tx_write_seq - pcb->tx_nxt);
    if (unsent <= 0) break;
    int32_t wnd_rem = (int32_t)((pcb->tx_una + eff_wnd) - pcb->tx_nxt);
    if (wnd_rem <= 0) break;
#if defined(__x86_64__) && !defined(NET_HOST_TEST)
    if (virtio_net_tx_free() <= 0) break;
#endif
    uint32_t chunk = (uint32_t)unsent;
    if (chunk > (uint32_t)wnd_rem) chunk = (uint32_t)wnd_rem;
    if (chunk > mss) chunk = mss;
    if (!pcb->tcp_nodelay && !pcb->fin_pending && chunk < mss &&
        (int32_t)(pcb->tx_nxt - pcb->tx_una) > 0 && chunk == (uint32_t)unsent) {
      break;
    }
    uint8_t fl = (chunk == (uint32_t)unsent) ? 0x18 : 0x10;
    if (pcb->tx_una == pcb->tx_nxt) {
      uint64_t now_ms = timer_get_ms();
      pcb->tx_last_sent_ms = now_ms;
      if (pcb->tx_stall_start_ms == 0) pcb->tx_stall_start_ms = now_ms;
    }
    if (!pcb->rtt_measuring && (int32_t)(pcb->tx_nxt - pcb->tx_high_seq) >= 0) {
      pcb->rtt_measuring = 1;
      pcb->rtt_seq = pcb->tx_nxt;
      pcb->rtt_ts_us = timer_get_us();
    }
    send_tcp_txbuf_segment(pcb, fl, pcb->tx_nxt, (uint16_t)chunk);
    pcb->tx_nxt += chunk;
    if ((int32_t)(pcb->tx_nxt - pcb->tx_high_seq) > 0) {
      pcb->tx_high_seq = pcb->tx_nxt;
    }
    pcb->seq = pcb->tx_nxt;
    sent_segs++;
  }
  return sent_segs;
}

static void tcp_maybe_send_fin_locked(struct socket_pcb* pcb, int force_retransmit) {
  if (!pcb || !pcb->in_use || !pcb->mac_cached) return;
  if (!pcb->fin_pending || pcb->fin_acked) return;
  if (pcb->state != SOCKET_FIN_WAIT && pcb->state != SOCKET_LAST_ACK) return;
  /* Never emit FIN ahead of queued TX payload bytes. */
  if ((int32_t)(pcb->tx_write_seq - pcb->tx_nxt) > 0) return;
  if (pcb->fin_sent && !force_retransmit) return;
#if defined(__x86_64__) && !defined(NET_HOST_TEST)
  extern int virtio_net_tx_free(void);
  if (virtio_net_tx_free() <= 0) return;
#endif

  uint32_t fin_seq = pcb->tx_write_seq;
  uint32_t fin_end = fin_seq + 1u;
  send_tcp_segment_at(pcb, 0x11, fin_seq, NULL, 0);
  pcb->fin_sent = 1;
  pcb->seq = fin_end;
  if ((int32_t)(fin_end - pcb->tx_high_seq) > 0) {
    pcb->tx_high_seq = fin_end;
  }
  if (pcb->tx_una == fin_seq) {
    pcb->tx_last_sent_ms = timer_get_ms();
  }
}

static int tcp_tx_check_rto_locked(struct socket_pcb* pcb) {
  if (pcb->state != SOCKET_ESTABLISHED && pcb->state != SOCKET_CLOSE_WAIT &&
      pcb->state != SOCKET_FIN_WAIT && pcb->state != SOCKET_LAST_ACK) {
    return 0;
  }
  uint64_t now = timer_get_ms();
  if ((int32_t)(pcb->tx_nxt - pcb->tx_una) > 0) {
    if (pcb->tcp_user_timeout_ms > 0 && pcb->tx_stall_start_ms != 0 &&
        (now - pcb->tx_stall_start_ms >= (uint64_t)pcb->tcp_user_timeout_ms)) {
      pcb->connect_err = ETIMEDOUT;
      pcb->state = SOCKET_CLOSED;
      pcb->connect_started = 0;
      return 1;
    }
    uint32_t rto = pcb->tx_rto_ms ? pcb->tx_rto_ms : TCP_RTO_INIT_MS;
    if (now - pcb->tx_last_sent_ms >= (uint64_t)rto) {
      tcp_cc_on_rto_locked(pcb);
      if (pcb->tx_wnd > 0 && pcb->mac_cached) {
        pcb->tx_nxt = pcb->tx_una;
        pcb->seq = pcb->tx_una;
        if (pcb->fin_pending && !pcb->fin_acked) {
          pcb->fin_sent = 0;
        }
        tcp_tx_pump_locked(pcb, 8);
        tcp_maybe_send_fin_locked(pcb, 0);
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
        return 1;
      }
    }
  } else if (pcb->tx_wnd == 0 &&
             (int32_t)(pcb->tx_write_seq - pcb->tx_una) > 0 &&
             pcb->mac_cached && pcb->tx_buf && pcb->tx_buf_size > 0) {
    if (pcb->tcp_user_timeout_ms > 0 && pcb->tx_stall_start_ms != 0 &&
        (now - pcb->tx_stall_start_ms >= (uint64_t)pcb->tcp_user_timeout_ms)) {
      pcb->connect_err = ETIMEDOUT;
      pcb->state = SOCKET_CLOSED;
      pcb->connect_started = 0;
      return 1;
    }
    if (now - pcb->tx_last_sent_ms >= TCP_ZWP_MS) {
      uint32_t idx = (pcb->tx_una - pcb->tx_base_seq) % pcb->tx_buf_size;
      uint8_t b = pcb->tx_buf[idx];
      send_tcp_segment_at(pcb, 0x10, pcb->tx_una, &b, 1);
      pcb->tx_nxt = pcb->tx_una + 1u;
      pcb->seq = pcb->tx_nxt;
      if ((int32_t)(pcb->tx_nxt - pcb->tx_high_seq) > 0) {
        pcb->tx_high_seq = pcb->tx_nxt;
      }
      pcb->tx_last_sent_ms = now;
    }
  } else if (pcb->fin_sent && !pcb->fin_acked &&
             pcb->tx_una == pcb->tx_write_seq && pcb->mac_cached) {
    uint32_t rto = pcb->tx_rto_ms ? pcb->tx_rto_ms : TCP_RTO_INIT_MS;
    if (now - pcb->tx_last_sent_ms >= (uint64_t)rto) {
      tcp_maybe_send_fin_locked(pcb, 1);
      pcb->tx_last_sent_ms = now;
      pcb->tx_rto_ms = rto * 2u;
      if (pcb->tx_rto_ms > TCP_RTO_MAX_MS) pcb->tx_rto_ms = TCP_RTO_MAX_MS;
      pcb->tx_rto_retries++;
      if (pcb->tx_rto_retries > 12) {
        pcb->connect_err = ETIMEDOUT;
        pcb->state = SOCKET_CLOSED;
        pcb->connect_started = 0;
        return 1;
      }
    }
  }
  return 0;
}

/* ============================================================================
 * Unified IPv4 / IPv6 TCP Receive Handler
 * ============================================================================ */

static struct socket_pcb *remote_find_listener_v4_locked(uint32_t dst_ip_be,
                                                         uint16_t port_host) {
  struct socket_pcb *wild4 = NULL;
  struct socket_pcb *wild6 = NULL;
  for (int s = 0; s < NET_MAX_SLABS; s++) {
    uint32_t m = pcb_slabs[s].used_mask;
    if (!pcb_slabs[s].slots || !m) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!(m & (1u << k))) continue;
      struct socket_pcb *p = &pcb_slabs[s].slots[k];
      if (p->protocol != IP_PROTO_TCP || !p->listening || p->bound_port != port_host)
        continue;
      if (p->family == NET_AF_INET) {
        if (p->bind_ip == dst_ip_be) return p;
        if (p->bind_ip == 0 && !wild4) wild4 = p;
      } else if (p->family == NET_AF_INET6 && !p->ipv6_v6only) {
        if (ip6_is_v4mapped(p->bind_ip6) && ip6_v4mapped_get(p->bind_ip6) == dst_ip_be)
          return p;
        if (ip6_is_zero(p->bind_ip6) && !wild6) wild6 = p;
      }
    }
  }
  return wild4 ? wild4 : wild6;
}

static struct socket_pcb *remote_find_listener_v6_locked(const uint8_t dst_ip6[16],
                                                         uint16_t port_host) {
  struct socket_pcb *wild6 = NULL;
  for (int s = 0; s < NET_MAX_SLABS; s++) {
    uint32_t m = pcb_slabs[s].used_mask;
    if (!pcb_slabs[s].slots || !m) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!(m & (1u << k))) continue;
      struct socket_pcb *p = &pcb_slabs[s].slots[k];
      if (p->protocol != IP_PROTO_TCP || p->family != NET_AF_INET6 ||
          !p->listening || p->bound_port != port_host) continue;
      if (ip6_equal(p->bind_ip6, dst_ip6)) return p;
      if (ip6_is_zero(p->bind_ip6) && !wild6) wild6 = p;
    }
  }
  return wild6;
}

static int count_syn_rcvd_for_listener_locked(const struct socket_pcb *lp) {
  int half = 0;
  for (int s = 0; s < NET_MAX_SLABS; s++) {
    uint32_t m = pcb_slabs[s].used_mask;
    if (!pcb_slabs[s].slots || !m) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!(m & (1u << k))) continue;
      const struct socket_pcb *p = &pcb_slabs[s].slots[k];
      if (p->state == SOCKET_SYN_RCVD && p->parent == lp) half++;
    }
  }
  return half;
}

static void handle_tcp_matched_locked(struct socket_pcb *matched,
                                      struct tcp_hdr *tcp,
                                      const uint8_t *opts_ptr, uint32_t opt_len,
                                      const uint8_t *data_ptr, uint32_t data_len,
                                      const uint8_t *src_mac,
                                      struct net_freelist *fl,
                                      int *waiter_out,
                                      const void **wake_obj_out) {
  uint32_t seg_seq = ntohl(tcp->seq);
  uint32_t seg_ack = ntohl(tcp->ack);
  uint16_t max_mss = matched->is_ipv6_wire ? TCP6_MAX_PAYLOAD : TCP_MAX_PAYLOAD;

  if (src_mac && !matched->mac_cached) {
    for (int m = 0; m < 6; m++) matched->cached_mac[m] = src_mac[m];
    matched->mac_cached = 1;
  }

  if (tcp->rst) {
    if (matched->state == SOCKET_SYN_RCVD) {
      pcb_collect_free_locked(matched, fl);
    } else {
      matched->connect_err =
          (matched->state == SOCKET_SYN_SENT) ? ECONNREFUSED : ECONNRESET;
      matched->state = SOCKET_CLOSED;
      matched->connect_started = 0;
      if (*waiter_out == 0)
        *waiter_out = __atomic_exchange_n(&matched->rx_waiter, 0, __ATOMIC_SEQ_CST);
      if (matched->app_closed) pcb_collect_free_locked(matched, fl);
      *wake_obj_out = matched;
    }
    return;
  }

  if (matched->state == SOCKET_SYN_SENT) {
    if (tcp->syn && tcp->ack_flag) {
      uint16_t peer_mss = max_mss;
      if (opt_len > 0) parse_tcp_syn_options(opts_ptr, opt_len, max_mss, &peer_mss, NULL);
      matched->peer_mss = peer_mss;
      tcp_cc_init_locked(matched);
      matched->state = SOCKET_ESTABLISHED;
      matched->ack = seg_seq + 1u;
      matched->seq = seg_ack;
      matched->tx_una = seg_ack;
      matched->tx_nxt = seg_ack;
      matched->tx_write_seq = seg_ack;
      matched->tx_base_seq = seg_ack;
      matched->tx_high_seq = seg_ack;
      matched->tx_wnd = ntohs(tcp->window_size);
      matched->tx_rto_ms = TCP_RTO_INIT_MS;
      matched->tcp_last_rx_ms = timer_get_ms();
      matched->tcp_ka_probes = 0;
      matched->connect_err = 0;
      matched->connect_started = 1;
      if (matched->mac_cached) send_tcp_segment(matched, 0x10, NULL, 0);
      *wake_obj_out = matched;
    }
    return;
  }

  if (matched->state == SOCKET_SYN_RCVD) {
    if (tcp->syn && !tcp->ack_flag) {
      if (matched->mac_cached) send_synack_segment(matched, matched->tx_una);
    } else if (tcp->ack_flag) {
      if (seg_ack == matched->seq) {
        matched->tx_una = matched->seq;
        matched->tx_nxt = matched->seq;
        matched->tx_write_seq = matched->seq;
        matched->tx_base_seq = matched->seq;
        matched->tx_high_seq = matched->seq;
        matched->tx_wnd = (uint32_t)ntohs(tcp->window_size) << matched->snd_wscale;
        matched->tx_rto_ms = TCP_RTO_INIT_MS;
        matched->tcp_last_rx_ms = timer_get_ms();
        matched->tcp_ka_probes = 0;
        tcp_cc_init_locked(matched);
        matched->accepted = 1;
        matched->state = SOCKET_ESTABLISHED;
        struct socket_pcb *lp = matched->parent;
        matched->parent = NULL;
        int queued = 0;
        if (lp && lp->in_use && lp->listening) {
          int used = lp->lo_tail - lp->lo_head;
          int backlog = lp->lo_backlog ? lp->lo_backlog : 16;
          if (used < backlog && used < 16) {
            lp->lo_q[lp->lo_tail % 16] = matched;
            lp->lo_tail++;
            *waiter_out = lp->lo_waiter;
            lp->lo_waiter = 0;
            *wake_obj_out = lp;
            queued = 1;
          }
        }
        if (!queued) {
          if (matched->mac_cached) {
            if (matched->is_ipv6_wire) {
              send_raw_tcp6_frame(matched->local_ip6, matched->remote_ip6,
                                  matched->local_port, matched->remote_port,
                                  matched->cached_mac, matched->seq, 0,
                                  0x04, 0, NULL, 0, NULL, 0);
            } else {
              send_raw_tcp_frame(matched->local_ip, matched->remote_ip,
                                 matched->local_port, matched->remote_port,
                                 matched->cached_mac, matched->seq, 0,
                                 0x04, 0, NULL, 0, NULL, 0);
            }
          }
          pcb_collect_free_locked(matched, fl);
        } else {
          int send_ack = 0;
          if (data_len > 0 && seg_seq == matched->ack) {
            pcb_rx_store_locked(matched, data_ptr, data_len);
            send_ack = 1;
          }
          if (tcp->fin && seg_seq + data_len == matched->ack) {
            matched->ack++;
            matched->state = SOCKET_CLOSE_WAIT;
            matched->connect_err = 0;
            matched->poll_rx_gen++;
            send_ack = 1;
          }
          if (send_ack && matched->mac_cached) {
            send_tcp_segment(matched, 0x10, NULL, 0);
          }
        }
      } else {
        if (matched->mac_cached) {
          if (matched->is_ipv6_wire) {
            send_raw_tcp6_frame(matched->local_ip6, matched->remote_ip6,
                                matched->local_port, matched->remote_port,
                                matched->cached_mac, seg_ack, 0,
                                0x04, 0, NULL, 0, NULL, 0);
          } else {
            send_raw_tcp_frame(matched->local_ip, matched->remote_ip,
                               matched->local_port, matched->remote_port,
                               matched->cached_mac, seg_ack, 0,
                               0x04, 0, NULL, 0, NULL, 0);
          }
        }
        pcb_collect_free_locked(matched, fl);
      }
    }
    return;
  }

  /* ESTABLISHED, CLOSE_WAIT, FIN_WAIT, LAST_ACK */
  matched->tcp_last_rx_ms = timer_get_ms();
  matched->tcp_ka_probes = 0;
  int send_ack = 0;
  if (tcp->ack_flag) {
    uint32_t new_wnd = (uint32_t)ntohs(tcp->window_size) << matched->snd_wscale;
    if ((int32_t)(seg_ack - matched->tx_una) > 0 &&
        (int32_t)(seg_ack - matched->tx_high_seq) <= 0) {
      uint32_t acked = seg_ack - matched->tx_una;
      uint64_t now_us = timer_get_us();

      if (matched->rtt_measuring && (int32_t)(seg_ack - matched->rtt_seq) > 0) {
        uint32_t rtt_us = (now_us >= matched->rtt_ts_us)
                              ? (uint32_t)(now_us - matched->rtt_ts_us)
                              : 0u;
        matched->rtt_measuring = 0;
        tcp_rtt_sample_locked(matched, rtt_us);
      }

      matched->tx_una = seg_ack;
      if (matched->tx_full) {
        matched->tx_full = 0;
        matched->poll_tx_gen++;
        *wake_obj_out = matched;
      }
      if ((int32_t)(seg_ack - matched->tx_nxt) > 0) {
        matched->tx_nxt = seg_ack;
        matched->seq = seg_ack;
      }
      if (matched->tx_buf_size > 0) {
        while ((uint32_t)(matched->tx_una - matched->tx_base_seq) >= matched->tx_buf_size) {
          matched->tx_base_seq += matched->tx_buf_size;
        }
      }
      matched->tx_wnd = new_wnd;
      matched->tx_rto_retries = 0;
      matched->tx_stall_start_ms = 0;
      if (!matched->rtt_valid) matched->tx_rto_ms = TCP_RTO_INIT_MS;
      if ((matched->fin_sent || matched->fin_pending) &&
          seg_ack == matched->tx_write_seq + 1u) {
        matched->fin_sent = 1;
        matched->fin_acked = 1;
      }
      if (matched->tx_una != matched->tx_nxt ||
          (matched->fin_sent && !matched->fin_acked)) {
        matched->tx_last_sent_ms = timer_get_ms();
      }
      tcp_cc_on_ack_locked(matched, seg_ack, acked, now_us);
      if (matched->cc_state == TCP_CA_OPEN) matched->tx_dup_acks = 0;

      *wake_obj_out = matched;
      if (matched->state == SOCKET_LAST_ACK && matched->fin_acked) {
        matched->state = SOCKET_CLOSED;
      }
      if (matched->in_use &&
          (matched->state == SOCKET_ESTABLISHED ||
           matched->state == SOCKET_CLOSE_WAIT ||
           matched->state == SOCKET_FIN_WAIT ||
           matched->state == SOCKET_LAST_ACK)) {
        if ((int32_t)(matched->tx_write_seq - matched->tx_nxt) > 0 && new_wnd > 0) {
          tcp_tx_pump_locked(matched, 16);
        }
        tcp_maybe_send_fin_locked(matched, 0);
      }
    } else if (seg_ack == matched->tx_una) {
      if (new_wnd != matched->tx_wnd) {
        matched->tx_wnd = new_wnd;
        matched->tx_dup_acks = 0;
        *wake_obj_out = matched;
        if ((matched->state == SOCKET_ESTABLISHED ||
             matched->state == SOCKET_CLOSE_WAIT ||
             matched->state == SOCKET_FIN_WAIT ||
             matched->state == SOCKET_LAST_ACK) &&
            new_wnd > 0) {
          if ((int32_t)(matched->tx_write_seq - matched->tx_nxt) > 0) {
            tcp_tx_pump_locked(matched, 16);
          }
          tcp_maybe_send_fin_locked(matched, 0);
        }
      } else if (data_len == 0 && !tcp->fin && !tcp->syn &&
                 (int32_t)(matched->tx_nxt - matched->tx_una) > 0) {
        matched->tx_dup_acks++;
        if (matched->tx_dup_acks == 3) {
          tcp_cc_on_3dupack_locked(matched);
          tcp_tx_retransmit_locked(matched);
        } else if (matched->tx_dup_acks > 3 && matched->cc_state == TCP_CA_RECOVERY) {
          matched->cwnd += tcp_pcb_mss(matched);
          if (matched->tx_wnd > 0) {
            tcp_tx_pump_locked(matched, 4);
            tcp_maybe_send_fin_locked(matched, 0);
          }
        }
      }
    }
  }

  if (matched->in_use && data_len > 0 &&
      (matched->state == SOCKET_ESTABLISHED || matched->state == SOCKET_FIN_WAIT)) {
    if (seg_seq == matched->ack) {
      uint32_t stored = 0;
      if (!matched->rx_shutdown) {
        stored = pcb_rx_store_locked(matched, data_ptr, data_len);
        if (stored < data_len) {
          matched->rx_drops += (data_len - stored);
          matched->rx_drop_segments++;
        }
        stored += tcp_ooo_drain_locked(matched);
      } else {
        matched->ack += data_len;
      }
      if (stored > 0) *wake_obj_out = matched;
      send_ack = 1;
    } else if ((int32_t)(seg_seq - matched->ack) < 0 &&
               (int32_t)((seg_seq + data_len) - matched->ack) > 0) {
      uint32_t skip = matched->ack - seg_seq;
      uint32_t rem = data_len - skip;
      uint32_t stored = 0;
      if (!matched->rx_shutdown) {
        stored = pcb_rx_store_locked(matched, data_ptr + skip, rem);
        stored += tcp_ooo_drain_locked(matched);
      } else {
        matched->ack += rem;
      }
      if (stored > 0) *wake_obj_out = matched;
      send_ack = 1;
    } else {
      if ((int32_t)(seg_seq - matched->ack) > 0) {
        int buffered = (!matched->rx_shutdown)
                           ? tcp_ooo_store_locked(matched, seg_seq, data_ptr, data_len)
                           : 0;
        if (!buffered) {
          matched->rx_drops += data_len;
          matched->rx_drop_segments++;
        }
      }
      send_ack = 1;
    }
  } else if (matched->in_use && data_len == 0 && !tcp->syn && !tcp->fin &&
             (matched->state == SOCKET_ESTABLISHED || matched->state == SOCKET_CLOSE_WAIT) &&
             seg_seq == matched->ack - 1u) {
    /* RFC 1122 peer keepalive probe: acknowledge current rcv.nxt immediately. */
    send_ack = 1;
  }

  if (matched->in_use && tcp->fin) {
    if (seg_seq + data_len == matched->ack) {
      matched->ack++;
      send_ack = 1;
      *wake_obj_out = matched;
      matched->poll_rx_gen++;
      if (matched->state == SOCKET_ESTABLISHED) {
        matched->state = SOCKET_CLOSE_WAIT;
        matched->connect_err = 0;
      } else if (matched->state == SOCKET_FIN_WAIT) {
        if (matched->fin_acked) {
          matched->state = SOCKET_CLOSED;
        } else {
          /* Peer FIN arrived while our TX data or FIN is still unacked:
           * move to LAST_ACK (CLOSING) until our FIN is ACKed. */
          matched->state = SOCKET_LAST_ACK;
        }
      }
    } else if ((int32_t)((seg_seq + data_len) - matched->ack) < 0) {
      /* Duplicate FIN retransmit from peer: re-ACK without double-advancing. */
      send_ack = 1;
    }
  }

  if (send_ack && matched->in_use && matched->mac_cached) {
    send_tcp_segment(matched, 0x10, NULL, 0);
  }

  if (*wake_obj_out && *waiter_out == 0) {
    *waiter_out = __atomic_exchange_n(&matched->rx_waiter, 0, __ATOMIC_SEQ_CST);
  }

  if (matched->in_use && matched->app_closed &&
      (matched->state == SOCKET_CLOSED || matched->fin_acked)) {
    pcb_collect_free_locked(matched, fl);
  }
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
  const void *wake_obj = NULL;
  struct net_freelist flist = { .count = 0 };

  uint64_t flags = spinlock_acquire_irqsave(&net_lock);

  struct socket_pcb *matched = NULL;
  for (int s = 0; s < NET_MAX_SLABS && !matched; s++) {
    uint32_t m = pcb_slabs[s].used_mask;
    if (!pcb_slabs[s].slots || !m) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!(m & (1u << k))) continue;
      struct socket_pcb *p = &pcb_slabs[s].slots[k];
      if (p->protocol == IP_PROTO_TCP && !p->is_ipv6_wire &&
          !p->listening && p->state != SOCKET_CLOSED &&
          p->local_port == dst_port && p->remote_port == src_port &&
          p->remote_ip == ip->src_ip) {
        matched = p;
        break;
      }
    }
  }

  if (matched) {
    handle_tcp_matched_locked(matched, tcp, packet + sizeof(struct tcp_hdr),
                              data_offset - sizeof(struct tcp_hdr),
                              packet + data_offset, data_len, src_mac,
                              &flist, &waiter, &wake_obj);
  } else if (local_ip != 0 && ip->dst_ip == local_ip) {
    if (tcp->syn && !tcp->ack_flag && !tcp->rst) {
      struct socket_pcb *lp = remote_find_listener_v4_locked(ip->dst_ip, dst_port);
      if (lp) {
        int q_used = lp->lo_tail - lp->lo_head;
        int half_open = count_syn_rcvd_for_listener_locked(lp);
        int backlog = lp->lo_backlog ? lp->lo_backlog : 16;
        if (q_used + half_open < backlog && q_used < 16) {
          struct socket_pcb *sp = pcb_alloc_isr_locked(lp->family, IP_PROTO_TCP, &flist);
          if (sp) {
            uint16_t peer_mss = TCP_MAX_PAYLOAD;
            int peer_wscale = -1;
            if (data_offset > sizeof(struct tcp_hdr)) {
              parse_tcp_syn_options(packet + sizeof(struct tcp_hdr),
                                    data_offset - sizeof(struct tcp_hdr),
                                    TCP_MAX_PAYLOAD, &peer_mss, &peer_wscale);
            }
            uint32_t isn = next_tcp_isn();
            sp->is_ipv6_wire = 0;
            sp->local_ip = ip->dst_ip;
            sp->local_port = lp->bound_port;
            sp->remote_ip = ip->src_ip;
            sp->remote_port = src_port;
            if (sp->family == NET_AF_INET6) {
              ip6_make_v4mapped(ip->dst_ip, sp->local_ip6);
              ip6_make_v4mapped(ip->src_ip, sp->remote_ip6);
            }
            sp->state = SOCKET_SYN_RCVD;
            sp->parent = lp;
            sp->connect_started = 1;
            sp->so_reuseaddr = lp->so_reuseaddr;
            sp->so_reuseport = lp->so_reuseport;
            sp->so_keepalive = lp->so_keepalive;
            sp->tcp_keepidle_s = lp->tcp_keepidle_s;
            sp->tcp_keepintvl_s = lp->tcp_keepintvl_s;
            sp->tcp_keepcnt = lp->tcp_keepcnt;
            sp->tcp_user_timeout_ms = lp->tcp_user_timeout_ms;
            sp->so_priority = lp->so_priority;
            sp->ip_recverr = lp->ip_recverr;
            sp->owner_uid = lp->owner_uid;
            sp->tcp_nodelay = lp->tcp_nodelay;
            sp->cc_algo = lp->cc_algo;
            sp->tx_buf_want = lp->tx_buf_want;
            sp->rx_buf_want = lp->rx_buf_want;
            sp->peer_mss = peer_mss;
            if (peer_wscale >= 0) {
              sp->snd_wscale = (uint8_t)peer_wscale;
              sp->rcv_wscale = 6;
            }
            sp->ack = seg_seq + 1u;
            sp->seq = isn + 1u;
            sp->tx_una = isn;
            sp->tx_nxt = isn + 1u;
            sp->tx_write_seq = isn + 1u;
            sp->tx_base_seq = isn;
            sp->tx_high_seq = isn + 1u;
            sp->tx_wnd = ntohs(tcp->window_size);
            sp->syn_last_ms = timer_get_ms();
            sp->syn_retries = 1;
            if (src_mac) {
              for (int m = 0; m < 6; m++) sp->cached_mac[m] = src_mac[m];
              sp->mac_cached = 1;
            }
            if (sp->mac_cached) send_synack_segment(sp, isn);
          }
        }
      } else if (src_mac) {
        send_raw_tcp_frame(ip->dst_ip, ip->src_ip, dst_port, src_port,
                           src_mac, 0, seg_seq + 1u, 0x14, 0, NULL, 0, NULL, 0);
      }
    } else if (tcp->fin && !tcp->rst && src_mac) {
      send_raw_tcp_frame(ip->dst_ip, ip->src_ip, dst_port, src_port,
                         src_mac, seg_ack, seg_seq + data_len + 1u,
                         0x10, 0, NULL, 0, NULL, 0);
    } else if (!tcp->rst && data_len > 0 && src_mac) {
      send_raw_tcp_frame(ip->dst_ip, ip->src_ip, dst_port, src_port,
                         src_mac, seg_ack, 0, 0x04, 0, NULL, 0, NULL, 0);
    }
  }

  spinlock_release_irqrestore(&net_lock, flags);
  net_freelist_flush(&flist);
  if (waiter > 0) process_wakeup(waiter - 1);
  if (wake_obj) poll_notify_obj(wake_obj);
}

static void handle_tcp6(struct ipv6_hdr *ip6, uint8_t *packet, uint32_t len, const uint8_t *src_mac) {
  if (len < sizeof(struct tcp_hdr)) return;
  if (ipv6_checksum(ip6->src_ip, ip6->dst_ip, IP_PROTO_TCP, packet, len) != 0) return;
  struct tcp_hdr *tcp = (struct tcp_hdr *)packet;
  uint32_t data_offset = (uint32_t)tcp->data_offset * 4u;
  if (data_offset < sizeof(struct tcp_hdr) || data_offset > len) return;
  if (ip6_is_multicast(ip6->dst_ip)) return;

  uint32_t data_len = len - data_offset;
  uint16_t dst_port = ntohs(tcp->dst_port);
  uint16_t src_port = ntohs(tcp->src_port);
  uint32_t seg_seq = ntohl(tcp->seq);
  uint32_t seg_ack = ntohl(tcp->ack);

  int waiter = 0;
  const void *wake_obj = NULL;
  struct net_freelist flist = { .count = 0 };

  uint64_t flags = spinlock_acquire_irqsave(&net_lock);

  struct socket_pcb *matched = NULL;
  for (int s = 0; s < NET_MAX_SLABS && !matched; s++) {
    uint32_t m = pcb_slabs[s].used_mask;
    if (!pcb_slabs[s].slots || !m) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!(m & (1u << k))) continue;
      struct socket_pcb *p = &pcb_slabs[s].slots[k];
      if (p->protocol == IP_PROTO_TCP && p->family == NET_AF_INET6 &&
          p->is_ipv6_wire && !p->listening && p->state != SOCKET_CLOSED &&
          p->local_port == dst_port && p->remote_port == src_port &&
          ip6_equal(p->remote_ip6, ip6->src_ip)) {
        matched = p;
        break;
      }
    }
  }

  if (matched) {
    handle_tcp_matched_locked(matched, tcp, packet + sizeof(struct tcp_hdr),
                              data_offset - sizeof(struct tcp_hdr),
                              packet + data_offset, data_len, src_mac,
                              &flist, &waiter, &wake_obj);
  } else if (ipv6_is_our_unicast(ip6->dst_ip)) {
    if (tcp->syn && !tcp->ack_flag && !tcp->rst) {
      struct socket_pcb *lp = remote_find_listener_v6_locked(ip6->dst_ip, dst_port);
      if (lp) {
        int q_used = lp->lo_tail - lp->lo_head;
        int half_open = count_syn_rcvd_for_listener_locked(lp);
        int backlog = lp->lo_backlog ? lp->lo_backlog : 16;
        if (q_used + half_open < backlog && q_used < 16) {
          struct socket_pcb *sp = pcb_alloc_isr_locked(NET_AF_INET6, IP_PROTO_TCP, &flist);
          if (sp) {
            uint16_t peer_mss = TCP6_MAX_PAYLOAD;
            int peer_wscale = -1;
            if (data_offset > sizeof(struct tcp_hdr)) {
              parse_tcp_syn_options(packet + sizeof(struct tcp_hdr),
                                    data_offset - sizeof(struct tcp_hdr),
                                    TCP6_MAX_PAYLOAD, &peer_mss, &peer_wscale);
            }
            uint32_t isn = next_tcp_isn();
            sp->is_ipv6_wire = 1;
            net_memcpy(sp->local_ip6, ip6->dst_ip, 16);
            net_memcpy(sp->remote_ip6, ip6->src_ip, 16);
            sp->local_port = lp->bound_port;
            sp->remote_port = src_port;
            sp->state = SOCKET_SYN_RCVD;
            sp->parent = lp;
            sp->connect_started = 1;
            sp->so_reuseaddr = lp->so_reuseaddr;
            sp->so_reuseport = lp->so_reuseport;
            sp->so_keepalive = lp->so_keepalive;
            sp->tcp_keepidle_s = lp->tcp_keepidle_s;
            sp->tcp_keepintvl_s = lp->tcp_keepintvl_s;
            sp->tcp_keepcnt = lp->tcp_keepcnt;
            sp->tcp_user_timeout_ms = lp->tcp_user_timeout_ms;
            sp->so_priority = lp->so_priority;
            sp->ip_recverr = lp->ip_recverr;
            sp->owner_uid = lp->owner_uid;
            sp->tcp_nodelay = lp->tcp_nodelay;
            sp->cc_algo = lp->cc_algo;
            sp->tx_buf_want = lp->tx_buf_want;
            sp->rx_buf_want = lp->rx_buf_want;
            sp->peer_mss = peer_mss;
            if (peer_wscale >= 0) {
              sp->snd_wscale = (uint8_t)peer_wscale;
              sp->rcv_wscale = 6;
            }
            sp->ack = seg_seq + 1u;
            sp->seq = isn + 1u;
            sp->tx_una = isn;
            sp->tx_nxt = isn + 1u;
            sp->tx_write_seq = isn + 1u;
            sp->tx_base_seq = isn;
            sp->tx_high_seq = isn + 1u;
            sp->tx_wnd = ntohs(tcp->window_size);
            sp->syn_last_ms = timer_get_ms();
            sp->syn_retries = 1;
            if (src_mac) {
              for (int m = 0; m < 6; m++) sp->cached_mac[m] = src_mac[m];
              sp->mac_cached = 1;
            }
            if (sp->mac_cached) send_synack_segment(sp, isn);
          }
        }
      } else if (src_mac) {
        send_raw_tcp6_frame(ip6->dst_ip, ip6->src_ip, dst_port, src_port,
                            src_mac, 0, seg_seq + 1u, 0x14, 0, NULL, 0, NULL, 0);
      }
    } else if (tcp->fin && !tcp->rst && src_mac) {
      send_raw_tcp6_frame(ip6->dst_ip, ip6->src_ip, dst_port, src_port,
                          src_mac, seg_ack, seg_seq + data_len + 1u,
                          0x10, 0, NULL, 0, NULL, 0);
    } else if (!tcp->rst && data_len > 0 && src_mac) {
      send_raw_tcp6_frame(ip6->dst_ip, ip6->src_ip, dst_port, src_port,
                          src_mac, seg_ack, 0, 0x04, 0, NULL, 0, NULL, 0);
    }
  }

  spinlock_release_irqrestore(&net_lock, flags);
  net_freelist_flush(&flist);
  if (waiter > 0) process_wakeup(waiter - 1);
  if (wake_obj) poll_notify_obj(wake_obj);
}

/* ============================================================================
 * IPv4 ICMP & Fragment Reassembly
 * ============================================================================ */

static void handle_icmp(struct ipv4_hdr* ip, uint8_t* packet, uint32_t len) {
  if (len < sizeof(struct icmp_hdr)) return;
  struct icmp_hdr* icmp = (struct icmp_hdr*)packet;

  if (icmp->type == 8 && icmp->code == 0) {
    uint8_t reply[1500];
    uint32_t reply_len = sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + len;
    if (reply_len > sizeof(reply)) return;

    struct eth_hdr* eth_out = (struct eth_hdr*)reply;
    struct ipv4_hdr* ip_out = (struct ipv4_hdr*)(reply + sizeof(struct eth_hdr));
    struct icmp_hdr* icmp_out = (struct icmp_hdr*)(reply + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr));

    uint8_t dest_mac[6];
    if (!arp_resolve(ip->src_ip, dest_mac)) return;

    for (int i = 0; i < 6; i++) {
      eth_out->dst_mac[i] = dest_mac[i];
      eth_out->src_mac[i] = local_mac[i];
    }
    eth_out->type = htons(ETH_TYPE_IPV4);

    ip_out->version = 4;
    ip_out->ihl = 5;
    ip_out->tos = 0;
    ip_out->total_len = htons((uint16_t)(sizeof(struct ipv4_hdr) + len));
    ip_out->id = 0;
    ip_out->frag_off = 0;
    ip_out->ttl = 64;
    ip_out->protocol = IP_PROTO_ICMP;
    ip_out->checksum = 0;
    ip_out->src_ip = local_ip;
    ip_out->dst_ip = ip->src_ip;
    ip_out->checksum = net_checksum(ip_out, sizeof(struct ipv4_hdr));

    for (uint32_t i = 0; i < len; i++) ((uint8_t*)icmp_out)[i] = packet[i];
    icmp_out->type = 0;
    icmp_out->checksum = 0;
    icmp_out->checksum = net_checksum(icmp_out, len);

    net_wire_send(reply, reply_len);
  }
}

#define IPR_SLOTS 8
#define IPR_MAX 65535u
#define IPR_UNITS ((IPR_MAX + 7u) / 8u)
#define IPR_TIMEOUT_MS 1000
struct ipr_slot {
  int state;
  uint32_t src, dst;
  uint16_t id;
  uint8_t proto;
  uint32_t total;
  uint32_t have;
  uint64_t t_ms;
  struct ipv4_hdr hdr;
  uint8_t units[(IPR_UNITS + 7u) / 8u];
  uint8_t data[IPR_MAX];
};
static struct ipr_slot ipr[IPR_SLOTS];
volatile uint32_t ipr_done, ipr_dropped, ipr_frags;
volatile uint32_t ipr_drop_bad, ipr_drop_timeout, ipr_drop_evict, ipr_drop_full;

static void ipr_free_locked(struct ipr_slot *sl) {
  sl->state = 0;
  sl->total = 0;
  sl->have = 0;
  for (uint32_t i = 0; i < sizeof sl->units; i++) sl->units[i] = 0;
}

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
      ipr_free_locked(oldest);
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

volatile uint32_t net_rx_last_type, net_rx_last_frag, net_rx_last_len;
volatile uint64_t net_rx_last_ms;

static void ipr_release(struct ipr_slot *sl) {
  uint64_t fl = spinlock_acquire_irqsave(&ipr_lock);
  ipr_free_locked(sl);
  spinlock_release_irqrestore(&ipr_lock, fl);
}

/* ============================================================================
 * Ethernet RX Demultiplexer
 * ============================================================================ */

void net_rx_packet(uint8_t* packet, uint32_t len) {
  if (len < sizeof(struct eth_hdr)) return;
  struct eth_hdr* eth = (struct eth_hdr*)packet;
  uint16_t etype = ntohs(eth->type);
  net_rx_last_type = (uint32_t)etype << 8;
  net_rx_last_frag = 0;
  net_rx_last_len = len;
  net_rx_last_ms = timer_get_ms();

  if (etype == ETH_TYPE_IPV4 && len >= sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr)) {
    const struct ipv4_hdr *lip = (const struct ipv4_hdr *)(packet + sizeof(struct eth_hdr));
    net_rx_last_type |= lip->protocol;
    net_rx_last_frag = ntohs(lip->frag_off);
    net_rx_last_len = ntohs(lip->total_len);
  } else if (etype == ETH_TYPE_IPV6 && len >= sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr)) {
    const struct ipv6_hdr *lip6 = (const struct ipv6_hdr *)(packet + sizeof(struct eth_hdr));
    net_rx_last_type |= lip6->next_hdr;
    net_rx_last_len = ntohs(lip6->payload_len);
  }

  if (etype == ETH_TYPE_ARP) {
    handle_arp(packet, len);
  } else if (etype == ETH_TYPE_IPV4) {
    if (len < sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr)) return;
    struct ipv4_hdr* ip = (struct ipv4_hdr*)(packet + sizeof(struct eth_hdr));
    if ((local_ip == 0U || ip->dst_ip == local_ip) &&
        (local_ip == 0U || local_netmask == 0U ||
         (ip->src_ip & local_netmask) == (local_ip & local_netmask))) {
      arp_cache_update(ip->src_ip, eth->src_mac);
    } else {
      (void)arp_cache_refresh_existing(ip->src_ip, eth->src_mac);
    }

    uint32_t iplen = (uint32_t)ntohs(ip->total_len);
    uint32_t framed_ip = len - sizeof(struct eth_hdr);
    if (iplen < sizeof(struct ipv4_hdr) || iplen > framed_ip) return;
    uint32_t l4len = iplen - sizeof(struct ipv4_hdr);

    if (ip->dst_ip != local_ip && ip->dst_ip != 0xFFFFFFFFu) return;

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
        ipr_release(sl);
        return;
      }
    }

    if (ip->protocol == IP_PROTO_ICMP) {
      handle_icmp(ip, packet + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr), l4len);
    } else if (ip->protocol == IP_PROTO_UDP) {
      handle_udp(ip, packet + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr), l4len);
    } else if (ip->protocol == IP_PROTO_TCP) {
      handle_tcp(ip, packet + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr), l4len, eth->src_mac);
    }
  } else if (etype == ETH_TYPE_IPV6) {
    if (len < sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr)) return;
    struct ipv6_hdr *ip6 = (struct ipv6_hdr *)(packet + sizeof(struct eth_hdr));
    if ((ntohl(ip6->vtc_flow) >> 28) != 6u) return;
    uint32_t plen = (uint32_t)ntohs(ip6->payload_len);
    uint32_t framed_l4 = len - sizeof(struct eth_hdr) - sizeof(struct ipv6_hdr);
    if (plen > framed_l4) return;
    if (!ipv6_is_our_addr(ip6->dst_ip)) return;

    uint8_t *l4 = packet + sizeof(struct eth_hdr) + sizeof(struct ipv6_hdr);
    if (ip6->next_hdr == IP_PROTO_ICMPV6) {
      handle_icmpv6(ip6, l4, plen, eth->src_mac);
    } else if (ip6->next_hdr == IP_PROTO_UDP) {
      handle_udp6(ip6, l4, plen);
    } else if (ip6->next_hdr == IP_PROTO_TCP) {
      handle_tcp6(ip6, l4, plen, eth->src_mac);
    }
  }
}

/* ============================================================================
 * Socket Creation, Tick, Connect, Readiness, Send/Recv, Close
 * ============================================================================ */

static uint32_t net_capture_uid(void) {
#ifdef NET_HOST_TEST
  return 0u;
#else
  extern void linux_cred_get_ids(struct process *p, uint32_t *uid_out,
                                 uint32_t *gid_out) __attribute__((weak));
  struct process *cur = current_process();
  uint32_t uid = 0;
  if (cur && linux_cred_get_ids)
    linux_cred_get_ids(cur, &uid, 0);
  return uid;
#endif
}

uint64_t net_socket_ino(const struct socket_pcb *pcb) {
  return (pcb && pcb->in_use) ? pcb->sock_ino : 0;
}

uint32_t net_socket_uid(const struct socket_pcb *pcb) {
  return (pcb && pcb->in_use) ? pcb->owner_uid : 0;
}

volatile uint32_t net_sock_created;
volatile uint32_t net_port_dup;

struct socket_pcb* net_socket_create_family(int family, int protocol) {
  if (family != NET_AF_INET && family != NET_AF_INET6) return NULL;
  if (protocol != IP_PROTO_TCP && protocol != IP_PROTO_UDP) return NULL;
  uint32_t caller_uid = net_capture_uid();

  int rdma_on = 0;
#ifdef __x86_64__
  rdma_on = g_rdma_active;
#endif
  uint32_t rx_want = (protocol == IP_PROTO_UDP && rdma_on)
                         ? SOCKET_RX_BUF_SIZE
                         : NET_DEFAULT_RX_BUF;
  volatile uint8_t *rx_v = NULL;
  uint64_t rx_p = 0;
  uint32_t rx_got = 0;
  uint32_t rx_nf = 0;
  if (net_alloc_buf_frames_fallback(rx_want, FRAME_SIZE,
                                    &rx_v, &rx_p, &rx_got, &rx_nf) != 0) return NULL;

  struct net_freelist flist = { .count = 0 };
  struct socket_pcb *pcb = NULL;
  int need_slab = 0;

  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  int s = -1, k = -1;
  pcb = pcb_find_free_slot_locked(&s, &k);
  if (!pcb) {
    reap_stale_pcbs_locked(timer_get_ms(), &flist, 0);
    pcb = pcb_find_free_slot_locked(&s, &k);
  }
  if (!pcb) {
    for (int i = 0; i < NET_MAX_SLABS; i++) {
      if (!pcb_slabs[i].slots) {
        need_slab = 1;
        break;
      }
    }
  }
  if (!pcb && !need_slab) {
    reap_stale_pcbs_locked(timer_get_ms(), &flist, 1);
    pcb = pcb_find_free_slot_locked(&s, &k);
  }
  if (!pcb && !need_slab) {
    spinlock_release_irqrestore(&net_lock, fl);
    net_freelist_flush(&flist);
    net_free_buf_frames(rx_p, rx_nf);
    return NULL;
  }

  if (pcb) {
    pcb_slabs[s].used_mask |= (1u << k);
    net_slab_set_nonempty(s);
    pcb_free_slots_cached = pcb_count_free_slots_locked();
    pcb->cc_algo = TCP_CC_CUBIC;
    pcb_reset_fields_locked(pcb, s, k, family, protocol);
    pcb->rx_buf = rx_v;
    pcb->rx_buf_phys = rx_p;
    pcb->rx_buf_size = rx_got;
    pcb->rx_buf_want = rx_got;
    pcb->rx_buf_frames = rx_nf;
    pcb->owner_uid = caller_uid;
    pcb->local_port = alloc_ephemeral_port_locked(pcb);
    net_sock_created++;
    spinlock_release_irqrestore(&net_lock, fl);
    net_freelist_flush(&flist);
    return pcb;
  }
  spinlock_release_irqrestore(&net_lock, fl);
  net_freelist_flush(&flist);

  /* Allocate a new PCB slab chunk outside net_lock */
  uint32_t sf = slab_chunk_frames();
  uint64_t sp = frame_alloc_contig((int)sf);
  if (!sp) {
    net_free_buf_frames(rx_p, rx_nf);
    return NULL;
  }
  struct socket_pcb *chunk = (struct socket_pcb *)phys_to_virt(sp);
  memset(chunk, 0, (size_t)sf * FRAME_SIZE);

  fl = spinlock_acquire_irqsave(&net_lock);
  int installed_slab = 0;
  pcb = pcb_find_free_slot_locked(&s, &k);
  if (!pcb) {
    for (int i = 0; i < NET_MAX_SLABS; i++) {
      if (!pcb_slabs[i].slots) {
        pcb_slabs[i].slots = chunk;
        pcb_slabs[i].phys = sp;
        pcb_slabs[i].frames = sf;
        pcb_slabs[i].used_mask = 0;
        installed_slab = 1;
        s = i;
        k = 0;
        pcb = &chunk[0];
        break;
      }
    }
  }
  if (!pcb) {
    spinlock_release_irqrestore(&net_lock, fl);
    net_free_buf_frames(sp, sf);
    net_free_buf_frames(rx_p, rx_nf);
    return NULL;
  }
  pcb_slabs[s].used_mask |= (1u << k);
  net_slab_set_nonempty(s);
  pcb_free_slots_cached = pcb_count_free_slots_locked();
  pcb->cc_algo = TCP_CC_CUBIC;
  pcb_reset_fields_locked(pcb, s, k, family, protocol);
  pcb->rx_buf = rx_v;
  pcb->rx_buf_phys = rx_p;
  pcb->rx_buf_size = rx_got;
  pcb->rx_buf_want = rx_got;
  pcb->rx_buf_frames = rx_nf;
  pcb->owner_uid = caller_uid;
  pcb->local_port = alloc_ephemeral_port_locked(pcb);
  net_sock_created++;
  spinlock_release_irqrestore(&net_lock, fl);
  if (!installed_slab) net_free_buf_frames(sp, sf);
  return pcb;
}

struct socket_pcb* net_socket_create(int protocol) {
  return net_socket_create_family(NET_AF_INET, protocol);
}

int net_sockets_in_use(void) {
  uint64_t flags = spinlock_acquire_irqsave(&net_lock);
  int n = 0;
  for (int s = 0; s < NET_MAX_SLABS; s++) {
    uint32_t m = pcb_slabs[s].used_mask;
    if (!pcb_slabs[s].slots || !m) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (m & (1u << k)) n++;
    }
  }
  spinlock_release_irqrestore(&net_lock, flags);
  return n;
}

static uint32_t syn_backoff_ms(int retry) {
  uint32_t ms = 500;
  for (int i = 1; i < retry && ms < 4000; i++) ms *= 2;
  return ms;
}

#define NET_WAKE_BATCH_CAP 16
struct net_wake_batch {
  int waiters[NET_WAKE_BATCH_CAP];
  const void *objs[NET_WAKE_BATCH_CAP];
  int count;
};

static void net_wake_batch_push(struct net_wake_batch *wb, int waiter, const void *obj) {
  if (!wb || (!waiter && !obj)) return;
  if (wb->count < NET_WAKE_BATCH_CAP) {
    wb->waiters[wb->count] = waiter;
    wb->objs[wb->count] = obj;
    wb->count++;
  }
}

static void net_wake_batch_flush(struct net_wake_batch *wb) {
  if (!wb) return;
  for (int i = 0; i < wb->count; i++) {
    if (wb->waiters[i] > 0) process_wakeup(wb->waiters[i] - 1);
    if (wb->objs[i]) poll_notify_obj(wb->objs[i]);
  }
  wb->count = 0;
}

static void net_socket_tick_locked(struct socket_pcb* pcb, struct net_freelist *fl,
                                   struct net_wake_batch *wb) {
  if (!pcb || !pcb->in_use || pcb->protocol != IP_PROTO_TCP) return;
  uint64_t now = timer_get_ms();
  if (pcb->app_closed) {
    if (pcb->state == SOCKET_CLOSED || pcb->fin_acked ||
        (now - pcb->close_ms >= TCP_ORPHAN_TIMEOUT_MS)) {
      pcb_collect_free_locked(pcb, fl);
      return;
    }
  }
  if (pcb->state == SOCKET_SYN_SENT && pcb->connect_started) {
    if (pcb->syn_retries >= TCP_SYN_MAX_RETRIES) {
      if (now - pcb->syn_last_ms >= syn_backoff_ms(TCP_SYN_MAX_RETRIES)) {
        pcb->state = SOCKET_CLOSED;
        pcb->connect_err = ETIMEDOUT;
        pcb->connect_started = 0;
        pcb->poll_rx_gen++;
        pcb->poll_tx_gen++;
        int rw = __atomic_exchange_n(&pcb->rx_waiter, 0, __ATOMIC_SEQ_CST);
        net_wake_batch_push(wb, rw, pcb);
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
      pcb_collect_free_locked(pcb, fl);
    } else if (pcb->mac_cached && pcb->syn_retries < 4 &&
               now - pcb->syn_last_ms >= syn_backoff_ms(pcb->syn_retries)) {
      send_synack_segment(pcb, pcb->tx_una);
      pcb->syn_retries++;
      pcb->syn_last_ms = now;
    }
  } else if (!pcb->peer) {
    int timed_out = tcp_tx_check_rto_locked(pcb);
    if (!timed_out && !pcb->app_closed && pcb->so_keepalive && pcb->mac_cached &&
        (pcb->state == SOCKET_ESTABLISHED || pcb->state == SOCKET_CLOSE_WAIT) &&
        (int32_t)(pcb->tx_nxt - pcb->tx_una) == 0 &&
        (int32_t)(pcb->tx_write_seq - pcb->tx_una) == 0) {
      uint64_t idle_ms = (uint64_t)(pcb->tcp_keepidle_s ? pcb->tcp_keepidle_s : 7200u) * 1000ULL;
      uint64_t intvl_ms = (uint64_t)(pcb->tcp_keepintvl_s ? pcb->tcp_keepintvl_s : 75u) * 1000ULL;
      uint32_t max_cnt = pcb->tcp_keepcnt ? pcb->tcp_keepcnt : 9u;
      if (pcb->tcp_last_rx_ms == 0) pcb->tcp_last_rx_ms = now;
      if (pcb->tcp_ka_probes == 0) {
        if (now - pcb->tcp_last_rx_ms >= idle_ms) {
          send_tcp_segment_at(pcb, 0x10, pcb->tx_una - 1u, NULL, 0);
          pcb->tcp_ka_probes = 1u;
          pcb->tcp_ka_last_ms = now;
        }
      } else if (now - pcb->tcp_ka_last_ms >= intvl_ms) {
        if (pcb->tcp_ka_probes >= max_cnt) {
          pcb->connect_err = ETIMEDOUT;
          pcb->state = SOCKET_CLOSED;
          pcb->connect_started = 0;
          timed_out = 1;
        } else {
          send_tcp_segment_at(pcb, 0x10, pcb->tx_una - 1u, NULL, 0);
          pcb->tcp_ka_probes++;
          pcb->tcp_ka_last_ms = now;
        }
      }
    }
    if (timed_out) {
      pcb->poll_rx_gen++;
      pcb->poll_tx_gen++;
      int rw = __atomic_exchange_n(&pcb->rx_waiter, 0, __ATOMIC_SEQ_CST);
      net_wake_batch_push(wb, rw, pcb);
    } else if (pcb->state == SOCKET_ESTABLISHED || pcb->state == SOCKET_CLOSE_WAIT ||
               pcb->state == SOCKET_FIN_WAIT || pcb->state == SOCKET_LAST_ACK) {
      tcp_tx_pump_locked(pcb, 8);
      tcp_maybe_send_fin_locked(pcb, 0);
    }
    if (pcb->app_closed && (pcb->state == SOCKET_CLOSED || pcb->fin_acked)) {
      pcb_collect_free_locked(pcb, fl);
    }
  }
}

void net_socket_tick(struct socket_pcb* pcb) {
  if (!pcb || pcb->protocol != IP_PROTO_TCP) return;
  struct net_freelist flist = { .count = 0 };
  struct net_wake_batch wb = { .count = 0 };
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  net_socket_tick_locked(pcb, &flist, &wb);
  spinlock_release_irqrestore(&net_lock, fl);
  net_freelist_flush(&flist);
  net_wake_batch_flush(&wb);
}

void net_socket_tick_all(void) {
  if (!net_initialized || !net_slab_any_nonempty()) return;
  struct net_freelist flist = { .count = 0 };
  struct net_wake_batch wb = { .count = 0 };
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  for (int s = 0; s < NET_MAX_SLABS; s++) {
    if (!pcb_slabs[s].slots || !pcb_slabs[s].used_mask) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!pcb_slabs[s].slots) break;
      if (!(pcb_slabs[s].used_mask & (1u << k))) continue;
      if (pcb_slabs[s].slots[k].protocol == IP_PROTO_TCP) {
        net_socket_tick_locked(&pcb_slabs[s].slots[k], &flist, &wb);
        if (flist.count >= NET_FREELIST_CAP - 4 || wb.count >= NET_WAKE_BATCH_CAP - 1) {
          spinlock_release_irqrestore(&net_lock, fl);
          net_freelist_flush(&flist);
          net_wake_batch_flush(&wb);
          fl = spinlock_acquire_irqsave(&net_lock);
        }
      }
    }
  }
  spinlock_release_irqrestore(&net_lock, fl);
  net_freelist_flush(&flist);
  net_wake_batch_flush(&wb);
}

void net_timer_tick(void) {
  if (!net_initialized) return;
#if defined(KERNEL_MODE_UNIT_TEST) || defined(NET_HOST_TEST)
  if (net_test_tx_suppress) return;
#endif
#if defined(__x86_64__) && !defined(NET_HOST_TEST)
  extern volatile int virtio_net_provider_active;
  if (virtio_net_provider_active) return;
#endif
  static uint64_t last_tick_ms = 0;
  uint64_t now = timer_get_ms();
  if (now - last_tick_ms < 20u) return;
  last_tick_ms = now;
  if (net_slab_any_nonempty()) {
    net_socket_tick_all();
  }
#ifndef NET_HOST_TEST
  dhcp_tick(now);
#endif
}

int net_socket_connect_start(struct socket_pcb* pcb, uint32_t ip, uint16_t port) {
  if (!pcb || !pcb->in_use) return -1;
  if (pcb->protocol == IP_PROTO_UDP) {
    if ((port == 7777 || pcb->local_port == 7777 || port == 2049 || port == 111) &&
        pcb->rx_buf_size < SOCKET_RX_BUF_SIZE) {
      (void)net_socket_set_bufsize(pcb, SOCKET_RX_BUF_SIZE, 0);
    }
  } else if (pcb->protocol == IP_PROTO_TCP) {
    if (ensure_rx_buf(pcb) != 0) return -1;
    if (ensure_tx_buf(pcb) != 0) return -1;
  } else {
    return -1;
  }

  pcb->is_ipv6_wire = 0;
  pcb->remote_ip = ip;
  pcb->remote_port = port;
  if (pcb->local_ip == 0) pcb->local_ip = local_ip;
  if (pcb->family == NET_AF_INET6) {
    ip6_make_v4mapped(ip, pcb->remote_ip6);
    ip6_make_v4mapped(pcb->local_ip, pcb->local_ip6);
  }
  pcb->connect_err = 0;
  pcb->connect_started = 1;

  if (pcb->protocol == IP_PROTO_UDP) {
    pcb->state = SOCKET_ESTABLISHED;
    return 0;
  }

  pcb->peer_mss = TCP_MAX_PAYLOAD;
  tcp_cc_init_locked(pcb);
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

  uint64_t start = timer_get_ms();
  while (pcb->state == SOCKET_SYN_SENT && pcb->connect_err == 0) {
    if (timer_get_ms() - start > 10000) {
      pcb->state = SOCKET_CLOSED;
      pcb->connect_err = ETIMEDOUT;
      pcb->connect_started = 0;
      return -1;
    }
    net_rx_pump();
    net_socket_tick(pcb);
    safe_wfi();
  }

  if (pcb->state == SOCKET_ESTABLISHED) {
    send_tcp_segment(pcb, 0x10, NULL, 0);
    return 0;
  }
  return -1;
}

static struct socket_pcb *lo_find_listener6(const uint8_t ip6[16], uint16_t port_host) {
  struct socket_pcb *lp = NULL;
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  for (int s = 0; s < NET_MAX_SLABS && !lp; s++) {
    uint32_t m = pcb_slabs[s].used_mask;
    if (!pcb_slabs[s].slots || !m) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!(m & (1u << k))) continue;
      struct socket_pcb *p = &pcb_slabs[s].slots[k];
      if (!p->listening || p->family != NET_AF_INET6 || p->bound_port != port_host)
        continue;
      if (ip6_is_zero(p->bind_ip6) || ip6_equal(p->bind_ip6, ip6)) {
        lp = p;
        break;
      }
    }
  }
  spinlock_release_irqrestore(&net_lock, fl);
  return lp;
}

static int net_socket_connect6_lo(struct socket_pcb *pcb, uint16_t port_host) {
  uint8_t lo6[16] = {0};
  lo6[15] = 1;
  struct socket_pcb *lp = lo_find_listener6(lo6, port_host);
  if (!lp) return -ECONNREFUSED;

  struct socket_pcb *sp = net_socket_create_family(NET_AF_INET6, IP_PROTO_TCP);
  if (!sp) return -ENFILE;

  net_memcpy(sp->local_ip6, lo6, 16);
  net_memcpy(sp->remote_ip6, lo6, 16);
  sp->local_port = port_host;
  sp->remote_port = pcb->local_port;
  sp->state = SOCKET_ESTABLISHED;
  sp->connect_started = 1;
  sp->accepted = 1;
  sp->owner_uid = lp->owner_uid;
  net_memcpy(pcb->local_ip6, lo6, 16);
  net_memcpy(pcb->remote_ip6, lo6, 16);
  pcb->remote_port = port_host;
  pcb->state = SOCKET_ESTABLISHED;
  pcb->connect_started = 1;
  sp->peer = pcb;
  pcb->peer = sp;

  struct net_freelist flist = { .count = 0 };
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  int used = lp->lo_tail - lp->lo_head;
  if (!lp->in_use || !lp->listening ||
      used >= (lp->lo_backlog ? lp->lo_backlog : 16) || used >= 16) {
    sp->peer = NULL;
    pcb->peer = NULL;
    pcb_collect_free_locked(sp, &flist);
    pcb->state = SOCKET_CLOSED;
    spinlock_release_irqrestore(&net_lock, fl);
    net_freelist_flush(&flist);
    return -ECONNREFUSED;
  }
  lp->lo_q[lp->lo_tail % 16] = sp;
  lp->lo_tail++;
  int waiter = lp->lo_waiter;
  lp->lo_waiter = 0;
  spinlock_release_irqrestore(&net_lock, fl);
  if (waiter > 0) process_wakeup(waiter - 1);
  poll_notify_obj(lp);
  return 0;
}

int net_socket_connect6_start(struct socket_pcb *pcb, const uint8_t ip6[16], uint16_t port_host) {
  if (!pcb || !pcb->in_use || !ip6) return -EINVAL;
  if (pcb->family != NET_AF_INET6) return -EAFNOSUPPORT;

  if (ip6_is_v4mapped(ip6)) {
    if (pcb->ipv6_v6only) return -ENETUNREACH;
    uint32_t ip4_be = ip6_v4mapped_get(ip6);
    if (ntohl(ip4_be) == LO_IP_WIRE) {
      int r = net_socket_connect_lo(pcb, ip4_be, htons(port_host));
      if (r == 1) {
        ip6_make_v4mapped(ip4_be, pcb->local_ip6);
        ip6_make_v4mapped(ip4_be, pcb->remote_ip6);
        return 0;
      }
      return r < 0 ? r : -ECONNREFUSED;
    }
    int r = net_socket_connect_start(pcb, ip4_be, port_host);
    if (r == 0 && pcb->protocol == IP_PROTO_TCP && pcb->nonblock) return -EINPROGRESS;
    return r < 0 ? -ETIMEDOUT : 0;
  }

  if (ip6_is_loopback(ip6)) {
    if (pcb->protocol == IP_PROTO_UDP) {
      net_memcpy(pcb->local_ip6, ip6, 16);
      net_memcpy(pcb->remote_ip6, ip6, 16);
      pcb->remote_port = port_host;
      pcb->state = SOCKET_ESTABLISHED;
      pcb->connect_started = 1;
      return 0;
    }
    return net_socket_connect6_lo(pcb, port_host);
  }

  if (pcb->protocol == IP_PROTO_TCP) {
    if (ensure_rx_buf(pcb) != 0) return -ENOMEM;
    if (ensure_tx_buf(pcb) != 0) return -ENOMEM;
  }

  pcb->is_ipv6_wire = 1;
  ipv6_select_src(ip6, pcb->local_ip6);
  net_memcpy(pcb->remote_ip6, ip6, 16);
  pcb->remote_port = port_host;
  pcb->connect_err = 0;
  pcb->connect_started = 1;

  if (pcb->protocol == IP_PROTO_UDP) {
    pcb->state = SOCKET_ESTABLISHED;
    return 0;
  }

  pcb->peer_mss = TCP6_MAX_PAYLOAD;
  tcp_cc_init_locked(pcb);
  pcb->state = SOCKET_SYN_SENT;
  pcb->syn_retries = 0;
  pcb->syn_last_ms = timer_get_ms();
  send_tcp_segment(pcb, 0x02, NULL, 0);
  pcb->syn_retries = 1;
  return pcb->nonblock ? -EINPROGRESS : 0;
}

int net_socket_connect6(struct socket_pcb *pcb, const uint8_t ip6[16], uint16_t port_host) {
  if (!pcb || !ip6) return -EINVAL;
  int r = net_socket_connect6_start(pcb, ip6, port_host);
  if (r != 0 && r != -EINPROGRESS) return r;
  if (pcb->protocol == IP_PROTO_UDP || pcb->peer || pcb->state == SOCKET_ESTABLISHED)
    return 0;
  if (pcb->nonblock) return -EINPROGRESS;

  if (!pcb->is_ipv6_wire && ip6_is_v4mapped(ip6)) {
    uint64_t start = timer_get_ms();
    while (pcb->state == SOCKET_SYN_SENT && pcb->connect_err == 0) {
      if (timer_get_ms() - start > 10000) {
        pcb->state = SOCKET_CLOSED;
        pcb->connect_err = ETIMEDOUT;
        pcb->connect_started = 0;
        return -ETIMEDOUT;
      }
      net_rx_pump();
      net_socket_tick(pcb);
      safe_wfi();
    }
    if (pcb->state == SOCKET_ESTABLISHED) {
      send_tcp_segment(pcb, 0x10, NULL, 0);
      return 0;
    }
    return pcb->connect_err ? -pcb->connect_err : -ECONNREFUSED;
  }

  uint64_t start = timer_get_ms();
  while (pcb->state == SOCKET_SYN_SENT && pcb->connect_err == 0) {
    if (timer_get_ms() - start > 10000) {
      pcb->state = SOCKET_CLOSED;
      pcb->connect_err = ETIMEDOUT;
      pcb->connect_started = 0;
      return -ETIMEDOUT;
    }
    net_rx_pump();
    net_socket_tick(pcb);
    safe_wfi();
  }
  if (pcb->state == SOCKET_ESTABLISHED) {
    send_tcp_segment(pcb, 0x10, NULL, 0);
    return 0;
  }
  return pcb->connect_err ? -pcb->connect_err : -ECONNREFUSED;
}

int net_socket_ready(struct socket_pcb* pcb, int for_write) {
  if (!pcb || !pcb->in_use) return 0;
  if (pcb->protocol == IP_PROTO_TCP) {
#if defined(__x86_64__) && !defined(NET_HOST_TEST)
    extern uint32_t virtio_net_rx_pending(void);
    if (virtio_net_rx_pending() > 0) net_rx_pump();
#endif
    net_socket_tick(pcb);
    if (pcb->listening) {
      if (for_write) return 0;
      net_listener_ensure_reserves(pcb->lo_backlog ? pcb->lo_backlog : 16);
      return (pcb->lo_head != pcb->lo_tail) ? 1 : 0;
    }
    if (for_write) {
      if (pcb->peer) {
        if (pcb->state == SOCKET_ESTABLISHED) {
          uint32_t psz = pcb->peer->rx_buf_size ? pcb->peer->rx_buf_size : NET_DEFAULT_RX_BUF;
          uint32_t used = pcb->peer->rx_tail - pcb->peer->rx_head;
          return (used < psz) ? 1 : 0;
        }
        if (pcb->connect_err != 0) return 1;
        if (pcb->connect_started && pcb->state == SOCKET_CLOSED) return 1;
        return 0;
      }
      if (pcb->tx_shutdown) return 1;
      if (pcb->state == SOCKET_ESTABLISHED || pcb->state == SOCKET_CLOSE_WAIT) {
        uint32_t tsz = pcb->tx_buf_size ? pcb->tx_buf_size
                                        : (pcb->tx_buf_want ? pcb->tx_buf_want : NET_DEFAULT_TX_BUF);
        uint32_t tx_used = pcb->tx_write_seq - pcb->tx_una;
        return (tx_used < tsz) ? 1 : 0;
      }
      if (pcb->connect_err != 0) return 1;
      if (pcb->connect_started && pcb->state == SOCKET_CLOSED) return 1;
      return 0;
    }
    if (pcb->rx_head != pcb->rx_tail) return 1;
    if (pcb->connect_err != 0) return 1;
    if (pcb->rx_shutdown) return 1;
    if (pcb->connect_started &&
        (pcb->state == SOCKET_CLOSED || pcb->state == SOCKET_CLOSE_WAIT)) {
      return 1;
    }
    return 0;
  }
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
  uint32_t idx = (pcb->tx_write_seq - pcb->tx_base_seq) % pcb->tx_buf_size;
  uint32_t first = pcb->tx_buf_size - idx;
  if (first >= count) {
    net_memcpy(&pcb->tx_buf[idx], src, count);
  } else {
    net_memcpy(&pcb->tx_buf[idx], src, first);
    net_memcpy(&pcb->tx_buf[0], src + first, count - first);
  }
  pcb->tx_write_seq += count;
}

static int send_udp4_dgram(struct socket_pcb *pcb, const void *buf, uint32_t len,
                           uint32_t dst_ip, uint16_t dst_port) {
  if (len > UDP_MAX_PAYLOAD) return -1;
  uint8_t packet[1500];
  uint32_t total_len = sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) +
                       sizeof(struct udp_hdr) + len;
  struct eth_hdr* eth = (struct eth_hdr*)packet;
  struct ipv4_hdr* ip = (struct ipv4_hdr*)(packet + sizeof(struct eth_hdr));
  struct udp_hdr* udp = (struct udp_hdr*)(packet + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr));
  uint8_t* payload = packet + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + sizeof(struct udp_hdr);

  uint8_t dest_mac[6];
  if (pcb->mac_cached && dst_ip == pcb->remote_ip) {
    for (int i = 0; i < 6; i++) dest_mac[i] = pcb->cached_mac[i];
  } else if (!arp_resolve(dst_ip, dest_mac)) {
    for (int i = 0; i < 6; i++) dest_mac[i] = 0xFF;
  } else if (dst_ip == pcb->remote_ip) {
    for (int i = 0; i < 6; i++) pcb->cached_mac[i] = dest_mac[i];
    pcb->mac_cached = 1;
  }

  for (int i = 0; i < 6; i++) {
    eth->dst_mac[i] = dest_mac[i];
    eth->src_mac[i] = local_mac[i];
  }
  eth->type = htons(ETH_TYPE_IPV4);

  uint32_t src_ip = pcb->local_ip ? pcb->local_ip : local_ip;
  ip->version = 4;
  ip->ihl = 5;
  ip->tos = 0;
  ip->total_len = htons((uint16_t)(sizeof(struct ipv4_hdr) + sizeof(struct udp_hdr) + len));
  ip->id = 0;
  ip->frag_off = 0;
  ip->ttl = 64;
  ip->protocol = IP_PROTO_UDP;
  ip->checksum = 0;
  ip->src_ip = src_ip;
  ip->dst_ip = dst_ip;
  ip->checksum = net_checksum(ip, sizeof(struct ipv4_hdr));

  udp->src_port = htons(pcb->local_port);
  udp->dst_port = htons(dst_port);
  udp->length = htons((uint16_t)(sizeof(struct udp_hdr) + len));
  udp->checksum = 0;
  for (uint32_t i = 0; i < len; i++) payload[i] = ((const uint8_t*)buf)[i];

  udp->checksum = tcp_udp_checksum(src_ip, dst_ip, IP_PROTO_UDP,
                                   (uint8_t*)udp, (uint16_t)(sizeof(struct udp_hdr) + len));
  if (udp->checksum == 0) udp->checksum = 0xFFFF;

  net_wire_send(packet, total_len);
  return (int)len;
}

static int send_udp6_dgram(struct socket_pcb *pcb, const void *buf, uint32_t len,
                           const uint8_t dst_ip6[16], uint16_t dst_port) {
  if (len > UDP6_MAX_PAYLOAD) return -EMSGSIZE;
  if (ip6_is_loopback(dst_ip6)) {
    /* Loopback UDP delivery to matching local AF_INET6 socket */
    uint8_t src_ip6[16];
    for (int i = 0; i < 15; i++) src_ip6[i] = 0;
    src_ip6[15] = 1;
    uint64_t fl = spinlock_acquire_irqsave(&net_lock);
    int delivered = 0;
    const void *hit_dst = NULL;
    for (int s = 0; s < NET_MAX_SLABS && !delivered; s++) {
      uint32_t m = pcb_slabs[s].used_mask;
      if (!pcb_slabs[s].slots || !m) continue;
      for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
        if (!(m & (1u << k))) continue;
        struct socket_pcb *dst = &pcb_slabs[s].slots[k];
        if (dst->protocol != IP_PROTO_UDP || dst->family != NET_AF_INET6 ||
            dst->local_port != dst_port) continue;
        udp_deliver_to_pcb_locked(dst, 0, src_ip6, pcb->local_port,
                                  (const uint8_t *)buf, len);
        hit_dst = dst;
        delivered = 1;
        break;
      }
    }
    spinlock_release_irqrestore(&net_lock, fl);
    if (hit_dst) poll_notify_obj(hit_dst);
    return (int)len;
  }

  uint8_t src_ip6[16];
  if (!ip6_is_zero(pcb->local_ip6) && !ip6_is_loopback(pcb->local_ip6)) {
    net_memcpy(src_ip6, pcb->local_ip6, 16);
  } else {
    ipv6_select_src(dst_ip6, src_ip6);
  }

  uint8_t dest_mac[6];
  if (pcb->mac_cached && ip6_equal(dst_ip6, pcb->remote_ip6)) {
    for (int i = 0; i < 6; i++) dest_mac[i] = pcb->cached_mac[i];
  } else if (!ndp_resolve(dst_ip6, dest_mac)) {
    return -EHOSTUNREACH;
  } else if (ip6_equal(dst_ip6, pcb->remote_ip6)) {
    for (int i = 0; i < 6; i++) pcb->cached_mac[i] = dest_mac[i];
    pcb->mac_cached = 1;
  }

  uint8_t l4[1460];
  struct udp_hdr *udp = (struct udp_hdr *)l4;
  uint8_t *payload = l4 + sizeof(struct udp_hdr);
  udp->src_port = htons(pcb->local_port);
  udp->dst_port = htons(dst_port);
  udp->length = htons((uint16_t)(sizeof(struct udp_hdr) + len));
  udp->checksum = 0;
  if (len > 0) net_memcpy(payload, buf, len);
  udp->checksum = ipv6_checksum(src_ip6, dst_ip6, IP_PROTO_UDP, l4,
                                (uint32_t)(sizeof(struct udp_hdr) + len));
  if (udp->checksum == 0) udp->checksum = 0xFFFF;

  send_ipv6_raw(src_ip6, dst_ip6, IP_PROTO_UDP, 64, dest_mac, l4,
                (uint16_t)(sizeof(struct udp_hdr) + len));
  return (int)len;
}

int net_socket_sendto(struct socket_pcb *pcb, const void *buf, uint32_t len,
                      uint32_t ip_be, uint16_t port_host) {
  if (!pcb || !pcb->in_use) return -EBADF;
  if (pcb->protocol == IP_PROTO_TCP) return net_socket_send(pcb, buf, len);
  if (pcb->local_ip == 0) pcb->local_ip = local_ip;
  if ((port_host == 7777 || pcb->local_port == 7777 || port_host == 2049 || port_host == 111) &&
      pcb->rx_buf_size < SOCKET_RX_BUF_SIZE) {
    (void)net_socket_set_bufsize(pcb, SOCKET_RX_BUF_SIZE, 0);
  }
  return send_udp4_dgram(pcb, buf, len, ip_be, port_host);
}

int net_socket_sendto6(struct socket_pcb *pcb, const void *buf, uint32_t len,
                       const uint8_t ip6[16], uint16_t port_host) {
  if (!pcb || !pcb->in_use || !ip6) return -EINVAL;
  if (pcb->protocol == IP_PROTO_TCP) return net_socket_send(pcb, buf, len);
  if (ip6_is_v4mapped(ip6)) {
    if (pcb->ipv6_v6only) return -ENETUNREACH;
    return send_udp4_dgram(pcb, buf, len, ip6_v4mapped_get(ip6), port_host);
  }
  return send_udp6_dgram(pcb, buf, len, ip6, port_host);
}

int net_socket_send(struct socket_pcb* pcb, const void* buf, uint32_t len) {
  if (!pcb) return -1;
  if (pcb->peer) return net_socket_lo_send(pcb, buf, len);
  if (pcb->local_ip == 0) pcb->local_ip = local_ip;
  if (pcb->protocol == IP_PROTO_TCP) {
    if (len == 0) {
      if (pcb->state != SOCKET_ESTABLISHED && pcb->state != SOCKET_CLOSE_WAIT)
        return -EPIPE;
      return 0;
    }
    if (ensure_tx_buf(pcb) != 0) return -ENOMEM;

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

      uint32_t tsz = pcb->tx_buf_size;
      uint32_t used = pcb->tx_write_seq - pcb->tx_una;
      uint32_t room = (used < tsz) ? (tsz - used) : 0;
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

      net_rx_pump();

      if (pcb->nonblock) {
        fl = spinlock_acquire_irqsave(&net_lock);
        uint32_t used2 = pcb->tx_write_seq - pcb->tx_una;
        if (used2 < pcb->tx_buf_size &&
            (pcb->state == SOCKET_ESTABLISHED || pcb->state == SOCKET_CLOSE_WAIT) &&
            !pcb->tx_shutdown) {
          uint32_t room2 = pcb->tx_buf_size - used2;
          uint32_t chunk2 = len - done;
          if (chunk2 > room2) chunk2 = room2;
          tx_buf_write_locked(pcb, send_ptr + done, chunk2);
          done += chunk2;
          tcp_tx_pump_locked(pcb, 16);
          spinlock_release_irqrestore(&net_lock, fl);
          continue;
        }
        pcb->tx_full = 1;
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
    if ((pcb->remote_port == 7777 || pcb->local_port == 7777 ||
         pcb->remote_port == 2049 || pcb->remote_port == 111) &&
        pcb->rx_buf_size < SOCKET_RX_BUF_SIZE) {
      (void)net_socket_set_bufsize(pcb, SOCKET_RX_BUF_SIZE, 0);
    }
    if (pcb->family == NET_AF_INET6 &&
        (pcb->is_ipv6_wire || ip6_is_loopback(pcb->remote_ip6))) {
      return send_udp6_dgram(pcb, buf, len, pcb->remote_ip6, pcb->remote_port);
    }
    return send_udp4_dgram(pcb, buf, len, pcb->remote_ip, pcb->remote_port);
  }
  return -1;
}

static void net_rx_pump(void) {
#if defined(__x86_64__) && !defined(NET_HOST_TEST)
  extern void virtio_net_poll_rx(void);
  extern volatile int virtio_net_provider_active;
  extern volatile uint32_t nfs_perf_pump_calls, nfs_perf_pump_hits;
  extern volatile uint32_t dbg_poll_rx_pkts;
  extern volatile int nfs_perf_legacy;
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
  if (!pcb->rx_buf || pcb->rx_buf_size == 0) return 0;
  uint32_t sz = pcb->rx_buf_size;
  uint32_t to_read = len < avail ? len : avail;
  uint32_t head_idx = pcb->rx_head % sz;
  uint32_t first = sz - head_idx;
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

  uint64_t start = timer_get_ms();
  while (pcb->rx_head == pcb->rx_tail && !pcb_rx_eof(pcb)) {
    if (!pcb->peer) {
      net_rx_pump();
      if (pcb->rx_head != pcb->rx_tail || pcb_rx_eof(pcb)) break;
    }
#ifndef NET_HOST_TEST
    struct process *cur = current_process();
    if (cur && (cur->abi_flags & PROC_FLAG_LINUX_ABI)) {
      uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
      __atomic_store_n(&pcb->rx_waiter, cur->pid + 1, __ATOMIC_SEQ_CST);
      if (__atomic_load_n(&pcb->rx_head, __ATOMIC_SEQ_CST) ==
              __atomic_load_n(&pcb->rx_tail, __ATOMIC_SEQ_CST) &&
          !pcb_rx_eof(pcb)) {
        if (process_park_ok_locked(cur)) {
          proc_set_deadline_us(cur, timer_get_us() + 10000);
          cur->state = PROC_STATE_BLOCKED;
          spinlock_release_irqrestore(&proc_lock, pf);
          return -2;
        }
        spinlock_release_irqrestore(&proc_lock, pf);
        return -EINTR;
      }
      spinlock_release_irqrestore(&proc_lock, pf);
      continue;
    }
#endif
    if (!pcb->peer && !pcb->accepted && timer_get_ms() - start > 5000) {
      return -1;
    }
    safe_wfi();
  }

  uint64_t flags = spinlock_acquire_irqsave(&net_lock);
  int have_dgram = (pcb->protocol == IP_PROTO_UDP &&
                    pcb->rx_dgram_head != pcb->rx_dgram_tail);
  uint32_t avail = have_dgram
      ? pcb->rx_dgram_len[pcb->rx_dgram_head % SOCKET_RX_DGRAM_MAX]
      : pcb->rx_tail - pcb->rx_head;
  if (avail == 0) {
    spinlock_release_irqrestore(&net_lock, flags);
    return 0;
  }

  uint32_t to_read = rx_buf_read_locked(pcb, (uint8_t*)buf, avail, have_dgram, len);
  const void *wake_peer_tx = NULL;
  if (to_read > 0 && pcb->peer && pcb->peer->tx_full) {
    pcb->peer->tx_full = 0;
    pcb->peer->poll_tx_gen++;
    wake_peer_tx = pcb->peer;
  }
  if (to_read > 0 && !pcb->peer && pcb->protocol == IP_PROTO_TCP &&
      (pcb->state == SOCKET_ESTABLISHED || pcb->state == SOCKET_CLOSE_WAIT) &&
      pcb->mac_cached) {
    send_tcp_segment(pcb, 0x10, NULL, 0);
  }
  spinlock_release_irqrestore(&net_lock, flags);
  if (wake_peer_tx) poll_notify_obj(wake_peer_tx);
  return (int)to_read;
}

int net_socket_recv_peek(struct socket_pcb* pcb, void* buf, uint32_t len, int nonblock) {
  if (!pcb || !pcb->in_use) return -EBADF;
  uint64_t start = timer_get_ms();
  for (;;) {
    if (!pcb->peer) net_rx_pump();
    net_socket_tick(pcb);

    uint64_t flags = spinlock_acquire_irqsave(&net_lock);
    int have_dgram = (pcb->protocol == IP_PROTO_UDP &&
                      pcb->rx_dgram_head != pcb->rx_dgram_tail);
    uint32_t avail = have_dgram
        ? pcb->rx_dgram_len[pcb->rx_dgram_head % SOCKET_RX_DGRAM_MAX]
        : (pcb->rx_tail - pcb->rx_head);
    if (avail > 0 && pcb->rx_buf && pcb->rx_buf_size > 0) {
      uint32_t sz = pcb->rx_buf_size;
      uint32_t to_read = len < avail ? len : avail;
      uint32_t head_idx = pcb->rx_head % sz;
      uint32_t first = sz - head_idx;
      if (to_read > 0 && buf) {
        if (first >= to_read) {
          net_memcpy(buf, (const void *)&pcb->rx_buf[head_idx], to_read);
        } else {
          net_memcpy(buf, (const void *)&pcb->rx_buf[head_idx], first);
          net_memcpy((uint8_t *)buf + first, (const void *)&pcb->rx_buf[0],
                     to_read - first);
        }
      }
      spinlock_release_irqrestore(&net_lock, flags);
      return (int)to_read;
    }
    int cerr = pcb->connect_err;
    int tcp_eof = (pcb->protocol == IP_PROTO_TCP) &&
                  (pcb->rx_shutdown || pcb->state == SOCKET_CLOSE_WAIT ||
                   (pcb->connect_started && pcb->state == SOCKET_CLOSED));
    int tcp_unconn = (pcb->protocol == IP_PROTO_TCP && !pcb->connect_started &&
                      !pcb->peer && pcb->state == SOCKET_CLOSED);
    int is_nb = nonblock || pcb->nonblock;
    spinlock_release_irqrestore(&net_lock, flags);
    if (cerr) return -cerr;
    if (tcp_unconn) return -ENOTCONN;
    if (tcp_eof) return 0;
    if (is_nb) return -EAGAIN;
#ifndef NET_HOST_TEST
    struct process *cur = current_process();
    if (cur && (cur->abi_flags & PROC_FLAG_LINUX_ABI)) {
      uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
      __atomic_store_n(&pcb->rx_waiter, cur->pid + 1, __ATOMIC_SEQ_CST);
      if (__atomic_load_n(&pcb->rx_head, __ATOMIC_SEQ_CST) ==
              __atomic_load_n(&pcb->rx_tail, __ATOMIC_SEQ_CST) &&
          !pcb_rx_eof(pcb)) {
        if (process_park_ok_locked(cur)) {
          proc_set_deadline_us(cur, timer_get_us() + 10000);
          cur->state = PROC_STATE_BLOCKED;
          spinlock_release_irqrestore(&proc_lock, pf);
          return -2;
        }
        spinlock_release_irqrestore(&proc_lock, pf);
        return -EINTR;
      }
      spinlock_release_irqrestore(&proc_lock, pf);
      continue;
    }
#endif
    if (!pcb->peer && !pcb->accepted && timer_get_ms() - start > 5000) {
      return -EAGAIN;
    }
    safe_wfi();
  }
}

int net_socket_recv_timeout(struct socket_pcb* pcb, void* buf, uint32_t len, int timeout_ms) {
  return net_socket_recv_timeout_st(pcb, buf, len, timeout_ms, 0);
}

static uint32_t net_rx_frames(void) {
#if defined(__x86_64__) && !defined(NET_HOST_TEST)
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
#if defined(__x86_64__) && !defined(NET_HOST_TEST)
    {
      extern void vm_arch_tlb_poll(void);
      vm_arch_tlb_poll();
    }
#endif
    if ((int)(timer_get_ms() - start) > timeout_ms) {
      if (st) {
#if defined(__x86_64__) && !defined(NET_HOST_TEST)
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
    return 0;
  }
  uint32_t to_read = rx_buf_read_locked(pcb, (uint8_t*)buf, avail, have_dgram, len);
  const void *wake_peer_tx = NULL;
  if (to_read > 0 && pcb->peer && pcb->peer->tx_full) {
    pcb->peer->tx_full = 0;
    pcb->peer->poll_tx_gen++;
    wake_peer_tx = pcb->peer;
  }
  if (to_read > 0 && !pcb->peer && pcb->protocol == IP_PROTO_TCP &&
      (pcb->state == SOCKET_ESTABLISHED || pcb->state == SOCKET_CLOSE_WAIT) &&
      pcb->mac_cached) {
    send_tcp_segment(pcb, 0x10, NULL, 0);
  }
  spinlock_release_irqrestore(&net_lock, flags);
  if (wake_peer_tx) poll_notify_obj(wake_peer_tx);
  return (int)to_read;
}

void net_socket_close(struct socket_pcb* pcb) {
  if (!pcb) return;
  int waiter = 0;
  struct net_freelist flist = { .count = 0 };

  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  if (!pcb->in_use) {
    spinlock_release_irqrestore(&net_lock, fl);
    return;
  }

  if (pcb->listening) {
    const void *cp_wake[16];
    int ncp_wake = 0;
    pcb->listening = 0;
    pcb->state = SOCKET_CLOSED;
    while (pcb->lo_head != pcb->lo_tail) {
      struct socket_pcb *sp = pcb->lo_q[pcb->lo_head % 16];
      pcb->lo_head++;
      if (sp && sp->in_use) {
        if (sp->peer) {
          struct socket_pcb *cp = sp->peer;
          sp->peer = NULL;
          if (cp->peer == sp) cp->peer = NULL;
          cp->state = SOCKET_CLOSED;
          if (ncp_wake < 16) cp_wake[ncp_wake++] = cp;
        }
        if (sp->protocol == IP_PROTO_TCP && sp->mac_cached &&
            sp->state == SOCKET_ESTABLISHED) {
          if (sp->is_ipv6_wire) {
            send_raw_tcp6_frame(sp->local_ip6, sp->remote_ip6, sp->local_port,
                                sp->remote_port, sp->cached_mac, sp->seq, 0,
                                0x04, 0, NULL, 0, NULL, 0);
          } else {
            send_raw_tcp_frame(sp->local_ip, sp->remote_ip, sp->local_port,
                               sp->remote_port, sp->cached_mac, sp->seq, 0,
                               0x04, 0, NULL, 0, NULL, 0);
          }
        }
        pcb_collect_free_locked(sp, &flist);
        if (flist.count >= NET_FREELIST_CAP - 4) {
          spinlock_release_irqrestore(&net_lock, fl);
          net_freelist_flush(&flist);
          fl = spinlock_acquire_irqsave(&net_lock);
        }
      }
    }
    for (int s = 0; s < NET_MAX_SLABS; s++) {
      if (!pcb_slabs[s].slots || !pcb_slabs[s].used_mask) continue;
      for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
        if (!pcb_slabs[s].slots) break;
        if (!(pcb_slabs[s].used_mask & (1u << k))) continue;
        struct socket_pcb *c = &pcb_slabs[s].slots[k];
        if (c->state == SOCKET_SYN_RCVD && c->parent == pcb) {
          pcb_collect_free_locked(c, &flist);
          if (flist.count >= NET_FREELIST_CAP - 4) {
            spinlock_release_irqrestore(&net_lock, fl);
            net_freelist_flush(&flist);
            fl = spinlock_acquire_irqsave(&net_lock);
          }
        }
      }
    }
    waiter = pcb->lo_waiter;
    pcb->lo_waiter = 0;
    pcb_collect_free_locked(pcb, &flist);
    if (count_active_listeners_locked() == 0) {
      rx_standby_drain_locked(&flist);
      pcb_drain_empty_slabs_locked(&flist);
    }
    spinlock_release_irqrestore(&net_lock, fl);
    net_freelist_flush(&flist);
    if (waiter > 0) process_wakeup(waiter - 1);
    poll_notify_obj(pcb);
    for (int i = 0; i < ncp_wake; i++) poll_notify_obj(cp_wake[i]);
    return;
  }

  if (pcb->peer) {
    struct socket_pcb *p = pcb->peer;
    pcb->peer = NULL;
    if (p->peer == pcb) p->peer = NULL;
    p->state = SOCKET_CLOSED;
    p->poll_rx_gen++;
    p->poll_tx_gen++;
    int prw = __atomic_exchange_n(&p->rx_waiter, 0, __ATOMIC_SEQ_CST);
    int mrw = __atomic_exchange_n(&pcb->rx_waiter, 0, __ATOMIC_SEQ_CST);
    pcb_collect_free_locked(pcb, &flist);
    spinlock_release_irqrestore(&net_lock, fl);
    net_freelist_flush(&flist);
    if (prw > 0) process_wakeup(prw - 1);
    if (mrw > 0) process_wakeup(mrw - 1);
    poll_notify_obj(p);
    poll_notify_obj(pcb);
    return;
  }

  int is_active_tcp = (pcb->protocol == IP_PROTO_TCP && pcb->mac_cached &&
                       (pcb->state == SOCKET_ESTABLISHED ||
                        pcb->state == SOCKET_CLOSE_WAIT ||
                        pcb->state == SOCKET_FIN_WAIT ||
                        pcb->state == SOCKET_LAST_ACK));
  int has_pending_tx = is_active_tcp &&
                       ((int32_t)(pcb->tx_write_seq - pcb->tx_una) > 0);

  if (is_active_tcp) {
    pcb->rx_shutdown = 1;
    pcb->tx_shutdown = 1;
    pcb->fin_pending = 1;
    if (pcb->state == SOCKET_ESTABLISHED) {
      pcb->state = SOCKET_FIN_WAIT;
    } else if (pcb->state == SOCKET_CLOSE_WAIT) {
      pcb->state = SOCKET_LAST_ACK;
    }
    if (has_pending_tx) {
      /* Asynchronous non-blocking drain: keep the PCB & tx_buf alive as an
       * orphan in FIN_WAIT / LAST_ACK so ACKs and periodic TCP ticks finish
       * transmitting all queued bytes, handle retransmits, and emit FIN at
       * tx_write_seq before freeing.  Reclaim rx_buf immediately since no
       * application reader remains. */
      pcb->app_closed = 1;
      pcb->close_ms = timer_get_ms();
      if (pcb->rx_buf_phys && pcb->rx_buf_frames) {
        net_freelist_push(&flist, pcb->rx_buf_phys, pcb->rx_buf_frames);
        pcb->rx_buf = NULL;
        pcb->rx_buf_phys = 0;
        pcb->rx_buf_size = 0;
        pcb->rx_buf_frames = 0;
        pcb->rx_head = 0;
        pcb->rx_tail = 0;
        for (int i = 0; i < TCP_OOO_SLOTS; i++) pcb->ooo[i].valid = 0;
      }
      tcp_tx_pump_locked(pcb, 16);
      tcp_maybe_send_fin_locked(pcb, 0);
      int mrw = __atomic_exchange_n(&pcb->rx_waiter, 0, __ATOMIC_SEQ_CST);
      spinlock_release_irqrestore(&net_lock, fl);
      net_freelist_flush(&flist);
      if (mrw > 0) process_wakeup(mrw - 1);
      poll_notify_obj(pcb);
      return;
    }
    tcp_maybe_send_fin_locked(pcb, 0);
  }

  int mrw = __atomic_exchange_n(&pcb->rx_waiter, 0, __ATOMIC_SEQ_CST);
  pcb_collect_free_locked(pcb, &flist);
  spinlock_release_irqrestore(&net_lock, fl);
  net_freelist_flush(&flist);
  if (mrw > 0) process_wakeup(mrw - 1);
  poll_notify_obj(pcb);
}

/* ============================================================================
 * Bind, Listen, Accept, Getname, Sockopts, Shutdown, Loopback
 * ============================================================================ */

static struct socket_pcb *lo_find_listener(uint16_t port_host) {
  struct socket_pcb *lp = NULL;
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  uint32_t lo_be = htonl(LO_IP_WIRE);
  for (int s = 0; s < NET_MAX_SLABS && !lp; s++) {
    uint32_t m = pcb_slabs[s].used_mask;
    if (!pcb_slabs[s].slots || !m) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!(m & (1u << k))) continue;
      struct socket_pcb *p = &pcb_slabs[s].slots[k];
      if (!p->listening || p->bound_port != port_host) continue;
      if (p->family == NET_AF_INET) {
        if (p->bind_ip == 0 || p->bind_ip == lo_be) {
          lp = p;
          break;
        }
      } else if (p->family == NET_AF_INET6 && !p->ipv6_v6only) {
        if (ip6_is_zero(p->bind_ip6) ||
            (ip6_is_v4mapped(p->bind_ip6) && ip6_v4mapped_get(p->bind_ip6) == lo_be)) {
          lp = p;
          break;
        }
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
  if (port_host != 0) {
    for (int s = 0; s < NET_MAX_SLABS; s++) {
      uint32_t m = pcb_slabs[s].used_mask;
      if (!pcb_slabs[s].slots || !m) continue;
      for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
        if (!(m & (1u << k))) continue;
        struct socket_pcb *o = &pcb_slabs[s].slots[k];
        if (o == pcb || o->protocol != pcb->protocol) continue;
        if (o->bound_port == port_host) {
          if (o->family == NET_AF_INET &&
              (ip_be == 0 || o->bind_ip == 0 || ip_be == o->bind_ip)) {
            spinlock_release_irqrestore(&net_lock, fl);
            return -EADDRINUSE;
          }
          if (o->family == NET_AF_INET6 && !o->ipv6_v6only &&
              (ip6_is_zero(o->bind_ip6) ||
               (ip6_is_v4mapped(o->bind_ip6) &&
                (ip_be == 0 || ip6_v4mapped_get(o->bind_ip6) == ip_be)))) {
            spinlock_release_irqrestore(&net_lock, fl);
            return -EADDRINUSE;
          }
        } else if (!pcb->so_reuseaddr && o->bound_port == 0 &&
                   o->local_port == port_host && o->state != SOCKET_CLOSED) {
          if (ip_be == 0 || o->local_ip == 0 || ip_be == o->local_ip) {
            spinlock_release_irqrestore(&net_lock, fl);
            return -EADDRINUSE;
          }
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
  if (ip_be != 0 && ip_be != lo_be) pcb->local_ip = ip_be;
  spinlock_release_irqrestore(&net_lock, fl);
  return 0;
}

int net_socket_bind6(struct socket_pcb *pcb, const uint8_t ip6[16], uint16_t port_host) {
  if (!pcb || !pcb->in_use || !ip6) return -EINVAL;
  if (pcb->family != NET_AF_INET6) return -EAFNOSUPPORT;
  if (pcb->listening || pcb->bind_ip_set || pcb->bound_port != 0) return -EINVAL;

  if (!ip6_is_zero(ip6) && !ip6_is_loopback(ip6) && !ipv6_is_our_unicast(ip6)) {
    if (ip6_is_v4mapped(ip6)) {
      uint32_t ip4 = ip6_v4mapped_get(ip6);
      uint32_t lo_be = htonl(LO_IP_WIRE);
      if (ip4 != 0 && ip4 != lo_be && (local_ip == 0 || ip4 != local_ip)) {
        return -EADDRNOTAVAIL;
      }
    } else {
      return -EADDRNOTAVAIL;
    }
  }

  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  if (port_host != 0) {
    for (int s = 0; s < NET_MAX_SLABS; s++) {
      uint32_t m = pcb_slabs[s].used_mask;
      if (!pcb_slabs[s].slots || !m) continue;
      for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
        if (!(m & (1u << k))) continue;
        struct socket_pcb *o = &pcb_slabs[s].slots[k];
        if (o == pcb || o->protocol != pcb->protocol) continue;
        if (o->bound_port == port_host) {
          if (o->family == NET_AF_INET6) {
            if (ip6_is_zero(ip6) || ip6_is_zero(o->bind_ip6) ||
                ip6_equal(ip6, o->bind_ip6)) {
              spinlock_release_irqrestore(&net_lock, fl);
              return -EADDRINUSE;
            }
          } else if (!pcb->ipv6_v6only &&
                     (ip6_is_zero(ip6) ||
                      (ip6_is_v4mapped(ip6) &&
                       (o->bind_ip == 0 || o->bind_ip == ip6_v4mapped_get(ip6))))) {
            spinlock_release_irqrestore(&net_lock, fl);
            return -EADDRINUSE;
          }
        }
      }
    }
    pcb->bound_port = port_host;
    pcb->local_port = port_host;
  } else {
    pcb->bound_port = pcb->local_port;
  }
  net_memcpy(pcb->bind_ip6, ip6, 16);
  pcb->bind_ip_set = 1;
  if (!ip6_is_zero(ip6)) net_memcpy(pcb->local_ip6, ip6, 16);
  if (ip6_is_v4mapped(ip6)) pcb->bind_ip = ip6_v4mapped_get(ip6);
  spinlock_release_irqrestore(&net_lock, fl);
  return 0;
}

int net_socket_listen(struct socket_pcb *pcb, int backlog) {
  if (!pcb || !pcb->in_use) return -EBADF;
  if (pcb->protocol != IP_PROTO_TCP) return -EOPNOTSUPP;
  if (!pcb->bound_port) return -EINVAL;
  if (backlog < 1) backlog = 1;
  if (backlog > 16) backlog = 16;

  struct net_freelist flist = { .count = 0 };
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  pcb->lo_backlog = backlog;
  if (!pcb->listening) {
    pcb->listening = 1;
    pcb->state = SOCKET_LISTEN;
    pcb->lo_waiter = 0;
  }
  /* Listeners skip tx_buf and recycle/free their own rx_buf */
  if (pcb->tx_buf_phys && pcb->tx_buf_frames) {
    net_freelist_push(&flist, pcb->tx_buf_phys, pcb->tx_buf_frames);
    pcb->tx_buf = NULL;
    pcb->tx_buf_phys = 0;
    pcb->tx_buf_size = 0;
    pcb->tx_buf_frames = 0;
  }
  if (pcb->rx_buf_phys && pcb->rx_buf_frames) {
    if (pcb->rx_buf_size >= FRAME_SIZE &&
        pcb->rx_buf_size <= NET_DEFAULT_RX_BUF &&
        rx_standby_count < NET_RX_STANDBY_MAX) {
      rx_standby[rx_standby_count].virt = pcb->rx_buf;
      rx_standby[rx_standby_count].phys = pcb->rx_buf_phys;
      rx_standby[rx_standby_count].size = pcb->rx_buf_size;
      rx_standby[rx_standby_count].frames = pcb->rx_buf_frames;
      rx_standby_count++;
    } else {
      net_freelist_push(&flist, pcb->rx_buf_phys, pcb->rx_buf_frames);
    }
    pcb->rx_buf = NULL;
    pcb->rx_buf_phys = 0;
    pcb->rx_buf_size = 0;
    pcb->rx_buf_frames = 0;
  }
  spinlock_release_irqrestore(&net_lock, fl);
  net_freelist_flush(&flist);

  net_listener_ensure_reserves(backlog);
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
  int backlog = lp->lo_backlog ? lp->lo_backlog : 16;
  spinlock_release_irqrestore(&net_lock, fl);

  net_listener_ensure_reserves(backlog);
  if (sp) {
    sp->owner_uid = net_capture_uid();
    if (!sp->peer) {
      (void)ensure_tx_buf(sp);
      if (sp->rx_buf_want && sp->rx_buf_size != sp->rx_buf_want) {
        (void)net_socket_set_bufsize(sp, sp->rx_buf_want, 0);
      }
    }
  }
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

int net_proc_snapshot_inet(int family, int protocol, int skip,
                           struct net_proc_inet_entry *out, int cap,
                           int *total_out) {
  if (total_out) *total_out = 0;
  if (!out && cap > 0) return -EINVAL;
  int total = 0;
  int n = 0;
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  for (int s = 0; s < NET_MAX_SLABS; s++) {
    uint32_t m = pcb_slabs[s].used_mask;
    if (!pcb_slabs[s].slots || !m) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!(m & (1u << k))) continue;
      const struct socket_pcb *p = &pcb_slabs[s].slots[k];
      if (!p->in_use) continue;
      if ((int)p->family != family || p->protocol != protocol) continue;
      if (p->app_closed && p->state == SOCKET_CLOSED) continue;
      int idx = total++;
      if (idx < skip || n >= cap) continue;

      struct net_proc_inet_entry *e = &out[n++];
      memset(e, 0, sizeof(*e));
      e->sock_ino = p->sock_ino;
      e->owner_uid = p->owner_uid;
      e->family = p->family;
      e->protocol = (uint8_t)p->protocol;
      e->state = (uint8_t)p->state;
      e->is_loopback = p->peer ? 1 : 0;
      e->listening = (uint8_t)p->listening;
      e->sk_addr = (uint64_t)(uintptr_t)p;
      e->ref_count = p->app_closed ? 0 : 1;
      e->tx_queue = (p->tx_write_seq >= p->tx_una)
                        ? (p->tx_write_seq - p->tx_una)
                        : 0;
      e->rx_queue = p->listening ? (uint32_t)(p->lo_tail - p->lo_head) : 0;

      uint16_t lp_host = p->bound_port ? p->bound_port : p->local_port;
      if (p->family == NET_AF_INET) {
        if (p->peer) {
          e->local_ip = htonl(LO_IP_WIRE);
          e->remote_ip = htonl(LO_IP_WIRE);
          e->local_port = lp_host;
          e->remote_port = p->remote_port;
        } else if (p->listening) {
          e->local_ip = p->bind_ip_set ? p->bind_ip : 0;
          e->local_port = lp_host;
        } else if (p->state == SOCKET_ESTABLISHED ||
                   p->state == SOCKET_SYN_SENT ||
                   p->state == SOCKET_SYN_RCVD ||
                   p->state == SOCKET_FIN_WAIT ||
                   p->state == SOCKET_CLOSE_WAIT ||
                   p->state == SOCKET_LAST_ACK) {
          e->local_ip = p->bind_ip_set ? p->bind_ip
                                       : (p->local_ip ? p->local_ip : local_ip);
          e->remote_ip = p->remote_ip;
          e->local_port = lp_host;
          e->remote_port = p->remote_port;
        } else {
          e->local_ip = p->bind_ip_set ? p->bind_ip : 0;
          e->local_port = (p->bound_port || p->bind_ip_set) ? lp_host : 0;
          if (p->protocol == IP_PROTO_UDP) {
            e->remote_ip = p->remote_ip;
            e->remote_port = p->remote_port;
          }
        }
      } else {
        int active6 = (p->peer || p->listening || p->bound_port ||
                       p->bind_ip_set || !ip6_is_zero(p->local_ip6) ||
                       p->state == SOCKET_ESTABLISHED ||
                       p->state == SOCKET_SYN_SENT ||
                       p->state == SOCKET_SYN_RCVD ||
                       p->state == SOCKET_FIN_WAIT ||
                       p->state == SOCKET_CLOSE_WAIT ||
                       p->state == SOCKET_LAST_ACK);
        e->local_port = active6 ? lp_host : 0;
        if (!ip6_is_zero(p->local_ip6)) {
          net_memcpy(e->local_ip6, p->local_ip6, 16);
        } else if (p->bind_ip_set) {
          net_memcpy(e->local_ip6, p->bind_ip6, 16);
        } else if (p->peer) {
          e->local_ip6[15] = 1;
        }
        if (p->peer || p->state == SOCKET_ESTABLISHED ||
            p->state == SOCKET_SYN_SENT || p->state == SOCKET_SYN_RCVD ||
            p->state == SOCKET_FIN_WAIT || p->state == SOCKET_CLOSE_WAIT ||
            p->state == SOCKET_LAST_ACK) {
          e->remote_port = p->remote_port;
          if (!ip6_is_zero(p->remote_ip6)) {
            net_memcpy(e->remote_ip6, p->remote_ip6, 16);
          } else if (p->remote_ip != 0) {
            ip6_make_v4mapped(p->remote_ip, e->remote_ip6);
          } else if (p->peer) {
            e->remote_ip6[15] = 1;
          }
        }
      }
    }
  }
  spinlock_release_irqrestore(&net_lock, fl);
  if (total_out) *total_out = total;
  return n;
}

void net_proc_get_counts(struct net_proc_counts *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  for (int s = 0; s < NET_MAX_SLABS; s++) {
    uint32_t m = pcb_slabs[s].used_mask;
    if (!pcb_slabs[s].slots || !m) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!(m & (1u << k))) continue;
      const struct socket_pcb *p = &pcb_slabs[s].slots[k];
      if (!p->in_use) continue;
      if (p->app_closed && p->state == SOCKET_CLOSED) continue;
      if (p->family == NET_AF_INET) {
        if (p->protocol == IP_PROTO_TCP) out->tcp4_inuse++;
        else if (p->protocol == IP_PROTO_UDP) out->udp4_inuse++;
      } else if (p->family == NET_AF_INET6) {
        if (p->protocol == IP_PROTO_TCP) out->tcp6_inuse++;
        else if (p->protocol == IP_PROTO_UDP) out->udp6_inuse++;
      }
    }
  }
  spinlock_release_irqrestore(&net_lock, fl);
}

int net_socket_getname6(struct socket_pcb *pcb, int peer, uint8_t sa6_out[28]) {
  if (!pcb || !pcb->in_use) return -EBADF;
  if (!sa6_out) return -EFAULT;
  memset(sa6_out, 0, 28);
  sa6_out[0] = NET_AF_INET6;
  sa6_out[1] = 0;

  uint8_t ip6[16];
  memset(ip6, 0, 16);
  uint16_t port_host = 0;

  if (peer) {
    if (!pcb->peer && pcb->state != SOCKET_ESTABLISHED &&
        pcb->state != SOCKET_CLOSE_WAIT && pcb->state != SOCKET_FIN_WAIT &&
        pcb->state != SOCKET_LAST_ACK) {
      return -ENOTCONN;
    }
    port_host = pcb->remote_port;
    if (!ip6_is_zero(pcb->remote_ip6)) {
      net_memcpy(ip6, pcb->remote_ip6, 16);
    } else if (pcb->remote_ip != 0) {
      ip6_make_v4mapped(pcb->remote_ip, ip6);
    } else if (pcb->peer) {
      ip6[15] = 1;
    }
  } else {
    port_host = pcb->bound_port ? pcb->bound_port : pcb->local_port;
    if (!ip6_is_zero(pcb->local_ip6)) {
      net_memcpy(ip6, pcb->local_ip6, 16);
    } else if (pcb->bind_ip_set) {
      net_memcpy(ip6, pcb->bind_ip6, 16);
    } else if (!pcb->bound_port) {
      port_host = 0;
    }
  }

  sa6_out[2] = (uint8_t)(port_host >> 8);
  sa6_out[3] = (uint8_t)(port_host & 0xFF);
  net_memcpy(sa6_out + 8, ip6, 16);
  return 0;
}

int net_socket_setsockopt(struct socket_pcb *pcb, int level, int optname,
                          const void *val, int len) {
  if (!pcb || !pcb->in_use) return -EBADF;
  if (level == NET_IPPROTO_TCP) {
    if (pcb->protocol != IP_PROTO_TCP) return -ENOPROTOOPT;
    if (optname == NET_TCP_CONGESTION) {
      if (!val || len <= 0) return -EINVAL;
      char name[16];
      int n = len < 15 ? len : 15;
      net_memcpy(name, val, (uint32_t)n);
      name[n] = '\0';
      if (net_streq(name, "cubic")) {
        pcb->cc_algo = TCP_CC_CUBIC;
        return 0;
      }
      if (net_streq(name, "reno")) {
        pcb->cc_algo = TCP_CC_RENO;
        return 0;
      }
      return -ENOENT;
    }
    int v = 0;
    if (val && len >= (int)sizeof(int)) net_memcpy(&v, val, sizeof(int));
    switch (optname) {
    case NET_TCP_NODELAY:
      if (!val || len < (int)sizeof(int)) return -EINVAL;
      pcb->tcp_nodelay = (v != 0) ? 1 : 0;
      return 0;
    case NET_TCP_MAXSEG:
      return 0;
    case NET_TCP_KEEPIDLE:
      if (!val || len < (int)sizeof(int) || v < 1) return -EINVAL;
      pcb->tcp_keepidle_s = (uint32_t)v;
      return 0;
    case NET_TCP_KEEPINTVL:
      if (!val || len < (int)sizeof(int) || v < 1) return -EINVAL;
      pcb->tcp_keepintvl_s = (uint32_t)v;
      return 0;
    case NET_TCP_KEEPCNT:
      if (!val || len < (int)sizeof(int) || v < 1) return -EINVAL;
      pcb->tcp_keepcnt = (uint32_t)v;
      return 0;
    case NET_TCP_USER_TIMEOUT:
      if (!val || len < (int)sizeof(int) || v < 0) return -EINVAL;
      pcb->tcp_user_timeout_ms = (uint32_t)v;
      return 0;
    default:
      return -ENOPROTOOPT;
    }
  }
  if (level == NET_IPPROTO_IPV6) {
    if (pcb->family != NET_AF_INET6) return -ENOPROTOOPT;
    if (optname == NET_IPV6_V6ONLY) {
      if (!val || len < (int)sizeof(int)) return -EINVAL;
      int v = 0;
      net_memcpy(&v, val, sizeof(int));
      pcb->ipv6_v6only = (v != 0) ? 1 : 0;
      return 0;
    }
    if (optname == NET_IPV6_RECVERR) {
      if (!val || len < (int)sizeof(int)) return -EINVAL;
      int v = 0;
      net_memcpy(&v, val, sizeof(int));
      pcb->ip_recverr = (v != 0) ? 1 : 0;
      return 0;
    }
    return -ENOPROTOOPT;
  }
  if (level == NET_IPPROTO_IP) {
    if (optname == NET_IP_RECVERR) {
      if (!val || len < (int)sizeof(int)) return -EINVAL;
      int v = 0;
      net_memcpy(&v, val, sizeof(int));
      pcb->ip_recverr = (v != 0) ? 1 : 0;
      return 0;
    }
    return 0;
  }
  if (level != NET_SOL_SOCKET) return -ENOPROTOOPT;

  if (optname == NET_SO_LINGER) {
    if (len < 8) return -EINVAL;
    return 0;
  }
  if (optname == NET_SO_ATTACH_FILTER) {
    if (!val || len < 8) return -EINVAL;
    return 0;
  }
  if (optname == NET_SO_DETACH_FILTER) {
    return 0;
  }
  if (!val || len < (int)sizeof(int)) {
    if (optname == NET_SO_SNDBUF || optname == NET_SO_RCVBUF ||
        optname == NET_SO_SNDBUFFORCE || optname == NET_SO_RCVBUFFORCE ||
        optname == NET_SO_PRIORITY ||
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
  case NET_SO_PRIORITY:
    pcb->so_priority = v;
    return 0;
  case NET_SO_KEEPALIVE:
    pcb->so_keepalive = (v != 0) ? 1 : 0;
    if (pcb->so_keepalive) {
      if (pcb->tcp_last_rx_ms == 0) pcb->tcp_last_rx_ms = timer_get_ms();
      pcb->tcp_ka_probes = 0;
    }
    return 0;
  case NET_SO_SNDBUF:
  case NET_SO_SNDBUFFORCE: {
    uint32_t req = v <= 0 ? NET_MIN_SOCK_BUF : (uint32_t)v;
    return net_socket_set_bufsize(pcb, 0, req);
  }
  case NET_SO_RCVBUF:
  case NET_SO_RCVBUFFORCE: {
    uint32_t req = v <= 0 ? NET_MIN_SOCK_BUF : (uint32_t)v;
    return net_socket_set_bufsize(pcb, req, 0);
  }
  default:
    return -ENOPROTOOPT;
  }
}

int net_socket_getsockopt(struct socket_pcb *pcb, int level, int optname,
                          void *val, int *len) {
  if (!pcb || !pcb->in_use) return -EBADF;
  if (!val || !len) return -EFAULT;
  if (*len < 0) return -EINVAL;

  if (level == NET_IPPROTO_TCP) {
    if (pcb->protocol != IP_PROTO_TCP) return -ENOPROTOOPT;
    if (optname == NET_TCP_CONGESTION) {
      const char *name = (pcb->cc_algo == TCP_CC_RENO) ? "reno" : "cubic";
      int n = 0;
      while (name[n]) n++;
      int copy = (n + 1 < *len) ? (n + 1) : *len;
      if (copy > 0) net_memcpy(val, name, (uint32_t)copy);
      *len = copy;
      return 0;
    }
    if (*len < (int)sizeof(int)) return -EINVAL;
    int v = 0;
    switch (optname) {
    case NET_TCP_NODELAY:
      v = pcb->tcp_nodelay ? 1 : 0;
      break;
    case NET_TCP_MAXSEG:
      v = (int)tcp_pcb_mss(pcb);
      break;
    case NET_TCP_KEEPIDLE:
      v = (int)(pcb->tcp_keepidle_s ? pcb->tcp_keepidle_s : 7200u);
      break;
    case NET_TCP_KEEPINTVL:
      v = (int)(pcb->tcp_keepintvl_s ? pcb->tcp_keepintvl_s : 75u);
      break;
    case NET_TCP_KEEPCNT:
      v = (int)(pcb->tcp_keepcnt ? pcb->tcp_keepcnt : 9u);
      break;
    case NET_TCP_USER_TIMEOUT:
      v = (int)pcb->tcp_user_timeout_ms;
      break;
    default:
      return -ENOPROTOOPT;
    }
    net_memcpy(val, &v, sizeof(int));
    *len = (int)sizeof(int);
    return 0;
  }

  if (level == NET_IPPROTO_IPV6) {
    if (pcb->family != NET_AF_INET6) return -ENOPROTOOPT;
    if (*len < (int)sizeof(int)) return -EINVAL;
    if (optname == NET_IPV6_V6ONLY) {
      int v = pcb->ipv6_v6only ? 1 : 0;
      net_memcpy(val, &v, sizeof(int));
      *len = (int)sizeof(int);
      return 0;
    }
    if (optname == NET_IPV6_RECVERR) {
      int v = pcb->ip_recverr ? 1 : 0;
      net_memcpy(val, &v, sizeof(int));
      *len = (int)sizeof(int);
      return 0;
    }
    return -ENOPROTOOPT;
  }

  if (level == NET_IPPROTO_IP) {
    if (*len < (int)sizeof(int)) return -EINVAL;
    if (optname == NET_IP_RECVERR) {
      int v = pcb->ip_recverr ? 1 : 0;
      net_memcpy(val, &v, sizeof(int));
      *len = (int)sizeof(int);
      return 0;
    }
    return -ENOPROTOOPT;
  }

  if (level != NET_SOL_SOCKET) return -ENOPROTOOPT;
  if (*len < (int)sizeof(int)) return -EINVAL;

  int v = 0;
  switch (optname) {
  case NET_SO_ERROR:
    v = net_socket_error(pcb);
    pcb->connect_err = 0;
    break;
  case NET_SO_TYPE:
    v = (pcb->protocol == IP_PROTO_TCP) ? NET_SOCK_STREAM : NET_SOCK_DGRAM;
    break;
  case NET_SO_DOMAIN:
    v = pcb->family ? (int)pcb->family : NET_AF_INET;
    break;
  case NET_SO_REUSEADDR:
    v = pcb->so_reuseaddr ? 1 : 0;
    break;
  case NET_SO_REUSEPORT:
    v = pcb->so_reuseport ? 1 : 0;
    break;
  case NET_SO_PRIORITY:
    v = pcb->so_priority;
    break;
  case NET_SO_KEEPALIVE:
    v = pcb->so_keepalive ? 1 : 0;
    break;
  case NET_SO_ACCEPTCONN:
    v = pcb->listening ? 1 : 0;
    break;
  case NET_SO_SNDBUF:
    v = pcb->tx_buf_size ? (int)pcb->tx_buf_size : (int)pcb->tx_buf_want;
    break;
  case NET_SO_RCVBUF:
    v = pcb->rx_buf_size ? (int)pcb->rx_buf_size : (int)pcb->rx_buf_want;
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
      struct net_freelist flist = { .count = 0 };
      pcb->listening = 0;
      pcb->state = SOCKET_CLOSED;
      waiter = pcb->lo_waiter;
      pcb->lo_waiter = 0;
      if (count_active_listeners_locked() == 0) {
        rx_standby_drain_locked(&flist);
        pcb_drain_empty_slabs_locked(&flist);
      }
      spinlock_release_irqrestore(&net_lock, fl);
      net_freelist_flush(&flist);
      if (waiter > 0) process_wakeup(waiter - 1);
      poll_notify_obj(pcb);
      return 0;
    }
    spinlock_release_irqrestore(&net_lock, fl);
    return -ENOTCONN;
  }

  if (pcb->state != SOCKET_ESTABLISHED && pcb->state != SOCKET_CLOSE_WAIT &&
      pcb->state != SOCKET_FIN_WAIT && pcb->state != SOCKET_LAST_ACK) {
    spinlock_release_irqrestore(&net_lock, fl);
    return -ENOTCONN;
  }

  if (how == 0 || how == 2) {
    pcb->rx_shutdown = 1;
    if (pcb->peer) pcb->peer->tx_shutdown = 1;
  }
  if (how == 1 || how == 2) {
    if (!pcb->tx_shutdown) {
      pcb->tx_shutdown = 1;
      if (pcb->peer) {
        pcb->peer->rx_shutdown = 1;
        if (pcb->peer->state == SOCKET_ESTABLISHED) {
          pcb->peer->state = SOCKET_CLOSE_WAIT;
        } else if (pcb->peer->tx_shutdown) {
          pcb->peer->state = SOCKET_CLOSED;
        }
        pcb->peer->poll_rx_gen++;
      } else if (pcb->protocol == IP_PROTO_TCP) {
        pcb->fin_pending = 1;
        if (pcb->state == SOCKET_ESTABLISHED) {
          pcb->state = SOCKET_FIN_WAIT;
        } else if (pcb->state == SOCKET_CLOSE_WAIT) {
          pcb->state = SOCKET_LAST_ACK;
        }
        if (pcb->mac_cached) {
          tcp_tx_pump_locked(pcb, 16);
          tcp_maybe_send_fin_locked(pcb, 0);
        }
      }
    }
  }
  const void *peer_wake = pcb->peer;
  int rw1 = __atomic_exchange_n(&pcb->rx_waiter, 0, __ATOMIC_SEQ_CST);
  int rw2 = pcb->peer ? __atomic_exchange_n(&pcb->peer->rx_waiter, 0, __ATOMIC_SEQ_CST) : 0;
  spinlock_release_irqrestore(&net_lock, fl);

  if (rw1 > 0) process_wakeup(rw1 - 1);
  if (rw2 > 0) process_wakeup(rw2 - 1);
  poll_notify_obj(pcb);
  if (peer_wake) poll_notify_obj(peer_wake);
  return 0;
}

int net_socket_peer_shut_wr(struct socket_pcb *pcb) {
  if (!pcb || pcb->protocol != IP_PROTO_TCP) return 0;
  return pcb->rx_shutdown ||
         pcb->state == SOCKET_CLOSE_WAIT ||
         pcb->state == SOCKET_LAST_ACK ||
         (pcb->connect_started && pcb->state == SOCKET_CLOSED);
}

void net_socket_edge_gen(struct socket_pcb *pcb, uint32_t *rx_gen,
                         uint32_t *tx_gen) {
  if (!pcb) {
    if (rx_gen) *rx_gen = 0;
    if (tx_gen) *tx_gen = 0;
    return;
  }
  if (rx_gen) {
    *rx_gen = __atomic_load_n(&pcb->rx_tail, __ATOMIC_ACQUIRE) +
              __atomic_load_n(&pcb->lo_tail, __ATOMIC_ACQUIRE) +
              __atomic_load_n(&pcb->poll_rx_gen, __ATOMIC_ACQUIRE);
  }
  if (tx_gen) {
    *tx_gen = __atomic_load_n(&pcb->poll_tx_gen, __ATOMIC_ACQUIRE);
  }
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
  if (ip_host != LO_IP_WIRE) return 0;
  uint16_t port_host = (uint16_t)((port_be >> 8) | (port_be << 8));

  struct socket_pcb *lp = lo_find_listener(port_host);
  if (!lp) return -ECONNREFUSED;

  struct socket_pcb *sp = net_socket_create_family(lp->family, IP_PROTO_TCP);
  if (!sp) return -ENFILE;

  sp->remote_ip = ip_be;
  sp->remote_port = pcb->local_port;
  sp->local_ip = ip_be;
  sp->local_port = port_host;
  if (sp->family == NET_AF_INET6) {
    ip6_make_v4mapped(sp->local_ip, sp->local_ip6);
    ip6_make_v4mapped(sp->remote_ip, sp->remote_ip6);
  }
  sp->state = SOCKET_ESTABLISHED;
  sp->connect_started = 1;
  sp->accepted = 1;
  sp->owner_uid = lp->owner_uid;
  pcb->state = SOCKET_ESTABLISHED;
  pcb->connect_started = 1;
  pcb->remote_ip = ip_be;
  pcb->remote_port = port_host;
  sp->peer = pcb;
  pcb->peer = sp;

  struct net_freelist flist = { .count = 0 };
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  int used = lp->lo_tail - lp->lo_head;
  if (!lp->in_use || !lp->listening ||
      used >= (lp->lo_backlog ? lp->lo_backlog : 16) || used >= 16) {
    sp->peer = NULL;
    pcb->peer = NULL;
    pcb_collect_free_locked(sp, &flist);
    pcb->state = SOCKET_CLOSED;
    spinlock_release_irqrestore(&net_lock, fl);
    net_freelist_flush(&flist);
    return -ECONNREFUSED;
  }
  lp->lo_q[lp->lo_tail % 16] = sp;
  lp->lo_tail++;
  int waiter = lp->lo_waiter;
  lp->lo_waiter = 0;
  spinlock_release_irqrestore(&net_lock, fl);
  if (waiter > 0) process_wakeup(waiter - 1);
  poll_notify_obj(lp);
  return 1;
}

int net_socket_accept_lo(struct socket_pcb *lp, struct socket_pcb **out) {
  return net_socket_accept(lp, out);
}

int net_socket_lo_send(struct socket_pcb *pcb, const void *buf, uint32_t len) {
  struct socket_pcb *p = pcb ? pcb->peer : NULL;
  if (!p) return -1;
  if (pcb->tx_shutdown) return -EPIPE;
  const uint8_t *s = (const uint8_t *)buf;
  uint32_t done = 0;
  while (done < len) {
    uint64_t fl = spinlock_acquire_irqsave(&net_lock);
    if (!pcb->peer || p->state == SOCKET_CLOSED || p->rx_shutdown ||
        !p->rx_buf || p->rx_buf_size == 0) {
      spinlock_release_irqrestore(&net_lock, fl);
      return done ? (int)done : -1;
    }
    uint32_t sz = p->rx_buf_size;
    uint32_t used = p->rx_tail - p->rx_head;
    uint32_t room = used < sz ? sz - used : 0;
    if (room == 0) {
      pcb->tx_full = 1;
      spinlock_release_irqrestore(&net_lock, fl);
      if (pcb->nonblock) return done ? (int)done : -EAGAIN;
      safe_wfi();
      continue;
    }
    uint32_t n = (len - done) < room ? (len - done) : room;
    uint32_t tail_idx = p->rx_tail % sz;
    uint32_t first = sz - tail_idx;
    if (first >= n) {
      net_memcpy((void *)&p->rx_buf[tail_idx], s + done, n);
    } else {
      net_memcpy((void *)&p->rx_buf[tail_idx], s + done, first);
      net_memcpy((void *)&p->rx_buf[0], s + done + first, n - first);
    }
    p->rx_tail += n;
    int prw = __atomic_exchange_n(&p->rx_waiter, 0, __ATOMIC_SEQ_CST);
    spinlock_release_irqrestore(&net_lock, fl);
    if (prw > 0) process_wakeup(prw - 1);
    poll_notify_obj(p);
    done += n;
  }
  return (int)done;
}

#if defined(KERNEL_MODE_UNIT_TEST) || defined(NET_HOST_TEST)
uint32_t net_test_syn_rcvd_seq(uint16_t local_port, uint16_t remote_port) {
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  uint32_t seq = 0;
  for (int s = 0; s < NET_MAX_SLABS && seq == 0; s++) {
    uint32_t m = pcb_slabs[s].used_mask;
    if (!pcb_slabs[s].slots || !m) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!(m & (1u << k))) continue;
      struct socket_pcb *p = &pcb_slabs[s].slots[k];
      if (p->state == SOCKET_SYN_RCVD && p->local_port == local_port &&
          p->remote_port == remote_port) {
        seq = p->seq;
        break;
      }
    }
  }
  spinlock_release_irqrestore(&net_lock, fl);
  return seq;
}

int net_test_rx_standby_count(void) {
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  int n = rx_standby_count;
  spinlock_release_irqrestore(&net_lock, fl);
  return n;
}

int net_test_free_slab_slots(void) {
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  int n = pcb_count_free_slots_locked();
  spinlock_release_irqrestore(&net_lock, fl);
  return n;
}

void net_test_expire_syn_rcvd(uint16_t local_port, uint64_t age_ms) {
  uint64_t now = timer_get_ms();
  uint64_t fl = spinlock_acquire_irqsave(&net_lock);
  for (int s = 0; s < NET_MAX_SLABS; s++) {
    uint32_t m = pcb_slabs[s].used_mask;
    if (!pcb_slabs[s].slots || !m) continue;
    for (int k = 0; k < NET_SLAB_CHUNK_SLOTS; k++) {
      if (!(m & (1u << k))) continue;
      struct socket_pcb *p = &pcb_slabs[s].slots[k];
      if (p->state == SOCKET_SYN_RCVD && p->local_port == local_port) {
        p->syn_last_ms = (now > age_ms) ? (now - age_ms) : 0;
      }
    }
  }
  spinlock_release_irqrestore(&net_lock, fl);
}
#endif
