/*
 * sysmon.c - SysMon: the HobbyOS Graphical Task Manager.
 *
 * A Windows Task Manager-inspired graphical system monitor that runs cleanly
 * in BOTH HobbyOS desktop environments:
 *   - Default IceWM desktop (via HBHOST.BIN virtual display + X11 window)
 *   - Native HobbyOS apps hosted under IceWM (HBHOST.BIN)
 *
 * Graphics & window protocol (window.h + wsurf.h):
 *   - Opts into pixel mode via ESC ] X 880;560 ~, sets title "SysMon" via
 *     ESC ] T SysMon ~, enables mouse/wheel/hover via ESC ] P 1 ~, and
 *     registers a native "Monitor" menu via ESC ] M.
 *   - Renders every frame offscreen into a heap-allocated 32bpp backbuffer
 *     (zero flicker; heap allocation avoids bloating flat .bin with .bss),
 *     blits through wsurf (render confinement), presents only the window
 *     damage rectangle via flush_fb_rect(), and notifies the WM with
 *     ESC ] F ~ so the pointer/menus re-stamp cleanly.
 *   - Waits on stdin (fd 0) via select() with a 1000 ms refresh deadline:
 *     0% idle CPU burn, instant input/expose/resize/close wakeup, exact 1s
 *     telemetry sampling cadence.
 *
 * Two primary screens:
 *   1. Performance (Resource Graphs):
 *      - Live total CPU core percentage-point readout (e.g. 500ms on 1 core
 *        = 50.0%, 1000ms on 2 cores = 200.0%) + 60s scrolling area/line
 *        graph scaled 0..num_cpus*100% with scrolling gridlines.
 *      - Responsive per-core 60s mini-graph grid (supports 1..16 SMP cores).
 *      - Live Memory readout with separate categories for program RAM and
 *        the filesystem block cache (plus system/kernel and page cache) in a
 *        stacked 60s composition graph, a numeric header line, a legend with
 *        per-category values, and a composition bar.  Autoscaled to the
 *        window's in-use peak so a small working set stays legible on a large
 *        machine; the bar keeps the physical-RAM proportions.
 *   2. Processes (Process Details):
 *      - Clean 4-column sortable table: Name, CPU, Memory, Location.
 *      - Row selection (mouse click + Up/Down/PageUp/PageDown/Home/End),
 *        smooth scrolling (mouse wheel + draggable scrollbar), clickable
 *        column header sorting, selection preserved by PID across refreshes.
 *      - End Task button + Delete/'k' shortcut with non-blocking in-window
 *        confirmation modal and protected/kernel-task guards.
 *
 * Host tests (src/host/sysmon_test.c, src/host/apps_suite_test.c) include
 * this file with HOST_TEST defined and drive the sm_* helpers, wire decoder,
 * pixel renderer, and injectable sysstat/kill hooks directly.
 */

#ifdef HOST_TEST
#include <sys/select.h>
#endif

#include "libc.h"
#include "graphics/graphics.h"
#include "graphics/theme.h"
#include "graphics/font.h"
#include "graphics/wsurf.h"

/* ---- Window / protocol constants ---- */

#define SYSMON_TITLE        "SysMon"
#define SYSMON_MARKER       "[APP] SYSMON started\n"
#define SYSMON_MENU_NAME    "Monitor"
#define SYSMON_MENU_ITEMS   "Performance,Processes,End Task,Refresh"
#define SYSMON_REFRESH_MS   1000
#define SYSMON_PREF_W       880
#define SYSMON_PREF_H       560

/* ---- View / sort / history constants ---- */

#define SM_TAB_PERF         0
#define SM_TAB_PROCS        1

#define SM_SORT_NAME        0
#define SM_SORT_CPU         1
#define SM_SORT_MEM         2
#define SM_SORT_LOC         3
#define SM_SORT_COUNT       4

#define SM_HIST_LEN         60

/* ---- Chrome & layout metrics ---- */

#define SM_TOPBAR_H         40
#define SM_ACTIONBAR_H      40
#define SM_THEAD_H          26
#define SM_ROW_H            24
#define SM_SCROLLBAR_W      14
#define SM_PAD              12
#define SM_CARD_GAP         10
#define SM_CARD_HDR_H       34

/* ---- Chart & UI accent colors (complementing theme.h) ---- */

#define SM_COL_CPU_LINE     THEME_ACCENT
#define SM_COL_CPU_FILL     COLOR(0x1A, 0x73, 0xE8)
#define SM_COL_CPU_GRID     COLOR(0xE6, 0xEE, 0xF8)
#define SM_COL_CPU_BORDER   COLOR(0x90, 0xB8, 0xE8)

#define SM_COL_MEM_TEXT     COLOR(0x6A, 0x1B, 0x9A)
#define SM_COL_MEM_FILL     COLOR(0x8E, 0x24, 0xAA)
#define SM_COL_MEM_GRID     COLOR(0xF1, 0xE6, 0xF6)
#define SM_COL_MEM_BORDER   COLOR(0xBA, 0x8F, 0xCE)

/* Memory composition bands. Program RAM is the purple family; the filesystem
 * block cache is orange so it can never be confused with programs or with the
 * neutral system/kernel and page-cache bands. */
#define SM_COL_PROG_FILL    SM_COL_MEM_FILL
#define SM_COL_OTHER_FILL   COLOR(0xAD, 0xBB, 0xC7) /* kernel & driver RAM */
#define SM_COL_BLK_FILL     COLOR(0xE8, 0x7A, 0x0F) /* filesystem block cache */
#define SM_COL_PCACHE_FILL  COLOR(0xF6, 0xCE, 0x96) /* clean page cache */
#define SM_COL_LEGEND_EDGE  COLOR(0x8C, 0x94, 0x9C)

#define SM_COL_ROW_ALT      COLOR(0xFA, 0xFB, 0xFC)
#define SM_COL_ROW_HOVER    COLOR(0xF1, 0xF6, 0xFE)
#define SM_COL_ROW_LINE     COLOR(0xEE, 0xF0, 0xF2)
#define SM_COL_BAR_TRACK    COLOR(0xE8, 0xEA, 0xED)
#define SM_COL_SHADOW       COLOR(0x00, 0x00, 0x00)

/* ---- Geometry helper types ---- */

struct sm_rect {
  int x;
  int y;
  int w;
  int h;
};

struct sm_canvas {
  uint32_t *px;
  int w;
  int h;
};

struct sm_layout {
  int cw;
  int ch;

  /* Top bar */
  struct sm_rect tab_perf;
  struct sm_rect tab_procs;
  struct sm_rect btn_refresh;

  /* Performance tab */
  struct sm_rect cpu_card;
  struct sm_rect cpu_overall_plot;
  struct sm_rect cpu_cores_area;
  int core_cols;
  int core_rows;
  struct sm_rect mem_card;
  struct sm_rect mem_plot;
  struct sm_rect mem_bar;

  /* Processes tab */
  struct sm_rect tbl_card;
  struct sm_rect tbl_head;
  struct sm_rect col_hdr[4];
  int col_x[4];
  int col_w[4];
  struct sm_rect tbl_body;
  struct sm_rect scrollbar;
  struct sm_rect sb_thumb;
  int visible_rows;
  struct sm_rect action_bar;
  struct sm_rect btn_end_task;

  /* Confirmation modal */
  struct sm_rect modal_card;
  struct sm_rect modal_cancel;
  struct sm_rect modal_confirm;
};

/* ---- Injectable hooks (replaceable in host tests) ---- */

typedef int (*sm_sysstat_fn)(struct sys_stat *out, size_t size);
typedef int (*sm_kill_fn)(int pid, int sig);
typedef int (*sm_now_ms_fn)(void);

static int sm_default_now_ms(void) {
  int ms = sysinfo(1, 0, 0);
  return ms > 0 ? ms : 0;
}

static sm_sysstat_fn sm_sysstat_hook = sysstat;
static sm_kill_fn sm_kill_hook = kill;
static sm_now_ms_fn sm_now_ms_hook = sm_default_now_ms;

/* ---- Application state (kept small in .bss; heavy buffers heap-allocated) ---- */

static struct sys_stat *sm_stat = 0;       /* ~42 KiB, allocated lazily */
static int sm_have_stat = 0;               /* 1 after first valid sample */
static int sm_order[SYSSTAT_MAX_PROCS];    /* sorted indices into sm_stat->procs */
static int sm_proc_count = 0;              /* valid entries in sm_order */

/* 60-second history ring buffer */
static uint16_t sm_hist_total[SM_HIST_LEN];
static uint16_t sm_hist_cpu[SYSSTAT_MAX_CPUS][SM_HIST_LEN];
static uint16_t sm_hist_mem[SM_HIST_LEN];
/* Stacked memory-composition series, each in permille of physical RAM. */
static uint16_t sm_hist_progs[SM_HIST_LEN];
static uint16_t sm_hist_other[SM_HIST_LEN];
static uint16_t sm_hist_blk[SM_HIST_LEN];
static uint16_t sm_hist_pcache[SM_HIST_LEN];
static int sm_hist_head = 0;               /* next write slot (0..SM_HIST_LEN-1) */
static int sm_hist_count = 0;              /* samples stored (0..SM_HIST_LEN) */
static uint64_t sm_last_seq = 0;           /* last sample_seq pushed to history */
static int sm_have_seq = 0;

/* UI navigation & interaction state */
static int sm_active_tab = SM_TAB_PERF;
static int sm_sort_col = SM_SORT_CPU;
static int sm_sort_desc = 1;
static int sm_selected = 0;                /* index into sm_order */
static int sm_scroll_top = 0;              /* first visible row index */
static int sm_hover_x = -1;
static int sm_hover_y = -1;
static int sm_hover_row = -1;
static int sm_sb_dragging = 0;
static int sm_sb_drag_off = 0;
static int sm_self_pid = -1;

/* Confirmation modal state (non-blocking in-window overlay) */
static int sm_confirm_open = 0;
static int32_t sm_confirm_pid = -1;
static char sm_confirm_name[SYSSTAT_NAME_MAX];
static char sm_confirm_path[SYSSTAT_PATH_MAX];

/* Transient status bar feedback */
static char sm_status_msg[128];

/* Window / framebuffer / render state */
static struct wsurf sm_surf;
static uint32_t *sm_canvas_px = 0;
static int sm_cw = 0;
static int sm_ch = 0;
static int sm_gx = 0;
static int sm_gy = 0;
static int sm_has_geom = 0;
static int sm_dirty = 1;
static int sm_repair_pending = 0;
static int sm_repair_full = 0;
static struct sm_rect sm_repair_rect;
static int sm_should_quit = 0;
static struct sm_layout sm_lay;

/* Wire-protocol input decoder state */
#define SM_SEQ_MAX 64
static int sm_in_st = 0;   /* 0=idle, 1=ESC, 2=CSI, 3=OSC, 4=ESC[D pending */
static unsigned char sm_in_seq[SM_SEQ_MAX];
static int sm_in_len = 0;
static int sm_in_mods = 0;

/* ================================================================== */
/* Small string / integer / formatting helpers                         */
/* ================================================================== */

static int sm_strlen(const char *s) {
  if (!s) return 0;
  int n = 0;
  while (s[n]) n++;
  return n;
}

static int sm_put(char *out, int cap, int len, const char *s) {
  if (!out || cap <= 0) return 0;
  if (len < 0) len = 0;
  if (len >= cap) len = cap - 1;
  if (s) {
    for (int i = 0; s[i] && len < cap - 1; i++)
      out[len++] = s[i];
  }
  out[len] = '\0';
  return len;
}

static int sm_putc(char *out, int cap, int len, char c) {
  if (!out || cap <= 0) return 0;
  if (len < 0) len = 0;
  if (len < cap - 1) out[len++] = c;
  out[len] = '\0';
  return len;
}

static int sm_put_u64(char *out, int cap, int len, uint64_t v) {
  char digits[24];
  int d = 0;
  if (v == 0) {
    digits[d++] = '0';
  } else {
    while (v > 0 && d < 24) {
      digits[d++] = (char)('0' + (v % 10ULL));
      v /= 10ULL;
    }
  }
  while (d > 0) len = sm_putc(out, cap, len, digits[--d]);
  return len;
}

static int sm_put_i32(char *out, int cap, int len, int32_t v) {
  if (v < 0) {
    len = sm_putc(out, cap, len, '-');
    uint64_t uv = (uint64_t)(-(int64_t)v);
    return sm_put_u64(out, cap, len, uv);
  }
  return sm_put_u64(out, cap, len, (uint64_t)v);
}

static int sm_put_u2(char *out, int cap, int len, unsigned v) {
  len = sm_putc(out, cap, len, (char)('0' + (v / 10u) % 10u));
  len = sm_putc(out, cap, len, (char)('0' + (v % 10u)));
  return len;
}

static void sm_copy_str(char *dst, int cap, const char *src) {
  if (!dst || cap <= 0) return;
  int i = 0;
  if (src) {
    while (src[i] && i < cap - 1) {
      dst[i] = src[i];
      i++;
    }
  }
  dst[i] = '\0';
}

static char sm_tolower(char c) {
  if (c >= 'A' && c <= 'Z') return (char)(c + ('a' - 'A'));
  return c;
}

static int sm_strcasecmp_tiebreak(const char *a, const char *b) {
  if (!a) a = "";
  if (!b) b = "";
  for (int i = 0;; i++) {
    unsigned char ca = (unsigned char)sm_tolower(a[i]);
    unsigned char cb = (unsigned char)sm_tolower(b[i]);
    if (ca != cb) return ca < cb ? -1 : 1;
    if (ca == 0) break;
  }
  for (int i = 0;; i++) {
    unsigned char ca = (unsigned char)a[i];
    unsigned char cb = (unsigned char)b[i];
    if (ca != cb) return ca < cb ? -1 : 1;
    if (ca == 0) return 0;
  }
}

/* Overflow-safe permille (0..1000 = 0.0%..100.0%) of used/total bytes. */
static uint32_t sm_mem_pct_x10(uint64_t used, uint64_t total) {
  if (total == 0 || used == 0) return 0;
  if (used >= total) return 1000;
  while (used > UINT64_MAX / 1000ULL) {
    used >>= 1;
    total >>= 1;
    if (total == 0) return 1000;
  }
  uint32_t v = (uint32_t)((used * 1000ULL) / total);
  return v > 1000u ? 1000u : v;
}

/* Physical-memory composition as disjoint categories that always sum to
 * total.  Programs and the filesystem block cache are reported separately
 * (graph bands + numeric readouts); "other" is system (kernel/driver) RAM and
 * "pcache" the clean file page cache, so the stack has no unexplained hole.
 * mem_free_bytes counts reclaimable cache as free, so the categories are
 * carved out of the free space in the same order the kernel accounts them. */
struct sm_mem_cat {
  uint64_t total;
  uint64_t used;    /* active, non-reclaimable RAM */
  uint64_t in_use;  /* used + cached: everything not free */
  uint64_t progs;   /* resident RAM attributed to processes */
  uint64_t other;   /* "System" band: used - progs (kernel, stacks, page tables, fb) */
  uint64_t cached;  /* reclaimable blk + clean page cache */
  uint64_t blk;     /* filesystem block cache */
  uint64_t pcache;  /* cached - blk */
  uint64_t free;    /* truly free (not used, not cached) */
};

static void sm_mem_cats(const struct sys_stat *st, struct sm_mem_cat *mc) {
  if (!mc) return;
  memset(mc, 0, sizeof(*mc));
  if (!st) return;

  uint64_t total = st->mem_total_bytes;
  uint64_t used = st->mem_used_bytes;
  if (used > total) used = total;

  uint64_t freeb = st->mem_free_bytes;
  if (freeb > total - used) freeb = total - used;

  uint64_t cached = (uint64_t)st->mem_cached_kib * 1024ULL;
  if (cached > freeb) cached = freeb;

  uint64_t blk = st->mem_blk_cache_bytes;
  if (blk > cached) blk = cached;

  /* Shared/COW pages can be resident in more than one address space, so the
   * per-process sum may exceed the active used frames; clamp so the stack
   * never claims more physical RAM than exists. */
  uint64_t progs = st->mem_proc_bytes;
  if (progs > used) progs = used;

  mc->total = total;
  mc->used = used;
  mc->in_use = used + cached;
  mc->progs = progs;
  mc->other = used - progs;
  mc->cached = cached;
  mc->blk = blk;
  mc->pcache = cached - blk;
  mc->free = freeb - cached;
}

/* Format tenths of a core percentage point: 500 -> "50.0%", 2000 -> "200.0%". */
static int sm_fmt_pct_x10(uint32_t pct_x10, char *out, int cap) {
  if (!out || cap <= 0) return 0;
  out[0] = '\0';
  int n = 0;
  n = sm_put_u64(out, cap, n, (uint64_t)(pct_x10 / 10u));
  n = sm_putc(out, cap, n, '.');
  n = sm_putc(out, cap, n, (char)('0' + (pct_x10 % 10u)));
  n = sm_putc(out, cap, n, '%');
  return n;
}

/* Format memory size accurately: "0 B", "512 B", "4 KB", "4.2 MB", "1.5 GB". */
static int sm_fmt_mem_bytes(uint64_t bytes, char *out, int cap) {
  if (!out || cap <= 0) return 0;
  out[0] = '\0';
  int n = 0;
  const uint64_t KB = 1024ULL;
  const uint64_t MB = 1024ULL * 1024ULL;
  const uint64_t GB = 1024ULL * 1024ULL * 1024ULL;

  if (bytes < KB) {
    n = sm_put_u64(out, cap, n, bytes);
    n = sm_put(out, cap, n, " B");
    return n;
  }
  if (bytes < MB) {
    uint64_t kb = (bytes + KB / 2ULL) / KB;
    if (kb >= 1024ULL) {
      n = sm_put(out, cap, n, "1.0 MB");
      return n;
    }
    n = sm_put_u64(out, cap, n, kb);
    n = sm_put(out, cap, n, " KB");
    return n;
  }
  uint64_t base = (bytes < GB) ? MB : GB;
  const char *unit = (bytes < GB) ? " MB" : " GB";
  uint64_t whole = bytes / base;
  uint64_t rem = bytes % base;
  uint64_t frac = (rem * 10ULL + base / 2ULL) / base;
  if (frac >= 10ULL) {
    whole++;
    frac = 0;
  }
  if (bytes < GB && whole >= 1024ULL) {
    n = sm_put(out, cap, n, "1.0 GB");
    return n;
  }
  n = sm_put_u64(out, cap, n, whole);
  n = sm_putc(out, cap, n, '.');
  n = sm_putc(out, cap, n, (char)('0' + (int)frac));
  n = sm_put(out, cap, n, unit);
  return n;
}

/* Build the numeric memory line for the card header.  Candidate tiers are
 * chosen by the pixel width actually available so the two composition
 * categories are never silently clipped: full labels first, then compact,
 * then values only. */
static int sm_fmt_mem_detail(const struct sm_mem_cat *mc, int avail_px,
                             char *out, int cap) {
  if (!out || cap <= 0) return 0;
  out[0] = '\0';
  if (!mc) return 0;

  char p[24], b[24], o[24], f[24];
  sm_fmt_mem_bytes(mc->progs, p, (int)sizeof(p));
  sm_fmt_mem_bytes(mc->blk, b, (int)sizeof(b));
  sm_fmt_mem_bytes(mc->other, o, (int)sizeof(o));
  sm_fmt_mem_bytes(mc->free, f, (int)sizeof(f));

  char cand[5][160];
  int n = 0;
  n = sm_put(cand[0], (int)sizeof(cand[0]), n, "Programs: ");
  n = sm_put(cand[0], (int)sizeof(cand[0]), n, p);
  n = sm_put(cand[0], (int)sizeof(cand[0]), n, "   Block Cache: ");
  n = sm_put(cand[0], (int)sizeof(cand[0]), n, b);
  n = sm_put(cand[0], (int)sizeof(cand[0]), n, "   System: ");
  n = sm_put(cand[0], (int)sizeof(cand[0]), n, o);
  n = sm_put(cand[0], (int)sizeof(cand[0]), n, "   Free: ");
  n = sm_put(cand[0], (int)sizeof(cand[0]), n, f);

  n = 0;
  n = sm_put(cand[1], (int)sizeof(cand[1]), n, "Programs: ");
  n = sm_put(cand[1], (int)sizeof(cand[1]), n, p);
  n = sm_put(cand[1], (int)sizeof(cand[1]), n, "   Block Cache: ");
  n = sm_put(cand[1], (int)sizeof(cand[1]), n, b);
  n = sm_put(cand[1], (int)sizeof(cand[1]), n, "   Free: ");
  n = sm_put(cand[1], (int)sizeof(cand[1]), n, f);

  n = 0;
  n = sm_put(cand[2], (int)sizeof(cand[2]), n, "Progs: ");
  n = sm_put(cand[2], (int)sizeof(cand[2]), n, p);
  n = sm_put(cand[2], (int)sizeof(cand[2]), n, "   Blk Cache: ");
  n = sm_put(cand[2], (int)sizeof(cand[2]), n, b);

  n = 0;
  n = sm_put(cand[3], (int)sizeof(cand[3]), n, "P: ");
  n = sm_put(cand[3], (int)sizeof(cand[3]), n, p);
  n = sm_put(cand[3], (int)sizeof(cand[3]), n, "  B: ");
  n = sm_put(cand[3], (int)sizeof(cand[3]), n, b);

  n = 0;
  n = sm_put(cand[4], (int)sizeof(cand[4]), n, p);

  for (int i = 0; i < 5; i++) {
    if (i == 4 || sm_strlen(cand[i]) * 8 <= avail_px) {
      sm_copy_str(out, cap, cand[i]);
      return sm_strlen(out);
    }
  }
  return 0;
}

/* Compact form for the graph legend ("590.0M", "15.1G"): same values as
 * sm_fmt_mem_bytes, one unit letter, so four categories fit above the plot. */
static int sm_fmt_mem_short(uint64_t bytes, char *out, int cap) {
  if (!out || cap <= 0) return 0;
  out[0] = '\0';
  int n = 0;
  const uint64_t KB = 1024ULL;
  const uint64_t MB = 1024ULL * 1024ULL;
  const uint64_t GB = 1024ULL * 1024ULL * 1024ULL;

  if (bytes < KB) {
    n = sm_put_u64(out, cap, n, bytes);
    n = sm_putc(out, cap, n, 'B');
    return n;
  }
  if (bytes < MB) {
    uint64_t kb = (bytes + KB / 2ULL) / KB;
    n = sm_put_u64(out, cap, n, kb);
    n = sm_putc(out, cap, n, 'K');
    return n;
  }
  uint64_t base = (bytes < GB) ? MB : GB;
  char unit = (bytes < GB) ? 'M' : 'G';
  uint64_t whole = bytes / base;
  uint64_t rem = bytes % base;
  uint64_t frac = (rem * 10ULL + base / 2ULL) / base;
  if (frac >= 10ULL) {
    whole++;
    frac = 0;
  }
  n = sm_put_u64(out, cap, n, whole);
  n = sm_putc(out, cap, n, '.');
  n = sm_putc(out, cap, n, (char)('0' + (int)frac));
  n = sm_putc(out, cap, n, unit);
  return n;
}

/* Format uptime in ms as "HH:MM:SS" or "Nd HH:MM:SS". */
static int sm_fmt_uptime(uint64_t ms, char *out, int cap) {
  if (!out || cap <= 0) return 0;
  out[0] = '\0';
  uint64_t secs = ms / 1000ULL;
  uint64_t days = secs / 86400ULL;
  uint64_t rem = secs % 86400ULL;
  int n = 0;
  if (days > 0) {
    n = sm_put_u64(out, cap, n, days);
    n = sm_put(out, cap, n, "d ");
  }
  n = sm_put_u2(out, cap, n, (unsigned)(rem / 3600ULL));
  n = sm_putc(out, cap, n, ':');
  n = sm_put_u2(out, cap, n, (unsigned)((rem % 3600ULL) / 60ULL));
  n = sm_putc(out, cap, n, ':');
  n = sm_put_u2(out, cap, n, (unsigned)(rem % 60ULL));
  return n;
}

/* ================================================================== */
/* Process data model: telemetry, history, sorting, selection, kill    */
/* ================================================================== */

static int sm_ensure_stat(void) {
  if (!sm_stat) {
    sm_stat = (struct sys_stat *)malloc(sizeof(struct sys_stat));
    if (!sm_stat) return 0;
    memset(sm_stat, 0, sizeof(struct sys_stat));
  }
  return 1;
}

static uint32_t sm_online_cpus(void) {
  if (!sm_have_stat || !sm_stat || sm_stat->num_cpus == 0) return 1;
  uint32_t n = sm_stat->num_cpus;
  if (n > SYSSTAT_MAX_CPUS) n = SYSSTAT_MAX_CPUS;
  return n;
}

static const char *sm_proc_location(const struct sys_proc_stat *p) {
  if (!p) return "";
  if (p->exe_path[0] != '\0') return p->exe_path;
  if (p->flags & SYSSTAT_PF_KERNEL) return "[kernel]";
  if (p->name[0] != '\0') return p->name;
  return "";
}

static const struct sys_proc_stat *sm_proc_at(int row_idx) {
  if (!sm_stat || row_idx < 0 || row_idx >= sm_proc_count) return 0;
  int raw = sm_order[row_idx];
  if (raw < 0 || raw >= (int)sm_stat->proc_count) return 0;
  return &sm_stat->procs[raw];
}

static int32_t sm_selected_pid(void) {
  const struct sys_proc_stat *p = sm_proc_at(sm_selected);
  return p ? p->pid : -1;
}

static int sm_can_end_proc(const struct sys_proc_stat *p, const char **reason) {
  if (!p) {
    if (reason) *reason = "No process selected";
    return 0;
  }
  if ((p->flags & SYSSTAT_PF_KERNEL) != 0) {
    if (reason) *reason = "Cannot end kernel thread";
    return 0;
  }
  if ((p->flags & SYSSTAT_PF_PROTECTED) != 0) {
    if (reason) *reason = "Cannot end protected system task";
    return 0;
  }
  if (sm_self_pid > 0 && p->pid == sm_self_pid) {
    if (reason) *reason = "Cannot end SysMon itself";
    return 0;
  }
  if (reason) *reason = 0;
  return 1;
}

static int sm_cmp_proc_idx(int ia, int ib) {
  const struct sys_proc_stat *a = &sm_stat->procs[ia];
  const struct sys_proc_stat *b = &sm_stat->procs[ib];
  int cmp = 0;

  switch (sm_sort_col) {
  case SM_SORT_NAME:
    cmp = sm_strcasecmp_tiebreak(a->name, b->name);
    break;
  case SM_SORT_CPU:
    if (a->cpu_pct_x10 < b->cpu_pct_x10) cmp = -1;
    else if (a->cpu_pct_x10 > b->cpu_pct_x10) cmp = 1;
    break;
  case SM_SORT_MEM:
    if (a->mem_bytes < b->mem_bytes) cmp = -1;
    else if (a->mem_bytes > b->mem_bytes) cmp = 1;
    break;
  case SM_SORT_LOC:
    cmp = sm_strcasecmp_tiebreak(sm_proc_location(a), sm_proc_location(b));
    break;
  default:
    break;
  }

  if (cmp != 0) return sm_sort_desc ? -cmp : cmp;
  /* Deterministic PID tie-breaker keeps stable ordering across refreshes. */
  if (a->pid < b->pid) return -1;
  if (a->pid > b->pid) return 1;
  return 0;
}

static void sm_sort_procs(void) {
  if (!sm_stat) return;
  for (int i = 1; i < sm_proc_count; i++) {
    int key = sm_order[i];
    int j = i - 1;
    while (j >= 0 && sm_cmp_proc_idx(sm_order[j], key) > 0) {
      sm_order[j + 1] = sm_order[j];
      j--;
    }
    sm_order[j + 1] = key;
  }
}

static int sm_visible_rows_cur(void) {
  return sm_lay.visible_rows > 0 ? sm_lay.visible_rows : 1;
}

static void sm_clamp_scroll(int keep_selected_visible) {
  int vis = sm_visible_rows_cur();
  if (sm_proc_count <= 0) {
    sm_selected = 0;
    sm_scroll_top = 0;
    return;
  }
  if (sm_selected < 0) sm_selected = 0;
  if (sm_selected >= sm_proc_count) sm_selected = sm_proc_count - 1;

  if (keep_selected_visible) {
    if (sm_selected < sm_scroll_top) sm_scroll_top = sm_selected;
    if (sm_selected >= sm_scroll_top + vis)
      sm_scroll_top = sm_selected - vis + 1;
  }

  int max_top = sm_proc_count - vis;
  if (max_top < 0) max_top = 0;
  if (sm_scroll_top < 0) sm_scroll_top = 0;
  if (sm_scroll_top > max_top) sm_scroll_top = max_top;
}

static void sm_select_pid_or_clamp(int32_t keep_pid) {
  if (keep_pid >= 0 && sm_stat) {
    for (int i = 0; i < sm_proc_count; i++) {
      if (sm_stat->procs[sm_order[i]].pid == keep_pid) {
        sm_selected = i;
        sm_clamp_scroll(1);
        return;
      }
    }
  }
  sm_clamp_scroll(1);
}

static void sm_set_sort(int col, int toggle_if_same) {
  if (col < 0 || col >= SM_SORT_COUNT) return;
  int32_t keep = sm_selected_pid();
  if (sm_sort_col == col && toggle_if_same) {
    sm_sort_desc = !sm_sort_desc;
  } else {
    sm_sort_col = col;
    sm_sort_desc = (col == SM_SORT_CPU || col == SM_SORT_MEM) ? 1 : 0;
  }
  sm_sort_procs();
  sm_select_pid_or_clamp(keep);
  sm_dirty = 1;
}

static void sm_hist_push(uint32_t total_pct_x10, const uint32_t *per_cpu,
                         uint32_t num_cpus, uint32_t mem_pct_x10,
                         const struct sm_mem_cat *mc) {
  int idx = sm_hist_head;
  uint32_t max_total = (uint32_t)SYSSTAT_MAX_CPUS * 1000u;
  if (total_pct_x10 > max_total) total_pct_x10 = max_total;
  sm_hist_total[idx] = (uint16_t)total_pct_x10;
  if (mem_pct_x10 > 1000u) mem_pct_x10 = 1000u;
  sm_hist_mem[idx] = (uint16_t)mem_pct_x10;
  if (mc) {
    sm_hist_progs[idx] = (uint16_t)sm_mem_pct_x10(mc->progs, mc->total);
    sm_hist_other[idx] = (uint16_t)sm_mem_pct_x10(mc->other, mc->total);
    sm_hist_blk[idx] = (uint16_t)sm_mem_pct_x10(mc->blk, mc->total);
    sm_hist_pcache[idx] = (uint16_t)sm_mem_pct_x10(mc->pcache, mc->total);
  } else {
    sm_hist_progs[idx] = 0;
    sm_hist_other[idx] = 0;
    sm_hist_blk[idx] = 0;
    sm_hist_pcache[idx] = 0;
  }
  for (uint32_t c = 0; c < SYSSTAT_MAX_CPUS; c++) {
    uint32_t v = (per_cpu && c < num_cpus) ? per_cpu[c] : 0u;
    if (v > 1000u) v = 1000u;
    sm_hist_cpu[c][idx] = (uint16_t)v;
  }
  sm_hist_head = (sm_hist_head + 1) % SM_HIST_LEN;
  if (sm_hist_count < SM_HIST_LEN) sm_hist_count++;
}

static uint16_t sm_hist_get(const uint16_t *ring, int age_from_oldest) {
  if (sm_hist_count <= 0 || age_from_oldest < 0 ||
      age_from_oldest >= sm_hist_count)
    return 0;
  int oldest = (sm_hist_head - sm_hist_count + SM_HIST_LEN) % SM_HIST_LEN;
  return ring[(oldest + age_from_oldest) % SM_HIST_LEN];
}

/* Apply a snapshot into application state (used by sm_refresh & host tests). */
static void sm_apply_stat(const struct sys_stat *st) {
  if (!st || !sm_ensure_stat()) return;
  int32_t keep = sm_selected_pid();
  *sm_stat = *st;
  sm_have_stat = 1;

  uint32_t n = sm_stat->proc_count;
  if (n > SYSSTAT_MAX_PROCS) n = SYSSTAT_MAX_PROCS;
  sm_stat->proc_count = n;
  sm_proc_count = (int)n;
  for (int i = 0; i < sm_proc_count; i++) sm_order[i] = i;

  sm_sort_procs();
  sm_select_pid_or_clamp(keep);

  /* Append one history point only when a full 1s window has completed and
   * sample_seq has advanced (manual refreshes never duplicate points). */
  if (sm_stat->cpu_window_valid != 0 &&
      (!sm_have_seq || sm_stat->sample_seq != sm_last_seq)) {
    struct sm_mem_cat mc;
    sm_mem_cats(sm_stat, &mc);
    uint32_t mem_x10 = sm_mem_pct_x10(mc.in_use, mc.total);
    sm_hist_push(sm_stat->total_cpu_pct_x10, sm_stat->cpu_pct_x10,
                 sm_online_cpus(), mem_x10, &mc);
    sm_last_seq = sm_stat->sample_seq;
    sm_have_seq = 1;
  }
  sm_dirty = 1;
}

static int sm_refresh(void) {
  if (!sm_ensure_stat()) return -1;
  struct sys_stat *tmp = (struct sys_stat *)malloc(sizeof(struct sys_stat));
  if (!tmp) return -1;
  memset(tmp, 0, sizeof(struct sys_stat));
  int rc = sm_sysstat_hook(tmp, sizeof(struct sys_stat));
  if (rc == 0) {
    sm_apply_stat(tmp);
  }
  free(tmp);
  return rc;
}

static void sm_set_status(const char *msg) {
  sm_copy_str(sm_status_msg, (int)sizeof(sm_status_msg), msg ? msg : "");
}

static void sm_begin_end_task(void) {
  const struct sys_proc_stat *p = sm_proc_at(sm_selected);
  const char *reason = 0;
  if (!sm_can_end_proc(p, &reason)) {
    sm_set_status(reason ? reason : "Cannot end task");
    sm_dirty = 1;
    return;
  }
  sm_confirm_open = 1;
  sm_confirm_pid = p->pid;
  sm_copy_str(sm_confirm_name, (int)sizeof(sm_confirm_name), p->name);
  sm_copy_str(sm_confirm_path, (int)sizeof(sm_confirm_path),
              sm_proc_location(p));
  sm_dirty = 1;
}

static void sm_cancel_end_task(void) {
  if (!sm_confirm_open) return;
  sm_confirm_open = 0;
  sm_confirm_pid = -1;
  sm_dirty = 1;
}

static void sm_confirm_end_task(void) {
  if (!sm_confirm_open) return;
  int32_t pid = sm_confirm_pid;
  char name[SYSSTAT_NAME_MAX];
  sm_copy_str(name, (int)sizeof(name), sm_confirm_name);
  sm_confirm_open = 0;
  sm_confirm_pid = -1;

  int rc = sm_kill_hook((int)pid, 9);
  char msg[128];
  int n = 0;
  msg[0] = '\0';
  if (rc == 0) {
    n = sm_put(msg, (int)sizeof(msg), n, "Ended ");
    n = sm_put(msg, (int)sizeof(msg), n, name);
    n = sm_put(msg, (int)sizeof(msg), n, " (PID ");
    n = sm_put_i32(msg, (int)sizeof(msg), n, pid);
    n = sm_putc(msg, (int)sizeof(msg), n, ')');
  } else {
    n = sm_put(msg, (int)sizeof(msg), n, "Failed to end ");
    n = sm_put(msg, (int)sizeof(msg), n, name);
    n = sm_put(msg, (int)sizeof(msg), n, " (protected or exited)");
  }
  sm_set_status(msg);
  sm_refresh();
  sm_dirty = 1;
}

/* ================================================================== */
/* Responsive layout & hit-testing                                     */
/* ================================================================== */

static int sm_pt_in(const struct sm_rect *r, int x, int y) {
  return r && r->w > 0 && r->h > 0 &&
         x >= r->x && x < r->x + r->w &&
         y >= r->y && y < r->y + r->h;
}

static void sm_choose_core_grid(int ncpu, int area_w, int area_h,
                                int *out_cols, int *out_rows) {
  if (ncpu < 1) ncpu = 1;
  if (ncpu > (int)SYSSTAT_MAX_CPUS) ncpu = (int)SYSSTAT_MAX_CPUS;
  int cols = 1;
  if (ncpu <= 2) cols = ncpu;
  else if (ncpu <= 4) cols = 2;
  else if (ncpu <= 6) cols = (area_w >= 260) ? 3 : 2;
  else if (ncpu <= 8) cols = (area_w >= 340) ? 4 : 2;
  else cols = (area_w >= 320) ? 4 : 3;
  if (area_w < 160 && cols > 2) cols = 2;
  if (area_w < 96) cols = 1;
  int rows = (ncpu + cols - 1) / cols;
  if (rows < 1) rows = 1;
  (void)area_h;
  *out_cols = cols;
  *out_rows = rows;
}

static void sm_compute_layout(int cw, int ch, int ncpu, int proc_count,
                              int scroll_top, struct sm_layout *L) {
  memset(L, 0, sizeof(*L));
  if (cw < 1) cw = 1;
  if (ch < 1) ch = 1;
  L->cw = cw;
  L->ch = ch;

  /* Top tab bar */
  L->tab_perf.x = SM_PAD;
  L->tab_perf.y = 8;
  L->tab_perf.w = 124;
  L->tab_perf.h = SM_TOPBAR_H - 8;

  L->tab_procs.x = L->tab_perf.x + L->tab_perf.w + 6;
  L->tab_procs.y = 8;
  L->tab_procs.w = 112;
  L->tab_procs.h = SM_TOPBAR_H - 8;

  L->btn_refresh.w = 76;
  L->btn_refresh.h = 24;
  L->btn_refresh.x = cw - SM_PAD - L->btn_refresh.w;
  L->btn_refresh.y = 8;
  if (L->btn_refresh.x < L->tab_procs.x + L->tab_procs.w + 8)
    L->btn_refresh.w = 0;

  /* ---- Performance tab layout ---- */
  {
    int body_x = SM_PAD;
    int body_y = SM_TOPBAR_H + SM_PAD;
    int body_w = cw - 2 * SM_PAD;
    int body_h = ch - SM_TOPBAR_H - 2 * SM_PAD;
    if (body_w < 16) body_w = 16;
    if (body_h < 32) body_h = 32;

    int cpu_h = (body_h - SM_CARD_GAP) * 58 / 100;
    if (cpu_h < 80 && body_h > 140) cpu_h = 80;
    int mem_h = body_h - SM_CARD_GAP - cpu_h;
    if (mem_h < 40) {
      mem_h = body_h / 2;
      cpu_h = body_h - SM_CARD_GAP - mem_h;
    }

    L->cpu_card.x = body_x;
    L->cpu_card.y = body_y;
    L->cpu_card.w = body_w;
    L->cpu_card.h = cpu_h;

    L->mem_card.x = body_x;
    L->mem_card.y = body_y + cpu_h + SM_CARD_GAP;
    L->mem_card.w = body_w;
    L->mem_card.h = mem_h;

    /* CPU card inner split: overall plot left, per-core grid right */
    int inner_x = L->cpu_card.x + 12;
    int inner_y = L->cpu_card.y + SM_CARD_HDR_H + 18;
    int inner_w = L->cpu_card.w - 24;
    int inner_h = L->cpu_card.h - SM_CARD_HDR_H - 34;
    if (inner_w < 8) inner_w = 8;
    if (inner_h < 16) inner_h = 16;

    if (inner_w >= 380) {
      int split_gap = 12;
      int left_w = (inner_w - split_gap) * 52 / 100;
      int right_w = inner_w - split_gap - left_w;
      L->cpu_overall_plot.x = inner_x;
      L->cpu_overall_plot.y = inner_y;
      L->cpu_overall_plot.w = left_w;
      L->cpu_overall_plot.h = inner_h;

      L->cpu_cores_area.x = inner_x + left_w + split_gap;
      L->cpu_cores_area.y = inner_y;
      L->cpu_cores_area.w = right_w;
      L->cpu_cores_area.h = inner_h;
    } else {
      /* Narrow window: stack overall above per-core grid */
      int top_h = (inner_h - 14) / 2;
      if (top_h < 16) top_h = 16;
      L->cpu_overall_plot.x = inner_x;
      L->cpu_overall_plot.y = inner_y;
      L->cpu_overall_plot.w = inner_w;
      L->cpu_overall_plot.h = top_h;

      L->cpu_cores_area.x = inner_x;
      L->cpu_cores_area.y = inner_y + top_h + 14;
      L->cpu_cores_area.w = inner_w;
      L->cpu_cores_area.h = inner_h - top_h - 14;
    }
    sm_choose_core_grid(ncpu, L->cpu_cores_area.w, L->cpu_cores_area.h,
                        &L->core_cols, &L->core_rows);

    /* Memory card plot + bottom bar */
    L->mem_plot.x = L->mem_card.x + 12;
    L->mem_plot.y = L->mem_card.y + SM_CARD_HDR_H + 14;
    L->mem_plot.w = L->mem_card.w - 24;
    L->mem_plot.h = L->mem_card.h - SM_CARD_HDR_H - 38;
    if (L->mem_plot.w < 8) L->mem_plot.w = 8;
    if (L->mem_plot.h < 16) L->mem_plot.h = 16;

    L->mem_bar.x = L->mem_plot.x;
    L->mem_bar.y = L->mem_card.y + L->mem_card.h - 14;
    L->mem_bar.w = L->mem_plot.w;
    L->mem_bar.h = 6;
  }

  /* ---- Processes tab layout ---- */
  {
    L->action_bar.x = 0;
    L->action_bar.y = ch - SM_ACTIONBAR_H;
    L->action_bar.w = cw;
    L->action_bar.h = SM_ACTIONBAR_H;

    L->btn_end_task.w = 104;
    L->btn_end_task.h = 26;
    L->btn_end_task.x = cw - SM_PAD - L->btn_end_task.w;
    L->btn_end_task.y = L->action_bar.y + (SM_ACTIONBAR_H - 26) / 2;

    L->tbl_card.x = SM_PAD;
    L->tbl_card.y = SM_TOPBAR_H + SM_PAD;
    L->tbl_card.w = cw - 2 * SM_PAD;
    L->tbl_card.h = L->action_bar.y - SM_PAD - L->tbl_card.y;
    if (L->tbl_card.w < 40) L->tbl_card.w = 40;
    if (L->tbl_card.h < SM_THEAD_H + SM_ROW_H)
      L->tbl_card.h = SM_THEAD_H + SM_ROW_H;

    L->tbl_head.x = L->tbl_card.x + 1;
    L->tbl_head.y = L->tbl_card.y + 1;
    L->tbl_head.w = L->tbl_card.w - 2;
    L->tbl_head.h = SM_THEAD_H;

    int tw = L->tbl_head.w - SM_SCROLLBAR_W;
    if (tw < 80) tw = 80;
    int w0 = tw * 24 / 100;
    int w1 = tw * 14 / 100;
    int w2 = tw * 15 / 100;
    if (w0 < 88) w0 = 88;
    if (w1 < 68) w1 = 68;
    if (w2 < 76) w2 = 76;
    int w3 = tw - (w0 + w1 + w2);
    if (w3 < 64) {
      /* Very narrow tile: scale proportionally */
      w0 = tw * 28 / 100;
      w1 = tw * 18 / 100;
      w2 = tw * 20 / 100;
      w3 = tw - (w0 + w1 + w2);
    }
    L->col_w[0] = w0;
    L->col_w[1] = w1;
    L->col_w[2] = w2;
    L->col_w[3] = w3;

    int cx = L->tbl_head.x;
    for (int i = 0; i < 4; i++) {
      L->col_x[i] = cx;
      L->col_hdr[i].x = cx;
      L->col_hdr[i].y = L->tbl_head.y;
      L->col_hdr[i].w = L->col_w[i];
      L->col_hdr[i].h = L->tbl_head.h;
      cx += L->col_w[i];
    }

    L->tbl_body.x = L->tbl_head.x;
    L->tbl_body.y = L->tbl_head.y + L->tbl_head.h;
    L->tbl_body.w = tw;
    L->tbl_body.h = L->tbl_card.h - 2 - L->tbl_head.h;
    if (L->tbl_body.h < SM_ROW_H) L->tbl_body.h = SM_ROW_H;

    L->visible_rows = L->tbl_body.h / SM_ROW_H;
    if (L->visible_rows < 1) L->visible_rows = 1;

    L->scrollbar.x = L->tbl_body.x + L->tbl_body.w;
    L->scrollbar.y = L->tbl_body.y;
    L->scrollbar.w = SM_SCROLLBAR_W;
    L->scrollbar.h = L->tbl_body.h;

    /* Scrollbar thumb geometry */
    L->sb_thumb.x = L->scrollbar.x + 2;
    L->sb_thumb.w = L->scrollbar.w - 4;
    if (proc_count > L->visible_rows && L->scrollbar.h > 8) {
      int track_h = L->scrollbar.h - 4;
      int th = (track_h * L->visible_rows) / proc_count;
      if (th < 20) th = 20;
      if (th > track_h) th = track_h;
      int max_top = proc_count - L->visible_rows;
      int top = scroll_top;
      if (top < 0) top = 0;
      if (top > max_top) top = max_top;
      int ty = L->scrollbar.y + 2;
      if (max_top > 0 && track_h > th)
        ty += (top * (track_h - th)) / max_top;
      L->sb_thumb.y = ty;
      L->sb_thumb.h = th;
    } else {
      L->sb_thumb.y = L->scrollbar.y + 2;
      L->sb_thumb.h = 0;
    }
  }

  /* ---- Confirmation modal layout ---- */
  {
    int mw = 400;
    int mh = 138;
    if (mw > cw - 24) mw = cw - 24;
    if (mw < 200) mw = 200;
    if (mh > ch - 24) mh = ch - 24;
    if (mh < 100) mh = 100;
    L->modal_card.x = (cw - mw) / 2;
    L->modal_card.y = (ch - mh) / 2;
    L->modal_card.w = mw;
    L->modal_card.h = mh;

    L->modal_confirm.w = 96;
    L->modal_confirm.h = 26;
    L->modal_confirm.x = L->modal_card.x + L->modal_card.w - 14 - 96;
    L->modal_confirm.y = L->modal_card.y + L->modal_card.h - 14 - 26;

    L->modal_cancel.w = 80;
    L->modal_cancel.h = 26;
    L->modal_cancel.x = L->modal_confirm.x - 10 - 80;
    L->modal_cancel.y = L->modal_confirm.y;
  }
}

/* ================================================================== */
/* 32bpp offscreen pixel drawing primitives (integer math only)        */
/* ================================================================== */

static uint32_t sm_blend_color(uint32_t bg, uint32_t fg, int alpha) {
  int inv = 255 - alpha;
  int r = (((int)((fg >> 16) & 0xFF) * alpha) +
           ((int)((bg >> 16) & 0xFF) * inv)) / 255;
  int g = (((int)((fg >> 8) & 0xFF) * alpha) +
           ((int)((bg >> 8) & 0xFF) * inv)) / 255;
  int b = (((int)(fg & 0xFF) * alpha) +
           ((int)(bg & 0xFF) * inv)) / 255;
  return COLOR(r, g, b);
}

static void sm_put_px(struct sm_canvas *c, int x, int y, uint32_t col) {
  if (!c || !c->px || x < 0 || y < 0 || x >= c->w || y >= c->h) return;
  c->px[(size_t)y * (size_t)c->w + (size_t)x] = col;
}

static void sm_blend_px(struct sm_canvas *c, int x, int y, uint32_t col,
                        int alpha) {
  if (!c || !c->px || x < 0 || y < 0 || x >= c->w || y >= c->h) return;
  size_t off = (size_t)y * (size_t)c->w + (size_t)x;
  c->px[off] = sm_blend_color(c->px[off], col, alpha);
}

static void sm_fill_rect(struct sm_canvas *c, int x, int y, int w, int h,
                         uint32_t col) {
  if (!c || !c->px || w <= 0 || h <= 0) return;
  int x0 = x < 0 ? 0 : x;
  int y0 = y < 0 ? 0 : y;
  int x1 = x + w;
  int y1 = y + h;
  if (x1 > c->w) x1 = c->w;
  if (y1 > c->h) y1 = c->h;
  if (x0 >= x1 || y0 >= y1) return;
  for (int row = y0; row < y1; row++) {
    uint32_t *dst = c->px + (size_t)row * (size_t)c->w + (size_t)x0;
    for (int col_i = x0; col_i < x1; col_i++) *dst++ = col;
  }
}

static void sm_fill_rect_alpha(struct sm_canvas *c, int x, int y, int w, int h,
                               uint32_t col, int alpha) {
  if (!c || !c->px || w <= 0 || h <= 0) return;
  int x0 = x < 0 ? 0 : x;
  int y0 = y < 0 ? 0 : y;
  int x1 = x + w;
  int y1 = y + h;
  if (x1 > c->w) x1 = c->w;
  if (y1 > c->h) y1 = c->h;
  if (x0 >= x1 || y0 >= y1) return;
  for (int row = y0; row < y1; row++) {
    uint32_t *dst = c->px + (size_t)row * (size_t)c->w + (size_t)x0;
    for (int col_i = x0; col_i < x1; col_i++) {
      *dst = sm_blend_color(*dst, col, alpha);
      dst++;
    }
  }
}

static void sm_draw_hline(struct sm_canvas *c, int x, int y, int w,
                          uint32_t col) {
  sm_fill_rect(c, x, y, w, 1, col);
}

static void sm_draw_vline(struct sm_canvas *c, int x, int y, int h,
                          uint32_t col) {
  sm_fill_rect(c, x, y, 1, h, col);
}

static void sm_draw_rect(struct sm_canvas *c, int x, int y, int w, int h,
                         uint32_t col) {
  if (w <= 0 || h <= 0) return;
  sm_draw_hline(c, x, y, w, col);
  sm_draw_hline(c, x, y + h - 1, w, col);
  sm_draw_vline(c, x, y, h, col);
  sm_draw_vline(c, x + w - 1, y, h, col);
}

static void sm_draw_line_clip(struct sm_canvas *c, int x0, int y0, int x1,
                              int y1, uint32_t col, int thick,
                              const struct sm_rect *clip) {
  int dx = x1 - x0;
  if (dx < 0) dx = -dx;
  int dy = y1 - y0;
  if (dy < 0) dy = -dy;
  int sx = x0 < x1 ? 1 : -1;
  int sy = y0 < y1 ? 1 : -1;
  int err = dx - dy;
  int x = x0, y = y0;

  for (;;) {
    if (!clip || sm_pt_in(clip, x, y)) sm_put_px(c, x, y, col);
    if (thick >= 2) {
      if (!clip || sm_pt_in(clip, x, y + 1)) sm_put_px(c, x, y + 1, col);
      if (dy > dx) {
        if (!clip || sm_pt_in(clip, x + 1, y)) sm_put_px(c, x + 1, y, col);
      }
    }
    if (x == x1 && y == y1) break;
    int e2 = 2 * err;
    if (e2 > -dy) {
      err -= dy;
      x += sx;
    }
    if (e2 < dx) {
      err += dx;
      y += sy;
    }
  }
}

/* Crisp 8x8 '%' glyph (standard diagonal slash + circles, cleaner than the
 * built-in font8x8['%'] entry for dense percentage readouts). */
static const uint8_t sm_glyph_pct[8] = {
  0xC2, 0xC4, 0x08, 0x10, 0x20, 0x46, 0x86, 0x00
};

static int sm_draw_text(struct sm_canvas *c, int x, int y, const char *s,
                        int max_x, uint32_t col, int scale) {
  if (!c || !c->px || !s) return x;
  if (scale < 1) scale = 1;
  int adv = 8 * scale;
  int pen = x;
  for (int i = 0; s[i]; i++) {
    if (pen + adv > max_x) break;
    unsigned char ch = (unsigned char)s[i];
    if (ch < 32 || ch > 127) ch = '?';
    const uint8_t *rows = (ch == '%') ? sm_glyph_pct : font8x8[ch - 32];
    for (int gy = 0; gy < 8; gy++) {
      uint8_t bits = rows[gy];
      if (!bits) continue;
      for (int gx = 0; gx < 8; gx++) {
        if (bits & (1u << (7 - gx))) {
          if (scale == 1) {
            sm_put_px(c, pen + gx, y + gy, col);
          } else {
            sm_fill_rect(c, pen + gx * scale, y + gy * scale,
                         scale, scale, col);
          }
        }
      }
    }
    pen += adv;
  }
  return pen;
}

static void sm_draw_text_ellipsis(struct sm_canvas *c, int x, int y,
                                  const char *s, int max_x, uint32_t col) {
  if (!s) return;
  int avail = (max_x - x) / 8;
  if (avail <= 0) return;
  int len = sm_strlen(s);
  if (len <= avail) {
    sm_draw_text(c, x, y, s, max_x, col, 1);
    return;
  }
  char tmp[128];
  if (avail > (int)sizeof(tmp) - 1) avail = (int)sizeof(tmp) - 1;
  if (avail <= 3) {
    for (int i = 0; i < avail; i++) tmp[i] = '.';
    tmp[avail] = '\0';
  } else {
    int keep = avail - 3;
    for (int i = 0; i < keep; i++) tmp[i] = s[i];
    tmp[keep] = '.';
    tmp[keep + 1] = '.';
    tmp[keep + 2] = '.';
    tmp[avail] = '\0';
  }
  sm_draw_text(c, x, y, tmp, max_x, col, 1);
}

static void sm_draw_text_right(struct sm_canvas *c, int right_x, int y,
                               const char *s, int min_x, uint32_t col,
                               int scale) {
  if (!s) return;
  if (scale < 1) scale = 1;
  int w = sm_strlen(s) * 8 * scale;
  int x = right_x - w;
  if (x < min_x) x = min_x;
  sm_draw_text(c, x, y, s, right_x, col, scale);
}

/* ================================================================== */
/* Task Manager chart & widget rendering                               */
/* ================================================================== */

static void sm_draw_area_graph(struct sm_canvas *c, const struct sm_rect *r,
                               const uint16_t *ring, int count,
                               uint32_t max_val, uint32_t line_col,
                               uint32_t fill_col, uint32_t grid_col,
                               uint32_t border_col, int grid_rows,
                               int grid_cols, uint64_t seq) {
  if (!r || r->w < 6 || r->h < 6) return;
  if (max_val == 0) max_val = 1000;

  /* 1. White plot surface */
  sm_fill_rect(c, r->x, r->y, r->w, r->h, THEME_SURFACE);

  /* Inner plot clip (inside 1px border) */
  struct sm_rect inner = { r->x + 1, r->y + 1, r->w - 2, r->h - 2 };
  if (inner.w <= 1 || inner.h <= 1) {
    sm_draw_rect(c, r->x, r->y, r->w, r->h, border_col);
    return;
  }

  /* 2. Horizontal & scrolling vertical gridlines */
  for (int i = 1; i < grid_rows; i++) {
    int gy = inner.y + (inner.h * i) / grid_rows;
    sm_draw_hline(c, inner.x, gy, inner.w, grid_col);
  }
  if (grid_cols > 1) {
    int shift = (int)(seq % 10ULL);
    for (int g = 0; g <= grid_cols; g++) {
      int sec = g * 10 - shift;
      if (sec <= 0 || sec >= SM_HIST_LEN - 1) continue;
      int gx = inner.x + (sec * (inner.w - 1)) / (SM_HIST_LEN - 1);
      if (gx > inner.x && gx < inner.x + inner.w - 1)
        sm_draw_vline(c, gx, inner.y, inner.h, grid_col);
    }
  }

  /* 3. Area fill + polyline (newest sample anchored at right edge) */
  if (count > 0) {
    int n = count;
    if (n > SM_HIST_LEN) n = SM_HIST_LEN;
    int px_x[SM_HIST_LEN];
    int px_y[SM_HIST_LEN];
    int bottom_y = inner.y + inner.h - 1;

    for (int i = 0; i < n; i++) {
      uint32_t v = sm_hist_get(ring, i);
      if (v > max_val) v = max_val;
      int slot = (SM_HIST_LEN - n) + i;
      px_x[i] = inner.x + (slot * (inner.w - 1)) / (SM_HIST_LEN - 1);
      int span = inner.h - 2;
      int dy = (int)(((uint64_t)v * (uint64_t)span) / (uint64_t)max_val);
      px_y[i] = bottom_y - dy;
    }

    /* Translucent area-under-curve fill (gridlines stay softly visible!) */
    if (n == 1) {
      int x0 = px_x[0] - 2;
      if (x0 < inner.x) x0 = inner.x;
      int w = inner.x + inner.w - x0;
      int h = bottom_y - px_y[0] + 1;
      sm_fill_rect_alpha(c, x0, px_y[0], w, h, fill_col, 56);
      sm_fill_rect(c, x0, px_y[0], w, 2, line_col);
    } else {
      int last_filled_x = inner.x - 1;
      for (int i = 0; i < n - 1; i++) {
        int x0 = px_x[i], y0 = px_y[i];
        int x1 = px_x[i + 1], y1 = px_y[i + 1];
        int seg_dx = x1 - x0;
        if (seg_dx <= 0) {
          if (x0 > last_filled_x) {
            int yt = y0 < y1 ? y0 : y1;
            if (yt < inner.y) yt = inner.y;
            if (yt > bottom_y) yt = bottom_y;
            for (int yy = yt; yy <= bottom_y; yy++)
              sm_blend_px(c, x0, yy, fill_col, 56);
            last_filled_x = x0;
          }
        } else {
          int start_x = x0 > last_filled_x ? x0 : last_filled_x + 1;
          for (int xx = start_x; xx <= x1; xx++) {
            int yt = y0 + ((y1 - y0) * (xx - x0)) / seg_dx;
            if (yt < inner.y) yt = inner.y;
            if (yt > bottom_y) yt = bottom_y;
            for (int yy = yt; yy <= bottom_y; yy++)
              sm_blend_px(c, xx, yy, fill_col, 56);
          }
          if (x1 > last_filled_x) last_filled_x = x1;
        }
      }
      int thick = (inner.h >= 52) ? 2 : 1;
      for (int i = 0; i < n - 1; i++) {
        sm_draw_line_clip(c, px_x[i], px_y[i], px_x[i + 1], px_y[i + 1],
                          line_col, thick, &inner);
      }
    }
  }

  /* 4. Crisp border */
  sm_draw_rect(c, r->x, r->y, r->w, r->h, border_col);
}

/* Stacked (composition) area graph: each series is permille of `max_val` and
 * the bands are drawn bottom-up in the order given, so ring 0 hugs the
 * baseline and the unfilled remainder reads as free RAM.  Values interpolate
 * between adjacent samples exactly like sm_draw_area_graph's polyline. */
static void sm_draw_stacked_graph(struct sm_canvas *c, const struct sm_rect *r,
                                  uint16_t *const *rings,
                                  const uint32_t *fill, int nbands,
                                  uint32_t max_val, uint32_t grid_col,
                                  uint32_t border_col, uint64_t seq) {
  if (!r || r->w < 6 || r->h < 6 || !rings || nbands <= 0) return;

  sm_fill_rect(c, r->x, r->y, r->w, r->h, THEME_SURFACE);

  struct sm_rect inner = { r->x + 1, r->y + 1, r->w - 2, r->h - 2 };
  if (inner.w <= 1 || inner.h <= 1) {
    sm_draw_rect(c, r->x, r->y, r->w, r->h, border_col);
    return;
  }

  for (int i = 1; i < 4; i++) {
    int gy = inner.y + (inner.h * i) / 4;
    sm_draw_hline(c, inner.x, gy, inner.w, grid_col);
  }
  {
    int shift = (int)(seq % 10ULL);
    for (int g = 0; g <= 6; g++) {
      int sec = g * 10 - shift;
      if (sec <= 0 || sec >= SM_HIST_LEN - 1) continue;
      int gx = inner.x + (sec * (inner.w - 1)) / (SM_HIST_LEN - 1);
      if (gx > inner.x && gx < inner.x + inner.w - 1)
        sm_draw_vline(c, gx, inner.y, inner.h, grid_col);
    }
  }

  int n = sm_hist_count;
  if (n > SM_HIST_LEN) n = SM_HIST_LEN;

  /* max_val == 0 means autoscale: use the tallest in-use total in the
   * visible window so a 1 GB working set is not a 4-pixel sliver on a
   * 16 GB machine.  The bands stay proportional and their growth over the
   * minute remains visible relative to that peak. */
  uint32_t scale = max_val;
  if (scale == 0 || scale > 1000u) {
    uint32_t peak = 0;
    for (int i = 0; i < n; i++) {
      uint32_t sum = 0;
      for (int b = 0; b < nbands; b++) sum += sm_hist_get(rings[b], i);
      if (sum > peak) peak = sum;
    }
    if (peak < 10u) peak = 10u;
    scale = peak;
  }

  if (n > 0) {
    int span = inner.h - 2;
    int bottom = inner.y + inner.h - 1;
    int span_x = inner.w - 1;
    int oldest = SM_HIST_LEN - n;
    int x_first, x_last;
    if (n == 1) {
      x_first = inner.x + inner.w - 4;
      if (x_first < inner.x) x_first = inner.x;
    } else {
      x_first = inner.x + (oldest * span_x) / (SM_HIST_LEN - 1);
    }
    x_last = inner.x + inner.w - 1;

    for (int x = x_first; x <= x_last; x++) {
      int i0 = 0, i1 = 0, t = 0, den = 1;
      if (n > 1 && span_x > 0) {
        int rel = ((x - inner.x) * (SM_HIST_LEN - 1)) / span_x - oldest;
        if (rel < 0) rel = 0;
        if (rel > n - 1) rel = n - 1;
        i0 = rel;
        i1 = (rel + 1 < n) ? rel + 1 : rel;
        int x0 = inner.x + ((oldest + i0) * span_x) / (SM_HIST_LEN - 1);
        int x1 = inner.x + ((oldest + i1) * span_x) / (SM_HIST_LEN - 1);
        if (x1 > x0) {
          t = x - x0;
          den = x1 - x0;
        }
      }

      uint32_t cum_prev = 0;
      for (int b = 0; b < nbands; b++) {
        int64_t v0 = sm_hist_get(rings[b], i0);
        int64_t v1 = sm_hist_get(rings[b], i1);
        int64_t v = v0 + ((v1 - v0) * (int64_t)t) / (int64_t)den;
        if (v < 0) v = 0;
        uint32_t cum = cum_prev + (uint32_t)v;
        if (cum > scale) cum = scale;
        if (cum > cum_prev) {
          int ytop =
              bottom - (int)(((uint64_t)cum * (uint64_t)span) / scale);
          int ybot =
              bottom - (int)(((uint64_t)cum_prev * (uint64_t)span) / scale);
          if (ybot > ytop) sm_fill_rect(c, x, ytop, 1, ybot - ytop, fill[b]);
        }
        cum_prev = cum;
      }
    }
  }

  sm_draw_rect(c, r->x, r->y, r->w, r->h, border_col);
}

/* Width in pixels of a legend swatch + "label value" text item. */
static int sm_legend_item_w(const char *label, const char *val) {
  return 12 + (sm_strlen(label) + 1 + sm_strlen(val)) * 8;
}

/* Legend above the memory graph: colour swatch + numeric value per category.
 * Items are dropped right-to-left when the tile is too narrow; the header
 * detail line always keeps both values visible in compact form. */
static void sm_draw_mem_legend(struct sm_canvas *c, const struct sm_rect *plot,
                               const struct sm_mem_cat *mc) {
  if (!plot || !mc || plot->w < 160) return;
  int ly = plot->y - 11;
  int right = plot->x + plot->w;

  char t[24], iu[24];
  sm_fmt_mem_bytes(mc->total, t, (int)sizeof(t));
  sm_fmt_mem_bytes(mc->in_use, iu, (int)sizeof(iu));
  char scale[64];
  int sn = 0;
  scale[0] = '\0';
  sn = sm_put(scale, (int)sizeof(scale), sn, "In use ");
  sn = sm_put(scale, (int)sizeof(scale), sn, iu);
  sn = sm_put(scale, (int)sizeof(scale), sn, " of ");
  sn = sm_put(scale, (int)sizeof(scale), sn, t);
  int scale_x = right - sm_strlen(scale) * 8;
  if (scale_x < plot->x + 8) scale_x = plot->x + 8;

  char p[24], b[24], o[24], pc[24];
  sm_fmt_mem_short(mc->progs, p, (int)sizeof(p));
  sm_fmt_mem_short(mc->blk, b, (int)sizeof(b));
  sm_fmt_mem_short(mc->other, o, (int)sizeof(o));
  sm_fmt_mem_short(mc->pcache, pc, (int)sizeof(pc));

  static const char *const labels[4] = { "Programs", "Block Cache",
                                         "Page Cache", "System" };
  const char *vals[4];
  uint32_t cols[4];
  vals[0] = p;
  vals[1] = b;
  vals[2] = pc;
  vals[3] = o;
  cols[0] = SM_COL_PROG_FILL;
  cols[1] = SM_COL_BLK_FILL;
  cols[2] = SM_COL_PCACHE_FILL;
  cols[3] = SM_COL_OTHER_FILL;

  int x = plot->x;
  int limit = scale_x - 16;
  for (int i = 0; i < 4; i++) {
    int w = sm_legend_item_w(labels[i], vals[i]);
    if (x + w > limit) break;
    sm_fill_rect(c, x, ly, 8, 8, cols[i]);
    sm_draw_rect(c, x, ly, 8, 8, SM_COL_LEGEND_EDGE);
    char item[64];
    int n = 0;
    item[0] = '\0';
    n = sm_put(item, (int)sizeof(item), n, labels[i]);
    n = sm_putc(item, (int)sizeof(item), n, ' ');
    n = sm_put(item, (int)sizeof(item), n, vals[i]);
    sm_draw_text(c, x + 12, ly, item, x + w, THEME_TEXT_SUB, 1);
    x += w + 14;
  }

  sm_draw_text(c, scale_x, ly, scale, right, THEME_TEXT_SUB, 1);
}

static void sm_draw_button(struct sm_canvas *c, const struct sm_rect *r,
                           const char *label, uint32_t bg, uint32_t border,
                           uint32_t fg) {
  if (!r || r->w <= 0 || r->h <= 0) return;
  sm_fill_rect(c, r->x, r->y, r->w, r->h, bg);
  sm_draw_rect(c, r->x, r->y, r->w, r->h, border);
  int tw = sm_strlen(label) * 8;
  int tx = r->x + (r->w - tw) / 2;
  int ty = r->y + (r->h - 8) / 2;
  if (tx < r->x + 4) tx = r->x + 4;
  sm_draw_text(c, tx, ty, label, r->x + r->w - 4, fg, 1);
}

static void sm_render_topbar(struct sm_canvas *c, const struct sm_layout *L) {
  sm_fill_rect(c, 0, 0, L->cw, SM_TOPBAR_H, THEME_SURFACE_1);
  sm_draw_hline(c, 0, SM_TOPBAR_H - 1, L->cw, THEME_OUTLINE);

  /* Performance tab */
  {
    int active = (sm_active_tab == SM_TAB_PERF);
    int hover = (!sm_confirm_open && sm_pt_in(&L->tab_perf, sm_hover_x,
                                              sm_hover_y));
    uint32_t bg = active ? THEME_SURFACE
                         : (hover ? THEME_SURFACE_2 : THEME_SURFACE_1);
    sm_fill_rect(c, L->tab_perf.x, L->tab_perf.y, L->tab_perf.w,
                 L->tab_perf.h, bg);
    if (active) {
      sm_draw_hline(c, L->tab_perf.x, L->tab_perf.y, L->tab_perf.w,
                    THEME_OUTLINE);
      sm_draw_vline(c, L->tab_perf.x, L->tab_perf.y, L->tab_perf.h,
                    THEME_OUTLINE);
      sm_draw_vline(c, L->tab_perf.x + L->tab_perf.w - 1, L->tab_perf.y,
                    L->tab_perf.h, THEME_OUTLINE);
      sm_fill_rect(c, L->tab_perf.x + 1, L->tab_perf.y + L->tab_perf.h - 3,
                   L->tab_perf.w - 2, 3, THEME_ACCENT);
    }
    int tx = L->tab_perf.x + (L->tab_perf.w - 11 * 8) / 2;
    int ty = L->tab_perf.y + (L->tab_perf.h - 8) / 2;
    sm_draw_text(c, tx, ty, "Performance", L->tab_perf.x + L->tab_perf.w - 4,
                 active ? THEME_ACCENT_DEEP : THEME_TEXT_SUB, 1);
  }

  /* Processes tab */
  {
    int active = (sm_active_tab == SM_TAB_PROCS);
    int hover = (!sm_confirm_open && sm_pt_in(&L->tab_procs, sm_hover_x,
                                              sm_hover_y));
    uint32_t bg = active ? THEME_SURFACE
                         : (hover ? THEME_SURFACE_2 : THEME_SURFACE_1);
    sm_fill_rect(c, L->tab_procs.x, L->tab_procs.y, L->tab_procs.w,
                 L->tab_procs.h, bg);
    if (active) {
      sm_draw_hline(c, L->tab_procs.x, L->tab_procs.y, L->tab_procs.w,
                    THEME_OUTLINE);
      sm_draw_vline(c, L->tab_procs.x, L->tab_procs.y, L->tab_procs.h,
                    THEME_OUTLINE);
      sm_draw_vline(c, L->tab_procs.x + L->tab_procs.w - 1, L->tab_procs.y,
                    L->tab_procs.h, THEME_OUTLINE);
      sm_fill_rect(c, L->tab_procs.x + 1, L->tab_procs.y + L->tab_procs.h - 3,
                   L->tab_procs.w - 2, 3, THEME_ACCENT);
    }
    int tx = L->tab_procs.x + (L->tab_procs.w - 9 * 8) / 2;
    int ty = L->tab_procs.y + (L->tab_procs.h - 8) / 2;
    sm_draw_text(c, tx, ty, "Processes", L->tab_procs.x + L->tab_procs.w - 4,
                 active ? THEME_ACCENT_DEEP : THEME_TEXT_SUB, 1);
  }

  /* Refresh button */
  if (L->btn_refresh.w > 0) {
    int hover = (!sm_confirm_open && sm_pt_in(&L->btn_refresh, sm_hover_x,
                                              sm_hover_y));
    sm_draw_button(c, &L->btn_refresh, "Refresh",
                   hover ? THEME_SURFACE_2 : THEME_SURFACE,
                   THEME_OUTLINE_DARK, THEME_TEXT_ALT);
  }

  /* Compact live summary to the left of Refresh when room allows */
  if (sm_have_stat && sm_stat && L->btn_refresh.w > 0) {
    int pill_left = L->tab_procs.x + L->tab_procs.w + 16;
    int pill_right = L->btn_refresh.x - 12;
    if (pill_right - pill_left >= 200) {
      char summary[80];
      char cp[16], mp[16];
      struct sm_mem_cat pmc;
      sm_mem_cats(sm_stat, &pmc);
      uint32_t mem_x10 = sm_mem_pct_x10(pmc.in_use, pmc.total);
      sm_fmt_pct_x10(sm_stat->total_cpu_pct_x10, cp, (int)sizeof(cp));
      sm_fmt_pct_x10(mem_x10, mp, (int)sizeof(mp));
      int n = 0;
      summary[0] = '\0';
      n = sm_put(summary, (int)sizeof(summary), n, "CPU ");
      n = sm_put(summary, (int)sizeof(summary), n, cp);
      n = sm_put(summary, (int)sizeof(summary), n, "  |  Mem ");
      n = sm_put(summary, (int)sizeof(summary), n, mp);
      n = sm_put(summary, (int)sizeof(summary), n, "  |  ");
      n = sm_put_u64(summary, (int)sizeof(summary), n,
                     (uint64_t)sm_stat->total_proc_count);
      n = sm_put(summary, (int)sizeof(summary), n, " procs");
      sm_draw_text_right(c, pill_right, 16, summary, pill_left,
                         THEME_TEXT_SUB, 1);
    }
  }
}

static void sm_render_perf(struct sm_canvas *c, const struct sm_layout *L) {
  uint32_t ncpu = sm_online_cpus();
  uint32_t total_cpu_x10 = (sm_have_stat && sm_stat) ? sm_stat->total_cpu_pct_x10 : 0;
  uint64_t uptime_ms = (sm_have_stat && sm_stat) ? sm_stat->uptime_ms : 0;
  uint32_t total_procs = (sm_have_stat && sm_stat) ? sm_stat->total_proc_count : 0;
  struct sm_mem_cat mc;
  sm_mem_cats((sm_have_stat && sm_stat) ? sm_stat : 0, &mc);
  uint32_t mem_x10 = sm_mem_pct_x10(mc.in_use, mc.total);
  uint64_t seq = (sm_have_stat && sm_stat) ? sm_stat->sample_seq : 0;

  /* ---- CPU Card ---- */
  sm_fill_rect(c, L->cpu_card.x, L->cpu_card.y, L->cpu_card.w, L->cpu_card.h,
               THEME_SURFACE);
  sm_draw_rect(c, L->cpu_card.x, L->cpu_card.y, L->cpu_card.w, L->cpu_card.h,
               THEME_OUTLINE);
  sm_draw_hline(c, L->cpu_card.x + 1, L->cpu_card.y + SM_CARD_HDR_H,
                L->cpu_card.w - 2, SM_COL_ROW_LINE);

  {
    int hx = L->cpu_card.x + 12;
    int hy = L->cpu_card.y + 9;
    int hright = L->cpu_card.x + L->cpu_card.w - 12;

    int pen = sm_draw_text(c, hx, hy, "CPU", hright, THEME_TEXT, 2);
    char cpu_str[20];
    sm_fmt_pct_x10(total_cpu_x10, cpu_str, (int)sizeof(cpu_str));
    pen = sm_draw_text(c, pen + 12, hy, cpu_str, hright, THEME_ACCENT_DEEP, 2);

    /* Right side of CPU header: Uptime + Processes (measured first so the
     * middle subtitle never collides with it). */
    char up_s[32];
    char meta[64];
    sm_fmt_uptime(uptime_ms, up_s, (int)sizeof(up_s));
    int mn = 0;
    meta[0] = '\0';
    mn = sm_put(meta, (int)sizeof(meta), mn, "Uptime ");
    mn = sm_put(meta, (int)sizeof(meta), mn, up_s);
    mn = sm_put(meta, (int)sizeof(meta), mn, "   Procs ");
    mn = sm_put_u64(meta, (int)sizeof(meta), mn, (uint64_t)total_procs);
    int meta_w = sm_strlen(meta) * 8;
    int sub_max_x = hright - meta_w - 16;

    /* Subtitle: "of 400% (4 cores)" */
    char sub[48];
    int sn = 0;
    sub[0] = '\0';
    sn = sm_put(sub, (int)sizeof(sub), sn, "of ");
    sn = sm_put_u64(sub, (int)sizeof(sub), sn, (uint64_t)ncpu * 100ULL);
    sn = sm_put(sub, (int)sizeof(sub), sn, "% (");
    sn = sm_put_u64(sub, (int)sizeof(sub), sn, (uint64_t)ncpu);
    sn = sm_put(sub, (int)sizeof(sub), sn, ncpu == 1 ? " core)" : " cores)");
    if (pen + 12 + sm_strlen(sub) * 8 <= sub_max_x) {
      sm_draw_text(c, pen + 12, hy + 6, sub, sub_max_x, THEME_TEXT_SUB, 1);
    }

    sm_draw_text_right(c, hright, hy + 6, meta, pen + 12, THEME_TEXT_SUB, 1);
  }

  /* Overall CPU plot labels + chart */
  {
    int ly = L->cpu_overall_plot.y - 13;
    sm_draw_text(c, L->cpu_overall_plot.x, ly, "Overall CPU",
                 L->cpu_overall_plot.x + L->cpu_overall_plot.w - 48,
                 THEME_TEXT_SUB, 1);
    char max_s[16];
    int mn = 0;
    max_s[0] = '\0';
    mn = sm_put_u64(max_s, (int)sizeof(max_s), mn, (uint64_t)ncpu * 100ULL);
    mn = sm_putc(max_s, (int)sizeof(max_s), mn, '%');
    sm_draw_text_right(c, L->cpu_overall_plot.x + L->cpu_overall_plot.w, ly,
                       max_s, L->cpu_overall_plot.x, THEME_TEXT_SUB, 1);

    sm_draw_area_graph(c, &L->cpu_overall_plot, sm_hist_total, sm_hist_count,
                       ncpu * 1000u, SM_COL_CPU_LINE, SM_COL_CPU_FILL,
                       SM_COL_CPU_GRID, SM_COL_CPU_BORDER, 4, 6, seq);

    int ay = L->cpu_overall_plot.y + L->cpu_overall_plot.h + 4;
    sm_draw_text(c, L->cpu_overall_plot.x, ay, "60 seconds",
                 L->cpu_overall_plot.x + L->cpu_overall_plot.w - 20,
                 THEME_TEXT_SUB, 1);
    sm_draw_text_right(c, L->cpu_overall_plot.x + L->cpu_overall_plot.w, ay,
                       "0", L->cpu_overall_plot.x, THEME_TEXT_SUB, 1);
  }

  /* Per-core mini-graph grid */
  {
    int ly = L->cpu_cores_area.y - 13;
    char hdr[32];
    int hn = 0;
    hdr[0] = '\0';
    hn = sm_put(hdr, (int)sizeof(hdr), hn, "Per-Core (");
    hn = sm_put_u64(hdr, (int)sizeof(hdr), hn, (uint64_t)ncpu);
    hn = sm_putc(hdr, (int)sizeof(hdr), hn, ')');
    sm_draw_text(c, L->cpu_cores_area.x, ly, hdr,
                 L->cpu_cores_area.x + L->cpu_cores_area.w - 40,
                 THEME_TEXT_SUB, 1);
    sm_draw_text_right(c, L->cpu_cores_area.x + L->cpu_cores_area.w, ly,
                       "100%", L->cpu_cores_area.x, THEME_TEXT_SUB, 1);

    int cols = L->core_cols > 0 ? L->core_cols : 1;
    int rows = L->core_rows > 0 ? L->core_rows : 1;
    int gap_x = 8;
    int gap_y = 6;
    int cell_w = (L->cpu_cores_area.w - gap_x * (cols - 1)) / cols;
    int cell_h = (L->cpu_cores_area.h - gap_y * (rows - 1)) / rows;
    if (cell_w < 24) cell_w = 24;
    if (cell_h < 22) cell_h = 22;

    for (uint32_t ci = 0; ci < ncpu; ci++) {
      int col_i = (int)(ci % (uint32_t)cols);
      int row_i = (int)(ci / (uint32_t)cols);
      int cx = L->cpu_cores_area.x + col_i * (cell_w + gap_x);
      int cy = L->cpu_cores_area.y + row_i * (cell_h + gap_y);
      uint32_t cpct = (sm_have_stat && sm_stat) ? sm_stat->cpu_pct_x10[ci] : 0;

      /* Dedicated 11px micro-header row above each core's plot box so labels
       * never collide with the chart border or curve. */
      char clbl[16];
      char cpct_s[16];
      int ln = 0;
      clbl[0] = '\0';
      ln = sm_put(clbl, (int)sizeof(clbl), ln,
                  cell_w >= 112 ? "Core " : "C");
      ln = sm_put_u64(clbl, (int)sizeof(clbl), ln, (uint64_t)ci);
      sm_fmt_pct_x10(cpct, cpct_s, (int)sizeof(cpct_s));
      int pct_w = sm_strlen(cpct_s) * 8;
      sm_draw_text(c, cx, cy, clbl, cx + cell_w - pct_w - 4, THEME_TEXT_ALT, 1);
      sm_draw_text_right(c, cx + cell_w, cy, cpct_s, cx, THEME_ACCENT_DEEP, 1);

      struct sm_rect plot = { cx, cy + 11, cell_w, cell_h - 11 };
      sm_draw_area_graph(c, &plot, sm_hist_cpu[ci], sm_hist_count, 1000u,
                         SM_COL_CPU_LINE, SM_COL_CPU_FILL, SM_COL_CPU_GRID,
                         SM_COL_CPU_BORDER, 2, 3, seq);
    }
  }

  /* ---- Memory Card ---- */
  sm_fill_rect(c, L->mem_card.x, L->mem_card.y, L->mem_card.w, L->mem_card.h,
               THEME_SURFACE);
  sm_draw_rect(c, L->mem_card.x, L->mem_card.y, L->mem_card.w, L->mem_card.h,
               THEME_OUTLINE);
  sm_draw_hline(c, L->mem_card.x + 1, L->mem_card.y + SM_CARD_HDR_H,
                L->mem_card.w - 2, SM_COL_ROW_LINE);

  {
    int hx = L->mem_card.x + 12;
    int hy = L->mem_card.y + 9;
    int hright = L->mem_card.x + L->mem_card.w - 12;

    int pen = sm_draw_text(c, hx, hy, "Memory", hright, THEME_TEXT, 2);
    char mp_s[16];
    sm_fmt_pct_x10(mem_x10, mp_s, (int)sizeof(mp_s));
    pen = sm_draw_text(c, pen + 12, hy, mp_s, hright, SM_COL_MEM_TEXT, 2);

    /* Numeric category readout: programs and the filesystem block cache are
     * always named (compactly on narrow tiles) instead of being folded into
     * one "Cache" figure. */
    char detail[160];
    sm_fmt_mem_detail(&mc, hright - (pen + 8), detail, (int)sizeof(detail));
    if (detail[0] != '\0')
      sm_draw_text_right(c, hright, hy + 6, detail, pen + 8, THEME_TEXT_SUB, 1);
  }

  {
    sm_draw_mem_legend(c, &L->mem_plot, &mc);

    /* Stacked in-use composition: programs (purple) | system (slate) |
     * clean page cache (tan) | filesystem block cache (orange).  Autoscaled
     * to the window peak; the composition bar keeps physical proportions. */
    uint16_t *rings[4];
    uint32_t fills[4];
    rings[0] = sm_hist_progs;
    rings[1] = sm_hist_other;
    rings[2] = sm_hist_pcache;
    rings[3] = sm_hist_blk;
    fills[0] = SM_COL_PROG_FILL;
    fills[1] = SM_COL_OTHER_FILL;
    fills[2] = SM_COL_PCACHE_FILL;
    fills[3] = SM_COL_BLK_FILL;
    sm_draw_stacked_graph(c, &L->mem_plot, rings, fills, 4, 0u,
                          SM_COL_MEM_GRID, SM_COL_MEM_BORDER, seq);

    /* Composition bar below the graph: same categories, exact proportions. */
    sm_fill_rect(c, L->mem_bar.x, L->mem_bar.y, L->mem_bar.w, L->mem_bar.h,
                 SM_COL_BAR_TRACK);
    {
      uint64_t segs[4];
      uint32_t seg_cols[4];
      segs[0] = mc.progs;
      segs[1] = mc.other;
      segs[2] = mc.pcache;
      segs[3] = mc.blk;
      seg_cols[0] = SM_COL_PROG_FILL;
      seg_cols[1] = SM_COL_OTHER_FILL;
      seg_cols[2] = SM_COL_PCACHE_FILL;
      seg_cols[3] = SM_COL_BLK_FILL;
      uint64_t acc = 0;
      for (int i = 0; i < 4 && mc.total > 0; i++) {
        int x0 = L->mem_bar.x +
                 (int)((acc * (uint64_t)L->mem_bar.w) / mc.total);
        acc += segs[i];
        if (acc > mc.total) acc = mc.total;
        int x1 = L->mem_bar.x +
                 (int)((acc * (uint64_t)L->mem_bar.w) / mc.total);
        if (x1 > x0)
          sm_fill_rect(c, x0, L->mem_bar.y, x1 - x0, L->mem_bar.h,
                       seg_cols[i]);
      }
    }
    sm_draw_rect(c, L->mem_bar.x, L->mem_bar.y, L->mem_bar.w, L->mem_bar.h,
                 THEME_OUTLINE);
  }
}

static void sm_render_procs(struct sm_canvas *c, const struct sm_layout *L) {
  static const char *const col_titles[4] = {
    "Name", "CPU", "Memory", "Location"
  };

  /* Table outer card */
  sm_fill_rect(c, L->tbl_card.x, L->tbl_card.y, L->tbl_card.w, L->tbl_card.h,
               THEME_SURFACE);
  sm_draw_rect(c, L->tbl_card.x, L->tbl_card.y, L->tbl_card.w, L->tbl_card.h,
               THEME_OUTLINE);

  /* Column headers (strictly ONLY Name, CPU, Memory, Location) */
  sm_fill_rect(c, L->tbl_head.x, L->tbl_head.y, L->tbl_head.w, L->tbl_head.h,
               THEME_SURFACE_1);
  sm_draw_hline(c, L->tbl_head.x, L->tbl_head.y + L->tbl_head.h - 1,
                L->tbl_head.w, THEME_OUTLINE);

  for (int i = 0; i < 4; i++) {
    const struct sm_rect *hr = &L->col_hdr[i];
    int hover = (!sm_confirm_open && sm_pt_in(hr, sm_hover_x, sm_hover_y));
    if (hover) sm_fill_rect(c, hr->x, hr->y, hr->w, hr->h - 1, THEME_SURFACE_2);
    if (sm_sort_col == i) {
      sm_fill_rect(c, hr->x, hr->y, hr->w, 2, THEME_ACCENT);
    }
    if (i > 0) {
      sm_draw_vline(c, hr->x, hr->y + 4, hr->h - 8, THEME_OUTLINE);
    }

    char lbl[24];
    int n = 0;
    lbl[0] = '\0';
    n = sm_put(lbl, (int)sizeof(lbl), n, col_titles[i]);
    if (sm_sort_col == i) {
      n = sm_put(lbl, (int)sizeof(lbl), n, sm_sort_desc ? " v" : " ^");
    }
    uint32_t tc = (sm_sort_col == i) ? THEME_ACCENT_DEEP : THEME_TEXT_ALT;
    int ty = hr->y + (hr->h - 8) / 2;
    if (i == 1 || i == 2) {
      sm_draw_text_right(c, hr->x + hr->w - 10, ty, lbl, hr->x + 6, tc, 1);
    } else {
      sm_draw_text(c, hr->x + 10, ty, lbl, hr->x + hr->w - 6, tc, 1);
    }
  }

  /* Table body rows */
  if (sm_proc_count <= 0) {
    int ty = L->tbl_body.y + L->tbl_body.h / 2 - 4;
    int tx = L->tbl_body.x + (L->tbl_body.w - 14 * 8) / 2;
    sm_draw_text(c, tx, ty, "(No processes)", L->tbl_body.x + L->tbl_body.w - 8,
                 THEME_TEXT_SUB, 1);
  } else {
    for (int r = 0; r < L->visible_rows; r++) {
      int idx = sm_scroll_top + r;
      if (idx >= sm_proc_count) break;
      const struct sys_proc_stat *p = sm_proc_at(idx);
      if (!p) continue;

      int ry = L->tbl_body.y + r * SM_ROW_H;
      int is_sel = (idx == sm_selected);
      int is_hov = (!sm_confirm_open && idx == sm_hover_row);
      uint32_t bg = is_sel ? THEME_ACCENT_SOFT
                           : (is_hov ? SM_COL_ROW_HOVER
                                     : ((r & 1) ? SM_COL_ROW_ALT
                                                : THEME_SURFACE));
      sm_fill_rect(c, L->tbl_body.x, ry, L->tbl_body.w, SM_ROW_H, bg);
      if (is_sel) {
        sm_fill_rect(c, L->tbl_body.x, ry, 3, SM_ROW_H, THEME_ACCENT);
      }
      sm_draw_hline(c, L->tbl_body.x, ry + SM_ROW_H - 1, L->tbl_body.w,
                    SM_COL_ROW_LINE);

      /* Faint column guides */
      for (int k = 1; k < 4; k++) {
        sm_draw_vline(c, L->col_x[k], ry, SM_ROW_H - 1, SM_COL_ROW_LINE);
      }

      int ty = ry + (SM_ROW_H - 8) / 2;
      int is_prot = (p->flags & (SYSSTAT_PF_KERNEL | SYSSTAT_PF_PROTECTED)) != 0;
      uint32_t name_col = is_sel ? THEME_ACCENT_DEEP
                                 : (is_prot ? THEME_TEXT_SUB : THEME_TEXT);

      /* Col 0: Process Name */
      sm_draw_text_ellipsis(c, L->col_x[0] + 10, ty, p->name,
                            L->col_x[0] + L->col_w[0] - 8, name_col);

      /* Col 1: CPU usage (core percentage points) */
      char cpu_s[20];
      sm_fmt_pct_x10(p->cpu_pct_x10, cpu_s, (int)sizeof(cpu_s));
      uint32_t cpu_col = (p->cpu_pct_x10 >= 200u) ? THEME_ACCENT_DEEP
                                                  : THEME_TEXT;
      sm_draw_text_right(c, L->col_x[1] + L->col_w[1] - 10, ty, cpu_s,
                         L->col_x[1] + 6, cpu_col, 1);

      /* Col 2: Memory usage (KB/MB) */
      char mem_s[24];
      sm_fmt_mem_bytes(p->mem_bytes, mem_s, (int)sizeof(mem_s));
      sm_draw_text_right(c, L->col_x[2] + L->col_w[2] - 10, ty, mem_s,
                         L->col_x[2] + 6, THEME_TEXT, 1);

      /* Col 3: Process File Location (full path) */
      sm_draw_text_ellipsis(c, L->col_x[3] + 10, ty, sm_proc_location(p),
                            L->col_x[3] + L->col_w[3] - 8, THEME_TEXT_SUB);
    }
  }

  /* Scrollbar */
  sm_fill_rect(c, L->scrollbar.x, L->scrollbar.y, L->scrollbar.w,
               L->scrollbar.h, THEME_SURFACE_1);
  sm_draw_vline(c, L->scrollbar.x, L->scrollbar.y, L->scrollbar.h,
                THEME_OUTLINE);
  if (L->sb_thumb.h > 0) {
    int hover_sb = (!sm_confirm_open &&
                    (sm_sb_dragging ||
                     sm_pt_in(&L->sb_thumb, sm_hover_x, sm_hover_y)));
    sm_fill_rect(c, L->sb_thumb.x, L->sb_thumb.y, L->sb_thumb.w,
                 L->sb_thumb.h, hover_sb ? THEME_TEXT_SUB : THEME_OUTLINE_DARK);
  }

  /* Bottom action bar */
  sm_fill_rect(c, L->action_bar.x, L->action_bar.y, L->action_bar.w,
               L->action_bar.h, THEME_SURFACE_1);
  sm_draw_hline(c, L->action_bar.x, L->action_bar.y, L->action_bar.w,
                THEME_OUTLINE);

  {
    const struct sys_proc_stat *sel = sm_proc_at(sm_selected);
    const char *reason = 0;
    int can_end = sm_can_end_proc(sel, &reason);

    /* Left status line */
    char status[160];
    int sn = 0;
    status[0] = '\0';
    if (sm_status_msg[0] != '\0') {
      sn = sm_put(status, (int)sizeof(status), sn, sm_status_msg);
    } else {
      sn = sm_put_u64(status, (int)sizeof(status), sn, (uint64_t)sm_proc_count);
      sn = sm_put(status, (int)sizeof(status), sn,
                  sm_proc_count == 1 ? " process" : " processes");
      if (sel) {
        sn = sm_put(status, (int)sizeof(status), sn, "  |  Selected: ");
        sn = sm_put(status, (int)sizeof(status), sn, sel->name);
        if (!can_end && reason) {
          sn = sm_put(status, (int)sizeof(status), sn, " [protected]");
        }
      }
    }
    int sty = L->action_bar.y + (L->action_bar.h - 8) / 2;
    sm_draw_text_ellipsis(c, SM_PAD, sty, status, L->btn_end_task.x - 12,
                          THEME_TEXT_SUB);

    /* End Task button */
    int hov = (!sm_confirm_open && can_end &&
               sm_pt_in(&L->btn_end_task, sm_hover_x, sm_hover_y));
    uint32_t bg = !can_end ? THEME_SURFACE_1
                           : (hov ? THEME_RED : THEME_RED_SOFT);
    uint32_t bd = !can_end ? THEME_OUTLINE
                           : (hov ? THEME_RED : THEME_RED_EDGE);
    uint32_t fg = !can_end ? THEME_TEXT_DISABLED
                           : (hov ? THEME_SURFACE : THEME_RED);
    sm_draw_button(c, &L->btn_end_task, "End Task", bg, bd, fg);
  }
}

static void sm_render_confirm_modal(struct sm_canvas *c,
                                    const struct sm_layout *L) {
  if (!sm_confirm_open) return;

  /* Translucent backdrop dim over the entire content area */
  sm_fill_rect_alpha(c, 0, 0, L->cw, L->ch, SM_COL_SHADOW, 92);

  /* Drop shadow + modal card */
  sm_fill_rect_alpha(c, L->modal_card.x + 3, L->modal_card.y + 3,
                     L->modal_card.w, L->modal_card.h, SM_COL_SHADOW, 72);
  sm_fill_rect(c, L->modal_card.x, L->modal_card.y, L->modal_card.w,
               L->modal_card.h, THEME_SURFACE);
  sm_draw_rect(c, L->modal_card.x, L->modal_card.y, L->modal_card.w,
               L->modal_card.h, THEME_OUTLINE_DARK);

  /* Red-tinted danger header */
  sm_fill_rect(c, L->modal_card.x + 1, L->modal_card.y + 1,
               L->modal_card.w - 2, 28, THEME_RED_SOFT);
  sm_draw_hline(c, L->modal_card.x + 1, L->modal_card.y + 29,
                L->modal_card.w - 2, THEME_RED_EDGE);
  sm_draw_text(c, L->modal_card.x + 14, L->modal_card.y + 11, "End Task",
               L->modal_card.x + L->modal_card.w - 14, THEME_RED, 1);

  /* Body text */
  int bx = L->modal_card.x + 14;
  int bright = L->modal_card.x + L->modal_card.w - 14;

  char qline[96];
  int qn = 0;
  qline[0] = '\0';
  qn = sm_put(qline, (int)sizeof(qline), qn, "End process ");
  qn = sm_put(qline, (int)sizeof(qline), qn, sm_confirm_name);
  qn = sm_put(qline, (int)sizeof(qline), qn, " (PID ");
  qn = sm_put_i32(qline, (int)sizeof(qline), qn, sm_confirm_pid);
  qn = sm_put(qline, (int)sizeof(qline), qn, ")?");
  sm_draw_text_ellipsis(c, bx, L->modal_card.y + 42, qline, bright, THEME_TEXT);

  char pline[128];
  int pn = 0;
  pline[0] = '\0';
  pn = sm_put(pline, (int)sizeof(pline), pn, "Location: ");
  pn = sm_put(pline, (int)sizeof(pline), pn, sm_confirm_path);
  sm_draw_text_ellipsis(c, bx, L->modal_card.y + 58, pline, bright,
                        THEME_TEXT_SUB);

  sm_draw_text_ellipsis(c, bx, L->modal_card.y + 76,
                        "Unsaved work in this process may be lost.",
                        bright, THEME_TEXT_SUB);

  /* Buttons: [ Cancel ] and [ End Task ] */
  int hov_cancel = sm_pt_in(&L->modal_cancel, sm_hover_x, sm_hover_y);
  int hov_ok = sm_pt_in(&L->modal_confirm, sm_hover_x, sm_hover_y);
  sm_draw_button(c, &L->modal_cancel, "Cancel",
                 hov_cancel ? THEME_SURFACE_2 : THEME_SURFACE_1,
                 THEME_OUTLINE_DARK, THEME_TEXT);
  sm_draw_button(c, &L->modal_confirm, "End Task",
                 hov_ok ? COLOR(0xB3, 0x26, 0x1E) : THEME_RED,
                 THEME_RED, THEME_SURFACE);
}

/* Pure pixel renderer into any caller-supplied 32bpp buffer (used by both
 * live window presentation and headless host pixel unit tests). */
static void sm_render_pixels(uint32_t *buf, int cw, int ch) {
  if (!buf || cw <= 0 || ch <= 0) return;
  sm_compute_layout(cw, ch, (int)sm_online_cpus(), sm_proc_count,
                    sm_scroll_top, &sm_lay);
  sm_clamp_scroll(0);
  /* Recompute thumb after scroll clamp */
  sm_compute_layout(cw, ch, (int)sm_online_cpus(), sm_proc_count,
                    sm_scroll_top, &sm_lay);

  struct sm_canvas canvas = { buf, cw, ch };
  sm_fill_rect(&canvas, 0, 0, cw, ch, THEME_BG);
  sm_render_topbar(&canvas, &sm_lay);
  if (sm_active_tab == SM_TAB_PERF) {
    sm_render_perf(&canvas, &sm_lay);
  } else {
    sm_render_procs(&canvas, &sm_lay);
  }
  if (sm_confirm_open) {
    sm_render_confirm_modal(&canvas, &sm_lay);
  }
}

/* ================================================================== */
/* Input event handlers (mouse, wheel, scrollbar, keyboard, menu)      */
/* ================================================================== */

static void sm_scroll_by(int delta) {
  sm_scroll_top += delta;
  sm_clamp_scroll(0);
  sm_dirty = 1;
}

static void sm_move_selection(int delta) {
  if (sm_proc_count <= 0) return;
  sm_selected += delta;
  sm_clamp_scroll(1);
  sm_set_status("");
  sm_dirty = 1;
}

static void sm_switch_tab(int tab) {
  if (tab != SM_TAB_PERF && tab != SM_TAB_PROCS) return;
  if (sm_active_tab != tab) {
    sm_active_tab = tab;
    sm_confirm_open = 0;
    sm_sb_dragging = 0;
    sm_hover_row = -1;
    sm_dirty = 1;
  }
}

static void sm_handle_mouse_press(int x, int y, int btn) {
  /* Mouse wheel (btn 4 = up, btn 5 = down) */
  if (btn == 4 || btn == 5) {
    if (!sm_confirm_open && sm_active_tab == SM_TAB_PROCS) {
      sm_scroll_by(btn == 4 ? -3 : 3);
    }
    return;
  }
  if (btn != 1) return;

  /* Modal intercepts all left clicks when open */
  if (sm_confirm_open) {
    if (sm_pt_in(&sm_lay.modal_confirm, x, y)) {
      sm_confirm_end_task();
    } else if (sm_pt_in(&sm_lay.modal_cancel, x, y) ||
               !sm_pt_in(&sm_lay.modal_card, x, y)) {
      sm_cancel_end_task();
    }
    return;
  }

  /* Top bar tabs & Refresh button */
  if (sm_pt_in(&sm_lay.tab_perf, x, y)) {
    sm_switch_tab(SM_TAB_PERF);
    return;
  }
  if (sm_pt_in(&sm_lay.tab_procs, x, y)) {
    sm_switch_tab(SM_TAB_PROCS);
    return;
  }
  if (sm_pt_in(&sm_lay.btn_refresh, x, y)) {
    sm_set_status("");
    sm_refresh();
    return;
  }

  if (sm_active_tab != SM_TAB_PROCS) return;

  /* Sortable column headers */
  for (int i = 0; i < 4; i++) {
    if (sm_pt_in(&sm_lay.col_hdr[i], x, y)) {
      sm_set_sort(i, 1);
      return;
    }
  }

  /* Process rows */
  if (sm_pt_in(&sm_lay.tbl_body, x, y)) {
    int rel = (y - sm_lay.tbl_body.y) / SM_ROW_H;
    int idx = sm_scroll_top + rel;
    if (rel >= 0 && rel < sm_lay.visible_rows &&
        idx >= 0 && idx < sm_proc_count) {
      sm_selected = idx;
      sm_set_status("");
      sm_dirty = 1;
    }
    return;
  }

  /* Scrollbar thumb drag or track page-jump */
  if (sm_pt_in(&sm_lay.scrollbar, x, y) && sm_lay.sb_thumb.h > 0) {
    if (y >= sm_lay.sb_thumb.y && y < sm_lay.sb_thumb.y + sm_lay.sb_thumb.h) {
      sm_sb_dragging = 1;
      sm_sb_drag_off = y - sm_lay.sb_thumb.y;
    } else if (y < sm_lay.sb_thumb.y) {
      sm_scroll_by(-sm_visible_rows_cur());
    } else {
      sm_scroll_by(sm_visible_rows_cur());
    }
    return;
  }

  /* End Task button */
  if (sm_pt_in(&sm_lay.btn_end_task, x, y)) {
    sm_begin_end_task();
    return;
  }
}

static void sm_handle_mouse_drag(int x, int y, int btn) {
  (void)x;
  (void)btn;
  if (!sm_sb_dragging || sm_active_tab != SM_TAB_PROCS) return;
  int vis = sm_visible_rows_cur();
  int max_top = sm_proc_count - vis;
  int track_h = sm_lay.scrollbar.h - 4;
  int span = track_h - sm_lay.sb_thumb.h;
  if (max_top <= 0 || span <= 0) return;
  int rel_y = (y - sm_sb_drag_off) - (sm_lay.scrollbar.y + 2);
  if (rel_y < 0) rel_y = 0;
  if (rel_y > span) rel_y = span;
  int new_top = (rel_y * max_top + span / 2) / span;
  if (new_top != sm_scroll_top) {
    sm_scroll_top = new_top;
    sm_clamp_scroll(0);
    sm_dirty = 1;
  }
}

static void sm_handle_mouse_release(int x, int y, int btn) {
  (void)x;
  (void)y;
  (void)btn;
  if (sm_sb_dragging) {
    sm_sb_dragging = 0;
    sm_dirty = 1;
  }
}

static void sm_handle_hover(int lx, int ly) {
  int prev_row = sm_hover_row;
  int prev_perf = sm_pt_in(&sm_lay.tab_perf, sm_hover_x, sm_hover_y);
  int prev_procs = sm_pt_in(&sm_lay.tab_procs, sm_hover_x, sm_hover_y);
  int prev_ref = sm_pt_in(&sm_lay.btn_refresh, sm_hover_x, sm_hover_y);
  int prev_end = sm_pt_in(&sm_lay.btn_end_task, sm_hover_x, sm_hover_y);
  int prev_mc = sm_pt_in(&sm_lay.modal_cancel, sm_hover_x, sm_hover_y);
  int prev_mo = sm_pt_in(&sm_lay.modal_confirm, sm_hover_x, sm_hover_y);

  sm_hover_x = lx;
  sm_hover_y = ly;
  sm_hover_row = -1;
  if (!sm_confirm_open && sm_active_tab == SM_TAB_PROCS &&
      sm_pt_in(&sm_lay.tbl_body, lx, ly)) {
    int rel = (ly - sm_lay.tbl_body.y) / SM_ROW_H;
    int idx = sm_scroll_top + rel;
    if (rel >= 0 && rel < sm_lay.visible_rows &&
        idx >= 0 && idx < sm_proc_count) {
      sm_hover_row = idx;
    }
  }

  int changed = (sm_hover_row != prev_row) ||
      (sm_pt_in(&sm_lay.tab_perf, lx, ly) != prev_perf) ||
      (sm_pt_in(&sm_lay.tab_procs, lx, ly) != prev_procs) ||
      (sm_pt_in(&sm_lay.btn_refresh, lx, ly) != prev_ref) ||
      (sm_pt_in(&sm_lay.btn_end_task, lx, ly) != prev_end) ||
      (sm_confirm_open &&
       (sm_pt_in(&sm_lay.modal_cancel, lx, ly) != prev_mc ||
        sm_pt_in(&sm_lay.modal_confirm, lx, ly) != prev_mo));
  if (changed) sm_dirty = 1;
}

/* Key codes for non-ASCII keys */
#define SM_KEY_UP       0x101
#define SM_KEY_DOWN     0x102
#define SM_KEY_LEFT     0x103
#define SM_KEY_RIGHT    0x104
#define SM_KEY_HOME     0x105
#define SM_KEY_END      0x106
#define SM_KEY_PGUP     0x107
#define SM_KEY_PGDN     0x108
#define SM_KEY_DELETE   0x109
#define SM_KEY_BACKTAB  0x10A
#define SM_KEY_ESC      0x10B

static void sm_handle_key(int key) {
  if (sm_confirm_open) {
    if (key == '\r' || key == '\n' || key == 'y' || key == 'Y') {
      sm_confirm_end_task();
    } else if (key == SM_KEY_ESC || key == 'n' || key == 'N') {
      sm_cancel_end_task();
    }
    return;
  }

  if (key == '1') {
    sm_switch_tab(SM_TAB_PERF);
    return;
  }
  if (key == '2') {
    sm_switch_tab(SM_TAB_PROCS);
    return;
  }
  if (key == '\t' || key == SM_KEY_BACKTAB ||
      key == SM_KEY_LEFT || key == SM_KEY_RIGHT) {
    sm_switch_tab(sm_active_tab == SM_TAB_PERF ? SM_TAB_PROCS : SM_TAB_PERF);
    return;
  }
  if (key == 'r' || key == 'R') {
    sm_set_status("");
    sm_refresh();
    return;
  }

  if (sm_active_tab != SM_TAB_PROCS) return;

  switch (key) {
  case SM_KEY_UP:
    sm_move_selection(-1);
    break;
  case SM_KEY_DOWN:
    sm_move_selection(1);
    break;
  case SM_KEY_PGUP:
    sm_move_selection(-sm_visible_rows_cur());
    break;
  case SM_KEY_PGDN:
    sm_move_selection(sm_visible_rows_cur());
    break;
  case SM_KEY_HOME:
    sm_move_selection(-sm_proc_count);
    break;
  case SM_KEY_END:
    sm_move_selection(sm_proc_count);
    break;
  case SM_KEY_DELETE:
  case 'k':
  case 'K':
    sm_begin_end_task();
    break;
  case 's':
    sm_set_sort((sm_sort_col + 1) % SM_SORT_COUNT, 0);
    break;
  case 'S':
    sm_set_sort(sm_sort_col, 1);
    break;
  default:
    break;
  }
}

static void sm_handle_menu(int menu_idx, int item_idx) {
  if (menu_idx != 0) return;
  if (item_idx == 0) {
    sm_switch_tab(SM_TAB_PERF);
  } else if (item_idx == 1) {
    sm_switch_tab(SM_TAB_PROCS);
  } else if (item_idx == 2) {
    sm_switch_tab(SM_TAB_PROCS);
    sm_begin_end_task();
  } else if (item_idx == 3) {
    sm_set_status("");
    sm_refresh();
  }
}

/* ================================================================== */
/* Window geometry, repair queue & wire-protocol decoder               */
/* ================================================================== */

static void sm_on_geometry(int gx, int gy, int cw, int ch) {
  if (cw < 1) cw = 1;
  if (ch < 1) ch = 1;
  if (cw > SCREEN_WIDTH) cw = SCREEN_WIDTH;
  if (ch > SCREEN_HEIGHT) ch = SCREEN_HEIGHT;

  if (!sm_canvas_px || cw != sm_cw || ch != sm_ch) {
    uint32_t *fresh = (uint32_t *)malloc((size_t)cw * (size_t)ch * 4u);
    if (!fresh) return;
    if (sm_canvas_px) free(sm_canvas_px);
    sm_canvas_px = fresh;
    sm_cw = cw;
    sm_ch = ch;
  }
  sm_gx = gx;
  sm_gy = gy;
  sm_has_geom = 1;
  wsurf_set_rect(&sm_surf, gx, gy, cw, ch);
  sm_compute_layout(cw, ch, (int)sm_online_cpus(), sm_proc_count,
                    sm_scroll_top, &sm_lay);
  sm_clamp_scroll(0);
  sm_dirty = 1;
}

static void sm_on_repair(int full, int x, int y, int w, int h) {
  if (full || w <= 0 || h <= 0) {
    sm_repair_pending = 1;
    sm_repair_full = 1;
    return;
  }
  if (!sm_repair_pending) {
    sm_repair_pending = 1;
    sm_repair_full = 0;
    sm_repair_rect.x = x;
    sm_repair_rect.y = y;
    sm_repair_rect.w = w;
    sm_repair_rect.h = h;
  } else if (!sm_repair_full) {
    int x0 = x < sm_repair_rect.x ? x : sm_repair_rect.x;
    int y0 = y < sm_repair_rect.y ? y : sm_repair_rect.y;
    int x1 = x + w;
    int y1 = y + h;
    if (sm_repair_rect.x + sm_repair_rect.w > x1)
      x1 = sm_repair_rect.x + sm_repair_rect.w;
    if (sm_repair_rect.y + sm_repair_rect.h > y1)
      y1 = sm_repair_rect.y + sm_repair_rect.h;
    sm_repair_rect.x = x0;
    sm_repair_rect.y = y0;
    sm_repair_rect.w = x1 - x0;
    sm_repair_rect.h = y1 - y0;
  }
}

static int sm_next_int(const unsigned char *s, int *i) {
  while (s[*i] == ' ') (*i)++;
  int v = 0, any = 0;
  while (s[*i] >= '0' && s[*i] <= '9') {
    if (v < 1000000) v = v * 10 + (s[*i] - '0');
    (*i)++;
    any = 1;
  }
  return any ? v : -1;
}

static void sm_csi_dispatch(const unsigned char *seq, int len) {
  if (len <= 0) return;
  unsigned char k = seq[0];
  if (k == 'E') {
    int i = 1;
    int x = sm_next_int(seq, &i);
    if (x < 0) {
      sm_on_repair(1, 0, 0, 0, 0);
      return;
    }
    if (seq[i] == ';') i++;
    int y = sm_next_int(seq, &i);
    if (seq[i] == ';') i++;
    int w = sm_next_int(seq, &i);
    if (seq[i] == ';') i++;
    int h = sm_next_int(seq, &i);
    if (y < 0 || w <= 0 || h <= 0) sm_on_repair(1, 0, 0, 0, 0);
    else sm_on_repair(0, x, y, w, h);
    return;
  }
  if (k == 'P' || k == 'G' || k == 'R') {
    int i = 1;
    int x = sm_next_int(seq, &i);
    if (x < 0) return;
    if (seq[i] == ';') i++;
    int y = sm_next_int(seq, &i);
    if (y < 0) return;
    if (seq[i] == ';') i++;
    int btn = sm_next_int(seq, &i);
    if (btn < 0) btn = 1;
    if (k == 'P') sm_handle_mouse_press(x, y, btn);
    else if (k == 'G') sm_handle_mouse_drag(x, y, btn);
    else sm_handle_mouse_release(x, y, btn);
    return;
  }
  if (k == 'T') {
    int i = 1;
    int rx = sm_next_int(seq, &i);
    if (rx < 0) return;
    if (seq[i] == ';') i++;
    int ry = sm_next_int(seq, &i);
    if (ry < 0) return;
    sm_handle_hover(rx - sm_gx, ry - sm_gy);
    return;
  }
  if (k == 'K') {
    int i = 1;
    int mods = sm_next_int(seq, &i);
    sm_in_mods = mods >= 0 ? mods : 0;
    return;
  }
  if (k == 'M') {
    int i = 1;
    int m = sm_next_int(seq, &i);
    if (m < 0) return;
    if (seq[i] == ';') i++;
    int item = sm_next_int(seq, &i);
    if (item < 0) return;
    sm_handle_menu(m, item);
    return;
  }
  int i = 0;
  int n = sm_next_int(seq, &i);
  if (n == 3) sm_handle_key(SM_KEY_DELETE);
  else if (n == 5) sm_handle_key(SM_KEY_PGUP);
  else if (n == 6) sm_handle_key(SM_KEY_PGDN);
}

static void sm_osc_dispatch(const unsigned char *seq, int len) {
  if (len <= 0) return;
  if (seq[0] == 'G') {
    int i = 1;
    int x = sm_next_int(seq, &i);
    if (x < 0) return;
    if (seq[i] == ';') i++;
    int y = sm_next_int(seq, &i);
    if (y < 0) return;
    if (seq[i] == ';') i++;
    int w = sm_next_int(seq, &i);
    if (w < 0) return;
    if (seq[i] == ';') i++;
    int h = sm_next_int(seq, &i);
    if (h < 0) return;
    sm_on_geometry(x, y, w, h);
  }
}

/* Pure wire-protocol byte decoder (also driven directly by host tests). */
static void sm_feed_bytes(const unsigned char *buf, int len) {
  for (int i = 0; i < len; i++) {
    unsigned char c = buf[i];
    if (sm_in_st == 0) {
      if (c == 27) {
        sm_in_st = 1;
      } else {
        sm_handle_key((int)c);
      }
    } else if (sm_in_st == 1) {
      if (c == '[') {
        sm_in_st = 2;
        sm_in_len = 0;
      } else if (c == ']') {
        sm_in_st = 3;
        sm_in_len = 0;
      } else {
        sm_handle_key(SM_KEY_ESC);
        sm_in_st = 0;
        i--;
      }
    } else if (sm_in_st == 2) {
      if (sm_in_len == 0 && c == 'D') {
        /* ESC [ D is BOTH Left arrow and prefix of close ESC [ D ~. */
        sm_in_st = 4;
      } else if (sm_in_len == 0 &&
                 (c == 'A' || c == 'B' || c == 'C' ||
                  c == 'H' || c == 'F' || c == 'Z')) {
        sm_in_st = 0;
        if (c == 'A') sm_handle_key(SM_KEY_UP);
        else if (c == 'B') sm_handle_key(SM_KEY_DOWN);
        else if (c == 'C') sm_handle_key(SM_KEY_RIGHT);
        else if (c == 'H') sm_handle_key(SM_KEY_HOME);
        else if (c == 'F') sm_handle_key(SM_KEY_END);
        else if (c == 'Z') sm_handle_key(SM_KEY_BACKTAB);
      } else if (c == '~') {
        sm_in_seq[sm_in_len] = 0;
        sm_csi_dispatch(sm_in_seq, sm_in_len);
        sm_in_st = 0;
      } else if (sm_in_len < SM_SEQ_MAX - 1) {
        sm_in_seq[sm_in_len++] = c;
      } else {
        sm_in_st = 0;
      }
    } else if (sm_in_st == 4) {
      if (c == ' ') continue;
      if (c == '~') {
        /* ESC [ D ~: WM_DELETE_WINDOW / F4 clean close request. */
        sm_should_quit = 1;
        sm_in_st = 0;
      } else {
        sm_in_st = 0;
        sm_handle_key(SM_KEY_LEFT);
        i--;
      }
    } else { /* sm_in_st == 3: OSC */
      if (c == '~' || c == '\a') {
        sm_in_seq[sm_in_len] = 0;
        sm_osc_dispatch(sm_in_seq, sm_in_len);
        sm_in_st = 0;
      } else if (sm_in_len < SM_SEQ_MAX - 1) {
        sm_in_seq[sm_in_len++] = c;
      } else {
        sm_in_st = 0;
      }
    }
  }
}

static void sm_input_settle(int more_pending) {
  if (more_pending) return;
  if (sm_in_st == 1) {
    sm_in_st = 0;
    sm_handle_key(SM_KEY_ESC);
  } else if (sm_in_st == 4) {
    sm_in_st = 0;
    sm_handle_key(SM_KEY_LEFT);
  }
}

/* ================================================================== */
/* Framebuffer presentation, outbound protocol & event loop            */
/* ================================================================== */

static void sm_send_str(const char *s) {
  int n = sm_strlen(s);
  if (n > 0) {
    ssize_t wr = write(1, s, (size_t)n);
    (void)wr;
  }
}

static void sm_present_rect(int rx, int ry, int rw, int rh) {
  if (!sm_has_geom || !sm_canvas_px || !sm_surf.fb) return;
  if (rx < 0) {
    rw += rx;
    rx = 0;
  }
  if (ry < 0) {
    rh += ry;
    ry = 0;
  }
  if (rx + rw > sm_cw) rw = sm_cw - rx;
  if (ry + rh > sm_ch) rh = sm_ch - ry;
  if (rw <= 0 || rh <= 0) return;

  wsurf_blit(&sm_surf, rx, ry, rw, rh,
             sm_canvas_px + (size_t)ry * (size_t)sm_cw + (size_t)rx, sm_cw);
  int dmg[4];
  if (wsurf_take_damage(&sm_surf, dmg)) {
    flush_fb_rect(dmg[0], dmg[1], dmg[2], dmg[3]);
    sm_send_str("\033]F~");
  }
}

static void sm_present(void) {
  if (!sm_has_geom || !sm_canvas_px) return;
  if (sm_dirty) {
    sm_render_pixels(sm_canvas_px, sm_cw, sm_ch);
    sm_dirty = 0;
    sm_repair_pending = 0;
    sm_repair_full = 0;
    sm_present_rect(0, 0, sm_cw, sm_ch);
  } else if (sm_repair_pending) {
    int full = sm_repair_full;
    struct sm_rect rr = sm_repair_rect;
    sm_repair_pending = 0;
    sm_repair_full = 0;
    if (full) sm_present_rect(0, 0, sm_cw, sm_ch);
    else sm_present_rect(rr.x, rr.y, rr.w, rr.h);
  }
}

static void sm_startup(void) {
  sm_self_pid = getpid();
  uint32_t *fb = (uint32_t *)map_fb();
  wsurf_init(&sm_surf, fb, SCREEN_WIDTH, SCREEN_HEIGHT);

  /* Window title, native menu bar, pointer/wheel/hover opt-in, pixel mode */
  sm_send_str("\033]T " SYSMON_TITLE "~");
  gui_add_menu(0, SYSMON_MENU_NAME, SYSMON_MENU_ITEMS);
  sm_send_str("\033]P 1~");

  char xmsg[32];
  int xn = 0;
  xmsg[0] = '\0';
  xn = sm_put(xmsg, (int)sizeof(xmsg), xn, "\033]X ");
  xn = sm_put_u64(xmsg, (int)sizeof(xmsg), xn, (uint64_t)SYSMON_PREF_W);
  xn = sm_putc(xmsg, (int)sizeof(xmsg), xn, ';');
  xn = sm_put_u64(xmsg, (int)sizeof(xmsg), xn, (uint64_t)SYSMON_PREF_H);
  xn = sm_putc(xmsg, (int)sizeof(xmsg), xn, '~');
  sm_send_str(xmsg);

  print_console(SYSMON_MARKER);
}

static void sm_cleanup(void) {
  if (sm_canvas_px) {
    free(sm_canvas_px);
    sm_canvas_px = 0;
  }
  if (sm_stat) {
    free(sm_stat);
    sm_stat = 0;
  }
  sm_cw = 0;
  sm_ch = 0;
  sm_has_geom = 0;
}

#ifdef HOST_TEST
static void sm_reset_state(void) {
  sm_cleanup();
  sm_have_stat = 0;
  sm_proc_count = 0;
  memset(sm_order, 0, sizeof(sm_order));
  memset(sm_hist_total, 0, sizeof(sm_hist_total));
  memset(sm_hist_cpu, 0, sizeof(sm_hist_cpu));
  memset(sm_hist_mem, 0, sizeof(sm_hist_mem));
  memset(sm_hist_progs, 0, sizeof(sm_hist_progs));
  memset(sm_hist_other, 0, sizeof(sm_hist_other));
  memset(sm_hist_blk, 0, sizeof(sm_hist_blk));
  memset(sm_hist_pcache, 0, sizeof(sm_hist_pcache));
  sm_hist_head = 0;
  sm_hist_count = 0;
  sm_last_seq = 0;
  sm_have_seq = 0;
  sm_active_tab = SM_TAB_PERF;
  sm_sort_col = SM_SORT_CPU;
  sm_sort_desc = 1;
  sm_selected = 0;
  sm_scroll_top = 0;
  sm_hover_x = -1;
  sm_hover_y = -1;
  sm_hover_row = -1;
  sm_sb_dragging = 0;
  sm_sb_drag_off = 0;
  sm_confirm_open = 0;
  sm_confirm_pid = -1;
  sm_confirm_name[0] = '\0';
  sm_confirm_path[0] = '\0';
  sm_status_msg[0] = '\0';
  sm_dirty = 1;
  sm_repair_pending = 0;
  sm_repair_full = 0;
  sm_should_quit = 0;
  sm_in_st = 0;
  sm_in_len = 0;
  sm_in_mods = 0;
}
#endif

/* Wait up to timeout_ms for stdin (fd 0) readability; 1 = readable, 0 = timeout,
 * -1 = error. Uses kernel select() on device (0% idle CPU) and POSIX select()
 * on HOST_TEST. */
static int sm_wait_stdin(int timeout_ms) {
  if (timeout_ms < 0) timeout_ms = 0;
  fd_set rfds;
  FD_ZERO(&rfds);
  FD_SET(0, &rfds);
#ifdef HOST_TEST
  struct timeval tv;
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
  int r = select(1, &rfds, NULL, NULL, &tv);
#else
  int r = select(1, &rfds, 0, 0, timeout_ms);
#endif
  if (r > 0 && FD_ISSET(0, &rfds)) return 1;
  return r < 0 ? -1 : 0;
}

/* ================================================================== */
/* Entry point                                                         */
/* ================================================================== */

#ifdef HOST_TEST
int main(void) {
#else
__attribute__((section(".text._start")))
void _start(void) {
#endif
  sm_startup();
  sm_refresh();

  int next_tick = sm_now_ms_hook() + SYSMON_REFRESH_MS;

  while (!sm_should_quit) {
    sm_present();

    int now = sm_now_ms_hook();
    int rem = next_tick - now;
    if (rem < 0) rem = 0;
    if (rem > SYSMON_REFRESH_MS) rem = SYSMON_REFRESH_MS;
    /* If a partial ESC or ESC [ D is pending, wait at most 25 ms before
     * settling it as a lone Escape or Left arrow. */
    int settle_wait = (sm_in_st == 1 || sm_in_st == 4);
    if (settle_wait && rem > 25) rem = 25;

    int ready = sm_wait_stdin(rem);
    if (ready > 0) {
      unsigned char buf[256];
      ssize_t r = read(0, buf, sizeof(buf));
      if (r <= 0) break; /* desktop / HBHOST closed pipe */
      sm_feed_bytes(buf, (int)r);
      for (;;) {
        int av = available(0);
        if (av <= 0) break;
        int want = av > (int)sizeof(buf) ? (int)sizeof(buf) : av;
        r = read(0, buf, (size_t)want);
        if (r <= 0) {
          sm_should_quit = 1;
          break;
        }
        sm_feed_bytes(buf, (int)r);
      }
    } else if (ready == 0 && settle_wait) {
      sm_input_settle(0);
    }

    if (sm_should_quit) break;

    now = sm_now_ms_hook();
    if ((!settle_wait && ready == 0) || (int)(now - next_tick) >= 0) {
      sm_refresh();
      next_tick = now + SYSMON_REFRESH_MS;
    }
  }

  sm_cleanup();
#ifdef HOST_TEST
  return 0;
#else
  exit(0);
#endif
}
