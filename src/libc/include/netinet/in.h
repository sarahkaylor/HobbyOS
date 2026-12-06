/*
 * netinet/in.h — IPv4/IPv6 address types for the HobbyOS sysroot.
 *
 * Linux-compatible LP64 layouts (sockaddr_in = 16 bytes, sockaddr_in6 = 28).
 * Added for the X11 client stack (icewm.md M2: libxcb/xtrans include it
 * unconditionally even when only AF_UNIX transports are used).  Byte-order
 * helpers are static inline (both targets are little-endian).
 *
 * Host (HOST_TEST): the real <netinet/in.h> via include_next.
 */
#ifndef HOBBYOS_NETINET_IN_H
#define HOBBYOS_NETINET_IN_H

#ifdef HOST_TEST
#include_next <netinet/in.h>
#else

#include <stdint.h>
#include <sys/socket.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef AF_INET6
#define AF_INET6 10
#endif
#ifndef PF_UNIX
#define PF_UNIX  AF_UNIX
#define PF_INET  AF_INET
#define PF_INET6 AF_INET6
#endif
#ifndef AF_LOCAL
#define AF_LOCAL AF_UNIX
#endif

#ifndef IPPROTO_IPV6
#define IPPROTO_IPV6 41
#endif

  typedef uint16_t in_port_t;
  typedef uint32_t in_addr_t;

  struct in_addr { in_addr_t s_addr; };

  struct in6_addr {
    union {
      uint8_t  __u6_addr8[16];
      uint16_t __u6_addr16[8];
      uint32_t __u6_addr32[4];
    } __in6_u;
  };
#define s6_addr   __in6_u.__u6_addr8
#define s6_addr16 __in6_u.__u6_addr16
#define s6_addr32 __in6_u.__u6_addr32

  struct sockaddr_in {
    uint16_t sin_family;
    in_port_t sin_port;
    struct in_addr sin_addr;
    unsigned char sin_zero[8];
  };

  struct sockaddr_in6 {
    uint16_t sin6_family;
    in_port_t sin6_port;
    uint32_t sin6_flowinfo;
    struct in6_addr sin6_addr;
    uint32_t sin6_scope_id;
  };

#define INADDR_ANY       ((in_addr_t)0x00000000)
#define INADDR_BROADCAST ((in_addr_t)0xffffffff)
#define INADDR_NONE      ((in_addr_t)0xffffffff)
#define INADDR_LOOPBACK  ((in_addr_t)0x7f000001)
#define INET_ADDRSTRLEN  16
#define INET6_ADDRSTRLEN 46

  extern const struct in6_addr in6addr_any;
  extern const struct in6_addr in6addr_loopback;
#define IN6ADDR_ANY_INIT      { { { 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0 } } }
#define IN6ADDR_LOOPBACK_INIT { { { 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 } } }

#define IN6_IS_ADDR_V4MAPPED(a)                                          \
  ((a)->s6_addr32[0] == 0 && (a)->s6_addr32[1] == 0 &&                   \
   (a)->s6_addr32[2] == __builtin_bswap32(0xffffu))
#define IN6_IS_ADDR_LOOPBACK(a)                                          \
  ((a)->s6_addr32[0] == 0 && (a)->s6_addr32[1] == 0 &&                   \
   (a)->s6_addr32[2] == 0 && (a)->s6_addr32[3] == __builtin_bswap32(1u))

/* IPv6 multicast predicates (glibc's shapes).  HobbyOS's stack is IPv4,
 * but ported code (GIO's address classification) compiles these paths. */
#define IN6_IS_ADDR_UNSPECIFIED(a)                                       \
  ((a)->s6_addr32[0] == 0 && (a)->s6_addr32[1] == 0 &&                   \
   (a)->s6_addr32[2] == 0 && (a)->s6_addr32[3] == 0)
#define IN6_IS_ADDR_V4COMPAT(a)                                          \
  ((a)->s6_addr32[0] == 0 && (a)->s6_addr32[1] == 0 &&                   \
   (a)->s6_addr32[2] == 0 && ((a)->s6_addr[12] || (a)->s6_addr[13] ||    \
                              (a)->s6_addr[14] || (a)->s6_addr[15]))
#define IN6_IS_ADDR_LINKLOCAL(a)                                         \
  ((a)->s6_addr[0] == 0xfe && ((a)->s6_addr[1] & 0xc0) == 0x80)
#define IN6_IS_ADDR_SITELOCAL(a)                                         \
  ((a)->s6_addr[0] == 0xfe && ((a)->s6_addr[1] & 0xc0) == 0xc0)
#define IN6_IS_ADDR_MULTICAST(a) ((a)->s6_addr[0] == 0xff)
#define __HB_IN6_MC_SCOPE(a, s)                                          \
  (IN6_IS_ADDR_MULTICAST(a) && (((a)->s6_addr[1] & 0x0f) == (s)))
#define IN6_IS_ADDR_MC_NODELOCAL(a) __HB_IN6_MC_SCOPE(a, 0x1)
#define IN6_IS_ADDR_MC_LINKLOCAL(a) __HB_IN6_MC_SCOPE(a, 0x2)
#define IN6_IS_ADDR_MC_SITELOCAL(a) __HB_IN6_MC_SCOPE(a, 0x5)
#define IN6_IS_ADDR_MC_ORGLOCAL(a)  __HB_IN6_MC_SCOPE(a, 0x8)
#define IN6_IS_ADDR_MC_GLOBAL(a)    __HB_IN6_MC_SCOPE(a, 0xe)

/* IPv4 class predicates (glibc shapes; network byte order). */
#define IN_CLASSA(a)      ((((in_addr_t)(a)) & 0x80000000) == 0)
#define IN_CLASSB(a)      ((((in_addr_t)(a)) & 0xc0000000) == 0x80000000)
#define IN_CLASSC(a)      ((((in_addr_t)(a)) & 0xe0000000) == 0xc0000000)
#define IN_CLASSD(a)      ((((in_addr_t)(a)) & 0xf0000000) == 0xe0000000)
#define IN_MULTICAST(a)   IN_CLASSD(a)

  static __inline__ uint16_t htons(uint16_t x) { return __builtin_bswap16(x); }
  static __inline__ uint16_t ntohs(uint16_t x) { return __builtin_bswap16(x); }
  static __inline__ uint32_t htonl(uint32_t x) { return __builtin_bswap32(x); }
  static __inline__ uint32_t ntohl(uint32_t x) { return __builtin_bswap32(x); }
#define htons htons
#define ntohs ntohs
#define htonl htonl
#define ntohl ntohl

#ifdef __cplusplus
}
#endif

#endif /* !HOST_TEST */
#endif /* HOBBYOS_NETINET_IN_H */

#ifndef HOBBYOS_IN_MULTICAST_EXTRA
#define HOBBYOS_IN_MULTICAST_EXTRA
/* Multicast socket options + request structs (Linux values).  HobbyOS's
 * stack does not implement multicast, but GIO's socket code compiles the
 * paths and applications that set these options get ENOPROTOOPT from the
 * kernel, which is the honest answer. */
#define IP_TOS               1
#define IP_TTL               2
#define IP_HDRINCL           3
#define IP_OPTIONS           4
#define IP_PKTINFO           8
#define IP_MTU_DISCOVER      10
#define IP_RECVERR           11
#define IP_RECVTTL           12
#define IP_MTU               14
#define IP_FREEBIND          15

struct ip_mreq_source {
  struct in_addr imr_multiaddr;
  struct in_addr imr_sourceaddr;
  struct in_addr imr_interface;
};
#define IP_MULTICAST_IF      32
#define IP_MULTICAST_TTL     33
#define IP_MULTICAST_LOOP    34
#define IP_ADD_MEMBERSHIP    35
#define IP_DROP_MEMBERSHIP   36
#define IP_UNBLOCK_SOURCE    37
#define IP_BLOCK_SOURCE      38
#define IP_ADD_SOURCE_MEMBERSHIP  39
#define IP_DROP_SOURCE_MEMBERSHIP 40
#define IP_MSFILTER          41

#define IPV6_UNICAST_HOPS   16
#define IPV6_MULTICAST_IF   17
#define IPV6_MULTICAST_HOPS 18
#define IPV6_MULTICAST_LOOP 19
#define IPV6_JOIN_GROUP     20
#define IPV6_LEAVE_GROUP    21
#define IPV6_V6ONLY         26

struct ip_mreq {
  struct in_addr imr_multiaddr;
  struct in_addr imr_interface;
};

struct ip_mreqn {
  struct in_addr imr_multiaddr;
  struct in_addr imr_address;
  int imr_ifindex;
};

struct ipv6_mreq {
  struct in6_addr ipv6mr_multiaddr;
  unsigned int ipv6mr_interface;
};
#endif /* HOBBYOS_IN_MULTICAST_EXTRA */
