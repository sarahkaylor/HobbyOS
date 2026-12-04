#include "dhcp.h"
#include "net.h"
#include "virtio_net.h"
#include "timer.h"
#include "lock.h"

extern void uart_puts(const char* s);
extern void print_int(int val);
extern void uart_print_hex(uint64_t val);

#define DHCP_SERVER_PORT 67
#define DHCP_CLIENT_PORT 68

#define DHCP_STATE_INIT       0
#define DHCP_STATE_SELECTING  1
#define DHCP_STATE_REQUESTING 2
#define DHCP_STATE_BOUND      3
#define DHCP_STATE_RENEWING   4
#define DHCP_STATE_REBINDING  5

#define DHCP_MSG_DISCOVER 1
#define DHCP_MSG_OFFER    2
#define DHCP_MSG_REQUEST  3
#define DHCP_MSG_ACK      5
#define DHCP_MSG_NAK      6

#define DHCP_MAGIC_COOKIE 0x63825363u
#define DHCP_DEFAULT_LEASE_SEC 86400u
#define DHCP_MIN_LEASE_SEC     60u
#define DHCP_MAX_LEASE_SEC     31536000u
#define DHCP_RETRY_INIT_MS     2000u
#define DHCP_RETRY_RENEW_MS    4000u
#define DHCP_RETRY_MAX_MS      60000u

struct dhcp_packet {
  uint8_t op;
  uint8_t htype;
  uint8_t hlen;
  uint8_t hops;
  uint32_t xid;
  uint16_t secs;
  uint16_t flags;
  uint32_t ciaddr;
  uint32_t yiaddr;
  uint32_t siaddr;
  uint32_t giaddr;
  uint8_t chaddr[16];
  uint8_t sname[64];
  uint8_t file[128];
  uint32_t magic_cookie;
  uint8_t options[308];
} __attribute__((packed));

static spinlock_t dhcp_lock;
static volatile int dhcp_active = 0;
static volatile int dhcp_state = DHCP_STATE_INIT;
static uint32_t dhcp_xid = 0;
static uint32_t dhcp_xid_seq = 0;

static uint32_t offered_ip = 0;
static uint32_t server_ip = 0;
static uint32_t bound_ip = 0;
static uint32_t bound_netmask = 0;
static uint32_t bound_router = 0;

static uint64_t lease_start_ms = 0;
static uint64_t lease_duration_ms = (uint64_t)DHCP_DEFAULT_LEASE_SEC * 1000ULL;
static uint64_t lease_t1_ms = ((uint64_t)DHCP_DEFAULT_LEASE_SEC / 2ULL) * 1000ULL;
static uint64_t lease_t2_ms = (((uint64_t)DHCP_DEFAULT_LEASE_SEC * 7ULL) / 8ULL) * 1000ULL;

static uint64_t dhcp_last_tick_ms = 0;
static uint64_t dhcp_tx_last_ms = 0;
static uint32_t dhcp_retry_ms = DHCP_RETRY_INIT_MS;
static uint32_t dhcp_req_retries = 0;

static const uint8_t bcast_mac[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

static uint32_t dhcp_gen_xid(const uint8_t mac[6]) {
  uint64_t v = 0x9E3779B97F4A7C15ULL ^ timer_get_us();
  for (int i = 0; i < 6; i++) v = v * 131ULL + mac[i];
  v ^= (uint64_t)(++dhcp_xid_seq) * 0xBF58476D1CE4E5B9ULL;
  v ^= v >> 30;
  v *= 0xBF58476D1CE4E5B9ULL;
  v ^= v >> 27;
  uint32_t x = (uint32_t)(v ^ (v >> 32));
  return x ? x : 1u;
}

static void dhcp_zero_buf(uint8_t *buf, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) buf[i] = 0;
}

static void dhcp_append_prl(struct dhcp_packet *dhcp, int *opt) {
  /* Option 55: Parameter Request List (subnet, router, DNS, lease, T1, T2) */
  dhcp->options[(*opt)++] = 55;
  dhcp->options[(*opt)++] = 6;
  dhcp->options[(*opt)++] = 1;  /* Subnet Mask */
  dhcp->options[(*opt)++] = 3;  /* Router */
  dhcp->options[(*opt)++] = 6;  /* DNS Server */
  dhcp->options[(*opt)++] = 51; /* IP Address Lease Time */
  dhcp->options[(*opt)++] = 58; /* Renewal (T1) Time */
  dhcp->options[(*opt)++] = 59; /* Rebinding (T2) Time */
}

static void dhcp_send_discover_pkt(uint32_t xid, const uint8_t mac[6]) {
  uint8_t buf[sizeof(struct dhcp_packet)];
  dhcp_zero_buf(buf, (uint32_t)sizeof(buf));

  struct dhcp_packet *dhcp = (struct dhcp_packet *)buf;
  dhcp->op = 1; /* BootRequest */
  dhcp->htype = 1; /* Ethernet */
  dhcp->hlen = 6;
  dhcp->xid = htonl(xid);
  dhcp->flags = htons(0x8000); /* Broadcast reply flag */
  for (int i = 0; i < 6; i++) dhcp->chaddr[i] = mac[i];
  dhcp->magic_cookie = htonl(DHCP_MAGIC_COOKIE);

  int opt = 0;
  dhcp->options[opt++] = 53; /* DHCP Message Type */
  dhcp->options[opt++] = 1;
  dhcp->options[opt++] = DHCP_MSG_DISCOVER;
  dhcp_append_prl(dhcp, &opt);
  dhcp->options[opt++] = 255;

  net_send_raw_udp4(0u, DHCP_CLIENT_PORT, 0xFFFFFFFFu, DHCP_SERVER_PORT,
                    bcast_mac, buf, (uint16_t)sizeof(struct dhcp_packet));
}

static void dhcp_send_request_selecting_pkt(uint32_t xid, const uint8_t mac[6],
                                            uint32_t req_ip, uint32_t srv_ip) {
  uint8_t buf[sizeof(struct dhcp_packet)];
  dhcp_zero_buf(buf, (uint32_t)sizeof(buf));

  struct dhcp_packet *dhcp = (struct dhcp_packet *)buf;
  dhcp->op = 1;
  dhcp->htype = 1;
  dhcp->hlen = 6;
  dhcp->xid = htonl(xid);
  dhcp->flags = htons(0x8000);
  for (int i = 0; i < 6; i++) dhcp->chaddr[i] = mac[i];
  dhcp->magic_cookie = htonl(DHCP_MAGIC_COOKIE);

  int opt = 0;
  dhcp->options[opt++] = 53;
  dhcp->options[opt++] = 1;
  dhcp->options[opt++] = DHCP_MSG_REQUEST;

  dhcp->options[opt++] = 50; /* Requested IP Address */
  dhcp->options[opt++] = 4;
  dhcp->options[opt++] = (uint8_t)(req_ip & 0xFFu);
  dhcp->options[opt++] = (uint8_t)((req_ip >> 8) & 0xFFu);
  dhcp->options[opt++] = (uint8_t)((req_ip >> 16) & 0xFFu);
  dhcp->options[opt++] = (uint8_t)((req_ip >> 24) & 0xFFu);

  if (srv_ip != 0u) {
    dhcp->options[opt++] = 54; /* Server Identifier */
    dhcp->options[opt++] = 4;
    dhcp->options[opt++] = (uint8_t)(srv_ip & 0xFFu);
    dhcp->options[opt++] = (uint8_t)((srv_ip >> 8) & 0xFFu);
    dhcp->options[opt++] = (uint8_t)((srv_ip >> 16) & 0xFFu);
    dhcp->options[opt++] = (uint8_t)((srv_ip >> 24) & 0xFFu);
  }
  dhcp_append_prl(dhcp, &opt);
  dhcp->options[opt++] = 255;

  net_send_raw_udp4(0u, DHCP_CLIENT_PORT, 0xFFFFFFFFu, DHCP_SERVER_PORT,
                    bcast_mac, buf, (uint16_t)sizeof(struct dhcp_packet));
}

/* RFC 2131 §4.3.6: RENEWING (unicast to server_ip) and REBINDING (broadcast),
 * setting ciaddr = bound_ip and omitting Options 50 and 54. */
static void dhcp_send_renew_or_rebind_pkt(uint32_t xid, const uint8_t mac[6],
                                          uint32_t cur_ip, uint32_t cur_mask,
                                          uint32_t cur_gw, uint32_t srv_ip,
                                          int is_rebind) {
  uint8_t buf[sizeof(struct dhcp_packet)];
  dhcp_zero_buf(buf, (uint32_t)sizeof(buf));

  struct dhcp_packet *dhcp = (struct dhcp_packet *)buf;
  dhcp->op = 1;
  dhcp->htype = 1;
  dhcp->hlen = 6;
  dhcp->xid = htonl(xid);
  dhcp->ciaddr = cur_ip;
  for (int i = 0; i < 6; i++) dhcp->chaddr[i] = mac[i];
  dhcp->magic_cookie = htonl(DHCP_MAGIC_COOKIE);

  int opt = 0;
  dhcp->options[opt++] = 53;
  dhcp->options[opt++] = 1;
  dhcp->options[opt++] = DHCP_MSG_REQUEST;
  dhcp_append_prl(dhcp, &opt);
  dhcp->options[opt++] = 255;

  uint32_t dst_ip = 0xFFFFFFFFu;
  uint8_t dst_mac[6];
  for (int i = 0; i < 6; i++) dst_mac[i] = 0xFF;

  if (!is_rebind && srv_ip != 0u && srv_ip != 0xFFFFFFFFu) {
    uint32_t next_hop = srv_ip;
    if (cur_ip != 0u && cur_mask != 0u && cur_gw != 0u &&
        (srv_ip & cur_mask) != (cur_ip & cur_mask)) {
      next_hop = cur_gw;
    }
    if (arp_cache_lookup(next_hop, dst_mac)) {
      dst_ip = srv_ip;
      dhcp->flags = 0; /* Unicast reply */
    } else {
      /* Non-blocking ARP prime so the next retry can unicast; broadcast now. */
      net_arp_request(next_hop);
      dhcp->flags = htons(0x8000);
    }
  } else {
    dhcp->flags = htons(0x8000);
  }

  net_send_raw_udp4(cur_ip, DHCP_CLIENT_PORT, dst_ip, DHCP_SERVER_PORT,
                    dst_mac, buf, (uint16_t)sizeof(struct dhcp_packet));
}

void dhcp_rx(uint8_t* packet, uint32_t len) {
  if (!packet || len < sizeof(struct ipv4_hdr) + sizeof(struct udp_hdr) + 240u) return;

  struct ipv4_hdr *ip = (struct ipv4_hdr *)packet;
  uint32_t ip_hlen = (uint32_t)ip->ihl * 4u;
  if (ip_hlen < sizeof(struct ipv4_hdr) ||
      len < ip_hlen + sizeof(struct udp_hdr) + 240u) {
    return;
  }

  struct udp_hdr *udp = (struct udp_hdr *)(packet + ip_hlen);
  uint16_t ulen = ntohs(udp->length);
  if (ulen < sizeof(struct udp_hdr) + 240u) return;

  uint32_t dhcp_len = len - ip_hlen - sizeof(struct udp_hdr);
  uint32_t udp_pay = (uint32_t)ulen - sizeof(struct udp_hdr);
  if (udp_pay < dhcp_len) dhcp_len = udp_pay;
  if (dhcp_len < 240u) return;

  struct dhcp_packet *dhcp = (struct dhcp_packet *)(packet + ip_hlen + sizeof(struct udp_hdr));
  if (dhcp->op != 2 /* BootReply */) return;
  if (dhcp->htype != 1 || dhcp->hlen != 6) return;
  if (ntohl(dhcp->magic_cookie) != DHCP_MAGIC_COOKIE) return;

  uint8_t mac[6];
  virtio_net_get_mac(mac);
  for (int i = 0; i < 6; i++) {
    if (dhcp->chaddr[i] != mac[i]) return;
  }

  uint32_t opts_max = dhcp_len - 240u;
  if (opts_max > (uint32_t)sizeof(dhcp->options)) {
    opts_max = (uint32_t)sizeof(dhcp->options);
  }

  uint8_t msg_type = 0;
  uint32_t netmask = 0;
  uint32_t router = 0;
  uint32_t dns = 0;
  uint32_t srv_id = 0;
  uint32_t lease_sec = 0;
  uint32_t t1_sec = 0;
  uint32_t t2_sec = 0;

  uint32_t opt = 0;
  while (opt < opts_max) {
    uint8_t code = dhcp->options[opt++];
    if (code == 0) continue;   /* Pad */
    if (code == 255) break;    /* End */
    if (opt >= opts_max) break;
    uint8_t olen = dhcp->options[opt++];
    if (olen > opts_max - opt) break; /* Truncated option */

    const uint8_t *v = &dhcp->options[opt];
    if (code == 53 && olen >= 1) {
      msg_type = v[0];
    } else if (code == 1 && olen >= 4) {
      netmask = (uint32_t)v[0] | ((uint32_t)v[1] << 8) |
                ((uint32_t)v[2] << 16) | ((uint32_t)v[3] << 24);
    } else if (code == 3 && olen >= 4) {
      router = (uint32_t)v[0] | ((uint32_t)v[1] << 8) |
               ((uint32_t)v[2] << 16) | ((uint32_t)v[3] << 24);
    } else if (code == 6 && olen >= 4) {
      dns = (uint32_t)v[0] | ((uint32_t)v[1] << 8) |
            ((uint32_t)v[2] << 16) | ((uint32_t)v[3] << 24);
    } else if (code == 54 && olen >= 4) {
      srv_id = (uint32_t)v[0] | ((uint32_t)v[1] << 8) |
               ((uint32_t)v[2] << 16) | ((uint32_t)v[3] << 24);
    } else if (code == 51 && olen >= 4) {
      lease_sec = ((uint32_t)v[0] << 24) | ((uint32_t)v[1] << 16) |
                  ((uint32_t)v[2] << 8) | (uint32_t)v[3];
    } else if (code == 58 && olen >= 4) {
      t1_sec = ((uint32_t)v[0] << 24) | ((uint32_t)v[1] << 16) |
               ((uint32_t)v[2] << 8) | (uint32_t)v[3];
    } else if (code == 59 && olen >= 4) {
      t2_sec = ((uint32_t)v[0] << 24) | ((uint32_t)v[1] << 16) |
               ((uint32_t)v[2] << 8) | (uint32_t)v[3];
    }
    opt += olen;
  }

  uint64_t now_ms = timer_get_ms();
  int action = 0; /* 1=send_request, 2=bound_ack, 3=send_discover */
  uint32_t tx_xid = 0;
  uint32_t tx_req_ip = 0;
  uint32_t tx_srv_ip = 0;
  uint32_t new_ip = 0, new_mask = 0, new_router = 0;
  uint32_t new_lease_s = 0;
  int ip_changed = 0;
  int was_renew = 0;

  uint64_t fl = spinlock_acquire_irqsave(&dhcp_lock);
  if (ntohl(dhcp->xid) != dhcp_xid) {
    spinlock_release_irqrestore(&dhcp_lock, fl);
    return;
  }

  /* Ignore unsolicited DHCP replies when BOUND or INIT. */
  if (dhcp_state == DHCP_STATE_INIT || dhcp_state == DHCP_STATE_BOUND) {
    spinlock_release_irqrestore(&dhcp_lock, fl);
    return;
  }

  if (msg_type == DHCP_MSG_OFFER && dhcp_state == DHCP_STATE_SELECTING) {
    if (dhcp->yiaddr != 0u) {
      offered_ip = dhcp->yiaddr;
      server_ip = srv_id ? srv_id : ip->src_ip;
      dhcp_state = DHCP_STATE_REQUESTING;
      dhcp_tx_last_ms = now_ms;
      dhcp_retry_ms = DHCP_RETRY_INIT_MS;
      dhcp_req_retries = 0;
      tx_xid = dhcp_xid;
      tx_req_ip = offered_ip;
      tx_srv_ip = server_ip;
      action = 1;
    }
  } else if (msg_type == DHCP_MSG_ACK &&
             (dhcp_state == DHCP_STATE_REQUESTING ||
              dhcp_state == DHCP_STATE_RENEWING ||
              dhcp_state == DHCP_STATE_REBINDING)) {
    if (dhcp->yiaddr != 0u) {
      was_renew = (dhcp_state == DHCP_STATE_RENEWING ||
                   dhcp_state == DHCP_STATE_REBINDING);
      if (lease_sec == 0u) lease_sec = DHCP_DEFAULT_LEASE_SEC;
      if (lease_sec < DHCP_MIN_LEASE_SEC) lease_sec = DHCP_MIN_LEASE_SEC;
      if (lease_sec > DHCP_MAX_LEASE_SEC) lease_sec = DHCP_MAX_LEASE_SEC;
      if (t1_sec == 0u || t1_sec >= lease_sec) t1_sec = lease_sec / 2u;
      if (t2_sec == 0u || t2_sec <= t1_sec || t2_sec >= lease_sec) {
        t2_sec = (lease_sec * 7u) / 8u;
      }

      if (netmask == 0u) netmask = bound_netmask ? bound_netmask : 0x00FFFFFFu;
      if (router == 0u) router = bound_router ? bound_router : ip->src_ip;
      if (srv_id != 0u) server_ip = srv_id;
      else if (server_ip == 0u) server_ip = ip->src_ip;

      ip_changed = (!was_renew || bound_ip != dhcp->yiaddr ||
                    bound_netmask != netmask || bound_router != router);
      bound_ip = dhcp->yiaddr;
      bound_netmask = netmask;
      bound_router = router;
      lease_start_ms = now_ms;
      lease_duration_ms = (uint64_t)lease_sec * 1000ULL;
      lease_t1_ms = (uint64_t)t1_sec * 1000ULL;
      lease_t2_ms = (uint64_t)t2_sec * 1000ULL;
      dhcp_state = DHCP_STATE_BOUND;
      dhcp_req_retries = 0;

      new_ip = bound_ip;
      new_mask = bound_netmask;
      new_router = bound_router;
      new_lease_s = lease_sec;
      action = 2;
    }
  } else if (msg_type == DHCP_MSG_NAK &&
             (dhcp_state == DHCP_STATE_REQUESTING ||
              dhcp_state == DHCP_STATE_RENEWING ||
              dhcp_state == DHCP_STATE_REBINDING)) {
    dhcp_xid = dhcp_gen_xid(mac);
    dhcp_state = DHCP_STATE_SELECTING;
    dhcp_tx_last_ms = now_ms;
    dhcp_retry_ms = DHCP_RETRY_INIT_MS;
    dhcp_req_retries = 0;
    tx_xid = dhcp_xid;
    action = 3;
  }
  spinlock_release_irqrestore(&dhcp_lock, fl);

  if (action == 1) {
    uart_puts("DHCP Offer received\n");
    dhcp_send_request_selecting_pkt(tx_xid, mac, tx_req_ip, tx_srv_ip);
    uart_puts("DHCP Request sent\n");
  } else if (action == 2) {
    if (ip_changed) {
      uart_puts(was_renew ? "[DHCP] Lease renewed (config updated)\n"
                          : "DHCP Ack received\n");
      net_set_ip(new_ip, new_mask, new_router);
    } else {
      uart_puts("[DHCP] Lease renewed (lease_s=");
      print_int((int)new_lease_s);
      uart_puts(")\n");
    }
    net_send_gratuitous_arp(new_ip);
    if (new_router != 0u) net_arp_request(new_router);

    if (dns != 0u) {
      net_set_dns(dns);
      if (!was_renew) {
        uart_puts("DHCP DNS server: ");
        uint32_t nd = ntohl(dns);
        print_int((nd >> 24) & 0xFF); uart_puts(".");
        print_int((nd >> 16) & 0xFF); uart_puts(".");
        print_int((nd >> 8) & 0xFF); uart_puts(".");
        print_int(nd & 0xFF); uart_puts("\n");
      }
    } else if (!was_renew) {
      uart_puts("[DHCP] no DNS option (6) in Ack\n");
    }
  } else if (action == 3) {
    uart_puts("[DHCP] NAK received, restarting discovery\n");
    dhcp_send_discover_pkt(tx_xid, mac);
  }
}

static void dhcp_tick_inner(uint64_t now_ms, int force) {
  if (!force && !dhcp_active) return;

  uint8_t mac[6];
  int action = 0; /* 1=discover, 2=req_sel, 3=renew, 4=rebind */
  uint32_t tx_xid = 0, tx_ip = 0, tx_mask = 0, tx_gw = 0, tx_srv = 0;

  uint64_t fl = spinlock_acquire_irqsave(&dhcp_lock);
  if (dhcp_last_tick_ms != 0 &&
      (now_ms < dhcp_last_tick_ms || now_ms - dhcp_last_tick_ms < 1000u)) {
    spinlock_release_irqrestore(&dhcp_lock, fl);
    return;
  }
  dhcp_last_tick_ms = now_ms;
  virtio_net_get_mac(mac);

  if (dhcp_state == DHCP_STATE_BOUND) {
    uint64_t elapsed = (now_ms >= lease_start_ms) ? (now_ms - lease_start_ms) : 0ULL;
    if (elapsed >= lease_t1_ms) {
      dhcp_xid = dhcp_gen_xid(mac);
      dhcp_state = DHCP_STATE_RENEWING;
      dhcp_tx_last_ms = now_ms;
      dhcp_retry_ms = DHCP_RETRY_RENEW_MS;
      tx_xid = dhcp_xid;
      tx_ip = bound_ip;
      tx_mask = bound_netmask;
      tx_gw = bound_router;
      tx_srv = server_ip;
      action = 3;
    }
  } else if (dhcp_state == DHCP_STATE_RENEWING) {
    uint64_t elapsed = (now_ms >= lease_start_ms) ? (now_ms - lease_start_ms) : 0ULL;
    if (elapsed >= lease_t2_ms) {
      dhcp_xid = dhcp_gen_xid(mac);
      dhcp_state = DHCP_STATE_REBINDING;
      dhcp_tx_last_ms = now_ms;
      dhcp_retry_ms = DHCP_RETRY_RENEW_MS;
      tx_xid = dhcp_xid;
      tx_ip = bound_ip;
      tx_mask = bound_netmask;
      tx_gw = bound_router;
      tx_srv = 0u;
      action = 4;
    } else if (now_ms >= dhcp_tx_last_ms && now_ms - dhcp_tx_last_ms >= dhcp_retry_ms) {
      dhcp_tx_last_ms = now_ms;
      dhcp_retry_ms = dhcp_retry_ms * 2u;
      if (dhcp_retry_ms > DHCP_RETRY_MAX_MS) dhcp_retry_ms = DHCP_RETRY_MAX_MS;
      tx_xid = dhcp_xid;
      tx_ip = bound_ip;
      tx_mask = bound_netmask;
      tx_gw = bound_router;
      tx_srv = server_ip;
      action = 3;
    }
  } else if (dhcp_state == DHCP_STATE_REBINDING) {
    uint64_t elapsed = (now_ms >= lease_start_ms) ? (now_ms - lease_start_ms) : 0ULL;
    if (elapsed >= lease_duration_ms) {
      /* Lease expired: restart full discovery. */
      dhcp_xid = dhcp_gen_xid(mac);
      dhcp_state = DHCP_STATE_SELECTING;
      dhcp_tx_last_ms = now_ms;
      dhcp_retry_ms = DHCP_RETRY_INIT_MS;
      dhcp_req_retries = 0;
      tx_xid = dhcp_xid;
      action = 1;
    } else if (now_ms >= dhcp_tx_last_ms && now_ms - dhcp_tx_last_ms >= dhcp_retry_ms) {
      dhcp_tx_last_ms = now_ms;
      dhcp_retry_ms = dhcp_retry_ms * 2u;
      if (dhcp_retry_ms > DHCP_RETRY_MAX_MS) dhcp_retry_ms = DHCP_RETRY_MAX_MS;
      tx_xid = dhcp_xid;
      tx_ip = bound_ip;
      tx_mask = bound_netmask;
      tx_gw = bound_router;
      tx_srv = 0u;
      action = 4;
    }
  } else if (dhcp_state == DHCP_STATE_SELECTING) {
    if (now_ms >= dhcp_tx_last_ms && now_ms - dhcp_tx_last_ms >= dhcp_retry_ms) {
      dhcp_tx_last_ms = now_ms;
      dhcp_retry_ms = dhcp_retry_ms * 2u;
      if (dhcp_retry_ms > DHCP_RETRY_MAX_MS) dhcp_retry_ms = DHCP_RETRY_MAX_MS;
      tx_xid = dhcp_xid;
      action = 1;
    }
  } else if (dhcp_state == DHCP_STATE_REQUESTING) {
    if (now_ms >= dhcp_tx_last_ms && now_ms - dhcp_tx_last_ms >= dhcp_retry_ms) {
      dhcp_tx_last_ms = now_ms;
      dhcp_req_retries++;
      if (dhcp_req_retries >= 4u) {
        dhcp_xid = dhcp_gen_xid(mac);
        dhcp_state = DHCP_STATE_SELECTING;
        dhcp_retry_ms = DHCP_RETRY_INIT_MS;
        dhcp_req_retries = 0;
        tx_xid = dhcp_xid;
        action = 1;
      } else {
        dhcp_retry_ms = dhcp_retry_ms * 2u;
        if (dhcp_retry_ms > DHCP_RETRY_MAX_MS) dhcp_retry_ms = DHCP_RETRY_MAX_MS;
        tx_xid = dhcp_xid;
        tx_ip = offered_ip;
        tx_srv = server_ip;
        action = 2;
      }
    }
  }
  spinlock_release_irqrestore(&dhcp_lock, fl);

  if (action == 1) {
    dhcp_send_discover_pkt(tx_xid, mac);
  } else if (action == 2) {
    dhcp_send_request_selecting_pkt(tx_xid, mac, tx_ip, tx_srv);
  } else if (action == 3) {
    dhcp_send_renew_or_rebind_pkt(tx_xid, mac, tx_ip, tx_mask, tx_gw, tx_srv, 0);
  } else if (action == 4) {
    dhcp_send_renew_or_rebind_pkt(tx_xid, mac, tx_ip, tx_mask, tx_gw, 0u, 1);
  }
}

void dhcp_tick(uint64_t now_ms) {
  dhcp_tick_inner(now_ms, 0);
}

void dhcp_init(void) {
  uart_puts("Initializing DHCP...\n");
  spinlock_init(&dhcp_lock);

  uint8_t mac[6];
  virtio_net_get_mac(mac);
  uint64_t now_ms = timer_get_ms();

  uint64_t fl = spinlock_acquire_irqsave(&dhcp_lock);
  dhcp_xid = dhcp_gen_xid(mac);
  dhcp_state = DHCP_STATE_SELECTING;
  offered_ip = 0;
  server_ip = 0;
  dhcp_tx_last_ms = now_ms;
  dhcp_last_tick_ms = now_ms;
  dhcp_retry_ms = DHCP_RETRY_INIT_MS;
  dhcp_req_retries = 0;
  dhcp_active = 1;
  uint32_t xid = dhcp_xid;
  spinlock_release_irqrestore(&dhcp_lock, fl);

  dhcp_send_discover_pkt(xid, mac);
  uart_puts("DHCP Discover sent\n");

  /* Wait for DHCP to bind, with a 10-second timeout and periodic retries. */
  uint64_t start = now_ms;
  while (dhcp_state != DHCP_STATE_BOUND) {
    uint64_t cur_ms = timer_get_ms();
    if (cur_ms - start > 10000u) {
      uart_puts("[DHCP] Error: Initialization timeout. No DHCP server found.\n");
      return;
    }
    extern void virtio_net_handle_irq(void);
    virtio_net_handle_irq();
    dhcp_tick(cur_ms);
  }
  uart_puts("DHCP initialization complete.\n");
}

#ifdef KERNEL_MODE_UNIT_TEST
void dhcp_test_reset(int state, uint32_t xid, uint32_t cur_ip, uint32_t srv_ip,
                     uint64_t lease_ms) {
  uint64_t fl = spinlock_acquire_irqsave(&dhcp_lock);
  dhcp_active = 0;
  dhcp_state = state;
  dhcp_xid = xid;
  bound_ip = cur_ip;
  offered_ip = cur_ip;
  server_ip = srv_ip;
  bound_netmask = 0x00FFFFFFu;
  bound_router = srv_ip;
  lease_start_ms = timer_get_ms();
  lease_duration_ms = lease_ms;
  lease_t1_ms = lease_ms / 2ULL;
  lease_t2_ms = (lease_ms * 7ULL) / 8ULL;
  dhcp_last_tick_ms = 0;
  dhcp_tx_last_ms = lease_start_ms;
  dhcp_retry_ms = DHCP_RETRY_INIT_MS;
  dhcp_req_retries = 0;
  spinlock_release_irqrestore(&dhcp_lock, fl);
}

void dhcp_test_set_active(int on) {
  dhcp_active = on ? 1 : 0;
}

void dhcp_test_tick(uint64_t now_ms) {
  dhcp_tick_inner(now_ms, 1);
}

int dhcp_test_get_state(void) { return dhcp_state; }
uint32_t dhcp_test_get_xid(void) { return dhcp_xid; }
uint64_t dhcp_test_get_lease_ms(void) { return lease_duration_ms; }
uint64_t dhcp_test_get_t1_ms(void) { return lease_t1_ms; }
uint64_t dhcp_test_get_t2_ms(void) { return lease_t2_ms; }
#endif
