/*
 * src/user/net_ipv6_test.c — Linux-ABI user-space acceptance test for
 * AF_INET6 dual-stack sockets, congestion control, dynamic buffer sizing,
 * TCPv6/UDPv6 loopback, and ::ffff:a.b.c.d IPv4-mapped dual-stack.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef TCP_CONGESTION
#define TCP_CONGESTION 13
#endif
#ifndef IPV6_V6ONLY
#define IPV6_V6ONLY 26
#endif
#ifndef SO_DOMAIN
#define SO_DOMAIN 39
#endif

static int fails = 0;

static void check(const char *name, int ok) {
  printf("[LP] %-48s -> %s\n", name, ok ? "PASS" : "FAIL");
  if (!ok) fails++;
}

struct cli_arg {
  uint16_t port;
  int use_v4;
};

static void *tcp_client_thread(void *arg) {
  struct cli_arg *ca = (struct cli_arg *)arg;
  usleep(50000);
  if (ca->use_v4) {
    int c = socket(AF_INET, SOCK_STREAM, 0);
    if (c >= 0) {
      struct sockaddr_in sa;
      memset(&sa, 0, sizeof(sa));
      sa.sin_family = AF_INET;
      sa.sin_port = htons(ca->port);
      inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
      if (connect(c, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
        (void)!send(c, "v4mapped", 8, 0);
      }
      usleep(50000);
      close(c);
    }
  } else {
    int c = socket(AF_INET6, SOCK_STREAM, 0);
    if (c >= 0) {
      struct sockaddr_in6 sa6;
      memset(&sa6, 0, sizeof(sa6));
      sa6.sin6_family = AF_INET6;
      sa6.sin6_port = htons(ca->port);
      sa6.sin6_addr = in6addr_loopback;
      if (connect(c, (struct sockaddr *)&sa6, sizeof(sa6)) == 0) {
        (void)!send(c, "hello6", 6, 0);
      }
      usleep(50000);
      close(c);
    }
  }
  return NULL;
}

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);

  /* 1. Socket creation, SO_DOMAIN, SO_RCVBUF/SO_SNDBUF, TCP_CONGESTION, IPV6_V6ONLY */
  int s = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
  check("socket(AF_INET6, SOCK_STREAM) >= 0", s >= 0);
  if (s >= 0) {
    int dom = 0;
    socklen_t dlen = sizeof(dom);
    check("getsockopt(SO_DOMAIN) == AF_INET6",
          getsockopt(s, SOL_SOCKET, SO_DOMAIN, &dom, &dlen) == 0 && dom == AF_INET6);

    int v6o = -1;
    socklen_t olen = sizeof(v6o);
    check("getsockopt(IPV6_V6ONLY) == 0",
          getsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &v6o, &olen) == 0 && v6o == 0);
    v6o = 1;
    check("setsockopt(IPV6_V6ONLY, 1) == 0",
          setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &v6o, sizeof(v6o)) == 0);
    v6o = 0;
    check("setsockopt(IPV6_V6ONLY, 0) == 0",
          setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &v6o, sizeof(v6o)) == 0);

    char cc[16] = {0};
    socklen_t clen = sizeof(cc);
    check("default TCP_CONGESTION == cubic",
          getsockopt(s, IPPROTO_TCP, TCP_CONGESTION, cc, &clen) == 0 &&
              strcmp(cc, "cubic") == 0);
    check("setsockopt(TCP_CONGESTION, reno) == 0",
          setsockopt(s, IPPROTO_TCP, TCP_CONGESTION, "reno", 4) == 0);
    memset(cc, 0, sizeof(cc));
    clen = sizeof(cc);
    check("getsockopt(TCP_CONGESTION) == reno",
          getsockopt(s, IPPROTO_TCP, TCP_CONGESTION, cc, &clen) == 0 &&
              strcmp(cc, "reno") == 0);

    int rbuf = 4096;
    socklen_t rlen = sizeof(rbuf);
    check("setsockopt(SO_RCVBUF, 4096) == 0",
          setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rbuf, sizeof(rbuf)) == 0);
    rbuf = 0;
    check("getsockopt(SO_RCVBUF) >= 4096",
          getsockopt(s, SOL_SOCKET, SO_RCVBUF, &rbuf, &rlen) == 0 && rbuf >= 4096);
    close(s);
  }

  /* 2. TCPv6 ::1 bind/listen/connect/accept/getsockname/getpeername/send/recv */
  int ls = socket(AF_INET6, SOCK_STREAM, 0);
  struct sockaddr_in6 bind6;
  memset(&bind6, 0, sizeof(bind6));
  bind6.sin6_family = AF_INET6;
  bind6.sin6_port = htons(47601);
  bind6.sin6_addr = in6addr_loopback;
  int one = 1;
  setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  check("bind(::1:47601) + listen",
        bind(ls, (struct sockaddr *)&bind6, sizeof(bind6)) == 0 && listen(ls, 4) == 0);

  struct sockaddr_in6 sn;
  socklen_t snlen = sizeof(sn);
  memset(&sn, 0, sizeof(sn));
  check("getsockname(::1:47601)",
        getsockname(ls, (struct sockaddr *)&sn, &snlen) == 0 &&
            sn.sin6_family == AF_INET6 && ntohs(sn.sin6_port) == 47601);

  pthread_t t6;
  struct cli_arg ca6 = { .port = 47601, .use_v4 = 0 };
  pthread_create(&t6, NULL, tcp_client_thread, &ca6);
  struct sockaddr_in6 peer6;
  socklen_t p6len = sizeof(peer6);
  memset(&peer6, 0, sizeof(peer6));
  int as = accept(ls, (struct sockaddr *)&peer6, &p6len);
  check("accept(::1) returns valid fd + AF_INET6 peer",
        as >= 0 && peer6.sin6_family == AF_INET6 &&
            memcmp(&peer6.sin6_addr, &in6addr_loopback, 16) == 0);
  if (as >= 0) {
    char buf[16] = {0};
    ssize_t n = recv(as, buf, sizeof(buf), 0);
    check("recv(::1) receives hello6", n == 6 && memcmp(buf, "hello6", 6) == 0);
    struct sockaddr_in6 gp;
    socklen_t gplen = sizeof(gp);
    check("getpeername(::1) == ::1",
          getpeername(as, (struct sockaddr *)&gp, &gplen) == 0 &&
              memcmp(&gp.sin6_addr, &in6addr_loopback, 16) == 0);
    close(as);
  }
  pthread_join(t6, NULL);
  close(ls);

  /* 3. Dual-stack :: listener accepting AF_INET 127.0.0.1 client */
  int ds = socket(AF_INET6, SOCK_STREAM, 0);
  struct sockaddr_in6 any6;
  memset(&any6, 0, sizeof(any6));
  any6.sin6_family = AF_INET6;
  any6.sin6_port = htons(47602);
  int v6o = 0;
  setsockopt(ds, IPPROTO_IPV6, IPV6_V6ONLY, &v6o, sizeof(v6o));
  check("dual-stack bind(::47602) + listen",
        bind(ds, (struct sockaddr *)&any6, sizeof(any6)) == 0 && listen(ds, 4) == 0);
  pthread_t t4;
  struct cli_arg ca4 = { .port = 47602, .use_v4 = 1 };
  pthread_create(&t4, NULL, tcp_client_thread, &ca4);
  p6len = sizeof(peer6);
  memset(&peer6, 0, sizeof(peer6));
  int ds_cli = accept(ds, (struct sockaddr *)&peer6, &p6len);
  check("dual-stack accepts IPv4 127.0.0.1 as ::ffff:127.0.0.1",
        ds_cli >= 0 && peer6.sin6_family == AF_INET6 &&
            IN6_IS_ADDR_V4MAPPED(&peer6.sin6_addr));
  if (ds_cli >= 0) {
    char buf[16] = {0};
    ssize_t n = recv(ds_cli, buf, sizeof(buf), 0);
    check("dual-stack recv v4mapped", n == 8 && memcmp(buf, "v4mapped", 8) == 0);
    close(ds_cli);
  }
  pthread_join(t4, NULL);
  close(ds);

  /* 4. UDPv6 ::1 sendto / recvfrom */
  int u_srv = socket(AF_INET6, SOCK_DGRAM, 0);
  int u_cli = socket(AF_INET6, SOCK_DGRAM, 0);
  struct sockaddr_in6 ubind;
  memset(&ubind, 0, sizeof(ubind));
  ubind.sin6_family = AF_INET6;
  ubind.sin6_port = htons(47603);
  ubind.sin6_addr = in6addr_loopback;
  check("UDPv6 bind(::1:47603)",
        bind(u_srv, (struct sockaddr *)&ubind, sizeof(ubind)) == 0);
  ssize_t snt = sendto(u_cli, "udp6msg", 7, 0,
                       (struct sockaddr *)&ubind, sizeof(ubind));
  check("UDPv6 sendto(::1:47603) == 7", snt == 7);
  struct sockaddr_in6 from6;
  socklen_t flen = sizeof(from6);
  char ubuf[16] = {0};
  ssize_t rcv = recvfrom(u_srv, ubuf, sizeof(ubuf), 0,
                         (struct sockaddr *)&from6, &flen);
  check("UDPv6 recvfrom(::1) == udp6msg",
        rcv == 7 && memcmp(ubuf, "udp6msg", 7) == 0 &&
            from6.sin6_family == AF_INET6);
  close(u_srv);
  close(u_cli);

  printf("[LP] done rc=%d\n", fails);
  return fails ? 1 : 0;
}
