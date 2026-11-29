#ifndef HB_PRESENT_STATS_H
#define HB_PRESENT_STATS_H

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum {
   HB_PS_ACQ = 0,
   HB_PS_SUB,
   HB_PS_WAIT,
   HB_PS_FLIP,
   HB_PS_GEOM,
   HB_PS_N
};

struct hb_pstats {
   uint64_t t_last_ns;
   uint64_t frames;
   uint64_t scanout_ok;
   uint64_t putimage;
   uint64_t refused;
   uint64_t cyc[HB_PS_N];
   uint64_t cnt[HB_PS_N];
   uint32_t enabled;
   uint32_t inited;
};

#ifdef HB_PSTATS_DEFINE
struct hb_pstats hb_pstats_g;
#else
extern struct hb_pstats hb_pstats_g;
#endif

static inline const char *
hb_getenv(const char *name)
{
   const char *v = getenv(name);
   return (v && *v) ? v : NULL;
}

static inline uint64_t
hb_tsc(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline void
hb_pstats_init(void)
{
   if (hb_pstats_g.inited)
      return;
   hb_pstats_g.inited = 1;
   const char *e = hb_getenv("HB_PSTATS");
   hb_pstats_g.enabled = (!e || e[0] != '0') ? 1u : 0u;
   hb_pstats_g.t_last_ns = hb_tsc();
}

static inline void
hb_pstats_add(int idx, uint64_t dt_ns)
{
   hb_pstats_init();
   if (!hb_pstats_g.enabled || idx < 0 || idx >= HB_PS_N)
      return;
   __atomic_fetch_add(&hb_pstats_g.cyc[idx], dt_ns, __ATOMIC_RELAXED);
   __atomic_fetch_add(&hb_pstats_g.cnt[idx], 1, __ATOMIC_RELAXED);
}

static inline void
hb_pstats_present(int mode, int refused)
{
   hb_pstats_init();
   if (!hb_pstats_g.enabled)
      return;
   uint64_t f = __atomic_add_fetch(&hb_pstats_g.frames, 1, __ATOMIC_RELAXED);
   if (mode == 1)
      __atomic_fetch_add(&hb_pstats_g.scanout_ok, 1, __ATOMIC_RELAXED);
   else
      __atomic_fetch_add(&hb_pstats_g.putimage, 1, __ATOMIC_RELAXED);
   if (refused)
      __atomic_fetch_add(&hb_pstats_g.refused, 1, __ATOMIC_RELAXED);

   if ((f & 63u) != 0)
      return;
   uint64_t now = hb_tsc();
   uint64_t prev = hb_pstats_g.t_last_ns;
   uint64_t dt = now - prev;
   if (dt < 2000000000ull)
      return;
   if (!__atomic_compare_exchange_n(&hb_pstats_g.t_last_ns, &prev, now, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      return;

   uint64_t frames = __atomic_exchange_n(&hb_pstats_g.frames, 0, __ATOMIC_RELAXED);
   uint64_t sc = __atomic_exchange_n(&hb_pstats_g.scanout_ok, 0, __ATOMIC_RELAXED);
   uint64_t pi = __atomic_exchange_n(&hb_pstats_g.putimage, 0, __ATOMIC_RELAXED);
   uint64_t rf = __atomic_exchange_n(&hb_pstats_g.refused, 0, __ATOMIC_RELAXED);
   uint64_t c_sub = __atomic_exchange_n(&hb_pstats_g.cyc[HB_PS_SUB], 0, __ATOMIC_RELAXED);
   uint64_t c_wait = __atomic_exchange_n(&hb_pstats_g.cyc[HB_PS_WAIT], 0, __ATOMIC_RELAXED);
   uint64_t c_flip = __atomic_exchange_n(&hb_pstats_g.cyc[HB_PS_FLIP], 0, __ATOMIC_RELAXED);
   uint64_t n_sub = __atomic_exchange_n(&hb_pstats_g.cnt[HB_PS_SUB], 0, __ATOMIC_RELAXED);
   uint64_t n_wait = __atomic_exchange_n(&hb_pstats_g.cnt[HB_PS_WAIT], 0, __ATOMIC_RELAXED);
   uint64_t n_flip = __atomic_exchange_n(&hb_pstats_g.cnt[HB_PS_FLIP], 0, __ATOMIC_RELAXED);
   uint64_t c_q = __atomic_exchange_n(&hb_pstats_g.cyc[HB_PS_ACQ], 0, __ATOMIC_RELAXED);
   uint64_t n_q = __atomic_exchange_n(&hb_pstats_g.cnt[HB_PS_ACQ], 0, __ATOMIC_RELAXED);
   double secs = (double)dt / 1e9;
   double fps = secs > 0.0 ? (double)frames / secs : 0.0;
   const char *path = (sc && !pi) ? "scanout" : (sc ? "mixed" : "x11");
   fprintf(stderr,
           "[HBP] pid=%d n=%llu fps=%.1f path=%s sub=%llu/%llu wait=%llu/%llu qwait=%llu/%llu flip=%llu/%llu scanout=%llu putimage=%llu refused=%llu\n",
           (int)getpid(), (unsigned long long)frames, fps, path,
           (unsigned long long)(n_sub ? c_sub / (n_sub * 1000ull) : 0ull),
           (unsigned long long)n_sub,
           (unsigned long long)(n_wait ? c_wait / (n_wait * 1000ull) : 0ull),
           (unsigned long long)n_wait,
           (unsigned long long)(n_q ? c_q / (n_q * 1000ull) : 0ull),
           (unsigned long long)n_q,
           (unsigned long long)(n_flip ? c_flip / (n_flip * 1000ull) : 0ull),
           (unsigned long long)n_flip,
           (unsigned long long)sc, (unsigned long long)pi, (unsigned long long)rf);
}

#endif /* HB_PRESENT_STATS_H */
