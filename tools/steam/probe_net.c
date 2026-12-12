/* tools/steam/probe_net.c — what the Steam bootstrapper's HTTP path needs from
 * the compat layer, asked one syscall at a time and printed as [NET] rows.
 *
 * Built against the same glibc 2.31 pin the client runs on and executed as the
 * guest's only wave member, so a failure is attributable: getaddrinfo, then a
 * TCP connect, then a bare "GET /steam_client_steamrt64" over the socket.
 *
 * On a Linux host the same binary prints the reference rows, so a HobbyOS row
 * that differs is the compat layer's, not the network's.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

static void row(const char *what, long v) { printf("[NET] %s=%ld\n", what, v); }

int main(int argc, char **argv) {
  const char *host = argc > 1 ? argv[1] : "client-update.steamstatic.com";
  const char *port = argc > 2 ? argv[2] : "443";
  printf("[NET] start host=%s port=%s\n", host, port);
  printf("[NET] resolv.conf:\n");
  FILE *f = fopen("/etc/resolv.conf", "r");
  if (!f) {
    printf("[NET] no /etc/resolv.conf errno=%d\n", errno);
  } else {
    char line[256];
    while (fgets(line, sizeof line, f)) printf("[NET] | %s", line);
    fclose(f);
  }

  struct addrinfo hints, *res = 0;
  memset(&hints, 0, sizeof hints);
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  errno = 0;
  int g = getaddrinfo(host, port, &hints, &res);
  printf("[NET] getaddrinfo rc=%d (%s) errno=%d\n", g,
         g ? gai_strerror(g) : "ok", g ? errno : 0);
  int seen4 = 0, seen6 = 0;
  for (struct addrinfo *a = res; a; a = a->ai_next) {
    char buf[64] = "?";
    if (a->ai_family == AF_INET) {
      inet_ntop(AF_INET, &((struct sockaddr_in *)a->ai_addr)->sin_addr, buf,
                sizeof buf);
      seen4++;
    } else if (a->ai_family == AF_INET6) {
      inet_ntop(AF_INET6, &((struct sockaddr_in6 *)a->ai_addr)->sin6_addr, buf,
                sizeof buf);
      seen6++;
    }
    printf("[NET] addr family=%d %s\n", a->ai_family, buf);
  }
  row("v4", seen4);
  row("v6", seen6);

  /* Connect exactly the way a plain HTTP client would: blocking socket, no
   * timeout, to the first IPv4 answer. */
  int tried = 0;
  for (struct addrinfo *a = res; a; a = a->ai_next) {
    if (a->ai_family != AF_INET) continue;
    int s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
    row("socket", s);
    if (s < 0) { row("socket_errno", errno); continue; }
    int c = connect(s, a->ai_addr, a->ai_addrlen);
    row("connect", c);
    if (c != 0) { row("connect_errno", errno); close(s); continue; }
    const char *req = "GET /steam_client_steamrt64 HTTP/1.1\r\n"
                      "Host: client-update.steamstatic.com\r\n"
                      "Connection: close\r\n\r\n";
    ssize_t w = write(s, req, strlen(req));
    row("write", w);
    char buf[512];
    ssize_t r = read(s, buf, sizeof buf - 1);
    row("read", r);
    if (r > 0) {
      buf[r] = 0;
      /* Print the status line only (binary TLS bytes would flood the log). */
      char *nl = strchr(buf, '\n');
      if (nl) *nl = 0;
      printf("[NET] reply: %s\n", buf);
    } else {
      row("read_errno", errno);
    }
    close(s);
    tried++;
    if (tried >= 1) break; /* first IPv4 answer is the verdict */
  }
  if (res) freeaddrinfo(res);
  printf("[NET] done\n");
  return 0;
}
