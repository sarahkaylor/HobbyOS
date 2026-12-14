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

int linux_procfs_is_file(struct process *cur, const char *path, int open_flags) {
  if (!path || path[0] != '/') return 0;
  if (pf_resolv_intercept(path, open_flags)) return 1;
  if (pf_streq(path, "/proc/stat") || pf_streq(path, "/proc/meminfo") ||
      pf_streq(path, "/proc/swaps") ||
      pf_streq(path, "/proc/disks") ||
      pf_streq(path, "/proc/filesystems") ||
      pf_streq(path, "/proc/version") ||
      pf_streq(path, "/proc/sys/fs/mount-max") ||
      pf_streq(path, "/proc/sys/fs/inotify/max_user_watches") ||
      pf_streq(path, "/proc/sys/fs/inotify/max_user_instances") ||
      pf_streq(path, "/proc/sys/fs/inotify/max_queued_events"))
    return 1;
  struct process *t = 0;
  const char *rest = 0;
  if (!pf_parse_proc_pid(cur, path, &t, &rest)) return 0;
  if (pf_streq(rest, "/stat") || pf_streq(rest, "/statm") ||
      pf_streq(rest, "/cmdline") || pf_streq(rest, "/comm") ||
      pf_streq(rest, "/oom_score") || pf_streq(rest, "/oom_score_adj") ||
      pf_streq(rest, "/cgroup") || pf_streq(rest, "/clear_refs"))
    return 1;
  struct process *tidp = 0;
  const char *leaf = 0;
  if (pf_parse_task_tid(cur, t, rest, &tidp, &leaf)) {
    if (pf_streq(leaf, "/stat") || pf_streq(leaf, "/comm")) return 1;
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
  return cur && process_group(t) == process_group(cur);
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
  if (pf_streq(path, "/proc/sys/fs") || pf_streq(path, "/proc/sys/fs/inotify"))
    return 1;
  struct process *t = 0;
  const char *rest = 0;
  if (!pf_parse_proc_pid(cur, path, &t, &rest)) return 0;
  if (rest[0] == '\0' || pf_streq(rest, "/task") || pf_streq(rest, "/fd"))
    return 1;
  struct process *tidp = 0;
  const char *leaf = 0;
  if (pf_parse_task_tid(cur, t, rest, &tidp, &leaf) && leaf[0] == '\0')
    return 1;
  return 0;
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
  } else if (pf_streq(path, "/proc/version")) {
    len = 0;
    pf_s(tmp, &len, (int)sizeof tmp,
         "Linux version 6.12.0-hobbyos (gcc version 14.2.0) #1 SMP "
         "PREEMPT_DYNAMIC\n");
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

  /* 8. /proc/version, /proc/self/cgroup, /proc/self/clear_refs. */
  EXPECT_EQ(linux_procfs_is_file(cur, "/proc/version", 0), 1);
  int vfd = file_open(cur, "/proc/version", 0);
  ASSERT(vfd >= 0);
  char vbuf[128] = {0};
  int vn = file_read(cur, vfd, vbuf, (int)sizeof(vbuf) - 1, 0);
  ASSERT(vn > 0);
  vbuf[vn] = '\0';
  ASSERT(pf_prefix(vbuf, "Linux version 6.12", 0));
  file_close(cur, vfd);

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

  set_current_process_pid(0, old_pid);
  cur->state = PROC_STATE_FREE;
}
#endif
