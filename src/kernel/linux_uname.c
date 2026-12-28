/* src/kernel/linux_uname.c — GB-016 uname identity.
 *
 * The Linux-ABI uname syscall reports the real OS identity, not a foreign
 * Linux string: sysname (and therefore the `uname` command's operating-system
 * name) is "HobbyOS", with per-arch machine and a HobbyOS-marked
 * release/version.  See linux_uname.h.  Pure function, no syscall wiring here
 * (that rides GB-014's dispatch); host-buildable and T2-testable.
 */
#include "linux_uname.h"

#ifndef HB_UNAME_MACHINE
#ifdef __x86_64__
#define HB_UNAME_MACHINE "x86_64"
#else
#define HB_UNAME_MACHINE "aarch64"
#endif
#endif
/* Overridable at build time (Makefile KERNEL_RELEASE=...) so a rebuilt kernel
   package identifies itself in uname(2) and upgrade gates can observe which
   kernel image actually booted. */
#ifndef HB_UNAME_RELEASE
#define HB_UNAME_RELEASE "6.1-hobbyos"
#endif
#ifndef HB_UNAME_VERSION
#define HB_UNAME_VERSION "#1 HobbyOS"
#endif

/* Byte-wise copy (kernel is freestanding; no libc strcpy). */
static void kcopy(char *dst, const char *src, int cap) {
  int i = 0;
  for (; i < cap - 1 && src[i]; i++) dst[i] = src[i];
  for (; i < cap; i++) dst[i] = '\0';
}

int linux_fill_utsname(linux_utsname_t *u) {
  if (!u) return -1;
  kcopy(u->sysname,    "HobbyOS",    sizeof u->sysname);
  kcopy(u->nodename,   "hobbyos",    sizeof u->nodename);
  kcopy(u->release,    HB_UNAME_RELEASE, sizeof u->release);
  kcopy(u->version,    HB_UNAME_VERSION, sizeof u->version);
  kcopy(u->machine,    HB_UNAME_MACHINE, sizeof u->machine);
  kcopy(u->domainname, "(none)",     sizeof u->domainname);
  return 0;
}
