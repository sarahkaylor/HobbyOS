/*
 * netif.c — the one-interface if_nameindex() family (see net/if.h).
 * HobbyOS's network stack has a single virtio-net device; these calls let
 * ported code (GIO's multicast/bind-by-interface paths) link and either
 * find "eth0"/"lo" or get the POSIX "unknown" answer.
 */
#include <string.h>
#include <net/if.h>

static int name_is(const char *a, const char *b) {
  return a && b && strcmp(a, b) == 0;
}

unsigned int if_nametoindex(const char *ifname) {
  if (name_is(ifname, "eth0") || name_is(ifname, "lo") || name_is(ifname, "eth1"))
    return 1;
  return 0;
}

char *if_indextoname(unsigned int ifindex, char *ifname) {
  if (ifindex != 1 || !ifname) return 0;
  strcpy(ifname, "eth0");
  return ifname;
}

static struct if_nameindex hb_ifaces[2];

struct if_nameindex *if_nameindex(void) {
  hb_ifaces[0].if_index = 1;
  hb_ifaces[0].if_name = (char *)"eth0";
  hb_ifaces[1].if_index = 0;
  hb_ifaces[1].if_name = 0;
  return hb_ifaces;
}

void if_freenameindex(struct if_nameindex *ptr) { (void)ptr; }
