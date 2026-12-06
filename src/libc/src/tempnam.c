/*
 * tempnam.c — legacy unique-name helpers (tempnam/tmpnam).
 *
 * These return an unused path; the caller still opens it (and races are
 * possible, as POSIX warns).  VLC uses tempnam() for its keystore shadow
 * file.  New code should use mkstemp().
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static unsigned long hb_temp_counter;

static unsigned long hb_temp_seed(void) {
  return (unsigned long)getpid() * 2654435761UL ^ (unsigned long)&hb_temp_counter;
}

char *tempnam(const char *dir, const char *pfx) {
  const char *base = dir;
  char *buf;
  size_t n;
  if (!base || !*base) base = getenv("TMPDIR");
  if (!base || !*base) base = "/tmp";
  if (!pfx) pfx = "tmp";
  n = strlen(base) + 1 + strlen(pfx) + 6 + 1;
  buf = malloc(n);
  if (!buf) return NULL;
  for (int i = 0; i < 100; i++) {
    unsigned long v = hb_temp_seed() + (unsigned long)i * 1103515245UL +
                      ++hb_temp_counter;
    snprintf(buf, n, "%s/%s%06lx", base, pfx, v & 0xffffffUL);
    if (access(buf, F_OK) != 0) return buf;
  }
  free(buf);
  return NULL;
}

char *tmpnam(char *s) {
  static char buf[64];
  char *out = s ? s : buf;
  unsigned long v = hb_temp_seed() + ++hb_temp_counter;
  snprintf(out, s ? 64 : sizeof(buf), "/tmp/tmp%06lx", v & 0xffffffUL);
  return out;
}
