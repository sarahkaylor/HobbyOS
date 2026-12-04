#ifndef DHCP_H
#define DHCP_H

#include <stdint.h>

/**
 * Initializes the DHCP client.
 * Constructs and broadcasts a DHCP Discover packet to obtain an IP address,
 * subnet mask, gateway router, DNS server, and lease timers.
 */
void dhcp_init(void);

/**
 * Periodic DHCP timer tick (safe to invoke from net_timer_tick()).
 * Drives T1 unicast renewal, T2 broadcast rebinding, and lease-expiry fallback.
 */
void dhcp_tick(uint64_t now_ms);

/**
 * Processes an incoming IPv4+UDP+DHCP reply packet destined to UDP port 68.
 */
void dhcp_rx(uint8_t *packet, uint32_t len);

#endif // DHCP_H
