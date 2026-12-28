#ifndef LINUX_UNAME_H
#define LINUX_UNAME_H

#include "linux_layout.h"

/* GB-016: HobbyOS uname identity for the compat surface.
 *
 * This fills the Linux `struct utsname` layout with the OS's real identity:
 * sysname "HobbyOS", machine "x86_64" on x86_64 and "aarch64" on arm, plus a
 * HobbyOS-marked release/version so every compat uname() (and the `uname`
 * command built on it) reports HobbyOS consistently, not Linux.
 *
 * Pure function, no syscall wiring here (that rides GB-014's dispatch):
 * host-buildable and T2-testable.  Returns 0. */
int linux_fill_utsname(linux_utsname_t *u);

#endif /* LINUX_UNAME_H */
