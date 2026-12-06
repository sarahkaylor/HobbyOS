/* HobbyOS sysroot: <math.h> — C99 floating point (P3.2).
 *
 * HobbyOS userland may use the FPU/SSE since F1.5 (per-process save/restore)
 * but the library never had a <math.h>: this header + src/libc/src/math.c
 * are the first slice.  Classification macros compile to compiler builtins
 * (exact, no library call); the function implementations are a portable
 * subset (see math.c for the per-function notes and the host parity test).
 *
 * Both supported targets are IEEE-754 binary64 for double/binary32 for
 * float; long double is binary64-promoted on this port (see math.c), so
 * the *l functions alias their double counterparts.
 */
#ifndef HOBBYOS_MATH_H
#define HOBBYOS_MATH_H 1

#ifdef __cplusplus
extern "C" {
#endif

  /* ---- classification (glibc's C99 values) ---- */
#define FP_INFINITE 1
#define FP_NAN 0
#define FP_NORMAL 4
#define FP_SUBNORMAL 3
#define FP_ZERO 2

#define FP_ILOGB0 (-2147483647 - 1)
#define FP_ILOGBNAN 2147483647
#define MATH_ERRNO 1
#define MATH_ERREXCEPT 2
#define math_errhandling MATH_ERRNO

#define HUGE_VAL (__builtin_huge_val())
#define HUGE_VALF (__builtin_huge_valf())
#define HUGE_VALL (__builtin_huge_vall())
#define INFINITY (__builtin_inff())
double nan(const char *tagp);
float nanf(const char *tagp);
long double nanl(const char *tagp);
#define NAN (__builtin_nanf(""))

/* ---- XSI / POSIX numerical constants (M4/L5) ----
 *
 * <math.h> is required to expose these when _XOPEN_SOURCE / _GNU_SOURCE is
 * in effect; this header exposed none, so every Mesa TU that uses M_PI,
 * M_LOG2E, ... failed with "use of undeclared identifier".  Provided
 * unconditionally (they are macros, no ABI) and guarded so a TU that gets
 * them from elsewhere still wins.  Values are the usual correctly-rounded
 * literals from the C99 rationale. */
#ifndef M_E
#define M_E        2.7182818284590452354
#endif
#ifndef M_LOG2E
#define M_LOG2E    1.4426950408889634074
#endif
#ifndef M_LOG10E
#define M_LOG10E   0.43429448190325182765
#endif
#ifndef M_LN2
#define M_LN2      0.69314718055994530942
#endif
#ifndef M_LN10
#define M_LN10     2.30258509299404568402
#endif
#ifndef M_PI
#define M_PI       3.14159265358979323846
#endif
#ifndef M_PI_2
#define M_PI_2     1.57079632679489661923
#endif
#ifndef M_PI_4
#define M_PI_4     0.78539816339744830962
#endif
#ifndef M_1_PI
#define M_1_PI     0.31830988618379067154
#endif
#ifndef M_2_PI
#define M_2_PI     0.63661977236758134308
#endif
#ifndef M_2_SQRTPI
#define M_2_SQRTPI 1.12837916709551257390
#endif
#ifndef M_SQRT2
#define M_SQRT2    1.41421356237309504880
#endif
#ifndef M_SQRT1_2
#define M_SQRT1_2  0.70710678118654752440
#endif

#define fpclassify(x)                                                          \
  __builtin_fpclassify(FP_NAN, FP_INFINITE, FP_NORMAL, FP_SUBNORMAL, FP_ZERO,  \
                       x)
#define signbit(x) __builtin_signbit(x)
#define isfinite(x) __builtin_isfinite(x)
#define isinf(x) __builtin_isinf(x)
#define isnan(x) __builtin_isnan(x)
#define isnormal(x) __builtin_isnormal(x)
#define isgreater(x, y) __builtin_isgreater((x), (y))
#define isgreaterequal(x, y) __builtin_isgreaterequal((x), (y))
#define isless(x, y) __builtin_isless((x), (y))
#define islessequal(x, y) __builtin_islessequal((x), (y))
#define islessgreater(x, y) __builtin_islessgreater((x), (y))
#define isunordered(x, y) __builtin_isunordered((x), (y))

  typedef float float_t;
  typedef double double_t;

  /* ---- functions (implemented subset marked "impl."; the rest are
   * declared for source compatibility and fail at link time if used) ---- */

  /* impl. */
  double fabs(double x);
  float fabsf(float x);
  long double fabsl(long double x);
  double fmin(double x, double y);
  float fminf(float x, float y);
  double fmax(double x, double y);
  float fmaxf(float x, float y);
  double copysign(double x, double y);
  float copysignf(float x, float y);
  double trunc(double x);
  float truncf(float x);
  long double truncl(long double x);
  double floor(double x);
  float floorf(float x);
  long double floorl(long double x);
  double ceil(double x);
  float ceilf(float x);
  long double ceill(long double x);
  double round(double x);
  float roundf(float x);
  long double roundl(long double x);
  long lround(double x);
  long lroundf(float x);
  long long llround(double x);
  long long llroundf(float x);
  double fmod(double x, double y);
  float fmodf(float x, float y);
  double sqrt(double x);
  float sqrtf(float x);
  double rint(double x);
  float rintf(float x);
  double nearbyint(double x);
  float nearbyintf(float x);
  double fdim(double x, double y);

  /* impl. (P3.2 transcendentals: software kernels, glibc-raced; see
   * math.c for the per-function accuracy notes and the ulp budgets) */
  double asin(double x);
  double atan(double x);
  double atan2(double y, double x);
  double cos(double x);
  double sin(double x);
  double tan(double x);
  double log(double x);
  double pow(double x, double y);
  double modf(double value, double *iptr);
  float modff(float value, float *iptr);
  float expf(float x);
  float tanhf(float x);

  /* declared-only (link error if referenced) */
  double acos(double x);
  void sincos(double x, double *sinp, double *cosp);
  void sincosf(float x, float *sinp, float *cosp);
  float acosf(float x);
  long double acosl(long double x);
  float asinf(float x);
  long double asinl(long double x);
  float atanf(float x);
  long double atanl(long double x);
  float atan2f(float y, float x);
  long double atan2l(long double y, long double x);
  float cosf(float x);
  long double cosl(long double x);
  float sinf(float x);
  long double sinl(long double x);
  float tanf(float x);
  long double tanl(long double x);
  double cosh(double x);
  float coshf(float x);
  long double coshl(long double x);
  double sinh(double x);
  float sinhf(float x);
  long double sinhl(long double x);
  double tanh(double x);
  long double tanhl(long double x);
  double acosh(double x);
  float acoshf(float x);
  long double acoshl(long double x);
  double asinh(double x);
  float asinhf(float x);
  long double asinhl(long double x);
  double atanh(double x);
  float atanhf(float x);
  long double atanhl(long double x);
  double exp(double x);
  long double expl(long double x);
  double exp2(double x);
  float exp2f(float x);
  long double exp2l(long double x);
  double expm1(double x);
  float expm1f(float x);
  long double expm1l(long double x);
  double frexp(double value, int *exp);
  float frexpf(float value, int *exp);
  long double frexpl(long double value, int *exp);
  double ldexp(double value, int exp);
  float ldexpf(float value, int exp);
  long double ldexpl(long double value, int exp);
  float logf(float x);
  long double logl(long double x);
  double log10(double x);
  float log10f(float x);
  long double log10l(long double x);
  double log1p(double x);
  float log1pf(float x);
  long double log1pl(long double x);
  double log2(double x);
  float log2f(float x);
  long double log2l(long double x);
  double logb(double x);
  float logbf(float x);
  long double logbl(long double x);
  long double modfl(long double value, long double *iptr);
  double scalbn(double x, int n);
  float scalbnf(float x, int n);
  long double scalbnl(long double x, int n);
  double cbrt(double x);
  float cbrtf(float x);
  long double cbrtl(long double x);
  double hypot(double x, double y);
  float hypotf(float x, float y);
  long double hypotl(long double x, long double y);
  float powf(float x, float y);
  long double powl(long double x, long double y);
  double remainder(double x, double y);
  float remainderf(float x, float y);
  long double remainderl(long double x, long double y);
  double fma(double x, double y, double z);
  float fmaf(float x, float y, float z);
  long double fmal(long double x, long double y, long double z);
  double erf(double x);
  float erff(float x);
  double erfc(double x);
  float erfcf(float x);
  double tgamma(double x);
  float tgammaf(float x);
  double lgamma(double x);
  float lgammaf(float x);

  int ilogb(double x);
  int ilogbf(float x);
  long lrint(double x);
  long lrintf(float x);
  long long llrint(double x);
  long long llrintf(float x);
  double remquo(double x, double y, int *quo);
  float remquof(float x, float y, int *quo);

  /* C23 aliases the C99 singletons use */
  float fabsf(float);
  float sqrtf(float);

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_MATH_H */
