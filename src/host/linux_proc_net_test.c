/*
 * Host ABI & logic verification for Wave 2 proc/sched/sockopt additions:
 *   - PR_SET_CHILD_SUBREAPER (36) / PR_GET_CHILD_SUBREAPER (37)
 *   - sched_setattr (314) / sched_getattr (315) & struct sched_attr layout
 *   - SO_PRIORITY (12), SO_ATTACH_FILTER (26), SO_DETACH_FILTER (27),
 *     SO_SNDBUFFORCE (32), SO_RCVBUFFORCE (33), IP_RECVERR (11), IPV6_RECVERR (25)
 *   - Multi-generation subreaper reparenting model
 */

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __linux__
#include <linux/filter.h>
#include <linux/sched.h>
#include <linux/sched/types.h>
#include <netinet/in.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#endif

struct k_sched_attr {
  uint32_t size;
  uint32_t sched_policy;
  uint64_t sched_flags;
  int32_t  sched_nice;
  uint32_t sched_priority;
  uint64_t sched_runtime;
  uint64_t sched_deadline;
  uint64_t sched_period;
  uint32_t sched_util_min;
  uint32_t sched_util_max;
};

static void test_linux_abi_parity(void) {
#ifdef __linux__
  assert(PR_SET_CHILD_SUBREAPER == 36);
  assert(PR_GET_CHILD_SUBREAPER == 37);
#ifdef __x86_64__
  assert(__NR_sched_setattr == 314);
  assert(__NR_sched_getattr == 315);
#endif
  assert(sizeof(struct k_sched_attr) == sizeof(struct sched_attr));
  assert(sizeof(struct k_sched_attr) == 56);
  assert(SCHED_ATTR_SIZE_VER0 == 48);
  assert(SCHED_ATTR_SIZE_VER1 == 56);
  assert(offsetof(struct k_sched_attr, size) == offsetof(struct sched_attr, size));
  assert(offsetof(struct k_sched_attr, sched_policy) == offsetof(struct sched_attr, sched_policy));
  assert(offsetof(struct k_sched_attr, sched_flags) == offsetof(struct sched_attr, sched_flags));
  assert(offsetof(struct k_sched_attr, sched_nice) == offsetof(struct sched_attr, sched_nice));
  assert(offsetof(struct k_sched_attr, sched_priority) == offsetof(struct sched_attr, sched_priority));
  assert(offsetof(struct k_sched_attr, sched_runtime) == offsetof(struct sched_attr, sched_runtime));
  assert(offsetof(struct k_sched_attr, sched_deadline) == offsetof(struct sched_attr, sched_deadline));
  assert(offsetof(struct k_sched_attr, sched_period) == offsetof(struct sched_attr, sched_period));
  assert(offsetof(struct k_sched_attr, sched_util_min) == offsetof(struct sched_attr, sched_util_min));
  assert(offsetof(struct k_sched_attr, sched_util_max) == offsetof(struct sched_attr, sched_util_max));

  assert(SO_PRIORITY == 12);
  assert(SO_ATTACH_FILTER == 26);
  assert(SO_DETACH_FILTER == 27);
  assert(SO_SNDBUFFORCE == 32);
  assert(SO_RCVBUFFORCE == 33);
  assert(IP_RECVERR == 11);
  assert(IPV6_RECVERR == 25);
  assert(sizeof(struct sock_fprog) == 16);
  printf("[PASS] test_linux_abi_parity\n");
#else
  assert(sizeof(struct k_sched_attr) == 56);
  printf("[PASS] test_linux_abi_parity (non-linux host layout check)\n");
#endif
}

struct sim_proc {
  int pid;
  int parent_pid;
  int alive;
  int exited;
  int is_subreaper;
};

static int find_subreaper(const struct sim_proc *t, int n, int dying_idx) {
  int cur = t[dying_idx].parent_pid;
  for (int depth = 0; depth < n; depth++) {
    if (cur <= 0) return -1;
    int found = -1;
    for (int i = 0; i < n; i++) {
      if (t[i].pid == cur) { found = i; break; }
    }
    if (found < 0 || !t[found].alive || t[found].exited) return -1;
    if (t[found].is_subreaper) return t[found].pid;
    cur = t[found].parent_pid;
  }
  return -1;
}

static void sim_exit(struct sim_proc *t, int n, int idx) {
  t[idx].exited = 1;
  t[idx].alive = 0;
  int rpid = find_subreaper(t, n, idx);
  for (int i = 0; i < n; i++) {
    if ((t[i].alive || t[i].exited) && t[i].parent_pid == t[idx].pid) {
      if (rpid > 0) {
        t[i].parent_pid = rpid;
      } else if (t[i].exited) {
        t[i].exited = 0;
        t[i].parent_pid = -1;
      } else {
        t[i].parent_pid = -1;
      }
    }
  }
}

static void test_subreaper_reparenting_model(void) {
  struct sim_proc procs[5] = {
    { .pid = 10, .parent_pid = -1, .alive = 1, .is_subreaper = 1 }, /* outer */
    { .pid = 20, .parent_pid = 10, .alive = 1, .is_subreaper = 1 }, /* inner */
    { .pid = 30, .parent_pid = 20, .alive = 1, .is_subreaper = 0 }, /* mid */
    { .pid = 40, .parent_pid = 30, .alive = 1, .is_subreaper = 0 }, /* live grandchild */
    { .pid = 41, .parent_pid = 30, .alive = 0, .exited = 1 },       /* zombie grandchild */
  };
  sim_exit(procs, 5, 2); /* mid (30) exits -> nearest subreaper is 20 */
  assert(procs[3].parent_pid == 20);
  assert(procs[4].parent_pid == 20);
  assert(procs[4].exited == 1);

  sim_exit(procs, 5, 1); /* inner (20) exits -> reparented to outer (10) */
  assert(procs[3].parent_pid == 10);
  assert(procs[4].parent_pid == 10);
  assert(procs[4].exited == 1);

  /* Non-subreaper parent exit reaps zombie and orphans live child to -1 */
  procs[0].is_subreaper = 0;
  procs[1] = (struct sim_proc){ .pid = 50, .parent_pid = 10, .alive = 1 };
  procs[3].parent_pid = 50;
  procs[4].parent_pid = 50;
  sim_exit(procs, 5, 1);
  assert(procs[3].parent_pid == -1);
  assert(procs[4].exited == 0);
  printf("[PASS] test_subreaper_reparenting_model\n");
}

int main(void) {
  test_linux_abi_parity();
  test_subreaper_reparenting_model();
  printf("ALL linux_proc_net_test PASSED!\n");
  return 0;
}
