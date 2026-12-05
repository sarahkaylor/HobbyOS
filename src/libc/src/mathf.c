/*
 * mathf.c — single-precision entry points over the sysroot's double libm.
 *
 * The HobbyOS libm implements the double-precision core (Cody-Waite
 * reduction, etc.); aarch64's float ABI needs the *f symbols too, and
 * ported code (cairo's gradient math) links them directly.  The wrappers
 * are correctly rounded only to the extent double is, which is well inside
 * what rasterisation needs.
 */
#include <math.h>

#define HB_WRAP1(f, d) float f(float x) { return (float)d((double)x); }
#define HB_WRAP2(f, d) float f(float x, float y) { return (float)d((double)x, (double)y); }

HB_WRAP1(sinf, sin)
HB_WRAP1(cosf, cos)
HB_WRAP1(tanf, tan)
HB_WRAP1(asinf, asin)
HB_WRAP1(atanf, atan)
HB_WRAP1(logf, log)

HB_WRAP2(atan2f, atan2)
HB_WRAP2(powf, pow)

float nanf(const char *tagp) { (void)tagp; return (float)NAN; }

/* acos() from asin(): the sysroot has asin but not acos; the identity is
 * exact enough for rasterisation (both are correctly rounded to double). */
double acos(double x) { return 1.57079632679489661923 - asin(x); }

/* ---- small double-precision gaps cairo/pango reach ---------------------
 * Kept here (not math_ext.c) because they are one-liners over exp/log and
 * are only linked when a port needs them. */
#define HB_PI    3.14159265358979323846
#define HB_LN2   0.69314718055994530942
#define HB_LN10  2.30258509299404568402

double hypot(double x, double y) {
  double a = fabs(x), b = fabs(y), r;
  if (a < b) { double t = a; a = b; b = t; }
  if (a == 0.0) return 0.0;
  r = b / a;
  return a * sqrt(1.0 + r * r);
}

double log2(double x)  { return log(x) / HB_LN2; }
double log10(double x) { return log(x) / HB_LN10; }
double exp2(double x)  { return exp(x * HB_LN2); }

double expm1(double x) {
  if (fabs(x) < 1e-5) return x + 0.5 * x * x;
  return exp(x) - 1.0;
}

double log1p(double x) {
  if (fabs(x) < 1e-5) return x - 0.5 * x * x;
  return log(1.0 + x);
}

double sinh(double x) { double e = exp(x); return (e - 1.0 / e) * 0.5; }
double cosh(double x) { double e = exp(x); return (e + 1.0 / e) * 0.5; }
double tanh(double x) {
  double e;
  if (x > 20.0) return 1.0;
  if (x < -20.0) return -1.0;
  e = exp(2.0 * x);
  return (e - 1.0) / (e + 1.0);
}

double cbrt(double x) {
  double r = pow(fabs(x), 1.0 / 3.0);
  return x < 0 ? -r : r;
}

/* exp(): the sysroot ships only expf; range-reduced Taylor with a 14-term
 * series keeps ~1e-16 relative error on |r| <= ln2/2. */
double exp(double x) {
  double r, term, sum;
  int k;
  if (x != x) return x;
  if (x > 709.78271289338397) return __builtin_inf();
  if (x < -745.13321910194111) return 0.0;
  k = (int)(x / HB_LN2 + (x >= 0 ? 0.5 : -0.5));
  r = x - (double)k * HB_LN2;
  term = 1.0;
  sum = 1.0;
  for (int i = 1; i < 15; i++) {
    term *= r / (double)i;
    sum += term;
  }
  return ldexp(sum, k);
}

float hypotf(float x, float y) { return (float)hypot((double)x, (double)y); }

/* rounding-to-integer forms (gdk-pixbuf's scaling math) */
long lrint(double x) {
  double r = (x >= 0.0) ? floor(x + 0.5) : ceil(x - 0.5);
  return (long)r;
}
long long llrint(double x) { return (long long)lrint(x); }

void sincos(double x, double *sinp, double *cosp) {
  *sinp = sin(x);
  *cosp = cos(x);
}

void sincosf(float x, float *sinp, float *cosp) {
  *sinp = sinf(x);
  *cosp = cosf(x);
}
