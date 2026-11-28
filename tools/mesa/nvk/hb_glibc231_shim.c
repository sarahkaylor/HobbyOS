/* Compatibility shims so Mesa 26.2.6 (C + Rust NAK) compiled with newer
 * Clang/rustc has ZERO undefined symbol references above GLIBC_2.31.
 *
 * Linked directly into libvulkan_nouveau.so and libgallium-26.2.6.so / libGL.so.1.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* C23 strtol/strtoul/strtoll/strtoull (glibc 2.38+) when Clang targets C23 */
long
__isoc23_strtol(const char *nptr, char **endptr, int base)
{
   return strtol(nptr, endptr, base);
}

unsigned long
__isoc23_strtoul(const char *nptr, char **endptr, int base)
{
   return strtoul(nptr, endptr, base);
}

long long
__isoc23_strtoll(const char *nptr, char **endptr, int base)
{
   return strtoll(nptr, endptr, base);
}

unsigned long long
__isoc23_strtoull(const char *nptr, char **endptr, int base)
{
   return strtoull(nptr, endptr, base);
}

/* arc4random (glibc 2.36+) -- used by some Rust/LLVM runtimes */
uint32_t
arc4random(void)
{
   uint32_t val = 0;
   ssize_t n = syscall(SYS_getrandom, &val, sizeof(val), 0);
   if (n == sizeof(val))
      return val;
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint32_t)(ts.tv_nsec ^ ((uint64_t)ts.tv_sec << 16) ^ (uint32_t)getpid());
}

void
arc4random_buf(void *buf, size_t nbytes)
{
   uint8_t *p = (uint8_t *)buf;
   size_t off = 0;
   while (off < nbytes) {
      ssize_t n = syscall(SYS_getrandom, p + off, nbytes - off, 0);
      if (n > 0) {
         off += (size_t)n;
         continue;
      }
      if (n < 0 && errno == EINTR)
         continue;
      uint32_t r = arc4random();
      size_t chunk = nbytes - off < 4 ? nbytes - off : 4;
      memcpy(p + off, &r, chunk);
      off += chunk;
   }
}

/* close_range (glibc 2.34+) -- safe best-effort fallback */
int
close_range(unsigned int first, unsigned int last, int flags)
{
   (void)flags;
   if (first > last) {
      errno = EINVAL;
      return -1;
   }
   long r = syscall(436 /* __NR_close_range */, first, last, flags);
   if (r == 0 || errno != ENOSYS)
      return (int)r;
   unsigned int cap = last > 4096 ? 4096 : last;
   for (unsigned int fd = first; fd <= cap; fd++)
      close((int)fd);
   return 0;
}

/* getentropy was added in glibc 2.25; wrap safely anyway if needed */
/* pthread_cond_clockwait (glibc 2.30) is already in 2.31, no shim needed. */
