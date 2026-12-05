/*
 * err.h — BSD error-reporting functions (libepoxy's dispatch uses these).
 * Output goes to stderr; err()/errx() terminate with the given status.
 */
#ifndef HOBBYOS_ERR_H
#define HOBBYOS_ERR_H

#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

void warn(const char *fmt, ...);
void warnx(const char *fmt, ...);
void err(int eval, const char *fmt, ...);
void errx(int eval, const char *fmt, ...);
void verr(int eval, const char *fmt, va_list ap);
void verrx(int eval, const char *fmt, va_list ap);
void vwarn(const char *fmt, va_list ap);
void vwarnx(const char *fmt, va_list ap);

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_ERR_H */
