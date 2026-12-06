/*
 * stack_chk.c — SSP runtime for userland code built with
 * -fstack-protector-strong (VLC and most autotools projects).  The guard is
 * a fixed per-boot value; HobbyOS has no ASLR yet, matching the existing
 * threat model.  A canary mismatch is fatal.
 */
#include <stdint.h>
#include <stdlib.h>

uintptr_t __stack_chk_guard = 0x484f4253594f5301ULL;

void __stack_chk_fail(void) {
  abort();
}
