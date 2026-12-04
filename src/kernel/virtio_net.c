#include "virtio_net.h"
#include "lock.h"
#include "process.h"
#include "arch/cpu.h"
#include "kmem.h"

/* H7-fault (docs/cp-fault.md §3): RX backlog and TX ring counters for the
   NFS stall rows; defined on both arches (nfs.c prints them), counted by the
   x86_64 PCI driver below. */
volatile uint32_t virtio_net_rx_backlog_max, virtio_net_rx_ring_full;
volatile uint32_t virtio_net_tx_waits, virtio_net_tx_drops, virtio_net_tx_wait_max_us;
volatile uint32_t virtio_net_rx_reuse_risk;
/* H7-fault round 2: test kernels can stall an RX reader on purpose (nfs.c's
   ".cp-nfs-inject.rxstall.<us>"): every 32nd frame, the CPU that took it
   spins <us> after handing its descriptor back and before reading it -- the
   shape of a vCPU the host deschedules mid-copy. */
volatile uint32_t virtio_net_inj_rxstall_us;

#ifdef __x86_64__
#define NUM_RX_BUFFERS 512
#else
#define NUM_RX_BUFFERS 8
#endif
#define RX_BUFFER_SIZE 2048

struct virtq_desc {
  uint64_t addr;
  uint32_t len;
  uint16_t flags;
  uint16_t next;
} __attribute__((packed));

struct virtq_used_elem {
  uint32_t id;
  uint32_t len;
} __attribute__((packed));

#ifdef __x86_64__

#include "net.h"

extern void uart_puts(const char* s);
extern void print_int(int val);
extern void uart_print_hex(uint64_t val);

// Legacy VirtIO PCI Offsets
#define VIRTIO_PCI_HOST_FEATURES  0x00 // 32-bit R
#define VIRTIO_PCI_GUEST_FEATURES 0x04 // 32-bit RW
#define VIRTIO_PCI_QUEUE_PFN      0x08 // 32-bit RW
#define VIRTIO_PCI_QUEUE_NUM      0x0C // 16-bit R
#define VIRTIO_PCI_QUEUE_SEL      0x0E // 16-bit RW
#define VIRTIO_PCI_QUEUE_NOTIFY   0x10 // 16-bit RW
#define VIRTIO_PCI_STATUS         0x12 // 8-bit RW
#define VIRTIO_PCI_ISR            0x13 // 8-bit R
#define VIRTIO_PCI_CONFIG_OFF     0x14 // Config space (MAC)

// PCI specific VirtIO 256-Descriptor rings
struct virtq_avail_pci {
  uint16_t flags;
  uint16_t idx;
  uint16_t ring[256];
  uint16_t used_event;
} __attribute__((packed));

struct virtq_used_pci {
  uint16_t flags;
  uint16_t idx;
  struct virtq_used_elem ring[256];
  uint16_t avail_event;
} __attribute__((packed));

struct virtq_pci {
  struct virtq_desc desc[256];
  struct virtq_avail_pci avail;
  uint8_t padding[8192 - (4096 + sizeof(struct virtq_avail_pci))];
  struct virtq_used_pci used;
} __attribute__((packed)) __attribute__((aligned(4096)));

// PCI specific VirtIO 1024-Descriptor rings for RX
struct virtq_avail_pci_1024 {
  uint16_t flags;
  uint16_t idx;
  uint16_t ring[1024];
  uint16_t used_event;
} __attribute__((packed));

struct virtq_used_pci_1024 {
  uint16_t flags;
  uint16_t idx;
  struct virtq_used_elem ring[1024];
  uint16_t avail_event;
} __attribute__((packed));

struct virtq_pci_1024 {
  struct virtq_desc desc[1024];
  struct virtq_avail_pci_1024 avail;
  uint8_t padding[20480 - (16384 + sizeof(struct virtq_avail_pci_1024))];
  struct virtq_used_pci_1024 used;
} __attribute__((packed)) __attribute__((aligned(4096)));

struct virtio_net_hdr {
  uint8_t flags;
  uint8_t gso_type;
  uint16_t hdr_len;
  uint16_t gso_size;
  uint16_t csum_start;
  uint16_t csum_offset;
} __attribute__((packed));

static spinlock_t net_lock;
static spinlock_t net_tx_lock;
int virtio_net_irq = -1;
static uint8_t local_mac[6];
static uint16_t io_base = 0;
static volatile int net_rx_ready = 0;

// Debug counters for diagnosing network issues
volatile uint32_t dbg_handle_irq_calls = 0;
volatile uint32_t dbg_handle_irq_isr_nonzero = 0;
volatile uint32_t dbg_handle_irq_pkts = 0;
volatile uint32_t dbg_poll_rx_pkts = 0;

static struct virtq_pci rx_vq_256 __attribute__((aligned(4096)));
static struct virtq_pci_1024 rx_vq_1024 __attribute__((aligned(4096)));
static struct virtq_pci tx_vq_256 __attribute__((aligned(4096)));
static struct virtq_pci_1024 tx_vq_1024 __attribute__((aligned(4096)));

static struct virtq_desc* rx_desc = 0;
static volatile uint16_t* rx_avail_idx = 0;
static volatile uint16_t* rx_avail_ring = 0;
static volatile uint16_t* rx_used_idx = 0;
static volatile struct virtq_used_elem* rx_used_ring = 0;
static uint64_t rx_vq_phys = 0;
static uint16_t rx_qsize = 256;

static struct virtq_desc* tx_desc = 0;
static volatile uint16_t* tx_avail_flags = 0;
static volatile uint16_t* tx_avail_idx = 0;
static volatile uint16_t* tx_avail_ring = 0;
static volatile uint16_t* tx_used_flags = 0;
static volatile uint16_t* tx_used_idx = 0;
static uint64_t tx_vq_phys = 0;
static uint16_t tx_qsize_active = 256;

static uint8_t rx_buffers[NUM_RX_BUFFERS][RX_BUFFER_SIZE] __attribute__((aligned(4096)));
static struct virtio_net_hdr rx_hdrs[NUM_RX_BUFFERS] __attribute__((aligned(4096)));
static struct virtio_net_hdr tx_hdr __attribute__((aligned(4096)));

// Async TX buffer pool — sized to match the full 256-descriptor TX ring
// (128 header+payload descriptor pairs) for sustained >= 150 Mbps bursts.
#define NUM_TX_SLOTS 128
#define TX_BUF_SIZE 1536
static struct virtio_net_hdr tx_hdrs[NUM_TX_SLOTS] __attribute__((aligned(64)));
static uint8_t tx_buffers[NUM_TX_SLOTS][TX_BUF_SIZE] __attribute__((aligned(64)));
static uint16_t tx_submit_idx = 0;  // Next slot to submit
static uint16_t tx_slots_active = NUM_TX_SLOTS;

static uint16_t rx_ack_used_idx = 0;
static uint16_t tx_ack_used_idx = 0;

// Exported for RDMA STATS diagnostics
volatile uint16_t dbg_rx_ack_used_idx = 0;
volatile uint16_t dbg_rx_used_idx = 0;

static inline void outb(uint16_t port, uint8_t val) {
  __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint8_t inb(uint16_t port) {
  uint8_t ret;
  __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
  return ret;
}
static inline void outw(uint16_t port, uint16_t val) {
  __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint16_t inw(uint16_t port) {
  uint16_t ret;
  __asm__ volatile("inw %1, %0" : "=a"(ret) : "Nd"(port));
  return ret;
}
static inline void outl(uint16_t port, uint32_t val) {
  __asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint32_t inl(uint16_t port) {
  uint32_t ret;
  __asm__ volatile("inl %1, %0" : "=a"(ret) : "Nd"(port));
  return ret;
}

static uint32_t pci_read_config(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
  uint32_t address = ((uint32_t)1 << 31) |
                     ((uint32_t)bus << 16) |
                     ((uint32_t)slot << 11) |
                     ((uint32_t)func << 8) |
                     (offset & 0xFC);
  outl(0x0CF8, address);
  return inl(0x0CFC);
}

static void pci_write_config(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val) {
  uint32_t address = ((uint32_t)1 << 31) |
                     ((uint32_t)bus << 16) |
                     ((uint32_t)slot << 11) |
                     ((uint32_t)func << 8) |
                     (offset & 0xFC);
  outl(0x0CF8, address);
  outl(0x0CFC, val);
}

void virtio_net_get_mac(uint8_t *mac) {
  for (int i = 0; i < 6; i++) mac[i] = local_mac[i];
}

int virtio_net_init(void) {
  spinlock_init(&net_lock);
  spinlock_init(&net_tx_lock);

  // Scan PCI bus for Legacy VirtIO Network device (Vendor 0x1AF4, Device 0x1000)
  int found = 0;
  uint8_t net_bus = 0, net_slot = 0;
  for (uint32_t bus = 0; bus < 256; bus++) {
    for (uint32_t slot = 0; slot < 32; slot++) {
      uint32_t id = pci_read_config(bus, slot, 0, 0);
      if ((id & 0xFFFF) != 0xFFFF) {
        uint16_t vendor = id & 0xFFFF;
        uint16_t device = (id >> 16) & 0xFFFF;
        if (vendor == 0x1AF4 && device == 0x1000) {
          net_bus = bus;
          net_slot = slot;
          found = 1;
          break;
        }
      }
    }
    if (found) break;
  }

  if (!found) {
    uart_puts("[VIRTIO_NET] Legacy VirtIO network device not found!\n");
    return -1;
  }

  // Read BAR0 (I/O Port Base)
  uint32_t bar0 = pci_read_config(net_bus, net_slot, 0, 0x10);
  if (!(bar0 & 1)) {
    uart_puts("[VIRTIO_NET] Error: BAR0 is not I/O space!\n");
    return -1;
  }
  io_base = bar0 & ~1;

  // Read PCI Interrupt Line (offset 0x3C)
  uint32_t intr = pci_read_config(net_bus, net_slot, 0, 0x3C);
  uint8_t irq_line = intr & 0xFF;
  virtio_net_irq = 32 + irq_line;

  uart_puts("[VIRTIO_NET] PCI Interrupt Line: ");
  print_int(irq_line);
  uart_puts(" (Vector: ");
  print_int(virtio_net_irq);
  uart_puts(")\n");

  // Enable PCI Bus Mastering and I/O Space
  uint32_t cmd = pci_read_config(net_bus, net_slot, 0, 0x04);
  pci_write_config(net_bus, net_slot, 0, 0x04, cmd | 0x05); // Enable I/O Space (0x01) and Bus Master (0x04)

  // Reset VirtIO device
  outb(io_base + VIRTIO_PCI_STATUS, 0);

  // Set ACK & DRIVER status
  outb(io_base + VIRTIO_PCI_STATUS, 1 | 2);

  // Read host features and negotiate MAC (bit 5)
  uint32_t host_features = inl(io_base + VIRTIO_PCI_HOST_FEATURES);
  outl(io_base + VIRTIO_PCI_GUEST_FEATURES, host_features & (1 << 5));

  // Read MAC address from CONFIG space
  for (int i = 0; i < 6; i++) {
    local_mac[i] = inb(io_base + VIRTIO_PCI_CONFIG_OFF + i);
  }

  uart_puts("[VIRTIO_NET] MAC Address: ");
  for (int i = 0; i < 6; i++) {
    uart_print_hex(local_mac[i]);
    if (i < 5) uart_puts(":");
  }
  uart_puts("\n");

  // Setup RX queue (0)
  outw(io_base + VIRTIO_PCI_QUEUE_SEL, 0);
  uint16_t qsize = inw(io_base + VIRTIO_PCI_QUEUE_NUM);
  if (qsize == 0) return -1;
  rx_qsize = qsize;

  if (rx_qsize == 1024) {
    rx_vq_phys = kimg_pa(&rx_vq_1024);
    rx_desc = rx_vq_1024.desc;
    rx_avail_idx = &rx_vq_1024.avail.idx;
    rx_avail_ring = rx_vq_1024.avail.ring;
    rx_used_idx = &rx_vq_1024.used.idx;
    rx_used_ring = rx_vq_1024.used.ring;
  } else {
    rx_qsize = 256;
    rx_vq_phys = kimg_pa(&rx_vq_256);
    rx_desc = rx_vq_256.desc;
    rx_avail_idx = &rx_vq_256.avail.idx;
    rx_avail_ring = rx_vq_256.avail.ring;
    rx_used_idx = &rx_vq_256.used.idx;
    rx_used_ring = rx_vq_256.used.ring;
  }

  uart_puts("[VIRTIO_NET] RX queue size: ");
  print_int(rx_qsize);
  uart_puts(" rx_vq address: ");
  uart_print_hex(rx_vq_phys);
  uart_puts(" PFN: ");
  uart_print_hex((uint32_t)(rx_vq_phys / 4096));
  uart_puts("\n");
  outl(io_base + VIRTIO_PCI_QUEUE_PFN, (uint32_t)(rx_vq_phys / 4096));

  // Setup TX queue (1)
  outw(io_base + VIRTIO_PCI_QUEUE_SEL, 1);
  uint16_t tx_qsize = inw(io_base + VIRTIO_PCI_QUEUE_NUM);
  if (tx_qsize == 0) return -1;
  if (tx_qsize == 1024) {
    tx_qsize_active = 1024;
    tx_vq_phys = kimg_pa(&tx_vq_1024);
    tx_desc = tx_vq_1024.desc;
    tx_avail_flags = &tx_vq_1024.avail.flags;
    tx_avail_idx = &tx_vq_1024.avail.idx;
    tx_avail_ring = tx_vq_1024.avail.ring;
    tx_used_flags = &tx_vq_1024.used.flags;
    tx_used_idx = &tx_vq_1024.used.idx;
  } else {
    tx_qsize_active = 256;
    tx_vq_phys = kimg_pa(&tx_vq_256);
    tx_desc = tx_vq_256.desc;
    tx_avail_flags = &tx_vq_256.avail.flags;
    tx_avail_idx = &tx_vq_256.avail.idx;
    tx_avail_ring = tx_vq_256.avail.ring;
    tx_used_flags = &tx_vq_256.used.flags;
    tx_used_idx = &tx_vq_256.used.idx;
  }
  uint16_t max_tx = tx_qsize_active / 2;
  if (max_tx == 0) return -1;
  if (max_tx > NUM_TX_SLOTS) max_tx = NUM_TX_SLOTS;
  tx_slots_active = max_tx;
  /* Suppress TX completion IRQs: virtio_net_send() reclaims slots directly
     from *tx_used_idx, so avoiding per-burst TX IRQ injections eliminates
     thousands of wasted ISR exits/sec during high-rate TCP streaming. */
  *tx_avail_flags = 1;
  uart_puts("[VIRTIO_NET] TX queue size: ");
  print_int(tx_qsize_active);
  uart_puts(" slots=");
  print_int(tx_slots_active);
  uart_puts(" tx_vq address: ");
  uart_print_hex(tx_vq_phys);
  uart_puts(" PFN: ");
  uart_print_hex((uint32_t)(tx_vq_phys / 4096));
  uart_puts("\n");
  outl(io_base + VIRTIO_PCI_QUEUE_PFN, (uint32_t)(tx_vq_phys / 4096));

  // Populate RX descriptors
  int num_buffers = rx_qsize / 2;
  if (num_buffers > NUM_RX_BUFFERS) num_buffers = NUM_RX_BUFFERS;
  for (int i = 0; i < num_buffers; i++) {
    // Descriptor 0: header
    rx_desc[i * 2].addr = kimg_pa(&rx_hdrs[i]);
    rx_desc[i * 2].len = sizeof(struct virtio_net_hdr);
    rx_desc[i * 2].flags = 3; // NEXT | WRITE
    rx_desc[i * 2].next = i * 2 + 1;

    // Descriptor 1: buffer
    rx_desc[i * 2 + 1].addr = kimg_pa(rx_buffers[i]);
    rx_desc[i * 2 + 1].len = RX_BUFFER_SIZE;
    rx_desc[i * 2 + 1].flags = 2; // WRITE
    rx_desc[i * 2 + 1].next = 0;

    rx_avail_ring[i] = i * 2;
  }

  arch_memory_barrier();
  *rx_avail_idx = num_buffers;
  arch_memory_barrier();

  // Set DRIVER_OK status
  outb(io_base + VIRTIO_PCI_STATUS, 1 | 2 | 4);

  // Notify queue 0 (RX)
  outw(io_base + VIRTIO_PCI_QUEUE_NOTIFY, 0);

  net_rx_ready = 1;
  return 0;
}

/* H7-fault (docs/cp-fault.md §3): sends that found all NUM_TX_SLOTS in
   flight (the device -- QEMU's main loop for a user netdev -- had not taken
   the last 16 frames), sends dropped after the bounded spin, and the longest
   wait.  net_socket_send's UDP path ignores the drop, so an NFS READ that is
   dropped here is a reply that never comes. */
int virtio_net_tx_free(void) {
  if (io_base == 0 || tx_slots_active == 0 || !tx_used_idx) return 0;
  uint16_t used = *tx_used_idx;
  uint16_t submit = *(volatile uint16_t*)&tx_submit_idx;
  uint16_t in_flight = (uint16_t)(submit - used);
  return (in_flight < tx_slots_active) ? (int)(tx_slots_active - in_flight) : 0;
}

int virtio_net_send(const void *buf, uint32_t len) {
  uint64_t flags = spinlock_acquire_irqsave(&net_tx_lock);
  if (io_base == 0 || !tx_desc || !tx_used_idx || !tx_avail_ring ||
      !tx_avail_idx || !tx_used_flags) {
    uart_puts("[VIRTIO_NET] Error: io_base is 0!\n");
    spinlock_release_irqrestore(&net_tx_lock, flags);
    return -1;
  }

  // Reclaim completed TX slots: advance tx_ack_used_idx to match
  // what the device has consumed, freeing slots for reuse.
  tx_ack_used_idx = *tx_used_idx;

  uint16_t in_flight = (uint16_t)(tx_submit_idx - tx_ack_used_idx);
  if (in_flight >= tx_slots_active) {
    extern uint64_t timer_get_us(void);
    uint64_t tw0 = timer_get_us();
    virtio_net_tx_waits++;
    while (*tx_used_idx == tx_ack_used_idx) {
      __asm__ volatile("pause");
      if (timer_get_us() - tw0 > 50000ULL) {
        virtio_net_tx_drops++;
        uint32_t w = (uint32_t)(timer_get_us() - tw0);
        if (w > virtio_net_tx_wait_max_us) virtio_net_tx_wait_max_us = w;
        spinlock_release_irqrestore(&net_tx_lock, flags);
        return -1;
      }
    }
    {
      uint32_t w = (uint32_t)(timer_get_us() - tw0);
      if (w > virtio_net_tx_wait_max_us) virtio_net_tx_wait_max_us = w;
    }
    tx_ack_used_idx = *tx_used_idx;
  }

  // Pick our TX slot and copy data into the persistent buffer
  uint16_t slot = tx_submit_idx % tx_slots_active;

  // Zero the 10-byte TX header (2-byte aligned)
  {
    uint16_t *hp = (uint16_t*)&tx_hdrs[slot];
    hp[0] = 0; hp[1] = 0; hp[2] = 0; hp[3] = 0; hp[4] = 0;
  }

  // Copy payload into our persistent buffer so the caller's stack is safe
  uint32_t copy_len = len > TX_BUF_SIZE ? TX_BUF_SIZE : len;
  {
    uint8_t *dst = tx_buffers[slot];
    const uint8_t *src = (const uint8_t *)buf;
    uint32_t n = copy_len;
    if (((uintptr_t)src & 7u) == 0) {
      while (n >= 8) {
        *(uint64_t *)dst = *(const uint64_t *)src;
        dst += 8;
        src += 8;
        n -= 8;
      }
    }
    while (n--) *dst++ = *src++;
  }

  // Use descriptor pairs: slot*2 = header, slot*2+1 = data
  uint16_t desc_idx = slot * 2;

  // Header descriptor
  tx_desc[desc_idx].addr = kimg_pa(&tx_hdrs[slot]);
  tx_desc[desc_idx].len = sizeof(struct virtio_net_hdr);
  tx_desc[desc_idx].flags = 1; // NEXT
  tx_desc[desc_idx].next = desc_idx + 1;

  // Payload descriptor — points to our persistent buffer, not caller's stack
  tx_desc[desc_idx + 1].addr = kimg_pa(tx_buffers[slot]);
  tx_desc[desc_idx + 1].len = copy_len;
  tx_desc[desc_idx + 1].flags = 0; // End of chain
  tx_desc[desc_idx + 1].next = 0;

  tx_avail_ring[tx_submit_idx % tx_qsize_active] = desc_idx;

  arch_memory_barrier();
  *tx_avail_idx = tx_submit_idx + 1;
  arch_memory_barrier();

  tx_submit_idx++;

  // Notify QEMU unless VRING_USED_F_NO_NOTIFY (bit 0) is set.
  if (!(*tx_used_flags & 1u)) {
    outw(io_base + VIRTIO_PCI_QUEUE_NOTIFY, 1);
  }

  arch_memory_barrier();
  spinlock_release_irqrestore(&net_tx_lock, flags);
  return 0;
}

#ifdef KERNEL_MODE_UNIT_TEST
int virtio_net_test_vq_layout(void) {
  /* Legacy VirtIO-PCI layout invariants for both 256-entry and 1024-entry
   * queues (QEMU <=9.x uses 256, QEMU 10.0+ uses 1024). */
  if (__builtin_offsetof(struct virtq_pci, desc) != 0) return -1;
  if (__builtin_offsetof(struct virtq_pci, avail) != 4096) return -2;
  if (__builtin_offsetof(struct virtq_pci, used) != 8192) return -3;
  if (__builtin_offsetof(struct virtq_pci_1024, desc) != 0) return -4;
  if (__builtin_offsetof(struct virtq_pci_1024, avail) != 16384) return -5;
  if (__builtin_offsetof(struct virtq_pci_1024, used) != 20480) return -6;
  if (((uintptr_t)&rx_vq_256 & 4095u) != 0) return -7;
  if (((uintptr_t)&rx_vq_1024 & 4095u) != 0) return -8;
  if (((uintptr_t)&tx_vq_256 & 4095u) != 0) return -9;
  if (((uintptr_t)&tx_vq_1024 & 4095u) != 0) return -10;
  return 0;
}
#endif

// When set, handle_irq only clears the ISR and returns immediately.
// The provider_loop's poll_rx processes all packets without needing ISR.
// This prevents a deadlock: poll_rx holds net_lock → ISR fires →
// handle_irq tries to acquire net_lock → deadlock on single CPU.
volatile int virtio_net_provider_active = 0;

/* H7-fault: the deepest RX backlog a processing pass found (entries filled
   by the device and not yet processed), and how often it reached every
   posted buffer (the device had nowhere to put the next frame). */
/* H7-fault: a frame's descriptor is handed back to the device BEFORE
   net_rx_packet reads its buffer (see the comment in the loops).  If the
   device filled every other posted buffer meanwhile, it may already be
   writing the next frame into this one: count those reads (a torn frame is a
   lost IP fragment, an NFS reply that never completes). */
static void virtio_net_rx_note_reuse(uint16_t used_at_requeue) {
  uint32_t posted = rx_qsize / 2;
  if (posted > NUM_RX_BUFFERS) posted = NUM_RX_BUFFERS;
  uint16_t adv = (uint16_t)(*rx_used_idx - used_at_requeue);
  if (adv + 1u >= posted) virtio_net_rx_reuse_risk++;
}
#ifdef KERNEL_MODE_TEST
static void virtio_net_inj_stall(void) {
  static volatile uint32_t n;
  uint32_t us = virtio_net_inj_rxstall_us;
  if (!us || (__sync_add_and_fetch(&n, 1) & 31u)) return;
  extern uint64_t timer_get_us(void);
  uint64_t t0 = timer_get_us();
  while (timer_get_us() - t0 < us) __asm__ volatile("pause");
}
#else
static inline void virtio_net_inj_stall(void) {}
#endif
static void virtio_net_rx_note_backlog(void) {
  uint32_t pend = (uint16_t)(*rx_used_idx - rx_ack_used_idx);
  if (pend > virtio_net_rx_backlog_max) virtio_net_rx_backlog_max = pend;
  uint32_t posted = rx_qsize / 2;
  if (posted > NUM_RX_BUFFERS) posted = NUM_RX_BUFFERS;
  if (pend >= posted) virtio_net_rx_ring_full++;
}

/* H7-fault round 2 (docs/cp-fault.md §3, H7-05): A FRAME IS COPIED OUT
 * BEFORE ITS DESCRIPTOR GOES BACK.
 *
 * Both loops re-queue a descriptor before releasing net_lock (so two
 * processors never race on an avail slot) and then read the frame from the
 * buffer they just handed back.  If the reader stalls there -- a vCPU the
 * host deschedules -- while the device fills every other posted buffer, the
 * device writes the next frame into the one being read.  Measured with the
 * test kernels' rxstall injection (cpnfsbench rxpress): 30+ pipeline stalls
 * with one fragment missing (`ipr=6/31424`, the game boots' lost-stall
 * signature) and a file read back with WRONG bytes -- the stack checks no
 * IP or UDP checksum.  The frame is now copied into a per-CPU buffer under
 * net_lock, before the re-queue; a nested pass (an IRQ arriving while the
 * poll path reads) takes the next of three buffers. */
#define VN_BOUNCE_DEPTH 3
struct vn_bounce {
  int depth;
  uint8_t buf[VN_BOUNCE_DEPTH][RX_BUFFER_SIZE];
} __attribute__((aligned(64)));
static struct vn_bounce vn_bounce_pc[MAX_CPUS];
/* net_lock held: copy frame `bi` out, or 0 (no CPU record / too deep: the
   caller reads the ring buffer as before) */
static uint8_t *vn_bounce_take(uint32_t bi, uint32_t len) {
  uint32_t c = get_cpuid();
  if (c >= MAX_CPUS || len > RX_BUFFER_SIZE) return 0;
  struct vn_bounce *b = &vn_bounce_pc[c];
  if (b->depth >= VN_BOUNCE_DEPTH) return 0;
  uint8_t *dst = b->buf[b->depth++];
  const volatile uint8_t *src = rx_buffers[bi];
  for (uint32_t i = 0; i < len; i++) dst[i] = src[i];
  return dst;
}
static void vn_bounce_put(uint8_t *p) {
  if (!p) return;
  uint32_t c = get_cpuid();
  if (c < MAX_CPUS && vn_bounce_pc[c].depth > 0) vn_bounce_pc[c].depth--;
}

void virtio_net_handle_irq(void) {
  if (io_base == 0 || !net_rx_ready) return;
  dbg_handle_irq_calls++;

  // Read and clear legacy ISR status immediately to prevent interrupt storms
  uint8_t isr = inb(io_base + VIRTIO_PCI_ISR);
  if (isr == 0) return; // Not our interrupt or already cleared
  dbg_handle_irq_isr_nonzero++;

  // When provider_loop is active, only clear ISR — don't process packets.
  // poll_rx handles everything, and acquiring net_lock here would deadlock.
  if (virtio_net_provider_active) return;

  static volatile int handling_rx = 0;
  static volatile int rx_irq_recheck = 0;
  if (__sync_lock_test_and_set(&handling_rx, 1)) {
    __atomic_store_n(&rx_irq_recheck, 1, __ATOMIC_RELEASE);
    return; // Re-entrancy guard: active holder will re-check used ring
  }

  for (;;) {
    __atomic_store_n(&rx_irq_recheck, 0, __ATOMIC_RELEASE);
    uint64_t flags = spinlock_acquire_irqsave(&net_lock);
    virtio_net_rx_note_backlog();

    // Process all pending packets in the RX used ring
    int irq_processed = 0;
    while (rx_ack_used_idx != *rx_used_idx) {
      arch_memory_barrier();

      uint16_t used_idx = rx_ack_used_idx % rx_qsize;
      uint32_t id = rx_used_ring[used_idx].id;
      uint32_t len = rx_used_ring[used_idx].len;

      uint32_t buffer_idx = id / 2;

      if (buffer_idx >= NUM_RX_BUFFERS) {
        uart_puts("[VIRTIO_NET] ERROR: invalid buffer_idx=");
        print_int(buffer_idx);
        uart_puts(" id=");
        print_int(id);
        uart_puts(" len=");
        print_int(len);
        uart_puts("\n");
        rx_ack_used_idx++;
        irq_processed++;
        continue;
      }

      // H7-fault: take the frame out of the buffer before handing it back
      uint8_t *frame = len > sizeof(struct virtio_net_hdr)
          ? vn_bounce_take(buffer_idx, len - sizeof(struct virtio_net_hdr)) : 0;

      // Re-queue the descriptor BEFORE releasing the lock to call net_rx_packet.
      // If we refill AFTER, a concurrent poll or re-entrant IRQ could race on the
      // same avail slot when the lock is temporarily dropped, corrupting the ring.
      uint16_t avail_idx = (*rx_avail_idx) % rx_qsize;
      rx_avail_ring[avail_idx] = id;
      arch_memory_barrier();
      (*rx_avail_idx)++;
      arch_memory_barrier();
      rx_ack_used_idx++;
      dbg_handle_irq_pkts++;
      irq_processed++;

      if (len > sizeof(struct virtio_net_hdr)) {
        uint32_t packet_len = len - sizeof(struct virtio_net_hdr);

        // Debug: log large packets to see if RDMA packets arrive with correct length
        static int rdma_log_count = 0;
        if (packet_len > 1000 && rdma_log_count < 5) {
          uart_puts("[VIRTIO_NET] Large pkt: id=");
          print_int(id);
          uart_puts(" len=");
          print_int(len);
          uart_puts(" pktlen=");
          print_int(packet_len);
          uart_puts("\n");
          rdma_log_count++;
        }

        uint16_t used_at = *rx_used_idx;
        spinlock_release_irqrestore(&net_lock, flags);
        virtio_net_inj_stall();
        net_rx_packet(frame ? frame : rx_buffers[buffer_idx], packet_len);
        if (!frame) virtio_net_rx_note_reuse(used_at); /* read from the ring */
        flags = spinlock_acquire_irqsave(&net_lock);
        vn_bounce_put(frame);
      } else {
        vn_bounce_put(frame);
      }
    }

    // Batch-notify device after ALL packets processed (not per-packet).
    // Each outw causes a KVM VM exit. With millions of broadcast packets,
    // per-packet notification was consuming all CPU time.
    if (irq_processed > 0) {
      outw(io_base + VIRTIO_PCI_QUEUE_NOTIFY, 0);
    }

    spinlock_release_irqrestore(&net_lock, flags);

    if (!__atomic_load_n(&rx_irq_recheck, __ATOMIC_ACQUIRE)) {
      __sync_lock_release(&handling_rx);
      if (__atomic_load_n(&rx_irq_recheck, __ATOMIC_ACQUIRE) &&
          !__sync_lock_test_and_set(&handling_rx, 1)) {
        continue;
      }
      break;
    }
  }
}

// Polling version for the RDMA provider_loop.
// Bypasses the ISR check because the hardware IRQ handler may have already
// cleared the ISR, causing virtio_net_handle_irq to return without processing
// packets that are sitting in the used ring.
void virtio_net_poll_rx(void) {
  if (io_base == 0 || !net_rx_ready) return;

  // Directly check if there are pending packets in the used ring.
  // Do NOT read the ISR register here — each inb() causes a VM exit,
  // and in a tight polling loop this would cause millions of VM exits/sec.
  // Always notify QEMU that RX descriptors are available.
  // If we return early when rx_ack == rx_used, QEMU may not know we've
  // refilled descriptors (from a prior processing cycle), causing RX starvation
  // where QEMU holds packets but waits for a QUEUE_NOTIFY that never comes.
  // Throttle to 1-in-64 polls when idle to avoid excessive VM exits.
  arch_memory_barrier();
  // Throttle idle QUEUE_NOTIFY to at most 100Hz.
  // Without throttling, the tight provider loop causes ~234K VM exits/sec
  // which starves QEMU's event loop and prevents tap packet delivery.
  static volatile uint64_t last_idle_notify_ms = 0;
  if (rx_ack_used_idx == *rx_used_idx) {
    extern uint64_t timer_get_ms(void);
    uint64_t now_ms = timer_get_ms();
    if (now_ms - last_idle_notify_ms >= 10) {
      outw(io_base + VIRTIO_PCI_QUEUE_NOTIFY, 0);
      last_idle_notify_ms = now_ms;
    }
    return;
  }

  uint64_t flags = spinlock_acquire_irqsave(&net_lock);
  virtio_net_rx_note_backlog();

  int poll_processed = 0;
  while (rx_ack_used_idx != *rx_used_idx) {
    arch_memory_barrier();

    uint16_t used_idx = rx_ack_used_idx % rx_qsize;
    uint32_t id = rx_used_ring[used_idx].id;
    uint32_t len = rx_used_ring[used_idx].len;

    uint32_t buffer_idx = id / 2;
    if (buffer_idx >= NUM_RX_BUFFERS) {
      rx_ack_used_idx++;
      dbg_rx_ack_used_idx = rx_ack_used_idx;
      if (rx_used_idx) dbg_rx_used_idx = *rx_used_idx;
      poll_processed++;
      continue;
    }

    // H7-fault: take the frame out of the buffer before handing it back
    uint8_t *frame = len > sizeof(struct virtio_net_hdr)
        ? vn_bounce_take(buffer_idx, len - sizeof(struct virtio_net_hdr)) : 0;

    // Re-queue the descriptor BEFORE releasing lock to call net_rx_packet.
    // Avoids race with IRQ handler which could refill the same slot while lock is dropped.
    uint16_t avail_idx = (*rx_avail_idx) % rx_qsize;
    rx_avail_ring[avail_idx] = id;
    arch_memory_barrier();
    (*rx_avail_idx)++;
    arch_memory_barrier();
    rx_ack_used_idx++;
    dbg_rx_ack_used_idx = rx_ack_used_idx;
    if (rx_used_idx) dbg_rx_used_idx = *rx_used_idx;
    dbg_poll_rx_pkts++;
    poll_processed++;

    if (len > sizeof(struct virtio_net_hdr)) {
      uint32_t packet_len = len - sizeof(struct virtio_net_hdr);
      uint16_t used_at = *rx_used_idx;
      spinlock_release_irqrestore(&net_lock, flags);
      virtio_net_inj_stall();
      net_rx_packet(frame ? frame : rx_buffers[buffer_idx], packet_len);
      if (!frame) virtio_net_rx_note_reuse(used_at); /* read from the ring */
      flags = spinlock_acquire_irqsave(&net_lock);
      vn_bounce_put(frame);
    } else {
      vn_bounce_put(frame);
    }
  }

  // Always notify the RX queue that new descriptors are available.
  // This is critical: if we only notify when poll_processed > 0, the device
  // may miss the window when descriptors were refilled during the burst and
  // stop delivering packets (ring starvation). The VM exit cost is acceptable
  // since we're in the dedicated provider loop, not on the hot IRQ path.
  outw(io_base + VIRTIO_PCI_QUEUE_NOTIFY, 0);

  spinlock_release_irqrestore(&net_lock, flags);
}

int virtio_net_is_active(void) {
  return io_base != 0;
}

/* H7-fault: RX used-ring entries the device has filled and no path has
   processed yet (a peek: no lock, no side effect). */
uint32_t virtio_net_rx_pending(void) {
  if (io_base == 0 || !net_rx_ready || !rx_used_idx) return 0;
  return (uint16_t)(*rx_used_idx - rx_ack_used_idx);
}

#else

// VirtIO MMIO offsets
#define VIRTIO_MAGIC        0x000
#define VIRTIO_VERSION      0x004
#define VIRTIO_DEVICE_ID    0x008
#define VIRTIO_VENDOR_ID    0x00C
#define VIRTIO_DEVICE_FEAT  0x010
#define VIRTIO_DEVICE_FEAT_SEL 0x014
#define VIRTIO_DRIVER_FEAT  0x020
#define VIRTIO_DRIVER_FEAT_SEL 0x024
#define VIRTIO_GUEST_PAGE_SIZE 0x028
#define VIRTIO_QUEUE_SEL    0x030
#define VIRTIO_QUEUE_NUM_MAX 0x034
#define VIRTIO_QUEUE_NUM    0x038
#define VIRTIO_QUEUE_ALIGN  0x03C
#define VIRTIO_QUEUE_PFN    0x040
#define VIRTIO_QUEUE_NOTIFY 0x050
#define VIRTIO_INTERRUPT_STATUS 0x060
#define VIRTIO_INTERRUPT_ACK 0x064
#define VIRTIO_STATUS       0x070
#define VIRTIO_CONFIG       0x100

#define MMIO_BASE(slot) ((uint8_t*)0x0A000000 + (slot) * 0x200)

// VirtIO Features
#define VIRTIO_NET_F_MAC (1 << 5)

struct virtq_avail {
  uint16_t flags;
  uint16_t idx;
  uint16_t ring[16];
  uint16_t used_event;
} __attribute__((packed));

struct virtq_used {
  uint16_t flags;
  uint16_t idx;
  struct virtq_used_elem ring[16];
  uint16_t avail_event;
} __attribute__((packed));

struct virtq {
  struct virtq_desc desc[16];
  struct virtq_avail avail;
  uint8_t padding[4096 - (256 + sizeof(struct virtq_avail))];
  struct virtq_used used;
} __attribute__((packed)) __attribute__((aligned(4096)));

struct virtio_net_hdr {
  uint8_t flags;
  uint8_t gso_type;
  uint16_t hdr_len;
  uint16_t gso_size;
  uint16_t csum_start;
  uint16_t csum_offset;
} __attribute__((packed));

static struct virtq rx_vq __attribute__((aligned(4096)));
static struct virtq tx_vq __attribute__((aligned(4096)));

static uint8_t rx_buffers[NUM_RX_BUFFERS][RX_BUFFER_SIZE] __attribute__((aligned(4096)));
static struct virtio_net_hdr rx_hdrs[NUM_RX_BUFFERS] __attribute__((aligned(4096)));

/* TX slots owned by the driver.  The TX descriptor must NEVER point at a
 * caller-owned buffer: the device reads it asynchronously, so any stack or
 * console-owned memory at that address can be reused (or be mid-write) by
 * the time the DMA actually happens — observed as a socket send carrying
 * the last UART console line instead of the payload (WK-4: host server
 * logged "WK4 NET connect=ok ..." -> HTTP 400).  Each slot gets its own
 * header + data buffer exactly like the x86/PCI path, so the DMA source is
 * exclusively ours on both arches.  The queue holds 16 descriptors = 8
 * header+payload pairs, hence 8 slots. */
#define NUM_TX_SLOTS 8
static struct virtio_net_hdr tx_hdrs[NUM_TX_SLOTS] __attribute__((aligned(64)));
static uint8_t tx_buffers[NUM_TX_SLOTS][1500] __attribute__((aligned(64)));
static uint16_t tx_submit_idx = 0;  /* next slot to hand to the device */

static uint8_t* net_mmio = 0;
int virtio_net_irq = -1;
static spinlock_t net_lock;
static spinlock_t net_tx_lock;

static uint16_t rx_ack_used_idx = 0;
static uint16_t tx_ack_used_idx = 0;

static uint8_t local_mac[6];

extern void uart_puts(const char* s);
extern void print_int(int val);
extern void uart_print_hex(uint64_t val);

extern void net_rx_packet(uint8_t* packet, uint32_t len);

static inline void reg_write32(uint32_t offset, uint32_t val) {
  *(volatile uint32_t*)(net_mmio + offset) = val;
}

static inline uint32_t reg_read32(uint32_t offset) {
  return *(volatile uint32_t*)(net_mmio + offset);
}

static inline void reg_write8(uint32_t offset, uint8_t val) {
  *(volatile uint8_t*)(net_mmio + offset) = val;
}

static inline uint8_t reg_read8(uint32_t offset) {
  return *(volatile uint8_t*)(net_mmio + offset);
}

void virtio_net_get_mac(uint8_t *mac) {
  for (int i = 0; i < 6; i++) {
    mac[i] = local_mac[i];
  }
}

static void fill_rx_descriptors(void) {
  for (int i = 0; i < NUM_RX_BUFFERS; i++) {
    rx_vq.desc[i * 2].addr = (uint64_t)&rx_hdrs[i];
    rx_vq.desc[i * 2].len = sizeof(struct virtio_net_hdr);
    rx_vq.desc[i * 2].flags = 3; // NEXT | WRITE
    rx_vq.desc[i * 2].next = i * 2 + 1;

    rx_vq.desc[i * 2 + 1].addr = (uint64_t)rx_buffers[i];
    rx_vq.desc[i * 2 + 1].len = RX_BUFFER_SIZE;
    rx_vq.desc[i * 2 + 1].flags = 2; // WRITE
    rx_vq.desc[i * 2 + 1].next = 0;

    rx_vq.avail.ring[i] = i * 2;
  }

  arch_memory_barrier();
  rx_vq.avail.idx = NUM_RX_BUFFERS;
  arch_memory_barrier();

  reg_write32(VIRTIO_QUEUE_SEL, 0);
  reg_write32(VIRTIO_QUEUE_NOTIFY, 0);
}

int virtio_net_init(void) {
  spinlock_init(&net_lock);
  spinlock_init(&net_tx_lock);

  for (int i = 0; i < 32; i++) {
    uint8_t* mmio = MMIO_BASE(i);
    uint32_t magic = *(volatile uint32_t*)(mmio + VIRTIO_MAGIC);
    uint32_t devid = *(volatile uint32_t*)(mmio + VIRTIO_DEVICE_ID);
    if (magic == 0x74726976 && devid == 1) {
      net_mmio = mmio;
      virtio_net_irq = 48 + i;
      break;
    }
  }

  if (!net_mmio) {
    uart_puts("virtio-net device not found!\n");
    return -1;
  }

  uint32_t status = 0;
  reg_write32(VIRTIO_STATUS, status);

  status |= 1; reg_write32(VIRTIO_STATUS, status);
  status |= 2; reg_write32(VIRTIO_STATUS, status);

  reg_write32(VIRTIO_DRIVER_FEAT_SEL, 1);
  reg_write32(VIRTIO_DRIVER_FEAT, 1);

  reg_write32(VIRTIO_DRIVER_FEAT_SEL, 0);
  reg_write32(VIRTIO_DRIVER_FEAT, VIRTIO_NET_F_MAC);

  status |= 8; reg_write32(VIRTIO_STATUS, status);
  if (!(reg_read32(VIRTIO_STATUS) & 8)) return -1;

  for (int i = 0; i < 6; i++) {
    local_mac[i] = reg_read8(VIRTIO_CONFIG + i);
  }

  uart_puts("virtio-net MAC: ");
  for (int i=0; i<6; i++) {
    uart_print_hex(local_mac[i]);
    if (i < 5) uart_puts(":");
  }
  uart_puts("\n");

  reg_write32(VIRTIO_GUEST_PAGE_SIZE, 4096);
  reg_write32(VIRTIO_QUEUE_SEL, 0);
  uint32_t max_size = reg_read32(VIRTIO_QUEUE_NUM_MAX);
  if (max_size == 0 || max_size < 16) return -1;

  reg_write32(VIRTIO_QUEUE_NUM, 16);
  reg_write32(VIRTIO_QUEUE_ALIGN, 4096);
  reg_write32(VIRTIO_QUEUE_PFN, (uint32_t)((uint64_t)&rx_vq / 4096));

  reg_write32(VIRTIO_QUEUE_SEL, 1);
  max_size = reg_read32(VIRTIO_QUEUE_NUM_MAX);
  if (max_size == 0 || max_size < 16) return -1;

  reg_write32(VIRTIO_QUEUE_NUM, 16);
  reg_write32(VIRTIO_QUEUE_ALIGN, 4096);
  reg_write32(VIRTIO_QUEUE_PFN, (uint32_t)((uint64_t)&tx_vq / 4096));

  status |= 4; reg_write32(VIRTIO_STATUS, status);

  fill_rx_descriptors();

  return 0;
}

int virtio_net_send(const void *buf, uint32_t len) {
  uint64_t flags = spinlock_acquire_irqsave(&net_tx_lock);
  if (!net_mmio) {
    spinlock_release_irqrestore(&net_tx_lock, flags);
    return -1;
  }

  extern uint64_t timer_get_ms(void);

  /* Reclaim slots the device has already consumed. */
  tx_ack_used_idx = *(volatile uint16_t*)&tx_vq.used.idx;

  /* With NUM_TX_SLOTS pairs and the (bounded) synchronous wait below there
     is normally one in-flight send, but if the device lags (a dropped or
     delayed completion) cap the pending slots so a descriptor pair and its
     driver-owned buffer are never reused while still in the queue. */
  if ((uint16_t)(tx_submit_idx - tx_ack_used_idx) >= NUM_TX_SLOTS) {
    uint64_t t0 = timer_get_ms();
    while ((uint16_t)(tx_submit_idx - tx_ack_used_idx) >= NUM_TX_SLOTS) {
      tx_ack_used_idx = *(volatile uint16_t *)&tx_vq.used.idx;
      if ((uint16_t)(tx_submit_idx - tx_ack_used_idx) < NUM_TX_SLOTS) break;
      if (timer_get_ms() - t0 >= 500) {
        spinlock_release_irqrestore(&net_tx_lock, flags);
        return -1;
      }
      cpu_relax();
    }
  }

  uint16_t slot = tx_submit_idx % NUM_TX_SLOTS;
  uint16_t desc_idx = slot * 2;

  /* Zero this slot's header. */
  for (int i = 0; i < (int)sizeof(struct virtio_net_hdr); i++) {
    ((uint8_t*)&tx_hdrs[slot])[i] = 0;
  }

  /* Copy the payload into OUR slot buffer.  The descriptor must never
     point at the caller's memory: the device DMA-reads it asynchronously
     and any reuse (a stack frame taken over by the console write path, a
     format buffer, the caller's own scratch) shows up on the wire — the
     WK-4 400s sent a console line instead of the request. */
  uint32_t copy_len = len > 1500 ? 1500 : len;
  for (uint32_t i = 0; i < copy_len; i++) {
    tx_buffers[slot][i] = ((const uint8_t*)buf)[i];
  }

  tx_vq.desc[desc_idx].addr = kimg_pa(&tx_hdrs[slot]);
  tx_vq.desc[desc_idx].len = sizeof(struct virtio_net_hdr);
  tx_vq.desc[desc_idx].flags = 1;
  tx_vq.desc[desc_idx].next = desc_idx + 1;

  tx_vq.desc[desc_idx + 1].addr = kimg_pa(tx_buffers[slot]);
  tx_vq.desc[desc_idx + 1].len = copy_len;
  tx_vq.desc[desc_idx + 1].flags = 0;
  tx_vq.desc[desc_idx + 1].next = 0;

  tx_vq.avail.ring[tx_vq.avail.idx % 16] = desc_idx;
  arch_memory_barrier();
  tx_vq.avail.idx++;
  arch_memory_barrier();
  tx_submit_idx++;

  /* VirtIO MMIO QUEUE_NOTIFY accepts the queue index directly; avoid touching
     VIRTIO_QUEUE_SEL outside init so TX (net_tx_lock) and RX (net_lock) never race. */
  reg_write32(VIRTIO_QUEUE_NOTIFY, 1);

  /* Bounded poll: spin directly on the used ring instead of wfi.  The
     device updates used.idx in memory asynchronously, so polling needs
     no interrupt to progress, whereas the old wfi loop could park
     forever when the waking IRQ never arrived (observed as NFSTEST and
     PING left "RUNNING" with no CPU on them, blocking system halt ~1
     run in 3).  The clock bound also covers a genuinely-lost request
     without wedging the caller.  Normally the completion is visible
     within microseconds.  Note the payload stays valid while polling
     because it lives in the driver-owned slot, not on the caller's
     stack. */
  uint64_t tx_t0 = timer_get_ms();
  int tx_timeout = 0;
  while (*(volatile uint16_t*)&tx_vq.used.idx == tx_ack_used_idx) {
    if (timer_get_ms() - tx_t0 >= 500) {
      tx_timeout = 1;
      break;
    }
    cpu_relax();
  }
  tx_ack_used_idx = *(volatile uint16_t *)&tx_vq.used.idx;

  arch_memory_barrier();
  spinlock_release_irqrestore(&net_tx_lock, flags);
  return tx_timeout ? -1 : 0;
}

void virtio_net_handle_irq(void) {
  static volatile int handling_rx = 0;
  static volatile int rx_irq_recheck = 0;
  if (__sync_lock_test_and_set(&handling_rx, 1)) {
    __atomic_store_n(&rx_irq_recheck, 1, __ATOMIC_RELEASE);
    return; // Re-entrancy guard: active holder will re-check used ring
  }

  for (;;) {
    __atomic_store_n(&rx_irq_recheck, 0, __ATOMIC_RELEASE);
    uint64_t flags = spinlock_acquire_irqsave(&net_lock);
    if (!net_mmio) {
      spinlock_release_irqrestore(&net_lock, flags);
      __sync_lock_release(&handling_rx);
      return;
    }

    uint32_t status = reg_read32(VIRTIO_INTERRUPT_STATUS);
    if (status) {
      reg_write32(VIRTIO_INTERRUPT_ACK, status);
    }

    while (rx_ack_used_idx != *(volatile uint16_t *)&rx_vq.used.idx) {
      arch_memory_barrier();

      uint16_t used_idx = rx_ack_used_idx % 16;
      uint32_t id = rx_vq.used.ring[used_idx].id;
      uint32_t len = rx_vq.used.ring[used_idx].len;

      uint32_t buffer_idx = id / 2;
      if (buffer_idx >= NUM_RX_BUFFERS) {
        rx_ack_used_idx++;
        continue;
      }

      if (len > sizeof(struct virtio_net_hdr)) {
        uint32_t packet_len = len - sizeof(struct virtio_net_hdr);
        spinlock_release_irqrestore(&net_lock, flags);
        net_rx_packet(rx_buffers[buffer_idx], packet_len);
        flags = spinlock_acquire_irqsave(&net_lock);
      }

      uint16_t avail_idx = rx_vq.avail.idx % 16;
      rx_vq.avail.ring[avail_idx] = id;

      arch_memory_barrier();
      rx_vq.avail.idx++;
      arch_memory_barrier();

      rx_ack_used_idx++;

      reg_write32(VIRTIO_QUEUE_NOTIFY, 0);
    }

    spinlock_release_irqrestore(&net_lock, flags);

    if (!__atomic_load_n(&rx_irq_recheck, __ATOMIC_ACQUIRE)) {
      __sync_lock_release(&handling_rx);
      if (__atomic_load_n(&rx_irq_recheck, __ATOMIC_ACQUIRE) &&
          !__sync_lock_test_and_set(&handling_rx, 1)) {
        continue;
      }
      break;
    }
  }
  process_wake_all();
}

int virtio_net_is_active(void) {
  return net_mmio != NULL;
}

int virtio_net_tx_free(void) {
  return net_mmio ? NUM_TX_SLOTS : 0;
}

#endif
