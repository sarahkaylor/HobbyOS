#ifndef SYSSTAT_H
#define SYSSTAT_H

#include <stdint.h>

#define SYSSTAT_VERSION 2u
#define SYSSTAT_MAX_CPUS 16u
#define SYSSTAT_MAX_PROCS 128u
#define SYSSTAT_NAME_MAX 32u
#define SYSSTAT_PATH_MAX 256u

#define SYSSTAT_PF_KERNEL (1u << 0)
#define SYSSTAT_PF_PROTECTED (1u << 1)
#define SYSSTAT_PF_COMPAT (1u << 2)

struct sys_proc_stat {
  int32_t pid;
  int32_t parent_pid;
  int32_t state;
  uint32_t flags;
  uint32_t thread_count;
  uint32_t cpu_pct_x10; /* core percentage points x10 over last full 1s (500 = 50.0%, 2000 = 200.0%) */
  uint64_t cpu_time_us; /* cumulative process-group CPU time in microseconds */
  uint64_t mem_bytes; /* accurate resident RAM bytes (AS_V2 excludes static VMK_FB) */
  uint64_t mem_vsize_bytes; /* virtual mapping bytes */
  char name[SYSSTAT_NAME_MAX];
  char exe_path[SYSSTAT_PATH_MAX];
};

struct sys_stat {
  uint32_t version;
  uint32_t num_cpus; /* online SMP cores (1..SYSSTAT_MAX_CPUS) */
  uint32_t total_cpu_pct_x10; /* sum of per-core cpu_pct_x10 (0 .. num_cpus * 1000) */
  uint32_t cpu_window_valid; /* 0 until first full 1s window finishes, then 1 */
  uint32_t cpu_pct_x10[SYSSTAT_MAX_CPUS]; /* per-core 0..1000 (0.0%..100.0%) */
  uint64_t uptime_ms;
  uint64_t sample_seq; /* increments once per completed 1s window */
  uint64_t mem_total_bytes;
  uint64_t mem_used_bytes;
  uint64_t mem_free_bytes;
  /* v2 memory composition: the block cache used to be visible only folded
   * into mem_cached_kib, and per-process RAM only per-entry.  These make the
   * two categories independently reportable (SysMon graphs/numbers). */
  uint64_t mem_proc_bytes;      /* resident RAM of user programs (sum of non-kernel procs[].mem_bytes) */
  uint64_t mem_blk_cache_bytes; /* filesystem block cache frames (reclaimable, <= cached) */
  uint32_t proc_count; /* entries filled in procs[] (<= SYSSTAT_MAX_PROCS) */
  uint32_t total_proc_count; /* total live process groups */
  uint32_t thread_total_count;
  uint32_t mem_cached_kib; /* reclaimable clean disk/page cache in KiB */
  struct sys_proc_stat procs[SYSSTAT_MAX_PROCS];
};

#ifndef __cplusplus
_Static_assert(sizeof(struct sys_proc_stat) == 336,
               "struct sys_proc_stat ABI size mismatch");
_Static_assert(sizeof(struct sys_stat) == 43160,
               "struct sys_stat ABI size mismatch");
#endif

#endif /* SYSSTAT_H */
