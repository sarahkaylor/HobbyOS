/*
 * src/kernel/linux_compat_procfs.c — Linux virtual /proc and /etc/resolv.conf.
 *
 * Keeps Linux-specific procfs formatting isolated from generic fs.c:
 *   - /proc/stat
 *   - /proc/meminfo
 *   - /proc/filesystems
 *   - /proc/{self,<pid>}/stat   (exact 52-field Linux format)
 *   - /proc/{self,<pid>}/statm  (7-field page counts from vm_as_mem_stats)
 *   - /proc/{self,<pid>}/cmdline (NUL-separated argv from PCB eargv)
 *   - /proc/{self,<pid>}/comm
 *   - /proc/{self,<pid>}/task[/<tid>/{stat,comm}]
 *   - /etc/resolv.conf          (live DHCP DNS via net_get_dns(), fallback 10.0.2.3)
 *
 * Deliberately does NOT claim /proc/self/{fdinfo,status,uid_map,gid_map,setgroups},
 * leaving those paths free for the cred/ns/sandbox subsystem.
 */

#include "linux_compat_procfs.h"

#include <stdint.h>

#include "blk_cache.h"
#include "blkdev.h"
#include "errno.h"
#include "frame.h"
#include "fs.h"
#include "lock.h"
#include "net.h"
#include "unix.h"
#include "pipe.h"
#include "linux_compat_cred.h"
#include "linux_uname.h"
#include "page_cache.h"
#include "process.h"
#include "swap.h"
#include "timer.h"
#include "vfs.h"
#include "vm.h"

extern uint64_t hb_clock_realtime_ms(void);

static int pf_streq(const char *a, const char *b) {
  if (!a || !b) return 0;
  while (*a && *b) {
    if (*a != *b) return 0;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static int pf_prefix(const char *s, const char *pfx, const char **rest) {
  while (*pfx) {
    if (*s != *pfx) return 0;
    s++;
    pfx++;
  }
  if (rest) *rest = s;
  return 1;
}

static int pf_hex_digit(uint8_t v, int upper) {
  v &= 0xFu;
  if (v < 10) return '0' + v;
  return (upper ? 'A' : 'a') + (v - 10);
}

static void pf_hex(char *out, int *n, int cap, uint64_t v, int digits,
                   int upper) {
  for (int i = digits - 1; i >= 0; i--) {
    if (*n < cap - 1)
      out[(*n)++] = (char)pf_hex_digit((uint8_t)(v >> (i * 4)), upper);
  }
}

static void pf_u_pad(char *out, int *n, int cap, uint64_t v, int width) {
  char t[24];
  int k = 0;
  if (v == 0) t[k++] = '0';
  while (v > 0 && k < 23) {
    t[k++] = (char)('0' + (v % 10));
    v /= 10;
  }
  while (k < width && *n < cap - 1) {
    out[(*n)++] = ' ';
    width--;
  }
  while (k > 0 && *n < cap - 1) out[(*n)++] = t[--k];
}

static int pf_parse_u32(const char *s, uint32_t *val, const char **end) {
  if (!s || *s < '0' || *s > '9') return 0;
  uint32_t v = 0;
  while (*s >= '0' && *s <= '9') {
    if (v > 1000000u) return 0;
    v = v * 10u + (uint32_t)(*s - '0');
    s++;
  }
  *val = v;
  if (end) *end = s;
  return 1;
}

static void pf_s(char *out, int *n, int cap, const char *s) {
  while (*s && *n < cap - 1) out[(*n)++] = *s++;
}

static void pf_c(char *out, int *n, int cap, char c) {
  if (*n < cap - 1) out[(*n)++] = c;
}

static void pf_u(char *out, int *n, int cap, uint64_t v) {
  char t[24];
  int k = 0;
  if (v == 0) t[k++] = '0';
  while (v && k < 23) {
    t[k++] = (char)('0' + (v % 10u));
    v /= 10u;
  }
  while (k && *n < cap - 1) out[(*n)++] = t[--k];
}

static void pf_i(char *out, int *n, int cap, int64_t v) {
  if (v < 0) {
    pf_c(out, n, cap, '-');
    pf_u(out, n, cap, (uint64_t)(-v));
  } else {
    pf_u(out, n, cap, (uint64_t)v);
  }
}

static uint32_t pf_cpu_count(void) {
#if defined(__x86_64__)
  extern uint32_t smp_init_count(void);
  uint32_t n = smp_init_count();
  if (n < 1) n = 1;
  if (n > MAX_CPUS) n = MAX_CPUS;
  return n;
#else
  uint32_t n = (uint32_t)process_get_num_cpus();
  if (n < 1) n = 1;
  if (n > MAX_CPUS) n = MAX_CPUS;
  return n;
#endif
}

/* Weak PID-namespace helpers populated by linux_compat_ns.c. */
extern int linux_ns_resolve_pid(struct process *caller, int vpid)
    __attribute__((weak));
extern int linux_ns_vpid_in_caller(struct process *caller,
                                   struct process *target)
    __attribute__((weak));

/* Parse "/proc/self..." or "/proc/<pid>..." into a live process PCB (resolved
 * strictly inside `cur`'s PID namespace!) and the remainder.  Returns 1 if
 * matched and live. */
static int pf_parse_proc_pid(struct process *cur, const char *path,
                             struct process **out_t, const char **out_rest) {
  const char *r = 0;
  if (!pf_prefix(path, "/proc/", &r)) return 0;
  struct process *t = 0;
  if (pf_prefix(r, "self", &r)) {
    if (*r != '\0' && *r != '/') return 0;
    t = cur ? process_group(cur) : 0;
  } else {
    uint32_t pid = 0;
    if (!pf_parse_u32(r, &pid, &r)) return 0;
    if (*r != '\0' && *r != '/') return 0;
    if (pid == 0 || pid >= (uint32_t)MAX_PROCESSES) return 0;
    int hpid = (int)pid;
    if (cur && linux_ns_resolve_pid) {
      hpid = linux_ns_resolve_pid(cur, (int)pid);
      if (hpid <= 0 || hpid >= MAX_PROCESSES) return 0;
    }
    t = process_get_pcb(hpid);
  }
  if (!t || t->state == PROC_STATE_FREE) return 0;
  if (out_t) *out_t = t;
  if (out_rest) *out_rest = r;
  return 1;
}

/* Parse "/task/<tid>..." relative to a resolved process group `grp` (translating
 * `tid` inside `cur`'s PID namespace). */
static int pf_parse_task_tid(struct process *cur, struct process *grp,
                             const char *rest, struct process **out_tid,
                             const char **out_leaf) {
  const char *r = 0;
  if (!pf_prefix(rest, "/task/", &r)) return 0;
  uint32_t tid = 0;
  if (!pf_parse_u32(r, &tid, &r)) return 0;
  if (*r != '\0' && *r != '/') return 0;
  if (tid == 0 || tid >= (uint32_t)MAX_PROCESSES) return 0;
  int htid = (int)tid;
  if (cur && linux_ns_resolve_pid) {
    htid = linux_ns_resolve_pid(cur, (int)tid);
    if (htid <= 0 || htid >= MAX_PROCESSES) return 0;
  }
  struct process *t = process_get_pcb(htid);
  if (!t || t->state == PROC_STATE_FREE || t->state == PROC_STATE_EXITED ||
      t->state == PROC_STATE_THREAD_DONE)
    return 0;
  if (process_group(t) != process_group(grp)) return 0;
  if (out_tid) *out_tid = t;
  if (out_leaf) *out_leaf = r;
  return 1;
}

/* Renderers: all return byte count >= 0. */

static int pf_render_stat(char *out, int cap) {
  int n = 0;
  uint32_t ncpu = pf_cpu_count();
  uint64_t up_ms = timer_get_ms();
  uint64_t ticks = up_ms / 10u; /* USER_HZ = 100 */
  uint64_t user_t = ticks / 4u;
  uint64_t sys_t = ticks / 8u;
  uint64_t idle_t = ticks > (user_t + sys_t) ? (ticks - user_t - sys_t) : 0;

  pf_s(out, &n, cap, "cpu  ");
  pf_u(out, &n, cap, user_t * ncpu);
  pf_s(out, &n, cap, " 0 ");
  pf_u(out, &n, cap, sys_t * ncpu);
  pf_c(out, &n, cap, ' ');
  pf_u(out, &n, cap, idle_t * ncpu);
  pf_s(out, &n, cap, " 0 0 0 0 0 0\n");

  for (uint32_t c = 0; c < ncpu; c++) {
    pf_s(out, &n, cap, "cpu");
    pf_u(out, &n, cap, c);
    pf_c(out, &n, cap, ' ');
    pf_u(out, &n, cap, user_t);
    pf_s(out, &n, cap, " 0 ");
    pf_u(out, &n, cap, sys_t);
    pf_c(out, &n, cap, ' ');
    pf_u(out, &n, cap, idle_t);
    pf_s(out, &n, cap, " 0 0 0 0 0 0\n");
  }

  uint64_t now_s = hb_clock_realtime_ms() / 1000u;
  uint64_t up_s = up_ms / 1000u;
  uint64_t btime = now_s >= up_s ? (now_s - up_s) : 0;

  uint32_t total = 0, running = 0, blocked = 0;
  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct process *p = process_get_pcb(i);
    if (!p || p->state == PROC_STATE_FREE) continue;
    total++;
    if (p->state == PROC_STATE_RUNNING || p->state == PROC_STATE_READY)
      running++;
    else if (p->state == PROC_STATE_BLOCKED || p->state == PROC_STATE_FUTEX)
      blocked++;
  }
  if (running == 0) running = 1;

  pf_s(out, &n, cap, "intr 0\nctxt ");
  pf_u(out, &n, cap, ticks + 1u);
  pf_s(out, &n, cap, "\nbtime ");
  pf_u(out, &n, cap, btime);
  pf_s(out, &n, cap, "\nprocesses ");
  pf_u(out, &n, cap, total);
  pf_s(out, &n, cap, "\nprocs_running ");
  pf_u(out, &n, cap, running);
  pf_s(out, &n, cap, "\nprocs_blocked ");
  pf_u(out, &n, cap, blocked);
  pf_s(out, &n, cap, "\nsoftirq 0 0 0 0 0 0 0 0 0 0 0\n");
  out[n] = '\0';
  return n;
}

static int pf_render_meminfo(char *out, int cap) {
  if (current_process() != 0 && !lock_audit_in_irq() &&
      lock_audit_held_depth() == 0)
    (void)process_reap_parked_now();
  int n = 0;
  int tf = frame_total_count();
  int ff = frame_free_count();
  uint64_t total_kb = tf > 0 ? (uint64_t)tf * 4u : 0;
  uint64_t free_kb = ff > 0 ? (uint64_t)ff * 4u : 0;
  if (free_kb > total_kb) free_kb = total_kb;
  uint64_t used_kb = total_kb - free_kb;

  struct blk_cache_stats bcs;
  bcs.bytes = 0;
  if (blk_cache_is_ready())
    blk_cache_get_stats(&bcs);
  uint64_t buffers_kb = bcs.bytes / 1024u;

  struct pcache_stats pcs;
  pcs.resident_pages = 0;
  pcs.dirty_pages = 0;
  if (pcache_is_ready())
    pcache_get_stats(&pcs);
  uint64_t cached_kb = pcs.resident_pages * 4u;
  uint64_t dirty_kb = pcs.dirty_pages * 4u;
  uint64_t clean_cache_kb = cached_kb > dirty_kb ? (cached_kb - dirty_kb) : 0;

  struct swap_stats sws;
  sws.active = 0;
  sws.total_slots = 0;
  sws.used_slots = 0;
  sws.free_slots = 0;
  swap_get_stats(&sws);
  uint64_t swap_total_kb = (uint64_t)sws.total_slots * 4u;
  uint64_t swap_free_kb = (uint64_t)sws.free_slots * 4u;

  uint64_t avail_kb = free_kb + buffers_kb + clean_cache_kb;
  if (avail_kb > total_kb) avail_kb = total_kb;
  uint64_t anon_kb = vm_total_anon_frames() * 4u;
  if (anon_kb > used_kb) anon_kb = used_kb;
  uint64_t commit_limit_kb = total_kb + swap_total_kb;
  uint64_t committed_kb = used_kb + (swap_total_kb > swap_free_kb ? (swap_total_kb - swap_free_kb) : 0);

  pf_s(out, &n, cap, "MemTotal:       "); pf_u(out, &n, cap, total_kb);        pf_s(out, &n, cap, " kB\n");
  pf_s(out, &n, cap, "MemFree:        "); pf_u(out, &n, cap, free_kb);         pf_s(out, &n, cap, " kB\n");
  pf_s(out, &n, cap, "MemAvailable:   "); pf_u(out, &n, cap, avail_kb);        pf_s(out, &n, cap, " kB\n");
  pf_s(out, &n, cap, "Buffers:        "); pf_u(out, &n, cap, buffers_kb);      pf_s(out, &n, cap, " kB\n");
  pf_s(out, &n, cap, "Cached:         "); pf_u(out, &n, cap, cached_kb);       pf_s(out, &n, cap, " kB\n");
  pf_s(out, &n, cap, "SwapCached:            0 kB\n");
  pf_s(out, &n, cap, "Active:         "); pf_u(out, &n, cap, anon_kb);         pf_s(out, &n, cap, " kB\n");
  pf_s(out, &n, cap, "Inactive:       "); pf_u(out, &n, cap, clean_cache_kb);  pf_s(out, &n, cap, " kB\n");
  pf_s(out, &n, cap, "SwapTotal:      "); pf_u(out, &n, cap, swap_total_kb);   pf_s(out, &n, cap, " kB\n");
  pf_s(out, &n, cap, "SwapFree:       "); pf_u(out, &n, cap, swap_free_kb);    pf_s(out, &n, cap, " kB\n");
  pf_s(out, &n, cap, "Dirty:          "); pf_u(out, &n, cap, dirty_kb);        pf_s(out, &n, cap, " kB\n");
  pf_s(out, &n, cap, "Writeback:             0 kB\n");
  pf_s(out, &n, cap, "AnonPages:      "); pf_u(out, &n, cap, anon_kb);         pf_s(out, &n, cap, " kB\n");
  pf_s(out, &n, cap, "Mapped:                0 kB\n");
  pf_s(out, &n, cap, "Shmem:                 0 kB\n");
  pf_s(out, &n, cap, "CommitLimit:    "); pf_u(out, &n, cap, commit_limit_kb); pf_s(out, &n, cap, " kB\n");
  pf_s(out, &n, cap, "Committed_AS:   "); pf_u(out, &n, cap, committed_kb);    pf_s(out, &n, cap, " kB\n");
  out[n] = '\0';
  return n;
}

static int pf_render_swaps(char *out, int cap) {
  int n = 0;
  pf_s(out, &n, cap, "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
  struct swap_stats sws;
  sws.active = 0;
  sws.total_slots = 0;
  sws.used_slots = 0;
  swap_get_stats(&sws);
  if (sws.active && sws.total_slots > 0) {
    pf_s(out, &n, cap, "/swapfile                               file\t\t");
    pf_u(out, &n, cap, (uint64_t)sws.total_slots * 4u);
    pf_s(out, &n, cap, "\t\t");
    pf_u(out, &n, cap, (uint64_t)sws.used_slots * 4u);
    pf_s(out, &n, cap, "\t\t-2\n");
  }
  out[n] = '\0';
  return n;
}

static int pf_render_filesystems(char *out, int cap) {
  int n = 0;
  pf_s(out, &n, cap,
       "nodev\ttmpfs\n"
       "nodev\tproc\n"
       "nodev\tsysfs\n"
       "nodev\tdevtmpfs\n"
       "nodev\tpipefs\n"
       "nodev\tsockfs\n"
       "nodev\tanon_inodefs\n"
       "\text2\n"
       "\tvfat\n"
       "nodev\tnfs\n");
  out[n] = '\0';
  return n;
}

static int pf_render_resolv_conf(char *out, int cap) {
  int n = 0;
  uint32_t dns = net_get_dns();
  uint32_t a, b, c, d;
  if (dns != 0) {
    a = dns & 0xFFu;
    b = (dns >> 8) & 0xFFu;
    c = (dns >> 16) & 0xFFu;
    d = (dns >> 24) & 0xFFu;
  } else {
    a = 10; b = 0; c = 2; d = 3; /* QEMU slirp default DNS */
  }
  pf_s(out, &n, cap, "nameserver ");
  pf_u(out, &n, cap, a); pf_c(out, &n, cap, '.');
  pf_u(out, &n, cap, b); pf_c(out, &n, cap, '.');
  pf_u(out, &n, cap, c); pf_c(out, &n, cap, '.');
  pf_u(out, &n, cap, d); pf_c(out, &n, cap, '\n');
  out[n] = '\0';
  return n;
}

static int pf_count_threads(struct process *grp) {
  int cnt = 0;
  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct process *q = process_get_pcb(i);
    if (!q || q->state == PROC_STATE_FREE || q->state == PROC_STATE_EXITED ||
        q->state == PROC_STATE_THREAD_DONE)
      continue;
    if (process_group(q) == grp) cnt++;
  }
  return cnt > 0 ? cnt : 1;
}

static int pf_render_pid_stat(struct process *cur, struct process *t, char *out,
                              int cap) {
  struct process *grp = process_group(t);
  int vpid = (cur && linux_ns_vpid_in_caller)
                 ? linux_ns_vpid_in_caller(cur, t)
                 : t->pid;
  if (vpid < 0) vpid = 0;
  int vgrp = (cur && grp && linux_ns_vpid_in_caller)
                 ? linux_ns_vpid_in_caller(cur, grp)
                 : (grp ? grp->pid : t->pid);
  if (vgrp < 0) vgrp = vpid;
  int vppid = 0;
  if (grp && grp->parent_pid > 0) {
    if (cur && linux_ns_vpid_in_caller) {
      struct process *pp = process_get_pcb(grp->parent_pid);
      vppid = (pp && pp->state != PROC_STATE_FREE)
                  ? linux_ns_vpid_in_caller(cur, pp)
                  : 0;
      if (vppid < 0) vppid = 0;
    } else {
      vppid = grp->parent_pid;
    }
  }
  int n = 0;
  /* Field 1: pid (in viewer's PID namespace) */
  pf_i(out, &n, cap, vpid);
  /* Field 2: (comm) */
  pf_s(out, &n, cap, " (");
  const char *nm = t->name[0] ? t->name : "task";
  for (int i = 0; nm[i] && i < 15; i++) {
    char ch = nm[i];
    if (ch == ')' || ch == '\n' || ch == '\r') ch = '_';
    pf_c(out, &n, cap, ch);
  }
  pf_s(out, &n, cap, ") ");
  /* Field 3: state */
  char st = 'S';
  if (t->state == PROC_STATE_RUNNING || t->state == PROC_STATE_READY) st = 'R';
  else if (t->state == PROC_STATE_EXITED || t->state == PROC_STATE_THREAD_DONE) st = 'Z';
  pf_c(out, &n, cap, st);
  /* Fields 4, 5, 6: ppid, pgrp, session (in viewer's PID namespace) */
  pf_c(out, &n, cap, ' '); pf_i(out, &n, cap, vppid);
  pf_c(out, &n, cap, ' '); pf_i(out, &n, cap, vgrp);
  pf_c(out, &n, cap, ' '); pf_i(out, &n, cap, vgrp);
  /* Fields 7..13: tty_nr tpgid flags minflt cminflt majflt cmajflt */
  pf_s(out, &n, cap, " 0 0 0 0 0 0 0 ");
  /* Fields 14..17: utime stime cutime cstime (100 Hz ticks) */
  struct ho_rusage ru;
  process_rusage(t, 0, &ru);
  uint64_t uticks = (uint64_t)ru.ru_utime_sec * 100u + (uint64_t)ru.ru_utime_usec / 10000u;
  uint64_t sticks = (uint64_t)ru.ru_stime_sec * 100u + (uint64_t)ru.ru_stime_usec / 10000u;
  pf_u(out, &n, cap, uticks); pf_c(out, &n, cap, ' ');
  pf_u(out, &n, cap, sticks); pf_s(out, &n, cap, " 0 0 ");
  /* Fields 18..22: priority nice num_threads itrealvalue starttime */
  int nice = (int)t->nice;
  int prio = 20 + nice;
  int nthr = pf_count_threads(grp ? grp : t);
  pf_i(out, &n, cap, prio); pf_c(out, &n, cap, ' ');
  pf_i(out, &n, cap, nice); pf_c(out, &n, cap, ' ');
  pf_i(out, &n, cap, nthr); pf_s(out, &n, cap, " 0 1 ");
  /* Fields 23..25: vsize rss rsslim */
  uint64_t rss_bytes = 0, vsize_bytes = 0;
  if (grp && grp->as) (void)vm_as_mem_stats(grp->as, &rss_bytes, &vsize_bytes);
  pf_u(out, &n, cap, vsize_bytes); pf_c(out, &n, cap, ' ');
  pf_u(out, &n, cap, rss_bytes / 4096u);
  pf_s(out, &n, cap, " 18446744073709551615");
  /* Fields 26..52 (27 zeros) */
  for (int f = 26; f <= 52; f++) pf_s(out, &n, cap, " 0");
  pf_c(out, &n, cap, '\n');
  out[n] = '\0';
  return n;
}

static int pf_render_pid_statm(struct process *t, char *out, int cap) {
  struct process *grp = process_group(t);
  uint64_t rss_bytes = 0, vsize_bytes = 0;
  if (grp && grp->as) (void)vm_as_mem_stats(grp->as, &rss_bytes, &vsize_bytes);
  uint64_t sz_pg = vsize_bytes / 4096u;
  uint64_t res_pg = rss_bytes / 4096u;
  int n = 0;
  pf_u(out, &n, cap, sz_pg); pf_c(out, &n, cap, ' ');
  pf_u(out, &n, cap, res_pg); pf_s(out, &n, cap, " 0 0 0 ");
  pf_u(out, &n, cap, res_pg); pf_s(out, &n, cap, " 0\n");
  out[n] = '\0';
  return n;
}

static int pf_render_pid_comm(struct process *t, char *out, int cap) {
  int n = 0;
  const char *nm = t->name[0] ? t->name : "task";
  for (int i = 0; nm[i] && i < 15 && n < cap - 2; i++) out[n++] = nm[i];
  out[n++] = '\n';
  out[n] = '\0';
  return n;
}

/* Compute exact NUL-separated byte length of grp->eargv[0..eargc-1] (or fallback). */
static int pf_cmdline_read(struct process *t, uint32_t offset, char *ubuf,
                           int size) {
  struct process *grp = process_group(t);
  if (!grp || size <= 0) return 0;
  if (grp->eargc > 0) {
    /* Walk eargc NUL-terminated entries inside grp->eargv. */
    uint32_t total = 0;
    int seen = 0;
    while (seen < grp->eargc && total < (uint32_t)sizeof(grp->eargv)) {
      if (grp->eargv[total] == '\0') seen++;
      total++;
    }
    if (offset >= total) return 0;
    uint32_t rem = total - offset;
    int chunk = rem < (uint32_t)size ? (int)rem : size;
    for (int i = 0; i < chunk; i++) ubuf[i] = grp->eargv[offset + (uint32_t)i];
    return chunk;
  }
  const char *fb = grp->exe_path[0] ? grp->exe_path : grp->name;
  if (!fb[0]) return 0;
  uint32_t flen = 0;
  while (fb[flen]) flen++;
  uint32_t total = flen + 1u; /* include trailing NUL */
  if (offset >= total) return 0;
  uint32_t rem = total - offset;
  int chunk = rem < (uint32_t)size ? (int)rem : size;
  for (int i = 0; i < chunk; i++) {
    uint32_t idx = offset + (uint32_t)i;
    ubuf[i] = (idx < flen) ? fb[idx] : '\0';
  }
  return chunk;
}

/* ---- Public dispatch ---------------------------------------------------- */

static int pf_resolv_intercept(const char *path, int open_flags) {
  if (!pf_streq(path, "/etc/resolv.conf")) return 0;
  /* Never intercept writable opens so explicit writes can reach ext2. */
  if (open_flags & (1 /* O_WRONLY */ | 2 /* O_RDWR */ |
                    0x40 /* O_CREAT */ | 0x200 /* O_TRUNC */))
    return 0;
  if (net_get_dns() != 0) return 1;
  struct k_stat st;
  if (vfs_stat("/etc/resolv.conf", 1, &st) == 0) return 0;
  return 1;
}

static int pf_parse_dec_exact(const char *s, uint32_t *out) {
  if (!s || *s < '0' || *s > '9') return 0;
  uint64_t v = 0;
  while (*s) {
    if (*s < '0' || *s > '9') return 0;
    v = v * 10u + (uint64_t)(*s - '0');
    if (v > 1000000u) return 0;
    s++;
  }
  *out = (uint32_t)v;
  return 1;
}

int linux_procfs_can_inspect(struct process *cur, struct process *target) {
  if (!target) return 0;
  uint32_t cuid = 0, tuid = 0;
  linux_cred_get_ids(cur, &cuid, 0);
  linux_cred_get_ids(target, &tuid, 0);
  return cuid == 0 || cuid == tuid;
}

static const char *pf_net_leaf(struct process *cur, const char *path) {
  const char *r = 0;
  if (pf_prefix(path, "/proc/net/", &r)) return r;
  struct process *t = 0;
  const char *rest = 0;
  if (pf_parse_proc_pid(cur, path, &t, &rest) && pf_prefix(rest, "/net/", &r))
    return r;
  return 0;
}

static int pf_is_net_file(const char *leaf) {
  if (!leaf || !leaf[0]) return 0;
  return pf_streq(leaf, "tcp") || pf_streq(leaf, "tcp6") ||
         pf_streq(leaf, "udp") || pf_streq(leaf, "udp6") ||
         pf_streq(leaf, "udplite") || pf_streq(leaf, "udplite6") ||
         pf_streq(leaf, "raw") || pf_streq(leaf, "raw6") ||
         pf_streq(leaf, "unix") || pf_streq(leaf, "sockstat") ||
         pf_streq(leaf, "sockstat6");
}

static int pf_render_mounts(char *out, int cap) {
  int n = 0;
  pf_s(out, &n, cap,
       "devtmpfs /dev devtmpfs rw,nosuid,relatime 0 0\n"
       "proc /proc proc rw,nosuid,nodev,noexec,relatime 0 0\n"
       "tmpfs /tmp tmpfs rw,nosuid,nodev 0 0\n"
       "tmpfs /dev/shm tmpfs rw,nosuid,nodev 0 0\n"
       "/dev/nvme0n1p2 / ext2 rw,relatime 0 0\n");
  return n;
}

int linux_procfs_is_file(struct process *cur, const char *path, int open_flags) {
  if (!path || path[0] != '/') return 0;
  if (pf_resolv_intercept(path, open_flags)) return 1;
  if (pf_streq(path, "/proc/stat") || pf_streq(path, "/proc/meminfo") ||
      pf_streq(path, "/proc/swaps") ||
      pf_streq(path, "/proc/disks") ||
      pf_streq(path, "/proc/filesystems") ||
      pf_streq(path, "/proc/locks") ||
      pf_streq(path, "/proc/mounts") ||
      pf_streq(path, "/proc/version") ||
      pf_streq(path, "/proc/sys/kernel/ostype") ||
      pf_streq(path, "/proc/sys/kernel/osrelease") ||
      pf_streq(path, "/proc/sys/kernel/version") ||
      pf_streq(path, "/proc/sys/fs/mount-max") ||
      pf_streq(path, "/proc/sys/fs/inotify/max_user_watches") ||
      pf_streq(path, "/proc/sys/fs/inotify/max_user_instances") ||
      pf_streq(path, "/proc/sys/fs/inotify/max_queued_events"))
    return 1;
  const char *nleaf = pf_net_leaf(cur, path);
  if (nleaf && pf_is_net_file(nleaf)) return 1;
  struct process *t = 0;
  const char *rest = 0;
  if (!pf_parse_proc_pid(cur, path, &t, &rest)) return 0;
  if (pf_streq(rest, "/stat") || pf_streq(rest, "/statm") ||
      pf_streq(rest, "/cmdline") || pf_streq(rest, "/comm") ||
      pf_streq(rest, "/mounts") ||
      pf_streq(rest, "/oom_score") || pf_streq(rest, "/oom_score_adj") ||
      pf_streq(rest, "/cgroup") || pf_streq(rest, "/clear_refs") ||
      pf_streq(rest, "/attr/current"))
    return 1;
  const char *fd_s = 0;
  if (pf_prefix(rest, "/fdinfo/", &fd_s)) {
    uint32_t fdv = 0;
    struct process *tg = process_group(t);
    if (tg && linux_procfs_can_inspect(cur, tg) &&
        pf_parse_dec_exact(fd_s, &fdv) &&
        fs_fd_info(tg, (int)fdv, 0, 0) == 0)
      return 1;
  }
  struct process *tidp = 0;
  const char *leaf = 0;
  if (pf_parse_task_tid(cur, t, rest, &tidp, &leaf)) {
    if (pf_streq(leaf, "/stat") || pf_streq(leaf, "/comm")) return 1;
  }
  return 0;
}

int linux_procfs_open_file_check(struct process *cur, const char *path,
                                 int *err_out) {
  if (!path || path[0] != '/') return 0;
  const char *r = 0;
  if (!pf_prefix(path, "/proc/", &r)) return 0;
  struct process *t = 0;
  const char *rest = 0;
  if (!pf_parse_proc_pid(cur, path, &t, &rest)) return 0;
  const char *fd_s = 0;
  if (pf_prefix(rest, "/fdinfo/", &fd_s)) {
    struct process *tg = process_group(t);
    if (!tg || !linux_procfs_can_inspect(cur, tg)) {
      if (err_out) *err_out = -EACCES;
      return -1;
    }
    uint32_t fdv = 0;
    if (!pf_parse_dec_exact(fd_s, &fdv) ||
        fs_fd_info(tg, (int)fdv, 0, 0) != 0) {
      if (err_out) *err_out = -ENOENT;
      return -1;
    }
  }
  return 0;
}

int linux_procfs_is_task_dir(struct process *cur, const char *path,
                             int *target_grp_pid) {
  struct process *t = 0;
  const char *rest = 0;
  if (!pf_parse_proc_pid(cur, path, &t, &rest)) return 0;
  if (!pf_streq(rest, "/task")) return 0;
  struct process *g = process_group(t);
  if (!g) return 0;
  if (target_grp_pid) *target_grp_pid = g->pid;
  return 1;
}

int linux_procfs_is_pid_fd_dir(struct process *cur, const char *path) {
  struct process *t = 0;
  const char *rest = 0;
  if (!pf_parse_proc_pid(cur, path, &t, &rest)) return 0;
  if (!pf_streq(rest, "/fd")) return 0;
  return cur && linux_procfs_can_inspect(cur, process_group(t));
}

int linux_procfs_is_pid_maps(struct process *cur, const char *path) {
  struct process *t = 0;
  const char *rest = 0;
  if (!pf_parse_proc_pid(cur, path, &t, &rest)) return 0;
  if (!pf_streq(rest, "/maps")) return 0;
  return cur && process_group(t) == process_group(cur);
}

int linux_procfs_is_dir(struct process *cur, const char *path) {
  if (!path || path[0] != '/') return 0;
  if (pf_streq(path, "/proc/net") || pf_streq(path, "/proc/net/") ||
      pf_streq(path, "/proc/sys/kernel") ||
      pf_streq(path, "/proc/sys/fs") || pf_streq(path, "/proc/sys/fs/inotify"))
    return 1;
  struct process *t = 0;
  const char *rest = 0;
  if (!pf_parse_proc_pid(cur, path, &t, &rest)) return 0;
  if (rest[0] == '\0' || pf_streq(rest, "/") || pf_streq(rest, "/task") ||
      pf_streq(rest, "/fd") || pf_streq(rest, "/net") || pf_streq(rest, "/attr"))
    return 1;
  struct process *tidp = 0;
  const char *leaf = 0;
  if (pf_parse_task_tid(cur, t, rest, &tidp, &leaf) && leaf[0] == '\0')
    return 1;
  return 0;
}

int linux_procfs_open_dir(struct process *cur, const char *path,
                          int *target_pid_out, int *err_out) {
  if (target_pid_out) *target_pid_out = 0;
  if (!path || path[0] != '/') return 0;
  if (pf_streq(path, "/proc") || pf_streq(path, "/proc/net")) return 1;
  if (pf_streq(path, "/proc/self/fd") || pf_streq(path, "/proc/self/fdinfo") ||
      pf_streq(path, "/proc/self") || pf_streq(path, "/proc/self/net") ||
      pf_streq(path, "/proc/self/attr"))
    return 1;
  const char *r = 0;
  if (!pf_prefix(path, "/proc/", &r)) return 0;
  uint32_t pid = 0;
  const char *rest = 0;
  if (!pf_parse_u32(r, &pid, &rest)) return 0;
  if (*rest != '\0' && *rest != '/') return 0;
  if (!pf_streq(rest, "") && !pf_streq(rest, "/") &&
      !pf_streq(rest, "/fd") && !pf_streq(rest, "/fd/") &&
      !pf_streq(rest, "/fdinfo") && !pf_streq(rest, "/fdinfo/") &&
      !pf_streq(rest, "/net") && !pf_streq(rest, "/net/") &&
      !pf_streq(rest, "/attr") && !pf_streq(rest, "/attr/"))
    return 0;

  struct process *t = 0;
  if (pid > 0 && pid < (uint32_t)MAX_PROCESSES) {
    int hpid = (int)pid;
    if (cur && linux_ns_resolve_pid) {
      hpid = linux_ns_resolve_pid(cur, (int)pid);
      if (hpid <= 0 || hpid >= MAX_PROCESSES) hpid = 0;
    }
    if (hpid > 0) {
      struct process *cand = process_get_pcb(hpid);
      if (cand && cand->state != PROC_STATE_FREE &&
          cand->state != PROC_STATE_EXITED &&
          cand->state != PROC_STATE_THREAD_DONE)
        t = process_group(cand);
    }
  }
  if (!t) {
    if (err_out) *err_out = -ENOENT;
    return -1;
  }
  if ((pf_streq(rest, "/fd") || pf_streq(rest, "/fd/") ||
       pf_streq(rest, "/fdinfo") || pf_streq(rest, "/fdinfo/")) &&
      !linux_procfs_can_inspect(cur, t)) {
    if (err_out) *err_out = -EACCES;
    return -1;
  }
  if (target_pid_out) *target_pid_out = t->pid;
  return 1;
}

static uint8_t pf_linux_sock_state(const struct net_proc_inet_entry *e) {
  if (e->listening || e->state == SOCKET_LISTEN) return 0x0Au;
  switch (e->state) {
    case SOCKET_ESTABLISHED: return 0x01u;
    case SOCKET_SYN_SENT:    return 0x02u;
    case SOCKET_SYN_RCVD:    return 0x03u;
    case SOCKET_FIN_WAIT:    return 0x04u;
    case SOCKET_CLOSE_WAIT:  return 0x08u;
    case SOCKET_LAST_ACK:    return 0x09u;
    default:                 return 0x07u; /* TCP_CLOSE */
  }
}

static void pf_stream_copy(uint32_t off, uint32_t want, char *ubuf,
                           uint32_t *pos, uint32_t *copied,
                           const char *seg, int seg_len) {
  uint32_t s0 = *pos;
  uint32_t s1 = s0 + (uint32_t)seg_len;
  *pos = s1;
  if (s1 <= off || *copied >= want) return;
  uint32_t skip = (off > s0) ? (off - s0) : 0;
  uint32_t take = (uint32_t)seg_len - skip;
  if (take > want - *copied) take = want - *copied;
  for (uint32_t i = 0; i < take; i++)
    ubuf[*copied + i] = seg[skip + i];
  *copied += take;
}

static void pf_put_ipv6_words(char *line, int *n, int cap, const uint8_t a[16]) {
  for (int w = 0; w < 4; w++) {
    uint32_t word = ((uint32_t)a[w * 4 + 3] << 24) |
                    ((uint32_t)a[w * 4 + 2] << 16) |
                    ((uint32_t)a[w * 4 + 1] << 8) |
                    (uint32_t)a[w * 4 + 0];
    pf_hex(line, n, cap, word, 8, 1);
  }
}

static int pf_format_inet_row(int slot, const struct net_proc_inet_entry *e,
                              char *line, int cap) {
  int n = 0;
  pf_u_pad(line, &n, cap, (uint64_t)slot, 4);
  pf_s(line, &n, cap, ": ");
  if (e->family == NET_AF_INET6) {
    pf_put_ipv6_words(line, &n, cap, e->local_ip6);
  } else {
    pf_hex(line, &n, cap, (uint64_t)e->local_ip, 8, 1);
  }
  pf_c(line, &n, cap, ':');
  pf_hex(line, &n, cap, (uint64_t)e->local_port, 4, 1);
  pf_c(line, &n, cap, ' ');
  if (e->family == NET_AF_INET6) {
    pf_put_ipv6_words(line, &n, cap, e->remote_ip6);
  } else {
    pf_hex(line, &n, cap, (uint64_t)e->remote_ip, 8, 1);
  }
  pf_c(line, &n, cap, ':');
  pf_hex(line, &n, cap, (uint64_t)e->remote_port, 4, 1);
  pf_c(line, &n, cap, ' ');
  pf_hex(line, &n, cap, (uint64_t)pf_linux_sock_state(e), 2, 1);
  pf_c(line, &n, cap, ' ');
  pf_hex(line, &n, cap, (uint64_t)e->tx_queue, 8, 1);
  pf_c(line, &n, cap, ':');
  pf_hex(line, &n, cap, (uint64_t)e->rx_queue, 8, 1);
  pf_s(line, &n, cap, " 00:00000000 00000000 ");
  pf_u_pad(line, &n, cap, (uint64_t)e->owner_uid, 5);
  pf_s(line, &n, cap, "        0 ");
  pf_u(line, &n, cap, e->sock_ino);
  pf_c(line, &n, cap, ' ');
  pf_u(line, &n, cap, (uint64_t)(e->ref_count > 0 ? e->ref_count : 1));
  pf_c(line, &n, cap, ' ');
  pf_hex(line, &n, cap, e->sk_addr, 16, 0);
  if (e->protocol == IP_PROTO_TCP) {
    pf_s(line, &n, cap, " 20 4 30 10 -1\n");
  } else {
    pf_s(line, &n, cap, " 2\n");
  }
  line[n] = '\0';
  return n;
}

static int pf_format_unix_row(const struct usock_proc_entry *e, char *line,
                              int cap) {
  int n = 0;
  pf_hex(line, &n, cap, e->sk_addr, 16, 0);
  pf_s(line, &n, cap, ": ");
  pf_hex(line, &n, cap, (uint64_t)e->ref_count, 8, 1);
  pf_s(line, &n, cap, " 00000000 ");
  pf_hex(line, &n, cap, e->listening ? 0x00010000ULL : 0ULL, 8, 1);
  pf_c(line, &n, cap, ' ');
  uint32_t stype = 1;
  if (e->type == K_UNIX_DGRAM) stype = 2;
  else if (e->type == K_UNIX_SEQPACKET) stype = 5;
  pf_hex(line, &n, cap, stype, 4, 1);
  pf_c(line, &n, cap, ' ');
  uint32_t st = e->listening ? 1u : (e->connected ? 3u : 1u);
  pf_hex(line, &n, cap, st, 2, 1);
  pf_c(line, &n, cap, ' ');
  pf_u(line, &n, cap, e->sock_ino);
  if (e->name_len > 0) {
    pf_c(line, &n, cap, ' ');
    if (e->name_bytes[0] == 0) {
      pf_c(line, &n, cap, '@');
      for (uint8_t i = 1; i < e->name_len && n < cap - 2; i++) {
        uint8_t c = e->name_bytes[i];
        line[n++] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
      }
    } else {
      for (uint8_t i = 0; i < e->name_len && n < cap - 2; i++)
        line[n++] = (char)e->name_bytes[i];
    }
  }
  pf_c(line, &n, cap, '\n');
  line[n] = '\0';
  return n;
}

static int pf_stream_net(struct file *f, const char *leaf, char *ubuf, int size) {
  uint32_t off = f->maps_cursor;
  uint32_t want = (uint32_t)size;
  uint32_t pos = 0, copied = 0;
  char line[320];

  if (pf_streq(leaf, "sockstat") || pf_streq(leaf, "sockstat6")) {
    struct net_proc_counts cnt;
    net_proc_get_counts(&cnt);
    int n = 0;
    if (pf_streq(leaf, "sockstat")) {
      int tot = cnt.tcp4_inuse + cnt.udp4_inuse + cnt.tcp6_inuse + cnt.udp6_inuse;
      pf_s(line, &n, (int)sizeof line, "sockets: used ");
      pf_i(line, &n, (int)sizeof line, tot);
      pf_s(line, &n, (int)sizeof line, "\nTCP: inuse ");
      pf_i(line, &n, (int)sizeof line, cnt.tcp4_inuse);
      pf_s(line, &n, (int)sizeof line, " orphan 0 tw 0 alloc ");
      pf_i(line, &n, (int)sizeof line, cnt.tcp4_inuse);
      pf_s(line, &n, (int)sizeof line, " mem 1\nUDP: inuse ");
      pf_i(line, &n, (int)sizeof line, cnt.udp4_inuse);
      pf_s(line, &n, (int)sizeof line, " mem 0\nUDPLITE: inuse 0\nRAW: inuse 0\nFRAG: inuse 0 memory 0\n");
    } else {
      pf_s(line, &n, (int)sizeof line, "TCP6: inuse ");
      pf_i(line, &n, (int)sizeof line, cnt.tcp6_inuse);
      pf_s(line, &n, (int)sizeof line, "\nUDP6: inuse ");
      pf_i(line, &n, (int)sizeof line, cnt.udp6_inuse);
      pf_s(line, &n, (int)sizeof line, "\nUDPLITE6: inuse 0\nRAW6: inuse 0\nFRAG6: inuse 0 memory 0\n");
    }
    pf_stream_copy(off, want, ubuf, &pos, &copied, line, n);
    f->maps_cursor += copied;
    return (int)copied;
  }

  if (pf_streq(leaf, "unix")) {
    const char *hdr = "Num       RefCount Protocol Flags    Type St Inode Path\n";
    int hlen = 0;
    while (hdr[hlen]) hlen++;
    pf_stream_copy(off, want, ubuf, &pos, &copied, hdr, hlen);
    int skip = 0;
    while (copied < want) {
      struct usock_proc_entry batch[16];
      int total = 0;
      int got = usock_proc_snapshot(skip, batch, 16, &total);
      if (got <= 0) break;
      for (int i = 0; i < got && copied < want; i++) {
        int ln = pf_format_unix_row(&batch[i], line, (int)sizeof line);
        pf_stream_copy(off, want, ubuf, &pos, &copied, line, ln);
      }
      skip += got;
      if (skip >= total) break;
    }
    f->maps_cursor += copied;
    return (int)copied;
  }

  int v6 = (pf_streq(leaf, "tcp6") || pf_streq(leaf, "udp6") ||
            pf_streq(leaf, "udplite6") || pf_streq(leaf, "raw6"));
  const char *hdr4 =
      "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode                                                     \n";
  const char *hdr6 =
      "  sl  local_address                         remote_address                        st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n";
  const char *hdr = v6 ? hdr6 : hdr4;
  int hlen = 0;
  while (hdr[hlen]) hlen++;
  pf_stream_copy(off, want, ubuf, &pos, &copied, hdr, hlen);

  int family = v6 ? NET_AF_INET6 : NET_AF_INET;
  int proto = -1;
  if (pf_streq(leaf, "tcp") || pf_streq(leaf, "tcp6")) proto = IP_PROTO_TCP;
  else if (pf_streq(leaf, "udp") || pf_streq(leaf, "udp6")) proto = IP_PROTO_UDP;

  if (proto >= 0) {
    int skip = 0;
    while (copied < want) {
      struct net_proc_inet_entry batch[16];
      int total = 0;
      int got = net_proc_snapshot_inet(family, proto, skip, batch, 16, &total);
      if (got <= 0) break;
      for (int i = 0; i < got && copied < want; i++) {
        int ln = pf_format_inet_row(skip + i, &batch[i], line, (int)sizeof line);
        pf_stream_copy(off, want, ubuf, &pos, &copied, line, ln);
      }
      skip += got;
      if (skip >= total) break;
    }
  }
  f->maps_cursor += copied;
  return (int)copied;
}

int linux_procfs_read(struct process *cur, struct file *f, char *ubuf,
                      int size) {
  if (!f || !f->path[0] || size <= 0) return -1;
  const char *path = f->path;
  char tmp[2048];
  int len = -1;

  if (pf_streq(path, "/etc/resolv.conf")) {
    len = pf_render_resolv_conf(tmp, (int)sizeof tmp);
  } else if (pf_streq(path, "/proc/stat")) {
    len = pf_render_stat(tmp, (int)sizeof tmp);
  } else if (pf_streq(path, "/proc/meminfo")) {
    len = pf_render_meminfo(tmp, (int)sizeof tmp);
  } else if (pf_streq(path, "/proc/swaps")) {
    len = pf_render_swaps(tmp, (int)sizeof tmp);
  } else if (pf_streq(path, "/proc/disks")) {
    len = blkdev_format_proc_disks(tmp, sizeof tmp);
  } else if (pf_streq(path, "/proc/filesystems")) {
    len = pf_render_filesystems(tmp, (int)sizeof tmp);
  } else if (pf_streq(path, "/proc/locks")) {
    len = 0;
  } else if (pf_streq(path, "/proc/mounts")) {
    len = pf_render_mounts(tmp, (int)sizeof tmp);
  } else if (pf_net_leaf(cur, path) && pf_is_net_file(pf_net_leaf(cur, path))) {
    return pf_stream_net(f, pf_net_leaf(cur, path), ubuf, size);
  } else if (pf_streq(path, "/proc/version")) {
    linux_utsname_t u;
    linux_fill_utsname(&u);
    len = 0;
    pf_s(tmp, &len, (int)sizeof tmp, u.sysname);
    pf_s(tmp, &len, (int)sizeof tmp, " version ");
    pf_s(tmp, &len, (int)sizeof tmp, u.release);
    pf_s(tmp, &len, (int)sizeof tmp, " (gcc version 14.2.0) ");
    pf_s(tmp, &len, (int)sizeof tmp, u.version);
    pf_s(tmp, &len, (int)sizeof tmp, " SMP PREEMPT_DYNAMIC\n");
  } else if (pf_streq(path, "/proc/sys/kernel/ostype")) {
    linux_utsname_t u;
    linux_fill_utsname(&u);
    len = 0;
    pf_s(tmp, &len, (int)sizeof tmp, u.sysname);
    pf_c(tmp, &len, (int)sizeof tmp, '\n');
    tmp[len] = '\0';
  } else if (pf_streq(path, "/proc/sys/kernel/osrelease")) {
    linux_utsname_t u;
    linux_fill_utsname(&u);
    len = 0;
    pf_s(tmp, &len, (int)sizeof tmp, u.release);
    pf_c(tmp, &len, (int)sizeof tmp, '\n');
    tmp[len] = '\0';
  } else if (pf_streq(path, "/proc/sys/kernel/version")) {
    linux_utsname_t u;
    linux_fill_utsname(&u);
    len = 0;
    pf_s(tmp, &len, (int)sizeof tmp, u.version);
    pf_c(tmp, &len, (int)sizeof tmp, '\n');
    tmp[len] = '\0';
  } else if (pf_streq(path, "/proc/sys/fs/mount-max")) {
    len = 0;
    pf_s(tmp, &len, (int)sizeof tmp, "100000\n");
  } else if (pf_streq(path, "/proc/sys/fs/inotify/max_user_watches")) {
    len = 0;
    pf_s(tmp, &len, (int)sizeof tmp, "524288\n");
  } else if (pf_streq(path, "/proc/sys/fs/inotify/max_user_instances")) {
    len = 0;
    pf_s(tmp, &len, (int)sizeof tmp, "1024\n");
  } else if (pf_streq(path, "/proc/sys/fs/inotify/max_queued_events")) {
    len = 0;
    pf_s(tmp, &len, (int)sizeof tmp, "16384\n");
  } else {
    struct process *t = 0;
    const char *rest = 0;
    if (!pf_parse_proc_pid(cur, path, &t, &rest)) return -1;
    if (pf_streq(rest, "/cmdline")) {
      int got = pf_cmdline_read(t, f->maps_cursor, ubuf, size);
      if (got > 0) f->maps_cursor += (uint32_t)got;
      return got;
    }
    if (pf_streq(rest, "/stat")) {
      len = pf_render_pid_stat(cur, t, tmp, (int)sizeof tmp);
    } else if (pf_streq(rest, "/statm")) {
      len = pf_render_pid_statm(t, tmp, (int)sizeof tmp);
    } else if (pf_streq(rest, "/comm")) {
      len = pf_render_pid_comm(t, tmp, (int)sizeof tmp);
    } else if (pf_streq(rest, "/mounts")) {
      len = pf_render_mounts(tmp, (int)sizeof tmp);
    } else if (pf_streq(rest, "/oom_score")) {
      len = 0;
      pf_i(tmp, &len, (int)sizeof tmp, (int64_t)process_get_oom_score(t->pid));
      pf_c(tmp, &len, (int)sizeof tmp, '\n');
      tmp[len] = '\0';
    } else if (pf_streq(rest, "/oom_score_adj")) {
      len = 0;
      pf_i(tmp, &len, (int)sizeof tmp, (int64_t)process_get_oom_score_adj(t->pid));
      pf_c(tmp, &len, (int)sizeof tmp, '\n');
      tmp[len] = '\0';
    } else if (pf_streq(rest, "/cgroup")) {
      len = 0;
      pf_s(tmp, &len, (int)sizeof tmp, "0::/\n");
    } else if (pf_streq(rest, "/clear_refs")) {
      len = 0;
      tmp[0] = '\0';
    } else if (pf_streq(rest, "/attr/current")) {
      len = 0;
      pf_s(tmp, &len, (int)sizeof tmp, "unconfined\n");
    } else if (pf_prefix(rest, "/fdinfo/", 0)) {
      const char *fd_s = rest + 8;
      uint32_t fdv = 0;
      struct process *tg = process_group(t);
      uint32_t oflags = 0;
      uint64_t fino = 0;
      if (tg && linux_procfs_can_inspect(cur, tg) &&
          pf_parse_dec_exact(fd_s, &fdv) &&
          fs_fd_info(tg, (int)fdv, &oflags, &fino) == 0) {
        len = 0;
        pf_s(tmp, &len, (int)sizeof tmp, "pos:\t0\nflags:\t0");
        /* Print open_flags in octal with leading zero + 0100000 O_LARGEFILE bit */
        uint32_t fv = oflags | 0100000u;
        char oct[16];
        int oi = 0;
        while (fv > 0 && oi < 14) {
          oct[oi++] = (char)('0' + (fv & 7u));
          fv >>= 3;
        }
        if (oi == 0) oct[oi++] = '0';
        while (oi > 0) pf_c(tmp, &len, (int)sizeof tmp, oct[--oi]);
        pf_s(tmp, &len, (int)sizeof tmp, "\nmnt_id:\t0\nino:\t");
        pf_u(tmp, &len, (int)sizeof tmp, fino);
        pf_c(tmp, &len, (int)sizeof tmp, '\n');
        tmp[len] = '\0';
      }
    } else {
      struct process *tidp = 0;
      const char *leaf = 0;
      if (pf_parse_task_tid(cur, t, rest, &tidp, &leaf)) {
        if (pf_streq(leaf, "/stat"))
          len = pf_render_pid_stat(cur, tidp, tmp, (int)sizeof tmp);
        else if (pf_streq(leaf, "/comm"))
          len = pf_render_pid_comm(tidp, tmp, (int)sizeof tmp);
      }
    }
  }

  if (len < 0) return -1;
  if (f->maps_cursor >= (uint32_t)len) return 0;
  int rem = len - (int)f->maps_cursor;
  int chunk = rem < size ? rem : size;
  for (int i = 0; i < chunk; i++) ubuf[i] = tmp[f->maps_cursor + (uint32_t)i];
  f->maps_cursor += (uint32_t)chunk;
  return chunk;
}

int linux_procfs_is_writable(struct process *cur, const char *path) {
  if (!path || path[0] != '/') return 0;
  struct process *t = 0;
  const char *rest = 0;
  if (!pf_parse_proc_pid(cur, path, &t, &rest)) return 0;
  return pf_streq(rest, "/oom_score_adj") || pf_streq(rest, "/clear_refs");
}

/* Write handler for writable virtual files owned by linux_compat_procfs
 * (/proc/{self,<pid>}/oom_score_adj, /proc/{self,<pid>}/clear_refs).
 * Returns -ENOSYS for paths not owned here so fs.c falls through to
 * linux_compat_procfs_write (uid_map/setgroups). */
int linux_procfs_write(struct process *cur, const char *path, const void *buf,
                       int size) {
  if (!path || path[0] != '/') return -ENOSYS;
  struct process *t = 0;
  const char *rest = 0;
  if (!pf_parse_proc_pid(cur, path, &t, &rest)) return -ENOSYS;
  int is_oom = pf_streq(rest, "/oom_score_adj");
  int is_clear = pf_streq(rest, "/clear_refs");
  if (!is_oom && !is_clear) return -ENOSYS;
  if (!buf || size <= 0) return -EINVAL;

  const char *s = (const char *)buf;
  int i = 0;
  while (i < size && (s[i] == ' ' || s[i] == '\t')) i++;
  int neg = 0;
  if (is_oom && i < size && (s[i] == '-' || s[i] == '+')) {
    neg = (s[i] == '-');
    i++;
  }
  if (i >= size || s[i] < '0' || s[i] > '9') return -EINVAL;
  int64_t val = 0;
  while (i < size && s[i] >= '0' && s[i] <= '9') {
    val = val * 10 + (s[i] - '0');
    if (val > 100000) return -EINVAL;
    i++;
  }
  while (i < size && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' ||
                      s[i] == '\n' || s[i] == '\0')) {
    if (s[i] == '\0') { i = size; break; }
    i++;
  }
  if (i != size) return -EINVAL;
  if (is_clear) {
    if (val < 1 || val > 5) return -EINVAL;
    return size;
  }
  if (neg) val = -val;
  if (val < OOM_SCORE_ADJ_MIN || val > OOM_SCORE_ADJ_MAX) return -EINVAL;
  int rc = process_set_oom_score_adj(t->pid, (int)val);
  return rc < 0 ? rc : size;
}

static int pf_emit_dirent(void *ubuf, int used, int bufsize, uint64_t ino,
                          uint64_t off, uint8_t dt, const char *nm) {
  int nl = 0;
  while (nm[nl]) nl++;
  int reclen = (19 + nl + 1 + 7) & ~7;
  if (used + reclen > bufsize) return 0;
  uint8_t *pb = (uint8_t *)ubuf + used;
  for (int k = 0; k < 8; k++) pb[k] = (uint8_t)(ino >> (k * 8));
  for (int k = 0; k < 8; k++) pb[8 + k] = (uint8_t)(off >> (k * 8));
  pb[16] = (uint8_t)(reclen & 0xFF);
  pb[17] = (uint8_t)((reclen >> 8) & 0xFF);
  pb[18] = dt;
  for (int k = 0; k < nl; k++) pb[19 + k] = (uint8_t)nm[k];
  for (int k = 19 + nl; k < reclen; k++) pb[k] = 0;
  return reclen;
}

int linux_procfs_procfd_getdents64(struct process *cur, struct file *f,
                                   void *ubuf, int bufsize) {
  if (!f || !ubuf || bufsize <= 0) return -EINVAL;
  const char *path = f->path;
  int used = 0;
  uint32_t idx = f->procfd.cursor;

  /* Target thread group for /proc/<pid>/{,fd,fdinfo,net,attr} */
  struct process *tg = 0;
  if (f->procfd.target_pid > 0 && f->procfd.target_pid < MAX_PROCESSES) {
    struct process *tp = process_get_pcb(f->procfd.target_pid);
    if (tp && tp->state != PROC_STATE_FREE && tp->state != PROC_STATE_EXITED &&
        tp->state != PROC_STATE_THREAD_DONE)
      tg = process_group(tp);
  } else {
    tg = cur ? process_group(cur) : 0;
  }

  /* 1. /proc/self/fd, /dev/fd, /proc/<pid>/fd -> list target group's fds */
  if (pf_streq(path, "/proc/self/fd") || pf_streq(path, "/dev/fd") ||
      linux_procfs_is_pid_fd_dir(cur, path)) {
    if (!tg || !linux_procfs_can_inspect(cur, tg)) return 0;
    while (idx < 2u && used < bufsize) {
      const char *nm = (idx == 0) ? "." : "..";
      int r = pf_emit_dirent(ubuf, used, bufsize, 4090u + idx,
                             (uint64_t)(idx + 1u), 4 /* DT_DIR */, nm);
      if (r <= 0) break;
      used += r;
      idx++;
    }
    while (idx >= 2u && idx < (uint32_t)(2 + MAX_OPEN_FDS) && used < bufsize) {
      int q = (int)(idx - 2u);
      if (tg->open_fds[q] == -1) { idx++; continue; }
      char nm[16];
      int nl = 0;
      pf_u(nm, &nl, (int)sizeof nm, (uint64_t)q);
      nm[nl] = '\0';
      int r = pf_emit_dirent(ubuf, used, bufsize, 4096u + (uint64_t)(q + 1),
                             (uint64_t)(idx + 1u), 10 /* DT_LNK */, nm);
      if (r <= 0) break;
      used += r;
      idx++;
    }
    f->procfd.cursor = idx;
    return used;
  }

  /* 2. /proc/self/fdinfo, /proc/<pid>/fdinfo */
  {
    const char *rest = 0;
    struct process *pt = 0;
    if (pf_streq(path, "/proc/self/fdinfo") ||
        (pf_parse_proc_pid(cur, path, &pt, &rest) &&
         pf_streq(rest, "/fdinfo"))) {
      if (!tg || !linux_procfs_can_inspect(cur, tg)) return 0;
      while (idx < 2u && used < bufsize) {
        const char *nm = (idx == 0) ? "." : "..";
        int r = pf_emit_dirent(ubuf, used, bufsize, 4090u + idx,
                               (uint64_t)(idx + 1u), 4, nm);
        if (r <= 0) break;
        used += r;
        idx++;
      }
      while (idx >= 2u && idx < (uint32_t)(2 + MAX_OPEN_FDS) && used < bufsize) {
        int q = (int)(idx - 2u);
        if (tg->open_fds[q] == -1) { idx++; continue; }
        char nm[16];
        int nl = 0;
        pf_u(nm, &nl, (int)sizeof nm, (uint64_t)q);
        nm[nl] = '\0';
        int r = pf_emit_dirent(ubuf, used, bufsize, 8192u + (uint64_t)(q + 1),
                               (uint64_t)(idx + 1u), 8 /* DT_REG */, nm);
        if (r <= 0) break;
        used += r;
        idx++;
      }
      f->procfd.cursor = idx;
      return used;
    }
  }

  /* 3. /proc -> static virtual entries + live PIDs in caller PID ns */
  if (pf_streq(path, "/proc")) {
    /* Inline char rows, not an array of pointers: the flat ARM64 image
       runs at a runtime slide without relocations, so a .rodata pointer
       table holds stale absolute addresses (empty names on ARM). */
    static const char root_names[][16] = {
      ".", "..", "self", "net", "locks", "mounts", "filesystems", "meminfo",
      "cpuinfo", "stat", "version", "swaps", "disks", "sys"
    };
    static const uint8_t root_dt[] = {
      4, 4, 10, 4, 8, 8, 8, 8, 8, 8, 8, 8, 8, 4
    };
    uint32_t nfixed = (uint32_t)(sizeof(root_names) / sizeof(root_names[0]));
    while (idx < nfixed && used < bufsize) {
      int r = pf_emit_dirent(ubuf, used, bufsize, 100u + idx,
                             (uint64_t)(idx + 1u), root_dt[idx],
                             root_names[idx]);
      if (r <= 0) break;
      used += r;
      idx++;
    }
    while (idx >= nfixed && idx < nfixed + (uint32_t)MAX_PROCESSES &&
           used < bufsize) {
      int pidx = (int)(idx - nfixed);
      if (pidx <= 0) { idx++; continue; }
      struct process *tp = process_get_pcb(pidx);
      if (!tp || tp->state == PROC_STATE_FREE ||
          tp->state == PROC_STATE_EXITED ||
          tp->state == PROC_STATE_THREAD_DONE) {
        idx++;
        continue;
      }
      if (process_group(tp) != tp) { idx++; continue; }
      int vpid = (cur && linux_ns_vpid_in_caller)
                     ? linux_ns_vpid_in_caller(cur, tp)
                     : tp->pid;
      if (vpid <= 0) { idx++; continue; }
      char nm[16];
      int nl = 0;
      pf_u(nm, &nl, (int)sizeof nm, (uint64_t)vpid);
      nm[nl] = '\0';
      int r = pf_emit_dirent(ubuf, used, bufsize, 2000u + (uint64_t)vpid,
                             (uint64_t)(idx + 1u), 4 /* DT_DIR */, nm);
      if (r <= 0) break;
      used += r;
      idx++;
    }
    f->procfd.cursor = idx;
    return used;
  }

  /* 4. /proc/net and /proc/<pid>/net */
  if (pf_streq(path, "/proc/net") ||
      (tg && pf_prefix(path, "/proc/", 0))) {
    struct process *pt = 0;
    const char *rest = 0;
    int is_net = pf_streq(path, "/proc/net") ||
                 (pf_parse_proc_pid(cur, path, &pt, &rest) &&
                  pf_streq(rest, "/net"));
    if (is_net) {
      static const char net_names[][16] = {
        ".", "..", "tcp", "tcp6", "udp", "udp6", "udplite", "udplite6",
        "raw", "raw6", "unix", "sockstat", "sockstat6"
      };
      uint32_t nnet = (uint32_t)(sizeof(net_names) / sizeof(net_names[0]));
      while (idx < nnet && used < bufsize) {
        uint8_t dt = (idx < 2u) ? 4 : 8;
        int r = pf_emit_dirent(ubuf, used, bufsize, 300u + idx,
                               (uint64_t)(idx + 1u), dt, net_names[idx]);
        if (r <= 0) break;
        used += r;
        idx++;
      }
      f->procfd.cursor = idx;
      return used;
    }
    if (pf_parse_proc_pid(cur, path, &pt, &rest) && rest[0] == '\0') {
      static const char pid_names[][16] = {
        ".", "..", "fd", "fdinfo", "task", "maps", "mounts", "stat", "status",
        "statm", "cmdline", "comm", "exe", "cwd", "root", "net", "attr", "ns"
      };
      static const uint8_t pid_dt[] = {
        4, 4, 4, 4, 4, 8, 8, 8, 8, 8, 8, 8, 10, 10, 10, 4, 4, 4
      };
      uint32_t npid = (uint32_t)(sizeof(pid_names) / sizeof(pid_names[0]));
      while (idx < npid && used < bufsize) {
        int r = pf_emit_dirent(ubuf, used, bufsize, 400u + idx,
                               (uint64_t)(idx + 1u), pid_dt[idx],
                               pid_names[idx]);
        if (r <= 0) break;
        used += r;
        idx++;
      }
      f->procfd.cursor = idx;
      return used;
    }
    if (pf_parse_proc_pid(cur, path, &pt, &rest) && pf_streq(rest, "/attr")) {
      static const char attr_names[][16] = {".", "..", "current"};
      while (idx < 3u && used < bufsize) {
        uint8_t dt = (idx < 2u) ? 4 : 8;
        int r = pf_emit_dirent(ubuf, used, bufsize, 450u + idx,
                               (uint64_t)(idx + 1u), dt, attr_names[idx]);
        if (r <= 0) break;
        used += r;
        idx++;
      }
      f->procfd.cursor = idx;
      return used;
    }
  }

  /* 5. Fallback empty procfs directory (., ..) */
  while (idx < 2u && used < bufsize) {
    const char *nm = (idx == 0) ? "." : "..";
    int r = pf_emit_dirent(ubuf, used, bufsize, 4090u + idx,
                           (uint64_t)(idx + 1u), 4 /* DT_DIR */, nm);
    if (r <= 0) break;
    used += r;
    idx++;
  }
  f->procfd.cursor = idx;
  return used;
}

int linux_procfs_task_getdents64(struct file *f, void *ubuf, int bufsize) {
  if (!f || !ubuf || bufsize <= 0) return -EINVAL;
  int grp_pid = f->proctask.target_pid;
  struct process *grp = (grp_pid > 0 && grp_pid < MAX_PROCESSES)
                            ? process_get_pcb(grp_pid)
                            : 0;
  if (!grp || grp->state == PROC_STATE_FREE) return 0;
  grp = process_group(grp);

  int used = 0;
  int cur = f->proctask.cursor;

  if (cur == 0) {
    int r = pf_emit_dirent(ubuf, used, bufsize, 8192u, 1u, 4 /* DT_DIR */, ".");
    if (!r) return used ? used : -EINVAL;
    used += r;
    cur = 1;
  }
  if (cur == 1) {
    int r = pf_emit_dirent(ubuf, used, bufsize, 8193u, 2u, 4 /* DT_DIR */, "..");
    if (!r) { f->proctask.cursor = cur; return used; }
    used += r;
    cur = 2;
  }

  struct process *viewer = current_process();
  for (int pid = cur - 1; pid < MAX_PROCESSES; pid++) {
    struct process *q = process_get_pcb(pid);
    if (!q || q->state == PROC_STATE_FREE || q->state == PROC_STATE_EXITED ||
        q->state == PROC_STATE_THREAD_DONE) {
      cur = pid + 2;
      continue;
    }
    if (process_group(q) != grp) {
      cur = pid + 2;
      continue;
    }
    int vtid = (viewer && linux_ns_vpid_in_caller)
                   ? linux_ns_vpid_in_caller(viewer, q)
                   : pid;
    if (vtid <= 0) {
      cur = pid + 2;
      continue;
    }
    char nm[16];
    int n = 0;
    pf_u(nm, &n, (int)sizeof nm, (uint64_t)vtid);
    nm[n] = '\0';
    int r = pf_emit_dirent(ubuf, used, bufsize, 8200u + (uint64_t)vtid,
                           (uint64_t)(pid + 2), 4 /* DT_DIR */, nm);
    if (!r) break;
    used += r;
    cur = pid + 2;
  }
  f->proctask.cursor = cur;
  return used;
}

#ifdef KERNEL_MODE_UNIT_TEST
#include "unit_test.h"
#include "tmpfs.h"

static int ut_contains(const char *hay, int hlen, const char *needle) {
  int nlen = 0;
  while (needle[nlen]) nlen++;
  if (nlen == 0) return 1;
  for (int i = 0; i + nlen <= hlen; i++) {
    int ok = 1;
    for (int j = 0; j < nlen; j++)
      if (hay[i + j] != needle[j]) { ok = 0; break; }
    if (ok) return 1;
  }
  return 0;
}

void linux_procfs_test_suite(void) {
  uart_puts("linux_procfs_test_suite:\n");
  uart_puts("  Running test_c0_virtual_proc_dev_etc...\n");
  tests_run++;

  int pid = process_create();
  ASSERT(pid > 0);
  struct process *cur = process_get_pcb(pid);
  cur->is_kernel_process = 1;
  cur->abi_flags |= PROC_FLAG_LINUX_ABI;
  const char *nm = "c0proc";
  for (int i = 0; i < 7; i++) cur->name[i] = nm[i];
  const char argv_blob[] = "/usr/bin/chrome\0--flag\0";
  proc_set_argv_array(cur, argv_blob, 2);

  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);

  /* 1. /proc/stat, /proc/meminfo, /proc/filesystems */
  char buf[2048];
  int fd = file_open(cur, "/proc/stat", 0);
  ASSERT(fd >= 0);
  int n = file_read(cur, fd, buf, (int)sizeof buf - 1, 0);
  ASSERT(n > 0);
  buf[n] = '\0';
  ASSERT(ut_contains(buf, n, "cpu  "));
  ASSERT(ut_contains(buf, n, "cpu0 "));
  ASSERT(ut_contains(buf, n, "btime "));
  ASSERT(ut_contains(buf, n, "procs_running "));
  file_close(cur, fd);

  fd = file_open(cur, "/proc/meminfo", 0);
  ASSERT(fd >= 0);
  n = file_read(cur, fd, buf, (int)sizeof buf - 1, 0);
  ASSERT(n > 0);
  ASSERT(ut_contains(buf, n, "MemTotal:"));
  ASSERT(ut_contains(buf, n, "MemFree:"));
  ASSERT(ut_contains(buf, n, "MemAvailable:"));
  ASSERT(ut_contains(buf, n, "SwapTotal:"));
  ASSERT(ut_contains(buf, n, "SwapFree:"));
  ASSERT(ut_contains(buf, n, "Cached:"));
  ASSERT(ut_contains(buf, n, "Buffers:"));
  file_close(cur, fd);

  fd = file_open(cur, "/proc/swaps", 0);
  ASSERT(fd >= 0);
  n = file_read(cur, fd, buf, (int)sizeof buf - 1, 0);
  ASSERT(n > 0);
  ASSERT(ut_contains(buf, n, "Filename"));
  file_close(cur, fd);

  fd = file_open(cur, "/proc/self/oom_score", 0);
  ASSERT(fd >= 0);
  n = file_read(cur, fd, buf, (int)sizeof buf - 1, 0);
  ASSERT(n > 0);
  file_close(cur, fd);

  fd = file_open(cur, "/proc/self/oom_score_adj", 0);
  ASSERT(fd >= 0);
  n = file_read(cur, fd, buf, (int)sizeof buf - 1, 0);
  ASSERT(n > 0);
  ASSERT(ut_contains(buf, n, "0\n"));
  file_close(cur, fd);

  /* Writable /proc/self/oom_score_adj: stat reports 0644, write updates PCB,
     and invalid/out-of-range inputs fail -EINVAL without mutating state. */
  {
    struct k_stat ost;
    int st_err = 0;
    ASSERT(file_stat_path(cur, "/proc/self/oom_score_adj", &ost, &st_err) == 0);
    EXPECT_EQ((int)(ost.st_mode & 0777), 0644);
    int wfd = file_open(cur, "/proc/self/oom_score_adj", 1 /* O_WRONLY */);
    ASSERT(wfd >= 0);
    EXPECT_EQ(file_write(cur, wfd, "-900\n", 5, 0), 5);
    EXPECT_EQ(process_get_oom_score_adj(cur->pid), -900);
    EXPECT_EQ(file_write(cur, wfd, "-1001\n", 6, 0), -EINVAL);
    EXPECT_EQ(file_write(cur, wfd, "bogus\n", 6, 0), -EINVAL);
    EXPECT_EQ(process_get_oom_score_adj(cur->pid), -900);
    file_close(cur, wfd);

    fd = file_open(cur, "/proc/self/oom_score_adj", 0);
    ASSERT(fd >= 0);
    n = file_read(cur, fd, buf, (int)sizeof buf - 1, 0);
    ASSERT(n > 0);
    ASSERT(ut_contains(buf, n, "-900\n"));
    file_close(cur, fd);

    wfd = file_open(cur, "/proc/self/oom_score_adj", 1);
    ASSERT(wfd >= 0);
    EXPECT_EQ(file_write(cur, wfd, "0\n", 2, 0), 2);
    EXPECT_EQ(process_get_oom_score_adj(cur->pid), 0);
    file_close(cur, wfd);
  }

  fd = file_open(cur, "/proc/filesystems", 0);
  ASSERT(fd >= 0);
  n = file_read(cur, fd, buf, (int)sizeof buf - 1, 0);
  ASSERT(n > 0);
  ASSERT(ut_contains(buf, n, "tmpfs"));
  ASSERT(ut_contains(buf, n, "ext2"));
  file_close(cur, fd);

  /* 2. /proc/self/stat (exact 52 fields: 50 tokens after ')') */
  fd = file_open(cur, "/proc/self/stat", 0);
  ASSERT(fd >= 0);
  n = file_read(cur, fd, buf, (int)sizeof buf - 1, 0);
  ASSERT(n > 0);
  buf[n] = '\0';
  ASSERT(ut_contains(buf, n, "(c0proc)"));
  int rparen = -1;
  for (int i = n - 1; i >= 0; i--)
    if (buf[i] == ')') { rparen = i; break; }
  ASSERT(rparen > 0);
  int fields_after = 0;
  int in_tok = 0;
  for (int i = rparen + 1; i < n; i++) {
    if (buf[i] == ' ' || buf[i] == '\n') in_tok = 0;
    else if (!in_tok) { in_tok = 1; fields_after++; }
  }
  EXPECT_EQ(fields_after, 50); /* fields 3..52 */
  file_close(cur, fd);

  /* 3. /proc/self/statm + /proc/self/cmdline (embedded NULs!) */
  fd = file_open(cur, "/proc/self/statm", 0);
  ASSERT(fd >= 0);
  n = file_read(cur, fd, buf, (int)sizeof buf - 1, 0);
  ASSERT(n > 0);
  file_close(cur, fd);

  fd = file_open(cur, "/proc/self/cmdline", 0);
  ASSERT(fd >= 0);
  n = file_read(cur, fd, buf, (int)sizeof buf, 0);
  EXPECT_EQ(n, (int)sizeof(argv_blob) - 1);
  for (int i = 0; i < n; i++) EXPECT_EQ(buf[i], argv_blob[i]);
  file_close(cur, fd);

  /* 4. /proc/self/task directory listing includes own pid */
  fd = file_open(cur, "/proc/self/task", 0x10000 /* O_DIRECTORY */);
  ASSERT(fd >= 0);
  uint8_t dbuf[512];
  int dn = file_getdents64(cur, fd, dbuf, (int)sizeof dbuf);
  ASSERT(dn > 0);
  char pid_str[16];
  int pn = 0;
  pf_u(pid_str, &pn, (int)sizeof pid_str, (uint64_t)pid);
  pid_str[pn] = '\0';
  int found_self = 0;
  int off = 0;
  while (off + 19 < dn) {
    uint16_t rl = (uint16_t)(dbuf[off + 16] | ((uint16_t)dbuf[off + 17] << 8));
    if (rl == 0 || off + rl > dn) break;
    if (pf_streq((const char *)(dbuf + off + 19), pid_str)) found_self = 1;
    off += rl;
  }
  EXPECT_EQ(found_self, 1);
  file_close(cur, fd);

  /* 5. /etc/resolv.conf dynamically reflects net_get_dns() */
  uint32_t old_dns = net_get_dns();
  net_set_dns(0x08080808u); /* 8.8.8.8 */
  fd = file_open(cur, "/etc/resolv.conf", 0);
  ASSERT(fd >= 0);
  n = file_read(cur, fd, buf, (int)sizeof buf - 1, 0);
  ASSERT(n > 0);
  buf[n] = '\0';
  ASSERT(ut_contains(buf, n, "nameserver 8.8.8.8\n"));
  file_close(cur, fd);
  net_set_dns(old_dns);

  /* 6. /dev/shm tmpfs (isolated from /tmp, TMPFS_MAGIC / K_DEV_TMPFS) */
  ASSERT(tmpfs_owns("/dev/shm") == 1);
  ASSERT(tmpfs_owns("/dev/shm/c0_shm_test") == 1);
  int sfd = file_open_mode(cur, "/dev/shm/c0_shm_test", 0x40 | 0x2 /* O_CREAT|O_RDWR */, 0600);
  ASSERT(sfd >= 0);
  struct k_stat sks;
  int serr = 0;
  EXPECT_EQ(file_stat_fd(cur, sfd, &sks, &serr), 0);
  EXPECT_EQ((int)sks.st_dev, (int)K_DEV_TMPFS);
  EXPECT_EQ(file_write_kbuf(cur, sfd, "SHM!", 4, 0, 0), 4);
  char srb[8];
  int64_t z = 0;
  EXPECT_EQ(file_read_kbuf(cur, sfd, srb, 4, &z, 0), 4);
  EXPECT_EQ(srb[0], 'S'); EXPECT_EQ(srb[3], '!');
  file_close(cur, sfd);
  /* Verify isolation: /tmp/c0_shm_test must NOT exist. */
  struct k_stat tmp_ks;
  EXPECT_EQ(tmpfs_stat("/tmp/c0_shm_test", 1, &tmp_ks), -ENOENT);
  char del_shm[64] = "/dev/shm/c0_shm_test";
  EXPECT_EQ(tmpfs_unlink(del_shm), 0);

  /* 7. /dev/fd/N opens pipe fd (bash process substitution) and /dev/zero reads zeroes.
   *    Verify recycled global file slots have cleared f->path (no stale path). */
  int pfd[2];
  EXPECT_EQ(file_pipe(cur, pfd), 0);
  char stale_chk[32];
  EXPECT_EQ(file_path_of(cur, pfd[0], stale_chk, sizeof stale_chk), -ENOENT);
  EXPECT_EQ(file_path_of(cur, pfd[1], stale_chk, sizeof stale_chk), -ENOENT);
  char devfd_path[32];
  int dp = 0;
  pf_s(devfd_path, &dp, (int)sizeof devfd_path, "/dev/fd/");
  pf_u(devfd_path, &dp, (int)sizeof devfd_path, (uint64_t)pfd[1]);
  devfd_path[dp] = '\0';
  int dfd = file_open(cur, devfd_path, 1 /* O_WRONLY */);
  ASSERT(dfd >= 0);
  EXPECT_EQ(file_write(cur, dfd, "PQ", 2, 0), 2);
  char pr[4] = {0};
  EXPECT_EQ(file_read(cur, pfd[0], pr, 2, 0), 2);
  EXPECT_EQ(pr[0], 'P'); EXPECT_EQ(pr[1], 'Q');
  /* 7b. getdents64 on /dev/fd enumerates live open fds (not just . and ..). */
  int devfd_dir = file_open(cur, "/dev/fd", 0);
  ASSERT(devfd_dir >= 0);
  uint8_t ddbuf[512];
  int ddgot = file_getdents64(cur, devfd_dir, ddbuf, (int)sizeof ddbuf);
  ASSERT(ddgot > 0);
  int saw_pipe_fd = 0;
  char pfd_str[16];
  int psp = 0;
  pf_u(pfd_str, &psp, (int)sizeof pfd_str, (uint64_t)pfd[1]);
  pfd_str[psp] = '\0';
  for (int o = 0; o < ddgot; ) {
    int rl = (int)ddbuf[o + 16] | ((int)ddbuf[o + 17] << 8);
    if (rl <= 0) break;
    if (pf_streq((const char *)(ddbuf + o + 19), pfd_str)) saw_pipe_fd = 1;
    o += rl;
  }
  EXPECT_EQ(saw_pipe_fd, 1);
  file_close(cur, devfd_dir);
  file_close(cur, dfd);
  file_close(cur, pfd[0]);
  file_close(cur, pfd[1]);

  int zfd = file_open(cur, "/dev/zero", 0);
  ASSERT(zfd >= 0);
  char zbuf[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  EXPECT_EQ(file_read(cur, zfd, zbuf, 8, 0), 8);
  for (int i = 0; i < 8; i++) EXPECT_EQ(zbuf[i], 0);
  file_close(cur, zfd);

  /* 8. /proc/version, /proc/sys/kernel identity, /proc/self/cgroup,
         /proc/self/clear_refs. */
  EXPECT_EQ(linux_procfs_is_file(cur, "/proc/version", 0), 1);
  int vfd = file_open(cur, "/proc/version", 0);
  ASSERT(vfd >= 0);
  char vbuf[160] = {0};
  int vn = file_read(cur, vfd, vbuf, (int)sizeof(vbuf) - 1, 0);
  ASSERT(vn > 0);
  vbuf[vn] = '\0';
  ASSERT(pf_prefix(vbuf, "HobbyOS version 6.1-hobbyos", 0));
  file_close(cur, vfd);

  EXPECT_EQ(linux_procfs_is_file(cur, "/proc/sys/kernel/ostype", 0), 1);
  int ofd = file_open(cur, "/proc/sys/kernel/ostype", 0);
  ASSERT(ofd >= 0);
  char obuf[64] = {0};
  int on = file_read(cur, ofd, obuf, (int)sizeof(obuf) - 1, 0);
  ASSERT(on > 0);
  obuf[on] = '\0';
  EXPECT_EQ(pf_streq(obuf, "HobbyOS\n"), 1);
  file_close(cur, ofd);
  EXPECT_EQ(linux_procfs_is_file(cur, "/proc/sys/kernel/osrelease", 0), 1);
  EXPECT_EQ(linux_procfs_is_file(cur, "/proc/sys/kernel/version", 0), 1);

  EXPECT_EQ(linux_procfs_is_file(cur, "/proc/self/cgroup", 0), 1);
  int cgfd = file_open(cur, "/proc/self/cgroup", 0);
  ASSERT(cgfd >= 0);
  char cgbuf[32] = {0};
  int cgn = file_read(cur, cgfd, cgbuf, (int)sizeof(cgbuf) - 1, 0);
  EXPECT_EQ(cgn, 5);
  EXPECT_EQ(pf_streq(cgbuf, "0::/\n"), 1);
  file_close(cur, cgfd);

  EXPECT_EQ(linux_procfs_is_file(cur, "/proc/self/clear_refs", 0), 1);
  EXPECT_EQ(linux_procfs_is_writable(cur, "/proc/self/clear_refs"), 1);
  EXPECT_EQ(linux_procfs_write(cur, "/proc/self/clear_refs", "1\n", 2), 2);
  EXPECT_EQ(linux_procfs_write(cur, "/proc/self/clear_refs", "4", 1), 1);
  EXPECT_EQ(linux_procfs_write(cur, "/proc/self/clear_refs", "99", 2), -EINVAL);

  /* 9. Sandbox paths remain unclaimed (zero collision with @kernel-sandbox). */
  EXPECT_EQ(linux_procfs_is_file(cur, "/proc/self/status", 0), 0);
  EXPECT_EQ(linux_procfs_is_file(cur, "/proc/self/uid_map", 0), 0);
  EXPECT_EQ(linux_procfs_is_dir(cur, "/proc/self/fdinfo"), 0);

  /* 10. /proc/locks, /proc & /proc/net listings, socket/pipe inodes,
         cross-PID inspection & streaming > 2048 bytes. */
  {
    /* /proc/locks: 0 bytes */
    EXPECT_EQ(linux_procfs_is_file(cur, "/proc/locks", 0), 1);
    int lfd = file_open(cur, "/proc/locks", 0);
    ASSERT(lfd >= 0);
    char lbuf[16];
    EXPECT_EQ(file_read(cur, lfd, lbuf, (int)sizeof lbuf, 0), 0);
    file_close(cur, lfd);

    /* /proc & /proc/net getdents64 */
    int pdir = file_open(cur, "/proc", 0);
    ASSERT(pdir >= 0);
    char dbuf[2048];
    int dn = file_getdents64(cur, pdir, dbuf, (int)sizeof dbuf);
    ASSERT(dn > 0);
    file_close(cur, pdir);
    int saw_net = 0, saw_locks = 0, saw_self_pid = 0;
    char self_pid_str[16];
    int spl = 0;
    pf_u(self_pid_str, &spl, (int)sizeof self_pid_str, (uint64_t)pid);
    self_pid_str[spl] = '\0';
    for (int off = 0; off < dn;) {
      uint16_t rl = (uint16_t)((uint8_t)dbuf[off + 16] |
                               ((uint16_t)(uint8_t)dbuf[off + 17] << 8));
      const char *nm = &dbuf[off + 19];
      if (pf_streq(nm, "net")) saw_net = 1;
      if (pf_streq(nm, "locks")) saw_locks = 1;
      if (pf_streq(nm, self_pid_str)) saw_self_pid = 1;
      off += rl;
    }
    EXPECT_EQ(saw_net, 1);
    EXPECT_EQ(saw_locks, 1);
    EXPECT_EQ(saw_self_pid, 1);

    int ndir = file_open(cur, "/proc/net", 0);
    ASSERT(ndir >= 0);
    int ndn = file_getdents64(cur, ndir, dbuf, (int)sizeof dbuf);
    ASSERT(ndn > 0);
    file_close(cur, ndir);
    int saw_tcp = 0, saw_unix = 0, saw_ss = 0;
    for (int off = 0; off < ndn;) {
      uint16_t rl = (uint16_t)((uint8_t)dbuf[off + 16] |
                               ((uint16_t)(uint8_t)dbuf[off + 17] << 8));
      const char *nm = &dbuf[off + 19];
      if (pf_streq(nm, "tcp")) saw_tcp = 1;
      if (pf_streq(nm, "unix")) saw_unix = 1;
      if (pf_streq(nm, "sockstat")) saw_ss = 1;
      off += rl;
    }
    EXPECT_EQ(saw_tcp, 1);
    EXPECT_EQ(saw_unix, 1);
    EXPECT_EQ(saw_ss, 1);

    /* Create loopback TCP pair + pipe + AF_UNIX pair owned by cur (uid 1000) */
    linux_cred_on_exec(cur, 04755u, 1000u, 1000u);
    int sfd = file_socket(cur, K_AF_INET, 1 /* SOCK_STREAM */, IP_PROTO_TCP);
    ASSERT(sfd >= 0);
    uint8_t sa[16] = {0};
    sa[0] = K_AF_INET;
    sa[2] = (uint8_t)(41234u >> 8);
    sa[3] = (uint8_t)(41234u & 0xFFu);
    sa[4] = 127; sa[5] = 0; sa[6] = 0; sa[7] = 1;
    EXPECT_EQ(file_bind(cur, sfd, sa, 16), 0);
    EXPECT_EQ(file_listen(cur, sfd, 4), 0);

    int cfd = file_socket(cur, K_AF_INET, 1 /* SOCK_STREAM */, IP_PROTO_TCP);
    ASSERT(cfd >= 0);
    EXPECT_EQ(file_connect_sa(cur, cfd, sa, 16), 0);
    uint8_t peersa[16] = {0};
    int psalen = 16;
    int afd = file_accept(cur, sfd, 0, peersa, &psalen);
    ASSERT(afd >= 0);

    struct k_stat st_s, st_c, st_a;
    int ferr = 0;
    EXPECT_EQ(file_stat_fd(cur, sfd, &st_s, &ferr), 0);
    EXPECT_EQ(file_stat_fd(cur, cfd, &st_c, &ferr), 0);
    EXPECT_EQ(file_stat_fd(cur, afd, &st_a, &ferr), 0);
    ASSERT((st_s.st_mode & K_S_IFMT) == K_S_IFSOCK);
    ASSERT((st_c.st_mode & K_S_IFMT) == K_S_IFSOCK);
    ASSERT(st_s.st_ino >= 100001u && st_c.st_ino >= 100001u && st_a.st_ino >= 100001u);
    ASSERT(st_s.st_ino != st_c.st_ino && st_c.st_ino != st_a.st_ino);

    char ltarget[64];
    int ltlen = fs_fd_link_target(cur, cfd, ltarget, (int)sizeof ltarget);
    ASSERT(ltlen > 8);
    char expected_lnk[48];
    int eln = 0;
    pf_s(expected_lnk, &eln, (int)sizeof expected_lnk, "socket:[");
    pf_u(expected_lnk, &eln, (int)sizeof expected_lnk, st_c.st_ino);
    pf_c(expected_lnk, &eln, (int)sizeof expected_lnk, ']');
    expected_lnk[eln] = '\0';
    EXPECT_EQ(pf_streq(ltarget, expected_lnk), 1);

    /* /proc/self/fdinfo/<cfd> reports matching ino */
    char fipath[48];
    int fin = 0;
    pf_s(fipath, &fin, (int)sizeof fipath, "/proc/self/fdinfo/");
    pf_u(fipath, &fin, (int)sizeof fipath, (uint64_t)cfd);
    fipath[fin] = '\0';
    int fifd = file_open(cur, fipath, 0);
    ASSERT(fifd >= 0);
    char fibuf[128] = {0};
    int fibn = file_read(cur, fifd, fibuf, (int)sizeof fibuf - 1, 0);
    ASSERT(fibn > 0);
    char ino_line[32];
    int iln = 0;
    pf_s(ino_line, &iln, (int)sizeof ino_line, "ino:\t");
    pf_u(ino_line, &iln, (int)sizeof ino_line, st_c.st_ino);
    pf_c(ino_line, &iln, (int)sizeof ino_line, '\n');
    ino_line[iln] = '\0';
    ASSERT(ut_contains(fibuf, fibn, ino_line));
    file_close(cur, fifd);

    /* /proc/net/tcp contains 0100007F:A112 (41234 = 0xA112), uid 1000 & st_c.st_ino */
    int tcpfd = file_open(cur, "/proc/net/tcp", 0);
    ASSERT(tcpfd >= 0);
    char tcpbuf[2048] = {0};
    int tn = file_read(cur, tcpfd, tcpbuf, (int)sizeof tcpbuf - 1, 0);
    ASSERT(tn > 0);
    file_close(cur, tcpfd);
    ASSERT(ut_contains(tcpbuf, tn, "0100007F:A112"));
    ASSERT(ut_contains(tcpbuf, tn, "0100007F:"));
    char ino_s[24];
    int isn = 0;
    pf_u(ino_s, &isn, (int)sizeof ino_s, st_c.st_ino);
    ino_s[isn] = '\0';
    ASSERT(ut_contains(tcpbuf, tn, ino_s));
    ASSERT(ut_contains(tcpbuf, tn, " 1000 "));

    /* Pipe & AF_UNIX socketpair inodes */
    int pfds[2] = {-1, -1};
    EXPECT_EQ(file_pipe(cur, pfds), 0);
    struct k_stat st_p;
    EXPECT_EQ(file_stat_fd(cur, pfds[0], &st_p, &ferr), 0);
    ASSERT(st_p.st_ino >= 300001u);
    ltlen = fs_fd_link_target(cur, pfds[0], ltarget, (int)sizeof ltarget);
    ASSERT(ltlen > 6 && pf_prefix(ltarget, "pipe:[", 0));
    file_close(cur, pfds[0]);
    file_close(cur, pfds[1]);

    int ufds[2] = {-1, -1};
    EXPECT_EQ(file_socketpair(cur, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0, ufds), 0);
    struct k_stat st_u;
    EXPECT_EQ(file_stat_fd(cur, ufds[0], &st_u, &ferr), 0);
    ASSERT(st_u.st_ino >= 200001u);
    int unfd = file_open(cur, "/proc/net/unix", 0);
    ASSERT(unfd >= 0);
    int unn = file_read(cur, unfd, buf, (int)sizeof buf - 1, 0);
    ASSERT(unn > 0);
    file_close(cur, unfd);
    isn = 0;
    pf_u(ino_s, &isn, (int)sizeof ino_s, st_u.st_ino);
    ino_s[isn] = '\0';
    ASSERT(ut_contains(buf, unn, ino_s));
    file_close(cur, ufds[0]);
    file_close(cur, ufds[1]);

    /* Cross-PID inspection: peer uid 1000 vs cur uid 1000, then peer uid 2000 */
    int peer_pid = process_create();
    ASSERT(peer_pid > 0);
    struct process *peer = process_get_pcb(peer_pid);
    peer->is_kernel_process = 1;
    peer->abi_flags |= PROC_FLAG_LINUX_ABI;
    linux_cred_on_exec(peer, 04755u, 1000u, 1000u);
    int psock = file_socket(peer, K_AF_INET, 2 /* SOCK_DGRAM */, IP_PROTO_UDP);
    ASSERT(psock >= 0);
    struct k_stat st_ps;
    EXPECT_EQ(file_stat_fd(peer, psock, &st_ps, &ferr), 0);

    char pfd_path[48];
    int ppn = 0;
    pf_s(pfd_path, &ppn, (int)sizeof pfd_path, "/proc/");
    pf_u(pfd_path, &ppn, (int)sizeof pfd_path, (uint64_t)peer_pid);
    pfd_path[ppn] = '\0';
    struct k_stat st_pdir;
    EXPECT_EQ(file_stat_path_ex(cur, pfd_path, 1, &st_pdir, &ferr), 0);
    EXPECT_EQ(st_pdir.st_uid, 1000u);

    pf_s(pfd_path, &ppn, (int)sizeof pfd_path, "/fd");
    pfd_path[ppn] = '\0';
    int xpdir = file_open(cur, pfd_path, 0);
    ASSERT(xpdir >= 0);
    int xdn = file_getdents64(cur, xpdir, dbuf, (int)sizeof dbuf);
    ASSERT(xdn > 0);
    file_close(cur, xpdir);
    char psock_nm[16];
    int psn = 0;
    pf_u(psock_nm, &psn, (int)sizeof psock_nm, (uint64_t)psock);
    psock_nm[psn] = '\0';
    int saw_psock = 0;
    for (int off = 0; off < xdn;) {
      uint16_t rl = (uint16_t)((uint8_t)dbuf[off + 16] |
                               ((uint16_t)(uint8_t)dbuf[off + 17] << 8));
      if (pf_streq(&dbuf[off + 19], psock_nm)) saw_psock = 1;
      off += rl;
    }
    EXPECT_EQ(saw_psock, 1);

    pf_c(pfd_path, &ppn, (int)sizeof pfd_path, '/');
    pf_s(pfd_path, &ppn, (int)sizeof pfd_path, psock_nm);
    pfd_path[ppn] = '\0';
    struct k_stat st_xlnk, st_xtgt;
    EXPECT_EQ(file_stat_path_ex(cur, pfd_path, 0, &st_xlnk, &ferr), 0);
    ASSERT((st_xlnk.st_mode & K_S_IFMT) == K_S_IFLNK);
    EXPECT_EQ(st_xlnk.st_uid, 1000u);
    EXPECT_EQ(file_stat_path_ex(cur, pfd_path, 1, &st_xtgt, &ferr), 0);
    ASSERT((st_xtgt.st_mode & K_S_IFMT) == K_S_IFSOCK);
    EXPECT_EQ(st_xtgt.st_ino, st_ps.st_ino);

    /* Change peer UID -> 2000: cur (uid 1000) gets -EACCES on /fd and /fd/N */
    linux_cred_on_exec(peer, 04755u, 2000u, 2000u);
    pfd_path[ppn - psn - 1] = '\0'; /* back to /proc/<peer>/fd */
    EXPECT_EQ(file_open(cur, pfd_path, 0), -EACCES);
    pfd_path[ppn - psn - 1] = '/';
    EXPECT_EQ(file_stat_path_ex(cur, pfd_path, 0, &st_xlnk, &ferr), -1);
    EXPECT_EQ(ferr, EACCES);

    /* Streaming > 2048 bytes: open 36 sockets and read /proc/net/tcp in 128B chunks */
    int extra_socks[36];
    int extra_n = 0;
    for (int i = 0; i < 36; i++) {
      extra_socks[i] = file_socket(cur, K_AF_INET, 1, IP_PROTO_TCP);
      if (extra_socks[i] >= 0) extra_n++;
    }
    ASSERT(extra_n == 36);
    int bigfd = file_open(cur, "/proc/net/tcp", 0);
    ASSERT(bigfd >= 0);
    int tot_bytes = 0;
    char c128[129];
    for (;;) {
      int r = file_read(cur, bigfd, c128, 128, 0);
      if (r <= 0) break;
      tot_bytes += r;
    }
    file_close(cur, bigfd);
    ASSERT(tot_bytes > 2500);
    for (int i = 0; i < 36; i++) {
      if (extra_socks[i] >= 0) file_close(cur, extra_socks[i]);
    }

    file_close(peer, psock);
    linux_cred_slot_reset(peer);
    peer->state = PROC_STATE_FREE;
    file_close(cur, afd);
    file_close(cur, cfd);
    file_close(cur, sfd);
    linux_cred_slot_reset(cur);
  }

  set_current_process_pid(0, old_pid);
  cur->state = PROC_STATE_FREE;
}
#endif
