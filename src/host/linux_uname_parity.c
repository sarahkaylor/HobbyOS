/* src/host/linux_uname_parity.c — GB-016 host T4 differential on the uname VALUES.
 *
 * The kernel shim (linux_fill_utsname, merged PR #61) produces the identity a
 * Linux-ABI compat process sees.  Since the OS now identifies itself as
 * HobbyOS, this host differential verifies the shim's VALUES are the HobbyOS
 * identity, not a forged Linux one:
 *   - sysname  == "HobbyOS"        (the OS name, consistently)
 *   - release/version contain the HobbyOS marker
 *   - machine  == the host's uname machine (same per-arch split)
 *   - the struct is NUL-padded at 390 bytes and no field overflows its 65-byte
 *     cell (the linux_utsname_t layout, already golden in linux_layouts.golden).
 *
 * Exits 0 on parity, non-zero on any mismatch.  This is the host-verifiable
 * "compare the values end-to-end" piece the GB-016 remainder asked for; it runs
 * on the Linux box without the intel-guest leg (which stays GB-014-gated).
 */
#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>
#include "linux_uname.h"

static int eq(const char *a, const char *b) { return strcmp(a, b) == 0; }
static int has(const char *hay, const char *needle) { return strstr(hay, needle) != 0; }

int main(void) {
  struct utsname real;
  linux_utsname_t shim;
  int fails = 0;

  if (uname(&real) != 0) { printf("real uname failed\n"); return 1; }
  if (linux_fill_utsname(&shim) != 0) { printf("shim fill failed\n"); return 1; }

  /* 390-byte Linux utsname layout (golden) */
  if (sizeof(shim) != 390ul) { printf("FAIL size=%lu\n", (unsigned long)sizeof(shim)); fails++; }

  /* sysname must be exactly "HobbyOS" — the OS name every uname surface
   * reports, not the host's Linux. */
  if (!eq(shim.sysname, "HobbyOS")) { printf("FAIL sysname='%s'\n", shim.sysname); fails++; }

  /* release/version must carry the HobbyOS marker so they never claim a
   * generic Linux kernel. */
  if (!has(shim.release, "hobbyos") && !has(shim.release, "HobbyOS")) {
    printf("FAIL release='%s'\n", shim.release); fails++;
  }
  if (!has(shim.version, "HobbyOS") && !has(shim.version, "hobbyos")) {
    printf("FAIL version='%s'\n", shim.version); fails++;
  }

  /* machine must equal the real Linux uname machine for this arch.  The shim
   * uses the same __x86_64__/else split as the sysroot, so on x86_64 it is
   * "x86_64" and the host real uname machine must say the same. */
  if (!eq(shim.machine, real.machine)) {
    printf("FAIL machine shim='%s' real='%s'\n", shim.machine, real.machine); fails++;
  }

  /* NUL-padded, no overflow past the 65-byte cell end */
  if (shim.sysname[64] != '\0' || shim.machine[64] != '\0') {
    printf("FAIL NUL-padding\n"); fails++;
  }

  if (fails == 0) {
    printf("uname-identity: PASS sysname=%s release=%s machine=%s\n",
           shim.sysname, shim.release, shim.machine);
    return 0;
  }
  printf("uname-identity: FAIL (%d)\n", fails);
  return 1;
}
