/*
 * rt_compat.c — the compiler-runtime hooks libffi and compiler-rt's
 * soft-float helpers reference on bare metal.
 *
 *  - __clear_cache: the aarch64 libffi closure path calls it after writing
 *    trampolines; clang turns this into the DC/IC maintenance sequence.
 *  - __fe_getround / __fe_raise_inexact: compiler-rt's fp_add_impl uses
 *    these when rounding modes are tracked.  HobbyOS runs round-to-nearest
 *    and records no exception flags, so both answer 0.
 */
__attribute__((weak)) void __clear_cache(void *beg, void *end) {
  __builtin___clear_cache((char *)beg, (char *)end);
}

__attribute__((weak)) int __fe_getround(void) { return 0; }
__attribute__((weak)) int __fe_raise_inexact(void) { return 0; }

/* ---- 128-bit integer division (compiler-rt's ti helpers) ---------------
 * clang lowers __int128 divisions to these; libcairo's wideint path does
 * 128/128 divides.  Shift-subtract is O(128) per divide — fine for the
 * handful of calls rasterisation makes. */
typedef unsigned __int128 hb_u128;
typedef __int128 hb_s128;

static hb_u128 hb_udivmod128(hb_u128 n, hb_u128 d, hb_u128 *rem) {
  hb_u128 q = 0, r = 0;
  if (d == 0) __builtin_trap();
  for (int i = 127; i >= 0; i--) {
    r = (r << 1) | ((n >> i) & 1);
    if (r >= d) {
      r -= d;
      q |= ((hb_u128)1) << i;
    }
  }
  if (rem) *rem = r;
  return q;
}

hb_u128 __udivti3(hb_u128 n, hb_u128 d) { return hb_udivmod128(n, d, 0); }
hb_u128 __umodti3(hb_u128 n, hb_u128 d) {
  hb_u128 r;
  (void)hb_udivmod128(n, d, &r);
  return r;
}

static hb_u128 hb_abs128(hb_s128 v, int *neg) {
  if (v < 0) {
    *neg = 1;
    return (hb_u128)(-(v + 1)) + 1; /* avoid overflow at INT128_MIN */
  }
  *neg = 0;
  return (hb_u128)v;
}

hb_s128 __divti3(hb_s128 n, hb_s128 d) {
  int sn, sd;
  hb_u128 un = hb_abs128(n, &sn), ud = hb_abs128(d, &sd);
  hb_u128 q = hb_udivmod128(un, ud, 0);
  return (sn ^ sd) ? -(hb_s128)q : (hb_s128)q;
}

hb_s128 __modti3(hb_s128 n, hb_s128 d) {
  int sn, sd;
  hb_u128 un = hb_abs128(n, &sn), ud = hb_abs128(d, &sd), r;
  (void)hb_udivmod128(un, ud, &r);
  return sn ? -(hb_s128)r : (hb_s128)r;
}
