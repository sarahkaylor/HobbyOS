/*
 * err.c — the BSD <err.h> family.  HobbyOS has no program-name registry,
 * so messages are prefixed with "hobbyos: "; errno text comes from
 * strerror().  err()/errx() exit through exit() so atexit handlers run.
 */
#include <err.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void hb_vmsg(const char *fmt, va_list ap) {
  fputs("hobbyos: ", stderr);
  if (fmt) vfprintf(stderr, fmt, ap);
}

void vwarnx(const char *fmt, va_list ap) {
  hb_vmsg(fmt, ap);
  fputc('\n', stderr);
}

void vwarn(const char *fmt, va_list ap) {
  hb_vmsg(fmt, ap);
  fprintf(stderr, ": %s\n", strerror(errno));
}

void warnx(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vwarnx(fmt, ap);
  va_end(ap);
}

void warn(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vwarn(fmt, ap);
  va_end(ap);
}

void verrx(int eval, const char *fmt, va_list ap) {
  vwarnx(fmt, ap);
  exit(eval);
}

void verr(int eval, const char *fmt, va_list ap) {
  vwarn(fmt, ap);
  exit(eval);
}

void errx(int eval, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  verrx(eval, fmt, ap);
  va_end(ap);
  exit(eval);
}

void err(int eval, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  verr(eval, fmt, ap);
  va_end(ap);
  exit(eval);
}
