/* Minimal freestanding host-test shim headers for compiling real
 * src/kernel/linux_compat_netlink.c directly on macOS/Linux hosts. */
#ifndef NL_HOST_SHIM_LINUX_COMPAT_H
#define NL_HOST_SHIM_LINUX_COMPAT_H
#include <stdint.h>
#define K_AF_UNIX 1
#define K_SOCK_DGRAM 2
#define K_SOCK_RAW 3
#define K_SOCK_NONBLOCK 0x800
#define K_SOCK_CLOEXEC 0x80000
#endif
