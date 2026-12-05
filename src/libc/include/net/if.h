/*
 * net/if.h — network interface naming for the HobbyOS sysroot.
 *
 * HobbyOS exposes one virtio-net interface and no interface ioctls; the
 * name/index pair below is the minimal glibc shape (GIO calls
 * if_nametoindex when an application binds to a named interface or joins
 * multicast).  "eth0"/"lo" map to index 1; anything else is 0 (unknown),
 * which is the POSIX failure value.
 */
#ifndef HOBBYOS_NET_IF_H
#define HOBBYOS_NET_IF_H

#ifdef __cplusplus
extern "C" {
#endif

#define IF_NAMESIZE 16
#define IFNAMSIZ    IF_NAMESIZE

struct if_nameindex {
  unsigned int if_index;
  char *if_name;
};

unsigned int if_nametoindex(const char *ifname);
char *if_indextoname(unsigned int ifindex, char *ifname);
struct if_nameindex *if_nameindex(void);
void if_freenameindex(struct if_nameindex *ptr);

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_NET_IF_H */
