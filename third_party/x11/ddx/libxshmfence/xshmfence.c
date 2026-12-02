/*
 * xshmfence.c -- HobbyOS libxshmfence implementation matching Linux / Debian 13
 * libxshmfence.so.1 futex wire layout byte-for-byte.
 *
 * Wire state at offset 0 of the shared memfd page:
 *   0  : untriggered, no waiters
 *   1  : triggered
 *  -1  : untriggered, waiter(s) sleeping on futex
 *
 * Cross-process wake/wait uses HobbyOS SYS_FUTEX (73), op=0 (WAIT), op=1 (WAKE)
 * on the shared mapping, interoperating directly with Linux glibc/libxshmfence
 * clients via shared physical-page futex keying.
 */
#include "xshmfence.h"

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

#define HB_XSHMFENCE_PAGE_SIZE 4096U
#define HB_SYS_FUTEX           73L
#define HB_FUTEX_WAIT          0L
#define HB_FUTEX_WAKE          1L

struct xshmfence {
    int32_t v;
};

static long hb_futex_sys(volatile int32_t *uaddr, long op, long val, long timeout_ms)
{
#ifdef __x86_64__
    long ret;
    register long rdi __asm__("rdi") = (long)uaddr;
    register long rsi __asm__("rsi") = op;
    register long rdx __asm__("rdx") = val;
    register long r10 __asm__("r10") = timeout_ms;
    __asm__ volatile("syscall\n"
                     : "=a"(ret)
                     : "a"(HB_SYS_FUTEX), "r"(rdi), "r"(rsi), "r"(rdx), "r"(r10)
                     : "rcx", "r11", "memory");
    return ret;
#elif defined(__aarch64__)
    register long x8 __asm__("x8") = HB_SYS_FUTEX;
    register long x0 __asm__("x0") = (long)uaddr;
    register long x1 __asm__("x1") = op;
    register long x2 __asm__("x2") = val;
    register long x3 __asm__("x3") = timeout_ms;
    __asm__ volatile("svc #0\n"
                     : "=r"(x0)
                     : "r"(x8), "r"(x0), "r"(x1), "r"(x2), "r"(x3)
                     : "memory");
    return x0;
#else
    (void)uaddr;
    (void)op;
    (void)val;
    (void)timeout_ms;
    return -ENOSYS;
#endif
}

int xshmfence_trigger(struct xshmfence *f)
{
    if (!f)
        return -1;
    if (__sync_bool_compare_and_swap(&f->v, 0, 1))
        return 0;
    if (__sync_val_compare_and_swap(&f->v, -1, 1) == -1) {
        long r = hb_futex_sys(&f->v, HB_FUTEX_WAKE, (long)INT_MAX, 0);
        if (r < 0 && r > -4096) {
            errno = (int)-r;
            return -1;
        }
    }
    return 0;
}

int xshmfence_await(struct xshmfence *f)
{
    if (!f)
        return -1;
    while (__sync_val_compare_and_swap(&f->v, 0, -1) != 1) {
        if (__atomic_load_n(&f->v, __ATOMIC_SEQ_CST) == 1)
            break;
        long r = hb_futex_sys(&f->v, HB_FUTEX_WAIT, -1L, -1L);
        if (r < 0 && r > -4096) {
            int err = (int)-r;
            if (err == EAGAIN || err == EINTR)
                continue;
            errno = err;
            return -1;
        }
    }
    return 0;
}

int xshmfence_query(struct xshmfence *f)
{
    if (!f)
        return 0;
    return __atomic_load_n(&f->v, __ATOMIC_ACQUIRE) == 1;
}

void xshmfence_reset(struct xshmfence *f)
{
    if (!f)
        return;
    (void)__sync_bool_compare_and_swap(&f->v, 1, 0);
}

int xshmfence_alloc_shm(void)
{
    int fd = memfd_create("xshmfence", MFD_CLOEXEC);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)HB_XSHMFENCE_PAGE_SIZE) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

struct xshmfence *xshmfence_map_shm(int fd)
{
    void *addr;
    if (fd < 0)
        return NULL;
    addr = mmap(NULL, HB_XSHMFENCE_PAGE_SIZE, PROT_READ | PROT_WRITE,
                MAP_SHARED, fd, 0);
    if (addr == MAP_FAILED)
        return NULL;
    return (struct xshmfence *)addr;
}

void xshmfence_unmap_shm(struct xshmfence *f)
{
    if (!f)
        return;
    munmap(f, HB_XSHMFENCE_PAGE_SIZE);
}
