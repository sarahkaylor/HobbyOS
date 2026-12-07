/*
 * tools/rw/test_netlink_uevent.c — Host integration test compiling the REAL
 * src/kernel/linux_compat_netlink.c to verify NETLINK_KOBJECT_UEVENT (15)
 * support required by Debian 13 libudev.so.1 / Unity SDL_UDEV_Init() while
 * preserving NETLINK_ROUTE (0) behavior and rejecting unsupported protocols.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define K_AF_UNIX 1
#define K_SOCK_DGRAM 2
#define K_SOCK_RAW 3
#define K_SOCK_NONBLOCK 0x800
#define K_SOCK_CLOEXEC 0x80000
#define L_AF_NETLINK 16
#define L_NETLINK_ROUTE 0
#define L_NETLINK_AUDIT 9
#define L_NETLINK_KOBJECT_UEVENT 15
#define L_EPROTONOSUPPORT 93
#define L_EOPNOTSUPP 95

struct process {
  int pid;
};
struct usock {
  int id;
};

/* Prototypes from src/kernel/linux_compat_netlink.c */
extern int linux_netlink_is(struct process *p, int fd);
extern int linux_netlink_socket(struct process *p, int type, int protocol);
extern int linux_netlink_bind(struct process *p, int fd, const uint8_t *sa, int len);
extern void linux_netlink_name(struct process *p, int fd, int self, uint8_t *sa);
extern int linux_netlink_send(struct process *p, int fd, const uint8_t *req, int len);

/* ---- Minimal in-memory fd/usock table backing linux_compat_netlink.c ---- */
#define MAX_FD 64
struct gfd_entry {
  int used;
  struct usock *u;
  int end;
};
static struct gfd_entry g_gfds[MAX_FD];
static int g_proc_fd[MAX_FD];
static struct usock g_usocks[MAX_FD];
static int g_next_usock = 0;
static int g_usock_sends = 0;
static int g_last_send_len = 0;

static void reset_fdt(void) {
  memset(g_gfds, 0, sizeof(g_gfds));
  for (int i = 0; i < MAX_FD; i++) g_proc_fd[i] = -1;
  memset(g_usocks, 0, sizeof(g_usocks));
  g_next_usock = 0;
  g_usock_sends = 0;
  g_last_send_len = 0;
}

uint32_t net_get_ip(void) { return 0x7f0aa8c0u; /* 192.168.10.127 */ }
struct process *process_group(struct process *p) { return p; }
int linux_ns_net_id(struct process *p) { (void)p; return 0; }

int fs_fd_gfd(struct process *p, int fd) {
  (void)p;
  if (fd < 0 || fd >= MAX_FD) return -1;
  return g_proc_fd[fd];
}

struct usock *fs_gfd_usock(int gfd, int *end) {
  if (gfd < 0 || gfd >= MAX_FD || !g_gfds[gfd].used) return NULL;
  if (end) *end = g_gfds[gfd].end;
  return g_gfds[gfd].u;
}

int fs_detach_fd(struct process *p, int fd) {
  (void)p;
  if (fd < 0 || fd >= MAX_FD) return -1;
  int g = g_proc_fd[fd];
  g_proc_fd[fd] = -1;
  return g;
}

void fs_close_global(int g_fd) {
  if (g_fd >= 0 && g_fd < MAX_FD) g_gfds[g_fd].used = 0;
}

int file_close(struct process *p, int fd) {
  (void)p;
  if (fd < 0 || fd >= MAX_FD || g_proc_fd[fd] < 0) return -1;
  int g = g_proc_fd[fd];
  g_proc_fd[fd] = -1;
  g_gfds[g].used = 0;
  return 0;
}

int file_socketpair(struct process *p, int domain, int type, int proto, int fds[2]) {
  (void)p;
  (void)domain;
  (void)type;
  (void)proto;
  if (g_next_usock >= MAX_FD) return -12;
  struct usock *u = &g_usocks[g_next_usock++];
  u->id = g_next_usock;
  int found = 0;
  for (int i = 3; i < MAX_FD && found < 2; i++) {
    if (g_proc_fd[i] < 0) {
      int g = -1;
      for (int k = 0; k < MAX_FD; k++) {
        if (!g_gfds[k].used) { g = k; break; }
      }
      if (g < 0) return -24;
      g_gfds[g].used = 1;
      g_gfds[g].u = u;
      g_gfds[g].end = found;
      g_proc_fd[i] = g;
      fds[found++] = i;
    }
  }
  return found == 2 ? 0 : -24;
}

int usock_send(struct usock *u, int end, const void *buf, int len, int nonblock) {
  (void)u;
  (void)end;
  (void)buf;
  (void)nonblock;
  g_usock_sends++;
  g_last_send_len = len;
  return len;
}

/* ---- Checks ------------------------------------------------------------- */
static int g_checks = 0;
static int g_fails = 0;
#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    g_checks++;                                                                \
    if (!(cond)) {                                                             \
      g_fails++;                                                               \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (msg));          \
    }                                                                          \
  } while (0)

static uint16_t rd16(const uint8_t *b) {
  return (uint16_t)(b[0] | ((uint16_t)b[1] << 8));
}
static uint32_t rd32(const uint8_t *b) {
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
         ((uint32_t)b[3] << 24);
}

int main(void) {
  struct process proc = { .pid = 42 };
  reset_fdt();

  /* 1. Debian 13 libudev / SDL_UDEV_Init() monitor socket */
  int ufd = linux_netlink_socket(&proc,
                                 K_SOCK_RAW | K_SOCK_NONBLOCK | K_SOCK_CLOEXEC,
                                 L_NETLINK_KOBJECT_UEVENT);
  CHECK(ufd >= 0, "NETLINK_KOBJECT_UEVENT socket(SOCK_RAW|NONBLOCK|CLOEXEC) succeeds");
  if (ufd >= 0) {
    CHECK(linux_netlink_is(&proc, ufd) == 1,
          "NETLINK_KOBJECT_UEVENT fd recognized by linux_netlink_is()");
    uint8_t sa[12];
    memset(sa, 0, sizeof(sa));
    sa[0] = L_AF_NETLINK;
    sa[8] = 2; /* udev group = 2 */
    CHECK(linux_netlink_bind(&proc, ufd, sa, 12) == 0,
          "NETLINK_KOBJECT_UEVENT bind(groups=2) succeeds");
    uint8_t got[12];
    linux_netlink_name(&proc, ufd, 1, got);
    CHECK(rd16(got) == L_AF_NETLINK && rd32(got + 4) == 42u && rd32(got + 8) == 2u,
          "NETLINK_KOBJECT_UEVENT getsockname returns {AF_NETLINK, pid=42, groups=2}");

    /* Sending a netlink request to a uevent socket must NOT invoke RTM_* route dumps */
    uint8_t dummy[16];
    memset(dummy, 0, sizeof(dummy));
    dummy[0] = 16;
    dummy[4] = 18; /* RTM_GETLINK */
    dummy[6] = 0x01;
    dummy[7] = 0x03;
    int sr = linux_netlink_send(&proc, ufd, dummy, sizeof(dummy));
    CHECK(sr == -L_EOPNOTSUPP && g_usock_sends == 0,
          "NETLINK_KOBJECT_UEVENT send returns -EOPNOTSUPP without route dump");
    file_close(&proc, ufd);
  }

  /* 2. SOCK_DGRAM variant of NETLINK_KOBJECT_UEVENT also works */
  int ufd2 = linux_netlink_socket(&proc, K_SOCK_DGRAM | K_SOCK_CLOEXEC,
                                  L_NETLINK_KOBJECT_UEVENT);
  CHECK(ufd2 >= 0, "NETLINK_KOBJECT_UEVENT SOCK_DGRAM succeeds");
  if (ufd2 >= 0) file_close(&proc, ufd2);

  /* 3. Unsupported protocols (e.g., NETLINK_AUDIT) still return -EPROTONOSUPPORT */
  int afd = linux_netlink_socket(&proc, K_SOCK_RAW, L_NETLINK_AUDIT);
  CHECK(afd == -L_EPROTONOSUPPORT,
        "unsupported NETLINK_AUDIT still returns -EPROTONOSUPPORT");

  /* 4. Existing NETLINK_ROUTE RTM_GETLINK dump stays intact */
  int rfd = linux_netlink_socket(&proc, K_SOCK_RAW | K_SOCK_CLOEXEC, L_NETLINK_ROUTE);
  CHECK(rfd >= 0, "NETLINK_ROUTE socket still succeeds");
  if (rfd >= 0) {
    uint8_t req[20];
    memset(req, 0, sizeof(req));
    req[0] = 20;
    req[4] = 18; /* RTM_GETLINK */
    req[6] = 0x01;
    req[7] = 0x03; /* NLM_F_REQUEST | NLM_F_DUMP */
    int sr = linux_netlink_send(&proc, rfd, req, sizeof(req));
    CHECK(sr == (int)sizeof(req) && g_usock_sends == 1 && g_last_send_len > 32,
          "NETLINK_ROUTE RTM_GETLINK dump still produces interface reply");
    file_close(&proc, rfd);
  }

  printf("netlink_uevent: %d checks, %d failures\n", g_checks, g_fails);
  return g_fails ? 1 : 0;
}
