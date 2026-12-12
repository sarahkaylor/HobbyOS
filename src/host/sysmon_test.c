/*
 * sysmon_test.c - Host unit, interaction, wire-protocol, and pixel rendering
 * tests for the HobbyOS Graphical Task Manager (src/user/sysmon.c).
 *
 * Includes src/user/sysmon.c directly (with main renamed) so all internal
 * formatters, history buffers, sorting/selection logic, hit-testing, wire
 * decoder, End Task modal/protection flow, and 32bpp pixel rendering can be
 * exercised deterministically on the host without QEMU.
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../user_include/libc.h"

#define main sysmon_app_main
#include "../user/sysmon.c"
#undef main

/* ================================================================== */
/* Check framework                                                     */
/* ================================================================== */

static int checks_run = 0;
static int checks_failed = 0;

static void check(int ok, const char *name) {
  checks_run++;
  if (ok) {
    printf("PASS: %s\n", name);
  } else {
    checks_failed++;
    printf("FAIL: %s\n", name);
  }
}

static void check_int(long got, long want, const char *name) {
  checks_run++;
  if (got == want) {
    printf("PASS: %s\n", name);
  } else {
    checks_failed++;
    printf("FAIL: %s (got %ld, want %ld)\n", name, got, want);
  }
}

static void check_str(const char *got, const char *want, const char *name) {
  checks_run++;
  if (got != NULL && want != NULL && strcmp(got, want) == 0) {
    printf("PASS: %s\n", name);
  } else {
    checks_failed++;
    printf("FAIL: %s\n      got  \"%s\"\n      want \"%s\"\n",
           name, got ? got : "(null)", want ? want : "(null)");
  }
}

/* ================================================================== */
/* Test fixtures & injectable mocks                                    */
/* ================================================================== */

static struct sys_stat g_mock_stat;
static int g_mock_sysstat_rc = 0;
static int g_mock_sysstat_calls = 0;
static int g_mock_kill_calls = 0;
static int g_mock_kill_pid = -1;
static int g_mock_kill_sig = -1;
static int g_mock_kill_rc = 0;
static int g_mock_remove_on_kill = 0;

static int mock_sysstat(struct sys_stat *out, size_t size) {
  g_mock_sysstat_calls++;
  if (g_mock_sysstat_rc != 0) return g_mock_sysstat_rc;
  if (!out || size < sizeof(struct sys_stat)) return -1;
  *out = g_mock_stat;
  return 0;
}

static int mock_kill(int pid, int sig) {
  g_mock_kill_calls++;
  g_mock_kill_pid = pid;
  g_mock_kill_sig = sig;
  if (g_mock_kill_rc != 0) return g_mock_kill_rc;
  if (g_mock_remove_on_kill) {
    for (uint32_t i = 0; i < g_mock_stat.proc_count; i++) {
      if (g_mock_stat.procs[i].pid == pid) {
        for (uint32_t j = i + 1; j < g_mock_stat.proc_count; j++) {
          g_mock_stat.procs[j - 1] = g_mock_stat.procs[j];
        }
        g_mock_stat.proc_count--;
        if (g_mock_stat.total_proc_count > 0) g_mock_stat.total_proc_count--;
        break;
      }
    }
  }
  return 0;
}

static struct sys_proc_stat mkproc(int32_t pid, const char *name,
                                   uint32_t cpu_x10, uint64_t mem_bytes,
                                   const char *path, uint32_t flags) {
  struct sys_proc_stat p;
  memset(&p, 0, sizeof(p));
  p.pid = pid;
  p.parent_pid = 1;
  p.state = 2;
  p.flags = flags;
  p.thread_count = 1;
  p.cpu_pct_x10 = cpu_x10;
  p.mem_bytes = mem_bytes;
  p.mem_vsize_bytes = mem_bytes * 2ULL;
  if (name) snprintf(p.name, sizeof(p.name), "%s", name);
  if (path) snprintf(p.exe_path, sizeof(p.exe_path), "%s", path);
  return p;
}

static void init_sample_stat(uint32_t ncpu, uint64_t seq) {
  memset(&g_mock_stat, 0, sizeof(g_mock_stat));
  g_mock_stat.version = SYSSTAT_VERSION;
  g_mock_stat.num_cpus = ncpu;
  g_mock_stat.cpu_window_valid = 1;
  g_mock_stat.sample_seq = seq;
  g_mock_stat.uptime_ms = 754000ULL; /* 00:12:34 */
  g_mock_stat.mem_total_bytes = 64ULL * 1024 * 1024;
  g_mock_stat.mem_used_bytes = 24ULL * 1024 * 1024;
  g_mock_stat.mem_free_bytes = 40ULL * 1024 * 1024;
  /* Memory composition: the process table below sums to 18.6 MiB, the block
   * cache is 6 MiB of the 8 MiB reclaimable cache (2 MiB clean page cache). */
  g_mock_stat.mem_proc_bytes = 4ULL * 1024 * 1024 + 64ULL * 1024 +
                               12ULL * 1024 * 1024 + 512ULL * 1024 +
                               2ULL * 1024 * 1024;
  g_mock_stat.mem_blk_cache_bytes = 6ULL * 1024 * 1024;
  g_mock_stat.mem_cached_kib = 8192u;

  uint32_t sum = 0;
  for (uint32_t c = 0; c < ncpu && c < SYSSTAT_MAX_CPUS; c++) {
    uint32_t v = (200u + (c * 175u)) % 950u;
    g_mock_stat.cpu_pct_x10[c] = v;
    sum += v;
  }
  g_mock_stat.total_cpu_pct_x10 = sum;

  g_mock_stat.procs[0] = mkproc(1, "DESKTOP.BIN", 125, 4ULL * 1024 * 1024,
                                "/DESKTOP.BIN", SYSSTAT_PF_PROTECTED);
  g_mock_stat.procs[1] = mkproc(2, "flusher", 10, 64ULL * 1024,
                                "[kernel]",
                                SYSSTAT_PF_KERNEL | SYSSTAT_PF_PROTECTED);
  g_mock_stat.procs[2] = mkproc(5, "WORKER.BIN", 2000, 12ULL * 1024 * 1024,
                                "/BIN/WORKER.BIN", 0);
  g_mock_stat.procs[3] = mkproc(7, "CALC.BIN", 500, 512ULL * 1024,
                                "/CALC.BIN", 0);
  g_mock_stat.procs[4] = mkproc(9, "SYSMON.BIN", 15, 2ULL * 1024 * 1024,
                                "/SYSMON.BIN", 0);
  g_mock_stat.proc_count = 5;
  g_mock_stat.total_proc_count = 5;
  g_mock_stat.thread_total_count = 7;
}

static void reset_env(void) {
  sm_reset_state();
  sm_sysstat_hook = mock_sysstat;
  sm_kill_hook = mock_kill;
  sm_self_pid = 9;
  g_mock_sysstat_rc = 0;
  g_mock_sysstat_calls = 0;
  g_mock_kill_calls = 0;
  g_mock_kill_pid = -1;
  g_mock_kill_sig = -1;
  g_mock_kill_rc = 0;
  g_mock_remove_on_kill = 0;
}

static int count_color_in_rect(const uint32_t *buf, int bw, int bh,
                               const struct sm_rect *r, uint32_t col) {
  int n = 0;
  int x0 = r->x < 0 ? 0 : r->x;
  int y0 = r->y < 0 ? 0 : r->y;
  int x1 = r->x + r->w;
  int y1 = r->y + r->h;
  if (x1 > bw) x1 = bw;
  if (y1 > bh) y1 = bh;
  for (int y = y0; y < y1; y++) {
    for (int x = x0; x < x1; x++) {
      if (buf[(size_t)y * (size_t)bw + (size_t)x] == col) n++;
    }
  }
  return n;
}

/* ================================================================== */
/* 1. Constants & locked ABI sizes                                     */
/* ================================================================== */

static void t_constants_and_abi(void) {
  printf("--- constants & ABI ---\n");
  check_str(SYSMON_TITLE, "SysMon", "window title is SysMon");
  check_str(SYSMON_MARKER, "[APP] SYSMON started\n",
            "startup marker preserved exactly");
  check_int(SYSMON_REFRESH_MS, 1000, "refresh period is 1000 ms");
  check_int(SM_HIST_LEN, 60, "history holds 60 samples");
  check_int(SM_SORT_COUNT, 4, "strictly 4 sortable process columns");
  check_int((long)sizeof(struct sys_proc_stat), 336,
            "ABI: sizeof(struct sys_proc_stat) == 336");
  check_int((long)sizeof(struct sys_stat), 43160,
            "ABI: sizeof(struct sys_stat) == 43160");
  check_int(SYSSTAT_VERSION, 2, "ABI: SYSSTAT_VERSION == 2");
  check_int(SYSSTAT_MAX_CPUS, 16, "ABI: SYSSTAT_MAX_CPUS == 16");
  check_int(SYSSTAT_MAX_PROCS, 128, "ABI: SYSSTAT_MAX_PROCS == 128");
}

/* ================================================================== */
/* 2. Formatting helpers                                               */
/* ================================================================== */

static void t_formatters(void) {
  char buf[64];
  printf("--- formatters ---\n");

  sm_fmt_pct_x10(0, buf, (int)sizeof(buf));
  check_str(buf, "0.0%", "pct_x10: 0 -> 0.0%");
  sm_fmt_pct_x10(5, buf, (int)sizeof(buf));
  check_str(buf, "0.5%", "pct_x10: 5 -> 0.5%");
  sm_fmt_pct_x10(500, buf, (int)sizeof(buf));
  check_str(buf, "50.0%", "pct_x10: 500 (500ms on 1 core) -> 50.0%");
  sm_fmt_pct_x10(1425, buf, (int)sizeof(buf));
  check_str(buf, "142.5%", "pct_x10: 1425 -> 142.5%");
  sm_fmt_pct_x10(2000, buf, (int)sizeof(buf));
  check_str(buf, "200.0%", "pct_x10: 2000 (1000ms on 2 cores) -> 200.0%");
  sm_fmt_pct_x10(16000, buf, (int)sizeof(buf));
  check_str(buf, "1600.0%", "pct_x10: 16000 (16 full cores) -> 1600.0%");

  sm_fmt_mem_bytes(0, buf, (int)sizeof(buf));
  check_str(buf, "0 B", "mem: 0 -> 0 B");
  sm_fmt_mem_bytes(512, buf, (int)sizeof(buf));
  check_str(buf, "512 B", "mem: 512 -> 512 B");
  sm_fmt_mem_bytes(1024, buf, (int)sizeof(buf));
  check_str(buf, "1 KB", "mem: 1024 -> 1 KB");
  sm_fmt_mem_bytes(4096, buf, (int)sizeof(buf));
  check_str(buf, "4 KB", "mem: 4096 -> 4 KB");
  sm_fmt_mem_bytes(512ULL * 1024, buf, (int)sizeof(buf));
  check_str(buf, "512 KB", "mem: 512 KiB -> 512 KB");
  sm_fmt_mem_bytes(1024ULL * 1024 - 1, buf, (int)sizeof(buf));
  check_str(buf, "1.0 MB", "mem: 1024 KiB - 1 rounds to 1.0 MB");
  sm_fmt_mem_bytes(24ULL * 1024 * 1024, buf, (int)sizeof(buf));
  check_str(buf, "24.0 MB", "mem: 24 MiB -> 24.0 MB");
  sm_fmt_mem_bytes(4ULL * 1024 * 1024 + 205ULL * 1024, buf, (int)sizeof(buf));
  check_str(buf, "4.2 MB", "mem: 4.2 MiB -> 4.2 MB");
  sm_fmt_mem_bytes(1024ULL * 1024 * 1024, buf, (int)sizeof(buf));
  check_str(buf, "1.0 GB", "mem: 1 GiB -> 1.0 GB");
  sm_fmt_mem_bytes(1536ULL * 1024 * 1024, buf, (int)sizeof(buf));
  check_str(buf, "1.5 GB", "mem: 1.5 GiB -> 1.5 GB");

  sm_fmt_mem_short(0, buf, (int)sizeof(buf));
  check_str(buf, "0B", "mem short: 0 -> 0B");
  sm_fmt_mem_short(512ULL * 1024, buf, (int)sizeof(buf));
  check_str(buf, "512K", "mem short: 512 KiB -> 512K");
  sm_fmt_mem_short(590ULL * 1024 * 1024, buf, (int)sizeof(buf));
  check_str(buf, "590.0M", "mem short: 590 MiB -> 590.0M");
  sm_fmt_mem_short(1536ULL * 1024 * 1024, buf, (int)sizeof(buf));
  check_str(buf, "1.5G", "mem short: 1.5 GiB -> 1.5G");

  check_int(sm_mem_pct_x10(0, 0), 0, "mem_pct_x10: 0/0 -> 0");
  check_int(sm_mem_pct_x10(24ULL << 20, 64ULL << 20), 375,
            "mem_pct_x10: 24M/64M -> 375 (37.5%)");
  check_int(sm_mem_pct_x10(100, 100), 1000, "mem_pct_x10: full -> 1000");
  check_int(sm_mem_pct_x10(200, 100), 1000, "mem_pct_x10: clamp > total");
  check_int(sm_mem_pct_x10(UINT64_MAX, UINT64_MAX), 1000,
            "mem_pct_x10: UINT64_MAX overflow-safe");

  sm_fmt_uptime(0, buf, (int)sizeof(buf));
  check_str(buf, "00:00:00", "uptime: 0 ms -> 00:00:00");
  sm_fmt_uptime(12345, buf, (int)sizeof(buf));
  check_str(buf, "00:00:12", "uptime: 12345 ms -> 00:00:12");
  sm_fmt_uptime(3661000ULL, buf, (int)sizeof(buf));
  check_str(buf, "01:01:01", "uptime: 1h1m1s -> 01:01:01");
  sm_fmt_uptime(86400000ULL, buf, (int)sizeof(buf));
  check_str(buf, "1d 00:00:00", "uptime: 24h -> 1d 00:00:00");
  sm_fmt_uptime(((uint64_t)(3 * 24 + 12) * 3600 + 34 * 60 + 56) * 1000ULL,
                buf, (int)sizeof(buf));
  check_str(buf, "3d 12:34:56", "uptime: 3d 12:34:56");
}

/* ================================================================== */
/* 2b. Memory composition categories                                   */
/* ================================================================== */

static void t_mem_categories(void) {
  printf("--- memory composition categories ---\n");
  const uint64_t MB = 1024ULL * 1024ULL;
  struct sys_stat st;
  memset(&st, 0, sizeof(st));
  st.mem_total_bytes = 100ULL * MB;
  st.mem_used_bytes = 40ULL * MB;
  st.mem_free_bytes = 60ULL * MB;
  st.mem_proc_bytes = 25ULL * MB;
  st.mem_cached_kib = 20u * 1024u;
  st.mem_blk_cache_bytes = 12ULL * MB;

  struct sm_mem_cat mc;
  sm_mem_cats(&st, &mc);
  check_int((long)mc.total, (long)(100ULL * MB), "memcat: total preserved");
  check_int((long)mc.used, (long)(40ULL * MB), "memcat: used preserved");
  check_int((long)mc.in_use, (long)(60ULL * MB),
            "memcat: in-use includes reclaimable caches");
  check_int((long)mc.progs, (long)(25ULL * MB), "memcat: programs = proc sum");
  check_int((long)mc.other, (long)(15ULL * MB), "memcat: other = used - programs");
  check_int((long)mc.cached, (long)(20ULL * MB), "memcat: cached from mem_cached_kib");
  check_int((long)mc.blk, (long)(12ULL * MB), "memcat: block cache reported separately");
  check_int((long)mc.pcache, (long)(8ULL * MB), "memcat: page cache = cached - blk");
  check_int((long)mc.free, (long)(40ULL * MB), "memcat: free excludes caches");
  check_int((long)(mc.progs + mc.other + mc.cached + mc.free), (long)mc.total,
            "memcat: four categories sum exactly to total");
  check_int((long)(mc.progs + mc.other), (long)mc.used,
            "memcat: programs + other == used");
  check_int((long)(mc.blk + mc.pcache), (long)mc.cached,
            "memcat: block cache + page cache == cached");

  /* Shared/COW overcount and impossible cache values must clamp, not
   * overflow the stack past 100% of RAM. */
  st.mem_proc_bytes = 90ULL * MB;
  st.mem_cached_kib = 999u * 1024u;
  st.mem_blk_cache_bytes = 999ULL * MB;
  sm_mem_cats(&st, &mc);
  check_int((long)mc.progs, (long)mc.used, "memcat: progs clamp to used");
  check_int((long)mc.in_use, (long)(100ULL * MB),
            "memcat: in-use clamps to total");
  check_int((long)mc.other, 0, "memcat: other clamps to 0");
  check_int((long)mc.cached, (long)(60ULL * MB), "memcat: cached clamp to free");
  check_int((long)mc.blk, (long)mc.cached, "memcat: blk clamps to cached");
  check_int((long)mc.pcache, 0, "memcat: pcache clamps to 0");
  check_int((long)mc.free, 0, "memcat: free clamps to 0");
  check_int((long)(mc.progs + mc.other + mc.cached + mc.free), (long)mc.total,
            "memcat: clamped categories still sum to total");

  /* Defensive: free larger than total-used must be recomputed, not trusted. */
  st.mem_total_bytes = 64ULL * MB;
  st.mem_used_bytes = 24ULL * MB;
  st.mem_free_bytes = 64ULL * MB;
  st.mem_proc_bytes = 10ULL * MB;
  st.mem_cached_kib = 8u * 1024u;
  st.mem_blk_cache_bytes = 6ULL * MB;
  sm_mem_cats(&st, &mc);
  check_int((long)mc.free, (long)(32ULL * MB),
            "memcat: free recomputed when stat is inconsistent");
  check_int((long)(mc.progs + mc.other + mc.cached + mc.free), (long)mc.total,
            "memcat: inconsistent stat still sums to total");

  /* No sample / no destination must be no-ops. */
  sm_mem_cats(0, &mc);
  check_int((long)mc.total, 0, "memcat: null stat yields zero categories");
  sm_mem_cats(&st, 0);
  check(1, "memcat: null destination does not crash");

  /* Numeric detail line keeps both categories named and measured, choosing a
   * tier that actually fits the available width. */
  st.mem_total_bytes = 100ULL * MB;
  st.mem_used_bytes = 40ULL * MB;
  st.mem_free_bytes = 60ULL * MB;
  st.mem_proc_bytes = 25ULL * MB;
  st.mem_cached_kib = 20u * 1024u;
  st.mem_blk_cache_bytes = 12ULL * MB;
  sm_mem_cats(&st, &mc);
  char d[160];

  sm_fmt_mem_detail(&mc, 800, d, (int)sizeof(d));
  check(strstr(d, "Programs: 25.0 MB") != NULL &&
            strstr(d, "Block Cache: 12.0 MB") != NULL,
        "detail: wide tier names programs and block cache with values");
  check(strstr(d, "System: 15.0 MB") != NULL,
        "detail: residual category is labelled System");
  check(strstr(d, "Other:") == NULL, "detail: old Other label is gone");
  check(sm_strlen(d) * 8 <= 800, "detail: wide tier fits available width");

  sm_fmt_mem_detail(&mc, 400, d, (int)sizeof(d));
  check(strstr(d, "Progs: 25.0 MB") != NULL &&
            strstr(d, "Blk Cache: 12.0 MB") != NULL,
        "detail: medium tier keeps both categories");
  check(sm_strlen(d) * 8 <= 400, "detail: medium tier fits available width");

  sm_fmt_mem_detail(&mc, 200, d, (int)sizeof(d));
  check(strstr(d, "P: 25.0 MB") != NULL && strstr(d, "B: 12.0 MB") != NULL,
        "detail: compact tier keeps both values");
  check(sm_strlen(d) * 8 <= 200, "detail: compact tier fits available width");

  sm_fmt_mem_detail(&mc, 60, d, (int)sizeof(d));
  check(strstr(d, "25.0 MB") != NULL, "detail: minimal tier keeps a value");
  check(sm_strlen(d) * 8 <= 60, "detail: minimal tier fits 60 px");

  check_int(sm_legend_item_w("Programs", "25.0M"), 124,
            "legend: item width includes swatch, compact label and value");
}

/* ================================================================== */
/* 3. History ring buffer & sample_seq gating                          */
/* ================================================================== */

static void t_history_ring(void) {
  printf("--- history ring buffer & sample_seq ---\n");
  reset_env();
  init_sample_stat(4, 1);

  /* Invalid first window must NOT push history. */
  g_mock_stat.cpu_window_valid = 0;
  sm_refresh();
  check_int(sm_hist_count, 0, "history: cpu_window_valid==0 does not push");

  /* Valid first window pushes 1 point. */
  g_mock_stat.cpu_window_valid = 1;
  g_mock_stat.sample_seq = 1;
  g_mock_stat.total_cpu_pct_x10 = 1500;
  g_mock_stat.cpu_pct_x10[0] = 500;
  g_mock_stat.cpu_pct_x10[1] = 1000;
  sm_refresh();
  check_int(sm_hist_count, 1, "history: valid window pushes first point");
  check_int(sm_hist_get(sm_hist_total, 0), 1500, "history: total CPU stored");
  check_int(sm_hist_get(sm_hist_cpu[0], 0), 500, "history: core 0 stored");
  check_int(sm_hist_get(sm_hist_cpu[1], 0), 1000, "history: core 1 stored");
  check_int(sm_hist_get(sm_hist_mem, 0), 500,
            "history: in-use % stored (includes caches)");
  {
    uint32_t want_progs = sm_mem_pct_x10(g_mock_stat.mem_proc_bytes,
                                         g_mock_stat.mem_total_bytes);
    uint32_t want_blk = sm_mem_pct_x10(g_mock_stat.mem_blk_cache_bytes,
                                       g_mock_stat.mem_total_bytes);
    check_int(sm_hist_get(sm_hist_progs, 0), (long)want_progs,
              "history: program-RAM category stored");
    check_int(sm_hist_get(sm_hist_blk, 0), (long)want_blk,
              "history: block-cache category stored separately");
    int sum = sm_hist_get(sm_hist_progs, 0) + sm_hist_get(sm_hist_other, 0) +
              sm_hist_get(sm_hist_blk, 0) + sm_hist_get(sm_hist_pcache, 0);
    check(sum <= 1000, "history: memory categories never exceed 100% of RAM");
  }

  /* Repeated refresh with same sample_seq must NOT duplicate history. */
  sm_refresh();
  sm_refresh();
  check_int(sm_hist_count, 1,
            "history: unchanged sample_seq does not duplicate points");

  /* Push 75 distinct ticks to verify ring wraparound at SM_HIST_LEN=60. */
  for (uint64_t s = 2; s <= 75; s++) {
    g_mock_stat.sample_seq = s;
    g_mock_stat.total_cpu_pct_x10 = (uint32_t)(s * 10u);
    g_mock_stat.cpu_pct_x10[3] = (uint32_t)((s * 7u) % 1000u);
    sm_refresh();
  }
  check_int(sm_hist_count, SM_HIST_LEN, "history: count caps at 60");
  check_int(sm_hist_get(sm_hist_total, 0), 160,
            "history: oldest sample after 75 ticks is seq 16 (160)");
  check_int(sm_hist_get(sm_hist_total, SM_HIST_LEN - 1), 750,
            "history: newest sample is seq 75 (750)");
  check_int(sm_hist_get(sm_hist_cpu[3], SM_HIST_LEN - 1), (75 * 7) % 1000,
            "history: per-core ring tracks wraparound accurately");
}

/* Track the two new category rings across a telemetry tick that changes only
 * program RAM and the block cache. */
static void t_mem_history(void) {
  printf("--- memory category history ---\n");
  const uint64_t MB = 1024ULL * 1024ULL;
  reset_env();
  init_sample_stat(4, 1);
  sm_refresh();
  check_int(sm_hist_count, 1, "memhist: first sample pushed");

  g_mock_stat.sample_seq = 2;
  g_mock_stat.mem_proc_bytes = 8ULL * MB;
  g_mock_stat.mem_blk_cache_bytes = 2ULL * MB;
  sm_refresh();
  check_int(sm_hist_count, 2, "memhist: changed sample_seq pushes a point");
  check_int(sm_hist_get(sm_hist_progs, sm_hist_count - 1), 125,
            "memhist: programs ring tracks 8 MB of 64 MB = 125 permille");
  check_int(sm_hist_get(sm_hist_blk, sm_hist_count - 1), 31,
            "memhist: block-cache ring tracks 2 MB of 64 MB = 31 permille");
  check_int(sm_hist_get(sm_hist_pcache, sm_hist_count - 1), 93,
            "memhist: page-cache ring tracks the remaining 6 MB = 93 permille");
  check_int(sm_hist_get(sm_hist_other, sm_hist_count - 1), 250,
            "memhist: other-used ring tracks 16 MB = 250 permille");

  /* A manual refresh with the same seq must not add duplicate points. */
  sm_refresh();
  check_int(sm_hist_count, 2, "memhist: unchanged seq does not duplicate");
}

/* ================================================================== */
/* 4. Sorting, PID tie-break & selection preservation                  */
/* ================================================================== */
static void t_sorting_and_selection(void) {
  printf("--- sorting & selection preservation ---\n");
  reset_env();
  init_sample_stat(4, 1);
  sm_refresh();

  /* Default sort is CPU descending: WORKER(2000), CALC(500), DESKTOP(125),
   * SYSMON(15), flusher(10). */
  check_int(sm_sort_col, SM_SORT_CPU, "default sort col is CPU");
  check_int(sm_sort_desc, 1, "default sort direction is descending");
  check_int(sm_proc_at(0)->pid, 5, "CPU desc: WORKER (200%) first");
  check_int(sm_proc_at(1)->pid, 7, "CPU desc: CALC (50%) second");
  check_int(sm_proc_at(2)->pid, 1, "CPU desc: DESKTOP (12.5%) third");
  check_int(sm_proc_at(3)->pid, 9, "CPU desc: SYSMON (1.5%) fourth");
  check_int(sm_proc_at(4)->pid, 2, "CPU desc: flusher (1.0%) fifth");

  /* Select CALC (PID 7), toggle CPU to ascending -> selection follows PID 7 */
  sm_selected = 1;
  check_int(sm_selected_pid(), 7, "selected PID 7 before sort toggle");
  sm_set_sort(SM_SORT_CPU, 1);
  check_int(sm_sort_desc, 0, "toggling CPU flips to ascending");
  check_int(sm_proc_at(0)->pid, 2, "CPU asc: lowest CPU first");
  check_int(sm_selected_pid(), 7, "selection follows PID 7 after flip");
  check_int(sm_selected, 3, "index updated to match PID 7");

  /* Sort by Name (defaults to ascending, case-insensitive) */
  sm_set_sort(SM_SORT_NAME, 1);
  check_int(sm_sort_col, SM_SORT_NAME, "switched to Name sort");
  check_int(sm_sort_desc, 0, "Name defaults to ascending");
  check_str(sm_proc_at(0)->name, "CALC.BIN", "Name asc[0]: CALC.BIN");
  check_str(sm_proc_at(1)->name, "DESKTOP.BIN", "Name asc[1]: DESKTOP.BIN");
  check_str(sm_proc_at(2)->name, "flusher", "Name asc[2]: flusher (ci)");
  check_str(sm_proc_at(3)->name, "SYSMON.BIN", "Name asc[3]: SYSMON.BIN");
  check_str(sm_proc_at(4)->name, "WORKER.BIN", "Name asc[4]: WORKER.BIN");
  check_int(sm_selected_pid(), 7, "selection still tracks PID 7");

  /* Sort by Memory (defaults to descending) */
  sm_set_sort(SM_SORT_MEM, 1);
  check_int(sm_sort_desc, 1, "Memory defaults to descending");
  check_int(sm_proc_at(0)->pid, 5, "Mem desc[0]: WORKER (12M)");
  check_int(sm_proc_at(1)->pid, 1, "Mem desc[1]: DESKTOP (4M)");
  check_int(sm_proc_at(2)->pid, 9, "Mem desc[2]: SYSMON (2M)");
  check_int(sm_proc_at(3)->pid, 7, "Mem desc[3]: CALC (512K)");
  check_int(sm_proc_at(4)->pid, 2, "Mem desc[4]: flusher (64K)");

  /* Sort by Location (defaults to ascending) */
  sm_set_sort(SM_SORT_LOC, 1);
  check_int(sm_sort_desc, 0, "Location defaults to ascending");
  check_str(sm_proc_at(0)->exe_path, "/BIN/WORKER.BIN",
            "Location asc[0]: /BIN/WORKER.BIN");
  check_str(sm_proc_at(4)->exe_path, "[kernel]",
            "Location asc[4]: [kernel]");

  /* Refresh preserves PID even when values change and reorder rows */
  sm_set_sort(SM_SORT_CPU, 0);
  sm_selected = 1; /* PID 7 (CALC) */
  g_mock_stat.procs[3].cpu_pct_x10 = 3000; /* CALC jumps to #1 */
  g_mock_stat.sample_seq = 2;
  sm_refresh();
  check_int(sm_selected_pid(), 7, "refresh preserves selected PID 7");
  check_int(sm_selected, 0, "selection moved to top row with PID 7");

  /* Refresh when selected PID disappears clamps safely */
  g_mock_stat.proc_count = 2;
  g_mock_stat.total_proc_count = 2;
  sm_selected = 4;
  sm_refresh();
  check_int(sm_proc_count, 2, "shrunk table has 2 procs");
  check(sm_selected >= 0 && sm_selected < 2, "selection clamped in range");

  /* Empty process list */
  g_mock_stat.proc_count = 0;
  g_mock_stat.total_proc_count = 0;
  sm_refresh();
  check_int(sm_proc_count, 0, "empty list count is 0");
  check_int(sm_selected_pid(), -1, "empty list has no selected PID");
  sm_handle_key(SM_KEY_DOWN);
  sm_handle_key(SM_KEY_UP);
  check_int(sm_selected, 0, "arrows on empty list stay safe");
}

/* ================================================================== */
/* 5. Layout, hit-testing, scrolling & keyboard navigation             */
/* ================================================================== */

static void t_layout_and_navigation(void) {
  printf("--- layout, hit-testing & navigation ---\n");
  reset_env();
  init_sample_stat(8, 1);

  /* Populate 40 processes to exercise scrolling and scrollbar */
  g_mock_stat.proc_count = 40;
  g_mock_stat.total_proc_count = 40;
  for (int i = 0; i < 40; i++) {
    char nm[32], lp[64];
    snprintf(nm, sizeof(nm), "PROC%02d.BIN", i);
    snprintf(lp, sizeof(lp), "/USR/BIN/PROC%02d.BIN", i);
    g_mock_stat.procs[i] = mkproc(100 + i, nm, (uint32_t)((40 - i) * 15),
                                  (uint64_t)(i + 1) * 128ULL * 1024ULL, lp, 0);
  }
  sm_refresh();

  /* Check responsive layout across standard, tiled, fullscreen, tiny sizes */
  static const int sizes[][3] = {
    { 880, 560, 4 },
    { 900, 480, 4 },
    { 956, 500, 8 },
    { 1916, 1044, 16 },
    { 420, 280, 4 },
  };
  for (unsigned s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
    struct sm_layout L;
    int w = sizes[s][0], h = sizes[s][1], nc = sizes[s][2];
    sm_compute_layout(w, h, nc, 40, 0, &L);
    check(L.col_w[0] + L.col_w[1] + L.col_w[2] + L.col_w[3] == L.tbl_body.w,
          "layout: 4 column widths sum to table body width");
    check(L.core_cols * L.core_rows >= nc,
          "layout: per-core grid fits all SMP cores");
    check(L.cpu_card.x >= 0 && L.cpu_card.x + L.cpu_card.w <= w &&
          L.mem_card.y + L.mem_card.h <= h,
          "layout: performance cards stay inside window bounds");
    check(L.sb_thumb.h >= 20, "layout: scrollbar thumb visible for 40 procs");
  }

  /* Set live geometry 880x560 */
  sm_on_geometry(0, 0, 880, 560);
  check_int(sm_active_tab, SM_TAB_PERF, "starts on Performance tab");

  /* Click Processes tab */
  sm_handle_mouse_press(sm_lay.tab_procs.x + 10, sm_lay.tab_procs.y + 10, 1);
  check_int(sm_active_tab, SM_TAB_PROCS, "clicking Processes tab switches view");

  /* Click row 3 in table body */
  sm_handle_mouse_press(sm_lay.tbl_body.x + 20,
                        sm_lay.tbl_body.y + 3 * SM_ROW_H + 5, 1);
  check_int(sm_selected, 3, "clicking row 3 selects index 3");

  /* Mouse wheel down (btn 5) scrolls by 3 rows, wheel up (btn 4) scrolls back */
  sm_handle_mouse_press(sm_lay.tbl_body.x + 20, sm_lay.tbl_body.y + 20, 5);
  check_int(sm_scroll_top, 3, "mouse wheel down scrolls +3 rows");
  sm_handle_mouse_press(sm_lay.tbl_body.x + 20, sm_lay.tbl_body.y + 20, 4);
  check_int(sm_scroll_top, 0, "mouse wheel up scrolls back to 0");

  /* Scrollbar drag to bottom */
  sm_compute_layout(880, 560, 8, 40, sm_scroll_top, &sm_lay);
  int sb_x = sm_lay.sb_thumb.x + 2;
  int sb_y = sm_lay.sb_thumb.y + 2;
  sm_handle_mouse_press(sb_x, sb_y, 1);
  check_int(sm_sb_dragging, 1, "clicking scrollbar thumb begins drag");
  sm_handle_mouse_drag(sb_x, sm_lay.scrollbar.y + sm_lay.scrollbar.h, 1);
  check_int(sm_scroll_top, 40 - sm_lay.visible_rows,
            "dragging scrollbar thumb reaches max scroll");
  sm_handle_mouse_release(sb_x, sm_lay.scrollbar.y + sm_lay.scrollbar.h, 1);
  check_int(sm_sb_dragging, 0, "releasing mouse ends scrollbar drag");

  /* Keyboard navigation: Home, Down, PageDown, End, PageUp */
  sm_handle_key(SM_KEY_HOME);
  check_int(sm_selected, 0, "Home jumps to row 0");
  check_int(sm_scroll_top, 0, "Home scrolls to top");
  sm_handle_key(SM_KEY_DOWN);
  check_int(sm_selected, 1, "Down advances selection");
  sm_handle_key(SM_KEY_PGDN);
  check_int(sm_selected, 1 + sm_lay.visible_rows, "PageDown advances by page");
  sm_handle_key(SM_KEY_END);
  check_int(sm_selected, 39, "End jumps to last row");
  check_int(sm_scroll_top, 40 - sm_lay.visible_rows,
            "End scrolls last row into view");

  /* Click Name column header -> switches sort */
  sm_handle_mouse_press(sm_lay.col_hdr[0].x + 10, sm_lay.col_hdr[0].y + 10, 1);
  check_int(sm_sort_col, SM_SORT_NAME, "clicking Name header sorts by Name");

  /* Keyboard tab switching & Refresh button */
  sm_handle_key('1');
  check_int(sm_active_tab, SM_TAB_PERF, "'1' switches to Performance tab");
  sm_handle_key('\t');
  check_int(sm_active_tab, SM_TAB_PROCS, "Tab toggles to Processes tab");
  int before_calls = g_mock_sysstat_calls;
  sm_handle_mouse_press(sm_lay.btn_refresh.x + 5, sm_lay.btn_refresh.y + 5, 1);
  check_int(g_mock_sysstat_calls, before_calls + 1,
            "Refresh button triggers telemetry sample");
}

/* ================================================================== */
/* 6. End Task modal, confirmation, cancel & protected guards          */
/* ================================================================== */

static void t_end_task_flow(void) {
  printf("--- End Task confirmation & protection ---\n");
  reset_env();
  init_sample_stat(4, 1);
  g_mock_remove_on_kill = 1;
  sm_refresh();
  sm_on_geometry(0, 0, 880, 560);
  sm_switch_tab(SM_TAB_PROCS);

  /* Protected process (DESKTOP.BIN, PID 1): must refuse cleanly */
  sm_select_pid_or_clamp(1);
  check_int(sm_selected_pid(), 1, "selected protected PID 1");
  sm_handle_key(SM_KEY_DELETE);
  check_int(sm_confirm_open, 0, "protected process does not open modal");
  check_int(g_mock_kill_calls, 0, "protected process never signaled");
  check(strstr(sm_status_msg, "protected") != NULL,
        "status explains protected task");

  /* Kernel thread (flusher, PID 2): must refuse cleanly */
  sm_select_pid_or_clamp(2);
  sm_handle_key('k');
  check_int(sm_confirm_open, 0, "kernel thread does not open modal");
  check_int(g_mock_kill_calls, 0, "kernel thread never signaled");
  check(strstr(sm_status_msg, "kernel") != NULL,
        "status explains kernel thread");

  /* Self (SYSMON.BIN, PID 9): must refuse cleanly */
  sm_select_pid_or_clamp(9);
  sm_handle_mouse_press(sm_lay.btn_end_task.x + 10,
                        sm_lay.btn_end_task.y + 10, 1);
  check_int(sm_confirm_open, 0, "SysMon self does not open modal");
  check_int(g_mock_kill_calls, 0, "SysMon self never signaled");

  /* Killable user process (WORKER.BIN, PID 5): open modal & cancel via Esc */
  sm_select_pid_or_clamp(5);
  sm_handle_mouse_press(sm_lay.btn_end_task.x + 10,
                        sm_lay.btn_end_task.y + 10, 1);
  check_int(sm_confirm_open, 1, "End Task opens in-window confirmation modal");
  check_int(sm_confirm_pid, 5, "modal targets PID 5");
  check_str(sm_confirm_name, "WORKER.BIN", "modal shows target name");
  check_str(sm_confirm_path, "/BIN/WORKER.BIN", "modal shows target path");

  /* Background click on Performance tab while modal open cancels modal, does
   * not switch tabs or kill. */
  sm_handle_mouse_press(sm_lay.tab_perf.x + 10, sm_lay.tab_perf.y + 10, 1);
  check_int(sm_confirm_open, 0, "clicking outside modal cancels it");
  check_int(sm_active_tab, SM_TAB_PROCS, "tab unchanged when modal dismissed");
  check_int(g_mock_kill_calls, 0, "cancel never calls kill");

  /* Re-open via Delete key, cancel via 'n' */
  sm_handle_key(SM_KEY_DELETE);
  check_int(sm_confirm_open, 1, "Delete opens confirm modal");
  sm_handle_key('n');
  check_int(sm_confirm_open, 0, "'n' cancels modal");
  check_int(g_mock_kill_calls, 0, "'n' never calls kill");

  /* Re-open via 'k', confirm via modal End Task button -> SIGKILL + refresh */
  sm_handle_key('k');
  check_int(sm_confirm_open, 1, "'k' opens confirm modal");
  sm_handle_mouse_press(sm_lay.modal_confirm.x + 10,
                        sm_lay.modal_confirm.y + 10, 1);
  check_int(sm_confirm_open, 0, "confirm closes modal");
  check_int(g_mock_kill_calls, 1, "confirm calls kill once");
  check_int(g_mock_kill_pid, 5, "kill targeted PID 5");
  check_int(g_mock_kill_sig, 9, "kill sent SIGKILL (9)");
  check_int(sm_proc_count, 4, "refresh removed ended process");
  check(strstr(sm_status_msg, "Ended WORKER.BIN") != NULL,
        "status reports ended process");

  /* Kill error path (EPERM from kernel): handled cleanly without crash */
  g_mock_kill_rc = -1;
  sm_select_pid_or_clamp(7);
  sm_handle_key(SM_KEY_DELETE);
  sm_handle_key('\r');
  check_int(sm_confirm_open, 0, "Enter confirms and closes modal");
  check(strstr(sm_status_msg, "Failed to end CALC.BIN") != NULL,
        "kill failure reported cleanly in status bar");
}

/* ================================================================== */
/* 7. Wire-protocol decoder                                            */
/* ================================================================== */

static void t_wire_decoder(void) {
  printf("--- wire-protocol decoder ---\n");
  reset_env();
  init_sample_stat(4, 1);
  sm_refresh();

  /* ESC ] G sets geometry */
  const unsigned char gseq[] = "\033]G 20;34;800;520~";
  sm_feed_bytes(gseq, (int)sizeof(gseq) - 1);
  check_int(sm_has_geom, 1, "wire: ESC ] G sets has_geom");
  check_int(sm_gx, 20, "wire: gx == 20");
  check_int(sm_gy, 34, "wire: gy == 34");
  check_int(sm_cw, 800, "wire: cw == 800");
  check_int(sm_ch, 520, "wire: ch == 520");

  /* Partial repair union */
  sm_repair_pending = 0;
  sm_repair_full = 0;
  const unsigned char rep1[] = "\033[E10;20;50;30~\033[E40;10;60;50~";
  sm_feed_bytes(rep1, (int)sizeof(rep1) - 1);
  check_int(sm_repair_pending, 1, "wire: ESC [ E queues partial repair");
  check_int(sm_repair_full, 0, "wire: partial repair stays partial");
  check_int(sm_repair_rect.x, 10, "wire: repair union x=10");
  check_int(sm_repair_rect.y, 10, "wire: repair union y=10");
  check_int(sm_repair_rect.w, 90, "wire: repair union w=90");
  check_int(sm_repair_rect.h, 50, "wire: repair union h=50");

  /* Full repair */
  const unsigned char rep2[] = "\033[E~";
  sm_feed_bytes(rep2, (int)sizeof(rep2) - 1);
  check_int(sm_repair_full, 1, "wire: bare ESC [ E ~ marks full repair");

  /* Modifier stamp ESC [ K 2 ~ consumed cleanly before key */
  const unsigned char kmod[] = "\033[K2~2";
  sm_feed_bytes(kmod, (int)sizeof(kmod) - 1);
  check_int(sm_in_mods, 2, "wire: ESC [ K 2 ~ recorded mods");
  check_int(sm_active_tab, SM_TAB_PROCS, "wire: key '2' after K switched tab");

  /* Pointer hover ESC [ T converts screen -> window-local */
  const unsigned char hov[] = "\033[T 120;134~";
  sm_feed_bytes(hov, (int)sizeof(hov) - 1);
  check_int(sm_hover_x, 100, "wire: hover x = 120 - gx(20) = 100");
  check_int(sm_hover_y, 100, "wire: hover y = 134 - gy(34) = 100");

  /* Native menu ESC [ M 0;0 ~ switches to Performance */
  const unsigned char menu0[] = "\033[M0;0~";
  sm_feed_bytes(menu0, (int)sizeof(menu0) - 1);
  check_int(sm_active_tab, SM_TAB_PERF, "wire: menu 0;0 selects Performance");

  /* ESC [ D followed by settle(0) is Left arrow (NOT close!) */
  const unsigned char left[] = "\033[D";
  sm_feed_bytes(left, (int)sizeof(left) - 1);
  sm_input_settle(0);
  check_int(sm_should_quit, 0, "wire: bare ESC [ D does NOT quit");
  check_int(sm_active_tab, SM_TAB_PROCS, "wire: bare ESC [ D acts as Left");

  /* ESC [ 3 ~ (Delete) opens End Task modal on killable PID 5 */
  sm_select_pid_or_clamp(5);
  const unsigned char delk[] = "\033[3~";
  sm_feed_bytes(delk, (int)sizeof(delk) - 1);
  check_int(sm_confirm_open, 1, "wire: ESC [ 3 ~ (Delete) opens confirm modal");

  /* Lone ESC followed by settle(0) cancels modal */
  const unsigned char esc1[] = "\033";
  sm_feed_bytes(esc1, 1);
  sm_input_settle(0);
  check_int(sm_confirm_open, 0, "wire: lone ESC cancels modal");

  /* ESC [ D ~ requests clean close */
  const unsigned char close_seq[] = "\033[D~";
  sm_feed_bytes(close_seq, (int)sizeof(close_seq) - 1);
  check_int(sm_should_quit, 1, "wire: ESC [ D ~ triggers clean quit");
}

/* ================================================================== */
/* 8. Headless pixel rendering & canary bounds checks                  */
/* ================================================================== */

static void t_pixel_rendering(void) {
  printf("--- pixel rendering & canary safety ---\n");
  reset_env();
  init_sample_stat(4, 1);

  /* Populate 25 seconds of varied CPU/Memory history */
  for (uint64_t s = 1; s <= 25; s++) {
    g_mock_stat.sample_seq = s;
    g_mock_stat.cpu_pct_x10[0] = (uint32_t)((s * 35u) % 900u + 50u);
    g_mock_stat.cpu_pct_x10[1] = (uint32_t)((s * 20u) % 700u + 100u);
    g_mock_stat.cpu_pct_x10[2] = (uint32_t)((s * 45u) % 800u + 150u);
    g_mock_stat.cpu_pct_x10[3] = (uint32_t)((s * 15u) % 600u + 50u);
    g_mock_stat.total_cpu_pct_x10 = g_mock_stat.cpu_pct_x10[0] +
                                    g_mock_stat.cpu_pct_x10[1] +
                                    g_mock_stat.cpu_pct_x10[2] +
                                    g_mock_stat.cpu_pct_x10[3];
    g_mock_stat.mem_used_bytes = (20ULL + (s % 16ULL)) * 1024ULL * 1024ULL;
    g_mock_stat.mem_free_bytes = g_mock_stat.mem_total_bytes -
                                 g_mock_stat.mem_used_bytes;
    sm_refresh();
  }

  /* Canary-guarded pixel buffer for 880x560 */
  const int W = 880, H = 560;
  const size_t GUARD = 1024;
  const uint32_t CANARY = 0xDEADBEEFu;
  size_t npix = (size_t)W * (size_t)H;
  uint32_t *raw = (uint32_t *)malloc((npix + 2 * GUARD) * sizeof(uint32_t));
  uint32_t *copy = (uint32_t *)malloc(npix * sizeof(uint32_t));
  check(raw != NULL && copy != NULL, "pixel: allocated test buffers");
  if (!raw || !copy) return;

  for (size_t i = 0; i < npix + 2 * GUARD; i++) raw[i] = CANARY;
  uint32_t *buf = raw + GUARD;

  /* Render Performance tab */
  sm_switch_tab(SM_TAB_PERF);
  sm_render_pixels(buf, W, H);

  int guard_ok = 1;
  for (size_t i = 0; i < GUARD; i++) {
    if (raw[i] != CANARY || raw[GUARD + npix + i] != CANARY) {
      guard_ok = 0;
      break;
    }
  }
  check(guard_ok, "pixel: Performance render leaves memory canaries intact");

  /* Determinism */
  memcpy(copy, buf, npix * sizeof(uint32_t));
  sm_render_pixels(buf, W, H);
  check(memcmp(copy, buf, npix * sizeof(uint32_t)) == 0,
        "pixel: identical state renders byte-identically");

  /* Verify key Performance UI elements rendered in expected regions */
  check(count_color_in_rect(buf, W, H, &sm_lay.tab_perf, THEME_ACCENT) > 50,
        "pixel: Performance tab has blue active indicator");
  check(count_color_in_rect(buf, W, H, &sm_lay.tab_procs, THEME_ACCENT) == 0,
        "pixel: inactive Processes tab has no blue indicator");
  check(count_color_in_rect(buf, W, H, &sm_lay.cpu_overall_plot,
                            SM_COL_CPU_LINE) > 40,
        "pixel: overall CPU graph renders blue curve");
  check(count_color_in_rect(buf, W, H, &sm_lay.cpu_overall_plot,
                            SM_COL_CPU_GRID) > 100,
        "pixel: overall CPU graph renders gridlines");
  check(count_color_in_rect(buf, W, H, &sm_lay.cpu_cores_area,
                            SM_COL_CPU_LINE) > 40,
        "pixel: per-core mini-graphs render curves");
  check(count_color_in_rect(buf, W, H, &sm_lay.mem_plot,
                            SM_COL_PROG_FILL) > 40,
        "pixel: Memory graph renders the program-RAM band");
  check(count_color_in_rect(buf, W, H, &sm_lay.mem_plot,
                            SM_COL_BLK_FILL) > 20,
        "pixel: Memory graph renders the block-cache band");
  check(count_color_in_rect(buf, W, H, &sm_lay.mem_bar,
                            SM_COL_PROG_FILL) > 20,
        "pixel: composition bar renders the program segment");
  check(count_color_in_rect(buf, W, H, &sm_lay.mem_bar,
                            SM_COL_BLK_FILL) > 5,
        "pixel: composition bar renders the block-cache segment");

  /* Advancing telemetry changes Performance pixels */
  g_mock_stat.sample_seq = 26;
  g_mock_stat.cpu_pct_x10[0] = 950;
  g_mock_stat.total_cpu_pct_x10 = 3200;
  sm_refresh();
  sm_render_pixels(buf, W, H);
  check(memcmp(copy, buf, npix * sizeof(uint32_t)) != 0,
        "pixel: live telemetry tick visibly updates Performance frame");

  /* Memory cache readout & recovery drop reflected in history + pixels */
  memcpy(copy, buf, npix * sizeof(uint32_t));
  g_mock_stat.sample_seq = 27;
  g_mock_stat.mem_used_bytes = 48ULL * 1024 * 1024;
  g_mock_stat.mem_free_bytes = 16ULL * 1024 * 1024;
  g_mock_stat.mem_cached_kib = 8192u; /* 8.0 MB reclaimable cache */
  sm_refresh();
  check_int(sm_hist_get(sm_hist_mem, sm_hist_count - 1) == 875u,
            1, "pixel: memory spike pushes 87.5% in-use sample into history");
  sm_render_pixels(buf, W, H);
  check(memcmp(copy, buf, npix * sizeof(uint32_t)) != 0,
        "pixel: memory spike + mem_cached_kib visibly updates Memory card");

  memcpy(copy, buf, npix * sizeof(uint32_t));
  g_mock_stat.sample_seq = 28;
  g_mock_stat.mem_used_bytes = 16ULL * 1024 * 1024;
  g_mock_stat.mem_free_bytes = 48ULL * 1024 * 1024;
  g_mock_stat.mem_cached_kib = 8192u;
  sm_refresh();
  check_int(sm_hist_get(sm_hist_mem, sm_hist_count - 1) == 375u,
            1, "pixel: memory drop pushes 37.5% in-use sample into history");
  sm_render_pixels(buf, W, H);
  check(memcmp(copy, buf, npix * sizeof(uint32_t)) != 0,
        "pixel: memory recovery updates Memory graph and capacity bar");
  int bar_filled = count_color_in_rect(buf, W, H, &sm_lay.mem_bar,
                                       SM_COL_PROG_FILL);
  check(bar_filled > 0 &&
            bar_filled < (sm_lay.mem_bar.w * sm_lay.mem_bar.h) / 2,
        "pixel: program segment drops below 50% after memory recovery");

  /* Render Processes tab */
  sm_switch_tab(SM_TAB_PROCS);
  sm_select_pid_or_clamp(5);
  sm_render_pixels(buf, W, H);
  check(count_color_in_rect(buf, W, H, &sm_lay.tab_procs, THEME_ACCENT) > 50,
        "pixel: Processes tab has blue active indicator");
  check(count_color_in_rect(buf, W, H, &sm_lay.tbl_body,
                            THEME_ACCENT_SOFT) > 500,
        "pixel: selected process row highlighted with THEME_ACCENT_SOFT");
  check(count_color_in_rect(buf, W, H, &sm_lay.tbl_body, THEME_TEXT) > 100,
        "pixel: process table renders crisp text glyphs");
  check(count_color_in_rect(buf, W, H, &sm_lay.btn_end_task, THEME_RED) > 20,
        "pixel: enabled End Task button renders danger glyph");

  /* Open End Task modal and verify dimmed backdrop + red confirm button */
  memcpy(copy, buf, npix * sizeof(uint32_t));
  sm_begin_end_task();
  sm_render_pixels(buf, W, H);
  check(memcmp(copy, buf, npix * sizeof(uint32_t)) != 0,
        "pixel: End Task modal visibly overlays the Processes table");
  check(count_color_in_rect(buf, W, H, &sm_lay.modal_confirm, THEME_RED) > 500,
        "pixel: modal End Task button filled with THEME_RED");
  check(count_color_in_rect(buf, W, H, &sm_lay.modal_card,
                            THEME_RED_SOFT) > 200,
        "pixel: modal header tinted with THEME_RED_SOFT");

  /* Small window stress render (420x280, 8 cores) — canary must survive */
  init_sample_stat(8, 30);
  g_mock_stat.mem_cached_kib = 4096u;
  sm_refresh();
  sm_switch_tab(SM_TAB_PERF);
  sm_render_pixels(buf, 420, 280);
  sm_switch_tab(SM_TAB_PROCS);
  sm_render_pixels(buf, 420, 280);
  for (size_t i = 0; i < GUARD; i++) {
    if (raw[i] != CANARY || raw[GUARD + npix + i] != CANARY) {
      guard_ok = 0;
      break;
    }
  }
  check(guard_ok, "pixel: narrow 420x280 8-core render stays strictly in bounds");

  free(raw);
  free(copy);
}

/* Each memory category must move the graph on its own: changing only program
 * RAM resizes the purple band, changing only the block cache resizes the
 * orange band without disturbing the program band. */
static void t_mem_category_pixels(void) {
  printf("--- memory category pixels ---\n");
  const uint64_t MB = 1024ULL * 1024ULL;
  const int W = 880, H = 560;
  size_t npix = (size_t)W * (size_t)H;
  uint32_t *buf = (uint32_t *)malloc(npix * sizeof(uint32_t));
  check(buf != NULL, "catpix: allocated frame buffer");
  if (!buf) return;

  reset_env();
  init_sample_stat(4, 1);
  sm_on_geometry(0, 0, W, H);
  for (uint64_t s = 1; s <= SM_HIST_LEN; s++) {
    g_mock_stat.sample_seq = s;
    sm_refresh();
  }
  sm_switch_tab(SM_TAB_PERF);

  /* The newest sample sits at the right edge of the plot; a narrow strip there
   * measures one sample's bands without averaging in 60 s of history. */
  struct sm_rect strip;
  strip.x = sm_lay.mem_plot.x + sm_lay.mem_plot.w - 8;
  strip.y = sm_lay.mem_plot.y + 1;
  strip.w = 7;
  strip.h = sm_lay.mem_plot.h - 2;

  sm_render_pixels(buf, W, H);
  int progs_hi = count_color_in_rect(buf, W, H, &strip, SM_COL_PROG_FILL);
  int blk_base = count_color_in_rect(buf, W, H, &strip, SM_COL_BLK_FILL);
  int pcache_base = count_color_in_rect(buf, W, H, &strip, SM_COL_PCACHE_FILL);
  int bar_progs =
      count_color_in_rect(buf, W, H, &sm_lay.mem_bar, SM_COL_PROG_FILL);
  int bar_blk =
      count_color_in_rect(buf, W, H, &sm_lay.mem_bar, SM_COL_BLK_FILL);
  check(progs_hi > 100, "catpix: program band visible at 18.6 MB");
  check(blk_base > 20, "catpix: block-cache band visible at 6 MB");
  check(pcache_base > 5, "catpix: page-cache band visible at 2 MB");
  check(bar_progs > 0 && bar_blk > 0,
        "catpix: composition bar shows both requested categories");

  /* Only program RAM shrinks: its band must shrink while the block-cache
   * band (which sits at the same cumulative height) is untouched. */
  g_mock_stat.sample_seq = 61;
  g_mock_stat.mem_proc_bytes = 6ULL * MB;
  sm_refresh();
  g_mock_stat.sample_seq = 62;
  sm_refresh();
  sm_render_pixels(buf, W, H);
  int progs_lo = count_color_in_rect(buf, W, H, &strip, SM_COL_PROG_FILL);
  int blk_after_progs =
      count_color_in_rect(buf, W, H, &strip, SM_COL_BLK_FILL);
  check(progs_lo < progs_hi / 2,
        "catpix: shrinking program RAM visibly shrinks its band");
  check_int(blk_after_progs, blk_base,
            "catpix: block-cache band unchanged when only programs move");

  /* Only the block cache grows (eats the page cache): the orange band must
   * grow and the tan page-cache band must disappear entirely. */
  g_mock_stat.sample_seq = 63;
  g_mock_stat.mem_blk_cache_bytes = 8ULL * MB;
  sm_refresh();
  g_mock_stat.sample_seq = 64;
  sm_refresh();
  sm_render_pixels(buf, W, H);
  int blk_new = count_color_in_rect(buf, W, H, &strip, SM_COL_BLK_FILL);
  int pcache_new =
      count_color_in_rect(buf, W, H, &strip, SM_COL_PCACHE_FILL);
  int progs_after_blk =
      count_color_in_rect(buf, W, H, &strip, SM_COL_PROG_FILL);
  check(blk_new > blk_base,
        "catpix: growing block cache visibly grows its band");
  check_int(pcache_new, 0,
            "catpix: block-cache growth removes the page-cache band");
  check_int(progs_after_blk, progs_lo,
            "catpix: program band unchanged when only the block cache moves");

  free(buf);
}

/* ================================================================== */
/* 9. Forked end-to-end wire protocol test                             */
/* ================================================================== */
static int wait_for_substr(int fd, char *buf, size_t cap, size_t *len,
                           const char *needle, int max_ms) {
  int elapsed = 0;
  while (elapsed < max_ms) {
    if (strstr(buf, needle) != NULL) return 1;
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    struct timeval tv = { 0, 50000 }; /* 50 ms */
    int sr = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (sr > 0) {
      ssize_t r = read(fd, buf + *len, cap - 1 - *len);
      if (r <= 0) break;
      *len += (size_t)r;
      buf[*len] = '\0';
      if (*len >= cap - 1) break;
    } else {
      elapsed += 50;
    }
  }
  return strstr(buf, needle) != NULL;
}

static void t_wire_end_to_end(void) {
  printf("--- forked end-to-end wire protocol ---\n");
  int in_p[2], out_p[2];
  if (pipe(in_p) != 0 || pipe(out_p) != 0) {
    check(0, "e2e: pipe creation");
    return;
  }

  pid_t pid = fork();
  if (pid == 0) {
    dup2(in_p[0], 0);
    dup2(out_p[1], 1);
    close(in_p[0]);
    close(in_p[1]);
    close(out_p[0]);
    close(out_p[1]);
    /* Use real compat.c sysstat() mock in the child */
    sm_reset_state();
    sm_sysstat_hook = sysstat;
    sm_kill_hook = kill;
    _exit(sysmon_app_main());
  }

  close(in_p[0]);
  close(out_p[1]);

  char cap[4096];
  size_t cap_len = 0;
  cap[0] = '\0';

  /* Wait for startup handshake + marker */
  int got_start = wait_for_substr(out_p[0], cap, sizeof(cap), &cap_len,
                                  "[APP] SYSMON started\n", 2000);
  check(got_start, "e2e: emits startup marker");

  /* Send content geometry + expose, wait for frame flush ESC ] F ~ */
  const char *geom = "\033]G 0;0;640;400~\033[E~";
  ssize_t wr = write(in_p[1], geom, strlen(geom));
  (void)wr;
  int got_flush = wait_for_substr(out_p[0], cap, sizeof(cap), &cap_len,
                                  "\033]F~", 2000);
  check(got_flush, "e2e: flushes frame and sends ESC ] F ~ after geometry");

  /* Switch to Processes tab ('2') and verify a second ESC ] F ~ arrives */
  size_t before_tab = cap_len;
  wr = write(in_p[1], "2", 1);
  (void)wr;
  int got_tab_flush = 0;
  for (int tries = 0; tries < 40; tries++) {
    if (strstr(cap + before_tab, "\033]F~") != NULL) {
      got_tab_flush = 1;
      break;
    }
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(out_p[0], &rfds);
    struct timeval tv = { 0, 50000 };
    if (select(out_p[0] + 1, &rfds, NULL, NULL, &tv) > 0) {
      ssize_t r = read(out_p[0], cap + cap_len, sizeof(cap) - 1 - cap_len);
      if (r <= 0) break;
      cap_len += (size_t)r;
      cap[cap_len] = '\0';
    }
  }
  check(got_tab_flush, "e2e: switching to Processes tab renders and flushes");

  /* Request graceful WM close via ESC [ D ~ */
  wr = write(in_p[1], "\033[D~", 4);
  (void)wr;
  close(in_p[1]);
  close(out_p[0]);

  int status = 0;
  pid_t w = waitpid(pid, &status, 0);
  check(w == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "e2e: child exits cleanly (status 0) on ESC [ D ~");
  check(strstr(cap, "\033]T SysMon~") != NULL,
        "e2e: emits window title ESC ] T SysMon ~");
  check(strstr(cap, "\033]P 1~") != NULL,
        "e2e: enables pointer/wheel/hover ESC ] P 1 ~");
  check(strstr(cap, "\033]X 880;560~") != NULL,
        "e2e: opts into pixel mode ESC ] X 880;560 ~");
}

int main(void) {
  printf("=== SysMon Graphical Task Manager Host Tests ===\n");
  t_constants_and_abi();
  t_formatters();
  t_mem_categories();
  t_history_ring();
  t_mem_history();
  t_sorting_and_selection();
  t_layout_and_navigation();
  t_end_task_flow();
  t_wire_decoder();
  t_pixel_rendering();
  t_mem_category_pixels();
  t_wire_end_to_end();

  printf("\n=== Summary: %d/%d passed ===\n",
         checks_run - checks_failed, checks_run);
  return checks_failed == 0 ? 0 : 1;
}
