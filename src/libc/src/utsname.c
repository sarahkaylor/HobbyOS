/*
 * HobbyOS libc: uname() / gethostname() (icewm.md M2, lane xlibs-core).
 *
 * Native programs get the same identity the Linux-ABI uname syscall reports:
 * sysname "HobbyOS", nodename = $HOSTNAME when set (else "hobbyos"), the
 * build's kernel release/version markers, and machine "aarch64" / "x86_64".
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

/* Keep these consistent with src/kernel/linux_uname.c.  The kernel build
 * passes KERNEL_RELEASE via -DHB_UNAME_RELEASE; the fallbacks match the
 * default release string. */
#ifndef HB_UNAME_RELEASE
#define HB_UNAME_RELEASE "6.1-hobbyos"
#endif
#ifndef HB_UNAME_VERSION
#define HB_UNAME_VERSION "#1 HobbyOS"
#endif

#ifdef HOST_TEST
#define HB_NAME(name) hbl_##name
#else
#define HB_NAME(name) name
#endif

static const char *hb_nodename(void) {
  const char *h = getenv("HOSTNAME");
  return (h && *h) ? h : "hobbyos";
}

static void put_n(char *dst, size_t cap, const char *src) {
  size_t n = strlen(src);
  if (n >= cap) n = cap - 1;
  memcpy(dst, src, n);
  dst[n] = '\0';
}
#define put(field, src) put_n((field), sizeof(field), (src))

int HB_NAME(uname)(struct utsname *u) {
  if (!u) { errno = EFAULT; return -1; }
  memset(u, 0, sizeof *u);
  put(u->sysname, "HobbyOS");
  put(u->nodename, hb_nodename());
  put(u->release, HB_UNAME_RELEASE);
  put(u->version, HB_UNAME_VERSION);
#if defined(__aarch64__)
  put(u->machine, "aarch64");
#elif defined(__x86_64__)
  put(u->machine, "x86_64");
#else
  put(u->machine, "unknown");
#endif
#ifndef HOST_TEST
  put(u->domainname, "(none)");
#endif
  return 0;
}

int HB_NAME(gethostname)(char *name, size_t len) {
  const char *h = hb_nodename();
  size_t n = strlen(h);
  if (!name) { errno = EFAULT; return -1; }
  if (n + 1 > len) {
    if (len) { memcpy(name, h, len); }
    errno = ENAMETOOLONG;
    return -1;
  }
  memcpy(name, h, n + 1);
  return 0;
}
