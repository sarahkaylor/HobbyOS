/*
 * src/kernel/linux_compat_sandbox_test.c — EL1 kernel unit tests for Gate C6
 * (Linux Credentials/Capabilities, User/PID/Net Namespaces + Chroot + Procfs,
 * and Seccomp-BPF filter pool + frame zero-leak + lock-scope compliance).
 *
 * Runs on BOTH ARCH=intel and ARCH=arm inside `make unit_tests`!
 */

#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"
#include "errno.h"
#include "frame.h"
#include "fs.h"
#include "linux_compat.h"
#include "linux_compat_cred.h"
#include "tmpfs.h"
#include "linux_compat_ns.h"
#include "linux_compat_seccomp.h"
#include "linux_syscall.h"
#include "process.h"
#include "vfs.h"
#include <stdint.h>

static int sb_strstr(const char *hay, const char *needle) {
  if (!hay || !needle) return 0;
  for (int i = 0; hay[i]; i++) {
    int j = 0;
    while (needle[j] && hay[i + j] == needle[j]) j++;
    if (!needle[j]) return 1;
  }
  return 0;
}

static void sb_init_fake_proc(struct process *p, int pid, int tgid, int ppid) {
  uint8_t *z = (uint8_t *)p;
  for (unsigned i = 0; i < sizeof(*p); i++) z[i] = 0;
  p->pid = pid;
  p->tgid = tgid;
  p->parent_pid = ppid;
  p->state = PROC_STATE_READY;
  p->abi_flags = PROC_FLAG_LINUX_ABI;
  p->live_threads = 1;
  p->cwd[0] = '/';
  p->cwd[1] = '\0';
  p->name[0] = 's';
  p->name[1] = 'b';
  p->name[2] = '\0';
}

__attribute__((noinline))
static void test_sandbox_cred_kernel(void) {
  static struct process p1, p2;
  /* Use high unused PCB slot IDs that don't collide with kernel boot tasks. */
  int s1 = MAX_PROCESSES - 4;
  int s2 = MAX_PROCESSES - 3;
  sb_init_fake_proc(&p1, s1, s1, 0);
  sb_init_fake_proc(&p2, s2, s2, s1);

  linux_cred_slot_reset(&p1);
  linux_cred_slot_reset(&p2);

  uint32_t uid = 99, gid = 99;
  linux_cred_get_ids(&p1, &uid, &gid);
  EXPECT_EQ((int)uid, 0);
  EXPECT_EQ((int)gid, 0);
  EXPECT_EQ(linux_cred_capable(&p1, L_CAP_SYS_ADMIN), 1);
  EXPECT_EQ(linux_cred_has_no_new_privs(&p1), 0);

  /* Set no_new_privs via prctl helper -> irreversible */
  int64_t pret = 0;
  EXPECT_EQ(linux_cred_prctl(&p1, L_PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0, &pret), 1);
  EXPECT_EQ((int)pret, 0);
  EXPECT_EQ(linux_cred_has_no_new_privs(&p1), 1);
  EXPECT_EQ(linux_cred_prctl(&p1, L_PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0, &pret), 1);
  EXPECT_EQ((int)pret, 1);

  /* Fork inherits no_new_privs cleanly */
  linux_cred_on_fork(&p1, &p2);
  EXPECT_EQ(linux_cred_has_no_new_privs(&p2), 1);

  /* Secondary thread execve transfer: p2 has NNP=1, p1 has NNP=0 -> transfer
     p2 -> p1 MUST preserve NNP=1 so S_ISUID execve cannot escalate! */
  linux_cred_slot_reset(&p1);
  EXPECT_EQ(linux_cred_has_no_new_privs(&p1), 0);
  linux_cred_on_exec_transfer(&p2, &p1);
  EXPECT_EQ(linux_cred_has_no_new_privs(&p1), 1);
  /* Simulate S_ISUID root binary exec on p1 after dropping to non-root cred:
     lcred_on_exec must NOT elevate when no_new_privs is set. */
  linux_cred_on_exec(&p1, K_S_IFREG | 04755u, 0, 0);
  EXPECT_EQ(linux_cred_has_no_new_privs(&p1), 1);

  /* DAC check: root can access 0600 root:root; unprivileged cannot */
  struct k_stat st;
  uint8_t *sz = (uint8_t *)&st;
  for (unsigned i = 0; i < sizeof(st); i++) sz[i] = 0;
  st.st_mode = K_S_IFREG | 0600u;
  st.st_uid = 0;
  st.st_gid = 0;
  EXPECT_EQ(linux_cred_check_perm(&p1, &st, L_CRED_R_OK | L_CRED_W_OK, 0), 0);

  /* Reset slots cleanly */
  linux_cred_slot_reset(&p1);
  linux_cred_slot_reset(&p2);
  tests_run++;
}

__attribute__((noinline))
static void test_sandbox_ns_and_procfs_kernel(void) {
  static struct process p1, p2;
  int s1 = MAX_PROCESSES - 4;
  int s2 = MAX_PROCESSES - 3;
  sb_init_fake_proc(&p1, s1, s1, 0);
  sb_init_fake_proc(&p2, s2, s2, s1);

  linux_cred_slot_reset(&p1);
  linux_cred_slot_reset(&p2);
  linux_ns_slot_reset(&p1);
  linux_ns_slot_reset(&p2);

  /* Verify /proc/self/fdinfo (Chrome chroot target!) & /proc/sys virtual paths */
  EXPECT_EQ(linux_compat_procfs_is_dir(&p1, "/proc/self/fdinfo"), 1);
  EXPECT_EQ(linux_compat_procfs_is_dir(&p1, "/proc/sys/kernel"), 1);
  EXPECT_EQ(linux_compat_procfs_is_file(&p1, "/proc/self/status"), 1);
  EXPECT_EQ(linux_compat_procfs_is_file(&p1, "/proc/self/uid_map"), 1);
  EXPECT_EQ(linux_compat_procfs_is_file(&p1, "/proc/self/gid_map"), 1);
  EXPECT_EQ(linux_compat_procfs_is_file(&p1, "/proc/self/setgroups"), 1);
  EXPECT_EQ(linux_compat_procfs_is_file(
                &p1, "/proc/sys/kernel/unprivileged_userns_clone"),
            1);
  EXPECT_EQ(linux_compat_procfs_is_file(&p1, "/proc/sys/user/max_user_namespaces"),
            1);

  /* Read /proc/self/status and check required Chrome/Linux fields */
  static char sbuf[1024];
  for (unsigned i = 0; i < sizeof(sbuf); i++) sbuf[i] = 0;
  uint32_t cur = 0;
  int n = linux_compat_procfs_read(&p1, "/proc/self/status", &cur, sbuf,
                                   (int)sizeof(sbuf) - 1);
  ASSERT(n > 0);
  sbuf[n] = '\0';
  ASSERT(sb_strstr(sbuf, "Uid:\t"));
  ASSERT(sb_strstr(sbuf, "Gid:\t"));
  ASSERT(sb_strstr(sbuf, "CapEff:\t"));
  ASSERT(sb_strstr(sbuf, "NoNewPrivs:\t"));
  ASSERT(sb_strstr(sbuf, "Seccomp:\t"));
  ASSERT(sb_strstr(sbuf, "NSpid:\t"));
  ASSERT(sb_strstr(sbuf, "TracerPid:\t"));
  ASSERT(sb_strstr(sbuf, "Threads:\t"));

  /* Fork into new userns + pidns + netns (Chrome Layer-1 combo!) */
  EXPECT_EQ(linux_ns_on_fork_flags(&p1, &p2,
                                   L_NS_CLONE_NEWUSER | L_NS_CLONE_NEWPID |
                                       L_NS_CLONE_NEWNET),
            0);
  EXPECT_EQ(linux_ns_in_init_userns(&p2), 0);
  EXPECT_EQ(linux_ns_in_root_pidns(&p2), 0);
  EXPECT_EQ(linux_ns_getpid(&p1), s1);   /* root PID ns fast path */
  EXPECT_EQ(linux_ns_gettid(&p1), s1);
  EXPECT_EQ(linux_ns_getpid(&p2), 1);    /* first child in new PID ns is PID 1 */
  EXPECT_EQ(linux_ns_gettid(&p2), 1);    /* lock-free fast path in child PID ns */
  EXPECT_EQ(linux_ns_getpid(&p2), 1);    /* repeated lock-free hit */
  EXPECT_EQ(linux_ns_getppid(&p2), 0);   /* parent outside child PID ns -> 0 */
  ASSERT(linux_ns_net_id(&p2) > 0);      /* isolated network namespace */
  /* Isolated netns MUST block external 8.8.8.8 connect -> -ENETUNREACH! */
  uint32_t ext_ip = (8u) | (8u << 8) | (8u << 16) | (8u << 24);
  EXPECT_EQ(linux_ns_net_check_peer(&p2, 6, 0, ext_ip, 0, 443), -ENETUNREACH);
  /* Loopback 127.0.0.1 bind allowed */
  uint32_t lo_ip = (127u) | (1u << 24);
  EXPECT_EQ(linux_ns_net_check_bind(&p2, 6, 0, lo_ip, 0, 8080), 0);

  /* NEGATIVE: unrelated sibling userns MUST NOT tamper with p2's setgroups/uid_map */
  {
    static struct process p3;
    int s3 = MAX_PROCESSES - 2;
    sb_init_fake_proc(&p3, s3, s3, s1);
    linux_cred_slot_reset(&p3);
    linux_ns_slot_reset(&p3);
    /* Put p3 in a SEPARATE child userns (has full caps in its OWN userns,
       NOT in p2's userns!). */
    EXPECT_EQ(linux_ns_on_fork_flags(&p1, &p3, L_NS_CLONE_NEWUSER), 0);
    /* p3 writes /proc/self/setgroups -> allowed in its own userns */
    EXPECT_EQ(linux_compat_procfs_write(&p3, "/proc/self/setgroups", "deny\n", 5),
              5);
    /* Verify prealloc abort cleans up without leaking slots even over 80 cycles
       (> LINUX_NS_MAX_USER=64). */
    for (int cyc = 0; cyc < 80; cyc++) {
      struct linux_ns_prealloc pa;
      EXPECT_EQ(linux_ns_clone_prepare(&p1,
                                       L_NS_CLONE_NEWUSER | L_NS_CLONE_NEWPID |
                                           L_NS_CLONE_NEWNET,
                                       &pa),
                0);
      linux_ns_clone_abort(&pa);
    }
    /* NEGATIVE: exhaust netns pool via prealloc -> preflight & prepare MUST
       return -ENOSPC (never fail open into parent ns!), then abort frees all. */
    static struct linux_ns_prealloc hold[LINUX_NS_MAX_NET];
    {
      uint8_t *hz = (uint8_t *)hold;
      for (unsigned i = 0; i < sizeof(hold); i++) hz[i] = 0;
    }
    int nhold = 0;
    while (nhold < LINUX_NS_MAX_NET) {
      int rc = linux_ns_clone_prepare(&p1, L_NS_CLONE_NEWNET, &hold[nhold]);
      if (rc == 0) {
        nhold++;
      } else {
        EXPECT_EQ(rc, -ENOSPC);
        break;
      }
    }
    EXPECT_EQ(linux_ns_clone_preflight(&p1, L_NS_CLONE_NEWNET), -ENOSPC);
    for (int i = 0; i < nhold; i++) linux_ns_clone_abort(&hold[i]);
    EXPECT_EQ(linux_ns_clone_preflight(&p1, L_NS_CLONE_NEWNET), 0);

    linux_ns_on_exit(&p3);
    linux_ns_slot_reset(&p3);
    linux_cred_slot_reset(&p3);
  }

  /* Clean exit releases namespace pool references */
  linux_ns_on_exit(&p2);
  linux_ns_slot_reset(&p1);
  linux_ns_slot_reset(&p2);
  EXPECT_EQ(linux_ns_getpid(&p2), s2);   /* slot reset republishes root host PID */
  EXPECT_EQ(linux_ns_gettid(&p2), s2);
  linux_cred_slot_reset(&p1);
  linux_cred_slot_reset(&p2);
  tests_run++;
}

__attribute__((noinline))
static void test_sandbox_seccomp_kernel_and_frame_leak(void) {
  static struct process p1, p2;
  int s1 = MAX_PROCESSES - 4;
  int s2 = MAX_PROCESSES - 3;
  sb_init_fake_proc(&p1, s1, s1, 0);
  sb_init_fake_proc(&p2, s2, s2, s1);

  linux_cred_slot_reset(&p1);
  linux_cred_slot_reset(&p2);
  linux_seccomp_slot_reset(&p1);
  linux_seccomp_slot_reset(&p2);

  int frames_before = frame_free_count();

  /* Install a valid 2-insn filter on p1 (root has CAP_SYS_ADMIN) */
  struct l_sock_filter prog[2] = {
      {L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 0},
      {L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW},
  };
  EXPECT_EQ(linux_seccomp_is_active(&p1), 0);
  EXPECT_EQ(linux_seccomp_fast_allow(&p1, 228), 1);
  EXPECT_EQ(linux_seccomp_install_kernel_filter(
                &p1, prog, 2, L_SECCOMP_FILTER_FLAG_SPEC_ALLOW),
            0);
  EXPECT_EQ(linux_seccomp_is_active(&p1), 1);
  EXPECT_EQ(linux_seccomp_fast_allow(&p1, 228), 1);
  EXPECT_EQ(linux_seccomp_fast_allow(&p1, 24), 1);
  EXPECT_EQ(linux_seccomp_fast_allow(&p1, 512), 0);
  EXPECT_EQ(linux_seccomp_get_mode(&p1), L_SECCOMP_MODE_FILTER);
  EXPECT_EQ((int)linux_seccomp_get_filter_count(&p1), 1);

  /* NEGATIVE: bad BPF program MUST fail verification without leaking frames! */
  struct l_sock_filter bad_prog[2] = {
      {L_BPF_JMP | L_BPF_JA, 0, 0, 0xFFFFFFFFu},
      {L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW},
  };
  EXPECT_EQ(linux_seccomp_install_kernel_filter(&p1, bad_prog, 2, 0), -EINVAL);
  EXPECT_EQ((int)linux_seccomp_get_filter_count(&p1), 1);

  /* Fork inherits filter chain (refcount bumped) */
  linux_seccomp_on_fork(&p1, &p2);
  EXPECT_EQ(linux_seccomp_is_active(&p2), 1);
  EXPECT_EQ(linux_seccomp_fast_allow(&p2, 228), 1);
  EXPECT_EQ((int)linux_seccomp_get_filter_count(&p2), 1);

  /* Stack a second filter on p2: deny nr=24, inspect args on nr=98, allow rest */
  struct l_sock_filter prog2[7] = {
      {L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 0},
      {L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 1, 24},
      {L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ERRNO | EPERM},
      {L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 2, 98},
      {L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 16},
      {L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW},
      {L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW},
  };
  EXPECT_EQ(linux_seccomp_install_kernel_filter(&p2, prog2, 7, 0), 0);
  EXPECT_EQ((int)linux_seccomp_get_filter_count(&p2), 2);
  EXPECT_EQ((int)linux_seccomp_get_filter_count(&p1), 1);
  EXPECT_EQ(linux_seccomp_fast_allow(&p2, 228), 1);
  EXPECT_EQ(linux_seccomp_fast_allow(&p2, 24), 0);  /* denied by stacked filter */
  EXPECT_EQ(linux_seccomp_fast_allow(&p2, 98), 0);  /* arg-inspected: never cached */
  EXPECT_EQ(linux_seccomp_fast_allow(&p1, 24), 1);  /* parent unaffected */

  /* /proc/self/status reflects Seccomp: 2 and Seccomp_filters: 2 */
  static char sbuf[1024];
  for (unsigned i = 0; i < sizeof(sbuf); i++) sbuf[i] = 0;
  uint32_t cur = 0;
  int n = linux_compat_procfs_read(&p2, "/proc/self/status", &cur, sbuf,
                                   (int)sizeof(sbuf) - 1);
  ASSERT(n > 0);
  sbuf[n] = '\0';
  ASSERT(sb_strstr(sbuf, "Seccomp:\t2\n"));
  ASSERT(sb_strstr(sbuf, "Seccomp_filters:\t2\n"));

  /* Exit both tasks and verify ZERO leaked frames! */
  linux_seccomp_on_exit(&p1);
  linux_seccomp_on_exit(&p2);
  EXPECT_EQ(linux_seccomp_is_active(&p1), 0);
  EXPECT_EQ(linux_seccomp_is_active(&p2), 0);
  EXPECT_EQ(frame_free_count(), frames_before);

  /* Strict mode kernel transition */
  EXPECT_EQ(linux_seccomp_set_strict_kernel(&p1), 0);
  EXPECT_EQ(linux_seccomp_get_mode(&p1), L_SECCOMP_MODE_STRICT);
#ifdef __aarch64__
  EXPECT_EQ(linux_seccomp_fast_allow(&p1, 63), 1);
  EXPECT_EQ(linux_seccomp_fast_allow(&p1, 228), 0);
#else
  EXPECT_EQ(linux_seccomp_fast_allow(&p1, 0), 1);
  EXPECT_EQ(linux_seccomp_fast_allow(&p1, 228), 0);
#endif
  /* NEGATIVE: cannot switch from STRICT to FILTER */
  EXPECT_EQ(linux_seccomp_install_kernel_filter(&p1, prog, 2, 0), -EINVAL);

  linux_seccomp_slot_reset(&p1);
  linux_seccomp_slot_reset(&p2);
  linux_cred_slot_reset(&p1);
  linux_cred_slot_reset(&p2);
  EXPECT_EQ(frame_free_count(), frames_before);
  tests_run++;
}

__attribute__((noinline))
static void test_sandbox_mnt_ns_kernel(void) {
  static struct process p1, p2, p3;
  int s1 = MAX_PROCESSES - 4;
  int s2 = MAX_PROCESSES - 3;
  int s3 = MAX_PROCESSES - 2;
  sb_init_fake_proc(&p1, s1, s1, 0);
  sb_init_fake_proc(&p2, s2, s2, s1);
  sb_init_fake_proc(&p3, s3, s3, s2);

  linux_cred_slot_reset(&p1);
  linux_cred_slot_reset(&p2);
  linux_cred_slot_reset(&p3);
  linux_ns_slot_reset(&p1);
  linux_ns_slot_reset(&p2);
  linux_ns_slot_reset(&p3);

  int frames_before = frame_free_count();

  /* Virtual /proc files for bwrap / pressure-vessel */
  EXPECT_EQ(linux_compat_procfs_is_file(&p1, "/proc/sys/kernel/overflowuid"), 1);
  EXPECT_EQ(linux_compat_procfs_is_file(&p1, "/proc/sys/kernel/overflowgid"), 1);
  EXPECT_EQ(linux_compat_procfs_is_file(&p1, "/proc/self/mountinfo"), 1);
  EXPECT_EQ(linux_compat_procfs_is_file(&p1, "/proc/self/ns/mnt"), 1);

  char buf[256];
  uint32_t cur = 0;
  int n = linux_compat_procfs_read(&p1, "/proc/sys/kernel/overflowuid", &cur,
                                   buf, (int)sizeof(buf) - 1);
  EXPECT_EQ(n, 6);
  buf[n] = '\0';
  ASSERT(sb_strstr(buf, "65534\n"));
  EXPECT_EQ(linux_compat_procfs_write(&p1, "/proc/sys/kernel/overflowuid", "1\n",
                                      2),
            -EACCES);

  cur = 0;
  n = linux_compat_procfs_read(&p1, "/proc/sys/kernel/overflowgid", &cur, buf,
                               (int)sizeof(buf) - 1);
  EXPECT_EQ(n, 6);
  buf[n] = '\0';
  ASSERT(sb_strstr(buf, "65534\n"));

  cur = 0;
  n = linux_compat_procfs_read(&p1, "/proc/self/mountinfo", &cur, buf,
                               (int)sizeof(buf) - 1);
  ASSERT(n > 0);
  buf[n] = '\0';
  ASSERT(sb_strstr(buf, " / / "));

  /* Fork into child userns + mnt_ns (CLONE_NEWUSER | CLONE_NEWNS) */
  EXPECT_EQ(linux_ns_on_fork_flags(&p1, &p2,
                                   L_NS_CLONE_NEWUSER | L_NS_CLONE_NEWNS),
            0);
  EXPECT_EQ(linux_ns_in_init_userns(&p2), 0);
  EXPECT_EQ(linux_compat_procfs_is_file(&p2, "/proc/self/mountinfo"), 1);
  EXPECT_EQ(linux_compat_procfs_is_file(&p2, "/proc/self/ns/mnt"), 1);

  cur = 0;
  n = linux_compat_procfs_read(&p2, "/proc/self/mountinfo", &cur, buf,
                               (int)sizeof(buf) - 1);
  ASSERT(n > 0);
  buf[n] = '\0';
  ASSERT(sb_strstr(buf, " / / "));

  /* Nested userns inherits parent setgroups=deny (fixes bwrap 2nd unshare) */
  EXPECT_EQ(linux_compat_procfs_write(&p2, "/proc/self/setgroups", "deny\n", 5),
            5);
  EXPECT_EQ(linux_ns_setgroups_denied(&p2), 1);
  EXPECT_EQ(linux_ns_on_fork_flags(&p2, &p3, L_NS_CLONE_NEWUSER), 0);
  EXPECT_EQ(linux_ns_setgroups_denied(&p3), 1);
  linux_ns_on_exit(&p3);

  /* Prealloc + abort for CLONE_NEWNS must leak zero backing frames */
  struct linux_ns_prealloc pa;
  EXPECT_EQ(linux_ns_clone_prepare(&p1, L_NS_CLONE_NEWNS, &pa), 0);
  linux_ns_clone_abort(&pa);

  linux_ns_on_exit(&p2);
  linux_ns_slot_reset(&p1);
  linux_ns_slot_reset(&p2);
  linux_ns_slot_reset(&p3);
  linux_cred_slot_reset(&p1);
  linux_cred_slot_reset(&p2);
  linux_cred_slot_reset(&p3);
  EXPECT_EQ(frame_free_count(), frames_before);

  /* /proc/self/fd/<N>/<subpath> kernel resolver with a real PCB fd table */
  int rpid = process_create();
  ASSERT(rpid > 0);
  struct process *rp = process_get_pcb(rpid);
  ASSERT(rp != 0);
  rp->is_kernel_process = 1;
  rp->abi_flags |= PROC_FLAG_LINUX_ABI;
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, rpid);
  linux_ns_slot_reset(rp);

  int dfd = file_open(rp, "/proc/sys/kernel", 0);
  ASSERT(dfd >= 0);
  char fdsub[128];
  int sn = 0;
  const char *pfx = "/proc/self/fd/";
  while (*pfx) fdsub[sn++] = *pfx++;
  int tmpv = dfd;
  char dig[16];
  int dn = 0;
  if (tmpv == 0) dig[dn++] = '0';
  while (tmpv > 0) { dig[dn++] = (char)('0' + (tmpv % 10)); tmpv /= 10; }
  while (dn > 0) fdsub[sn++] = dig[--dn];
  const char *sfx = "/overflowuid";
  while (*sfx) fdsub[sn++] = *sfx++;
  fdsub[sn] = '\0';

  char exp[VFS_PATH_MAX];
  int expanded = 0;
  EXPECT_EQ(linux_ns_resolve_fd_subpath_base(rp, L_AT_FDCWD, fdsub, exp,
                                             sizeof(exp), &expanded),
            0);
  EXPECT_EQ(expanded, 1);
  ASSERT(sb_strstr(exp, "/proc/sys/kernel/overflowuid"));
  file_close(rp, dfd);

  /* /proc/{self,<pid>}/{root,cwd}[/<subpath>] magic link kernel resolution */
  {
    int cpid = process_create();
    ASSERT(cpid > 0);
    struct process *cp = process_get_pcb(cpid);
    ASSERT(cp != 0);
    cp->is_kernel_process = 1;
    cp->abi_flags |= PROC_FLAG_LINUX_ABI;
    linux_ns_slot_reset(cp);
    const char *rcwd = "/tmp/sub";
    for (int i = 0; rcwd[i]; i++) rp->cwd[i] = rcwd[i];
    rp->cwd[8] = '\0';
    const char *ccwd = "/usr/bin";
    for (int i = 0; ccwd[i]; i++) cp->cwd[i] = ccwd[i];
    cp->cwd[8] = '\0';

    /* Bare /proc/self/root: follow=1 -> "/", follow=0 -> stays unexpanded */
    expanded = 0;
    EXPECT_EQ(linux_ns_resolve_fd_subpath_base_ex(rp, L_AT_FDCWD,
                                                  "/proc/self/root", 1, exp,
                                                  sizeof(exp), &expanded),
              0);
    EXPECT_EQ(expanded, 1);
    EXPECT_EQ(exp[0], '/');
    EXPECT_EQ(exp[1], '\0');

    expanded = 0;
    EXPECT_EQ(linux_ns_resolve_fd_subpath_base_ex(rp, L_AT_FDCWD,
                                                  "/proc/self/root", 0, exp,
                                                  sizeof(exp), &expanded),
              0);
    EXPECT_EQ(expanded, 0);
    ASSERT(sb_strstr(exp, "/proc/self/root"));

    /* Trailing slash or subpath ALWAYS follows even with follow=0 */
    expanded = 0;
    EXPECT_EQ(linux_ns_resolve_fd_subpath_base_ex(rp, L_AT_FDCWD,
                                                  "/proc/self/root/", 0, exp,
                                                  sizeof(exp), &expanded),
              0);
    EXPECT_EQ(expanded, 1);
    EXPECT_EQ(exp[0], '/');
    EXPECT_EQ(exp[1], '\0');

    expanded = 0;
    EXPECT_EQ(linux_ns_resolve_fd_subpath_base_ex(
                  rp, L_AT_FDCWD, "/proc/self/root/etc/os-release", 0, exp,
                  sizeof(exp), &expanded),
              0);
    EXPECT_EQ(expanded, 1);
    ASSERT(sb_strstr(exp, "/etc/os-release"));

    /* /proc/self/cwd/../var resolves relative to rp->cwd before .. collapse */
    expanded = 0;
    EXPECT_EQ(linux_ns_resolve_fd_subpath_base_ex(rp, L_AT_FDCWD,
                                                  "/proc/self/cwd/../var", 1,
                                                  exp, sizeof(exp), &expanded),
              0);
    EXPECT_EQ(expanded, 1);
    ASSERT(sb_strstr(exp, "/tmp/var"));

    /* /proc/<child_pid>/cwd/gcc resolves target child's cwd */
    char psub[64];
    int pn = 0;
    const char *pp = "/proc/";
    while (*pp) psub[pn++] = *pp++;
    int pv = cpid;
    char pdig[16];
    int pd = 0;
    while (pv > 0) { pdig[pd++] = (char)('0' + (pv % 10)); pv /= 10; }
    while (pd > 0) psub[pn++] = pdig[--pd];
    const char *ps = "/cwd/gcc";
    while (*ps) psub[pn++] = *ps++;
    psub[pn] = '\0';
    expanded = 0;
    EXPECT_EQ(linux_ns_resolve_fd_subpath_base_ex(rp, L_AT_FDCWD, psub, 1, exp,
                                                  sizeof(exp), &expanded),
              0);
    EXPECT_EQ(expanded, 1);
    ASSERT(sb_strstr(exp, "/usr/bin/gcc"));

    /* Nonexistent PID -> -ENOENT when followed */
    EXPECT_EQ(linux_ns_resolve_fd_subpath_base_ex(rp, L_AT_FDCWD,
                                                  "/proc/99991/root", 1, exp,
                                                  sizeof(exp), &expanded),
              -ENOENT);

    /* Open /proc/self/ns/{user,pid,net,mnt} and lstat /proc/self/root */
    int nsfd = file_open(rp, "/proc/self/ns/mnt", 0);
    ASSERT(nsfd >= 0);
    file_close(rp, nsfd);
    int rootfd = file_open(rp, "/", 0x10000 /* O_DIRECTORY */);
    ASSERT(rootfd >= 0);
    file_close(rp, rootfd);

    struct k_stat lst;
    int lerr = 0;
    EXPECT_EQ(file_stat_path_ex(rp, "/proc/self/root", 0, &lst, &lerr), 0);
    EXPECT_EQ((int)(lst.st_mode & 0170000), 0120000); /* S_IFLNK */

    /* Readlink target for self root is "/" */
    char rtgt[64];
    EXPECT_EQ(linux_ns_proc_root_target(rp, rp, rtgt, sizeof(rtgt)), 0);
    EXPECT_EQ(rtgt[0], '/');
    EXPECT_EQ(rtgt[1], '\0');

    /* Fork cp into isolated CLONE_NEWNS + CLONE_NEWPID and verify /proc/1/root */
    EXPECT_EQ(linux_ns_on_fork_flags(rp, cp,
                                     L_NS_CLONE_NEWNS | L_NS_CLONE_NEWPID),
              0);
    EXPECT_EQ(linux_ns_resolve_path_ex(cp, L_AT_FDCWD, "/proc/1/root", 1, exp,
                                       sizeof(exp)),
              0);
    EXPECT_EQ(exp[0], '/');
    EXPECT_EQ(exp[1], '\0');

    linux_ns_on_exit(cp);
    linux_ns_slot_reset(cp);
    cp->state = PROC_STATE_FREE;
  }

  /* O_PATH flag masking (O_RDWR|O_DIRECTORY|O_CLOEXEC|O_PATH on tmpfs & ext2) */
  {
    int op_k = l_open_flags_to_kernel(2 /* O_RDWR */ | 0x40 /* O_CREAT */ |
                                      0x200 /* O_TRUNC */ | L_O_DIRECTORY |
                                      L_O_CLOEXEC | L_O_PATH);
    EXPECT_EQ(op_k & 3, 0);
    EXPECT_EQ(op_k & (0x40 | 0x200), 0);
    ASSERT((op_k & L_O_PATH) != 0);
    ASSERT((op_k & 0x10000 /* kernel O_DIRECTORY */) != 0);
    ASSERT((op_k & L_O_CLOEXEC) != 0);

    (void)tmpfs_mkdir("/tmp/.sb_opath_d", 0755);
    (void)tmpfs_symlink("/tmp/.sb_opath_d", "/tmp/.sb_opath_l");
    int tdir_fd = file_open(rp, "/tmp/.sb_opath_d", op_k & ~L_O_CLOEXEC);
    ASSERT(tdir_fd >= 0);
    struct k_stat st;
    int serr = 0;
    EXPECT_EQ(file_stat_fd(rp, tdir_fd, &st, &serr), 0);
    EXPECT_EQ((int)(st.st_mode & 0170000), 0040000);
    uint8_t dbuf[64];
    EXPECT_EQ(file_getdents64(rp, tdir_fd, dbuf, sizeof(dbuf)), -EBADF);
    EXPECT_EQ(file_read(rp, tdir_fd, dbuf, 8, 0), -EBADF);
    file_close(rp, tdir_fd);

    int op_lnk = l_open_flags_to_kernel(2 | L_O_NOFOLLOW | L_O_PATH);
    int tlnk_fd = file_open(rp, "/tmp/.sb_opath_l", op_lnk & ~L_O_CLOEXEC);
    ASSERT(tlnk_fd >= 0);
    EXPECT_EQ(file_stat_fd(rp, tlnk_fd, &st, &serr), 0);
    EXPECT_EQ((int)(st.st_mode & 0170000), 0120000);
    file_close(rp, tlnk_fd);

    int rdir_fd = file_open(rp, "/", op_k & ~L_O_CLOEXEC);
    ASSERT(rdir_fd >= 0);
    EXPECT_EQ(file_stat_fd(rp, rdir_fd, &st, &serr), 0);
    EXPECT_EQ((int)(st.st_mode & 0170000), 0040000);
    EXPECT_EQ(file_getdents64(rp, rdir_fd, dbuf, sizeof(dbuf)), -EBADF);
    file_close(rp, rdir_fd);

    (void)tmpfs_unlink("/tmp/.sb_opath_l");
    (void)tmpfs_rmdir("/tmp/.sb_opath_d");
  }

  /* Mount-anchor propagation across pivot_root + overlapping binds (srt-bwrap
   * /oldroot + openat(oldroot_fd, ...) + readlink(/proc/self/fd/N)). */
  {
    int mpid = process_create();
    ASSERT(mpid > 0);
    struct process *mp = process_get_pcb(mpid);
    ASSERT(mp != 0);
    mp->is_kernel_process = 1;
    mp->abi_flags |= PROC_FLAG_LINUX_ABI;
    linux_ns_slot_reset(mp);
    EXPECT_EQ(linux_ns_on_fork_flags(rp, mp, L_NS_CLONE_NEWNS), 0);

    (void)tmpfs_mkdir("/tmp/.sb_mnt_host", 0755);
    (void)tmpfs_mkdir("/tmp/.sb_mnt_host/sub", 0755);

    EXPECT_EQ(linux_ns_mnt_mount_k(mp, "tmpfs", "/tmp/.sb_nr", "tmpfs", 0), 0);
    EXPECT_EQ(linux_ns_mnt_mount_k(mp, "/tmp/.sb_mnt_host",
                                   "/tmp/.sb_nr/run/host/home", "",
                                   L_MS_BIND | L_MS_REC),
              0);
    EXPECT_EQ(linux_ns_mnt_mount_k(mp, "/tmp/.sb_mnt_host", "/tmp/.sb_nr/home",
                                   "", L_MS_BIND | L_MS_REC),
              0);
    EXPECT_EQ(linux_ns_mnt_pivot_k(mp, "/tmp/.sb_nr", "/tmp/.sb_nr/oldroot"),
              0);

    char hbuf[VFS_PATH_MAX];
    char mrel[VFS_PATH_MAX];
    char rbuf[VFS_PATH_MAX];
    uint32_t old_mid = 0, sub_mid = 0;

    EXPECT_EQ(linux_ns_resolve_path_mnt(mp, L_AT_FDCWD, "/oldroot", 1, hbuf,
                                        sizeof(hbuf), &old_mid, mrel,
                                        sizeof(mrel)),
              0);
    EXPECT_EQ(hbuf[0], '/');
    EXPECT_EQ(hbuf[1], '\0');
    ASSERT(old_mid != 0);

    int oldfd = file_open(mp, hbuf, L_O_PATH | 0x10000 /* O_DIRECTORY */);
    ASSERT(oldfd >= 0);
    EXPECT_EQ(file_set_mnt_anchor(mp, oldfd, old_mid, mrel), 0);
    EXPECT_EQ(linux_ns_fd_readlink_path(mp, mp, oldfd, rbuf, sizeof(rbuf)), 0);
    ASSERT(sb_strstr(rbuf, "/oldroot"));
    EXPECT_EQ(rbuf[8], '\0');

    EXPECT_EQ(linux_ns_resolve_path_mnt(mp, oldfd, "tmp/.sb_mnt_host/sub", 1,
                                        hbuf, sizeof(hbuf), &sub_mid, mrel,
                                        sizeof(mrel)),
              0);
    ASSERT(sub_mid != 0);
    ASSERT(sub_mid != old_mid); /* crossed onto /oldroot/tmp mount */
    ASSERT(sb_strstr(hbuf, "/tmp/.sb_mnt_host/sub"));

    uint32_t bind_mid = 0;
    char bind_rel[VFS_PATH_MAX];
    EXPECT_EQ(linux_ns_resolve_path_mnt(mp, L_AT_FDCWD, "/run/host/home/sub", 1,
                                        hbuf, sizeof(hbuf), &bind_mid, bind_rel,
                                        sizeof(bind_rel)),
              0);
    ASSERT(bind_mid != 0);
    ASSERT(bind_mid != sub_mid);

    int subfd = file_open(mp, hbuf, L_O_PATH | 0x10000);
    ASSERT(subfd >= 0);
    EXPECT_EQ(file_set_mnt_anchor(mp, subfd, sub_mid, mrel), 0);
    EXPECT_EQ(linux_ns_fd_readlink_path(mp, mp, subfd, rbuf, sizeof(rbuf)), 0);
    ASSERT(sb_strstr(rbuf, "/oldroot/tmp/.sb_mnt_host/sub"));

    int dupfd = file_reopen_fd(mp, subfd, 0, 0);
    ASSERT(dupfd >= 0);
    EXPECT_EQ(linux_ns_fd_readlink_path(mp, mp, dupfd, rbuf, sizeof(rbuf)), 0);
    ASSERT(sb_strstr(rbuf, "/oldroot/tmp/.sb_mnt_host/sub"));

    /* /proc/self/fd/<oldfd>/tmp/.sb_mnt_host/sub resolves via oldfd anchor */
    char psub[128];
    int pn = 0;
    const char *pp = "/proc/self/fd/";
    while (*pp) psub[pn++] = *pp++;
    int ov = oldfd;
    char od[16];
    int odn = 0;
    if (ov == 0) od[odn++] = '0';
    while (ov > 0) { od[odn++] = (char)('0' + (ov % 10)); ov /= 10; }
    while (odn > 0) psub[pn++] = od[--odn];
    const char *ps = "/tmp/.sb_mnt_host/sub";
    while (*ps) psub[pn++] = *ps++;
    psub[pn] = '\0';

    uint32_t proc_mid = 0;
    EXPECT_EQ(linux_ns_resolve_path_mnt(mp, L_AT_FDCWD, psub, 1, hbuf,
                                        sizeof(hbuf), &proc_mid, mrel,
                                        sizeof(mrel)),
              0);
    EXPECT_EQ(proc_mid, sub_mid);
    ASSERT(sb_strstr(hbuf, "/tmp/.sb_mnt_host/sub"));

    file_close(mp, dupfd);
    file_close(mp, subfd);
    file_close(mp, oldfd);
    (void)tmpfs_rmdir("/tmp/.sb_mnt_host/sub");
    (void)tmpfs_rmdir("/tmp/.sb_mnt_host");
    linux_ns_on_exit(mp);
    linux_ns_slot_reset(mp);
    mp->state = PROC_STATE_FREE;
  }

  /* /proc/sys/fs/mount-max + >300 (400) mount-ns scale + pivot + umount */
  {
    int mfd = file_open(rp, "/proc/sys/fs/mount-max", 0);
    ASSERT(mfd >= 0);
    char mbuf[32];
    int mr = file_read(rp, mfd, mbuf, sizeof(mbuf) - 1, 0);
    ASSERT(mr > 0);
    mbuf[mr] = '\0';
    ASSERT(sb_strstr(mbuf, "100000"));
    file_close(rp, mfd);

    int spid = process_create();
    ASSERT(spid > 0);
    struct process *sp = process_get_pcb(spid);
    ASSERT(sp != 0);
    sp->is_kernel_process = 1;
    sp->abi_flags |= PROC_FLAG_LINUX_ABI;
    linux_ns_slot_reset(sp);
    EXPECT_EQ(linux_ns_on_fork_flags(rp, sp, L_NS_CLONE_NEWNS), 0);

    (void)tmpfs_mkdir("/tmp/.sb_scale_src", 0755);
    EXPECT_EQ(linux_ns_mnt_mount_k(sp, "tmpfs", "/tmp/.sb_sn", "tmpfs", 0), 0);
    for (int i = 0; i < 400; i++) {
      char dst[96];
      int dn = 0;
      const char *dp = "/tmp/.sb_sn/m_";
      while (*dp) dst[dn++] = *dp++;
      int v = i;
      char dg[16];
      int dgn = 0;
      if (v == 0) dg[dgn++] = '0';
      while (v > 0) { dg[dgn++] = (char)('0' + (v % 10)); v /= 10; }
      while (dgn > 0) dst[dn++] = dg[--dgn];
      dst[dn] = '\0';
      EXPECT_EQ(linux_ns_mnt_mount_k(sp, "/tmp/.sb_scale_src", dst, "",
                                     L_MS_BIND),
                0);
    }
    EXPECT_EQ(linux_ns_mnt_pivot_k(sp, "/tmp/.sb_sn", "/tmp/.sb_sn/oldroot"),
              0);
    char shbuf[VFS_PATH_MAX], srel[VFS_PATH_MAX];
    uint32_t smid = 0;
    EXPECT_EQ(linux_ns_resolve_path_mnt(sp, L_AT_FDCWD, "/m_399", 1, shbuf,
                                        sizeof(shbuf), &smid, srel,
                                        sizeof(srel)),
              0);
    ASSERT(smid != 0);
    ASSERT(sb_strstr(shbuf, "/tmp/.sb_scale_src"));
    EXPECT_EQ(linux_ns_mnt_umount_k(sp, "/oldroot", L_MNT_DETACH), 0);
    EXPECT_EQ(linux_ns_resolve_path_mnt(sp, L_AT_FDCWD, "/m_399", 1, shbuf,
                                        sizeof(shbuf), &smid, srel,
                                        sizeof(srel)),
              0);
    ASSERT(sb_strstr(shbuf, "/tmp/.sb_scale_src"));

    (void)tmpfs_rmdir("/tmp/.sb_scale_src");
    linux_ns_on_exit(sp);
    linux_ns_slot_reset(sp);
    sp->state = PROC_STATE_FREE;
  }

  /* O_PATH on TMPFS_T_SOCK (bwrap --bind on /run/user/1000/pulse/native) */
  {
    char sockp[64] = "/tmp/.sb_pulse_sock";
    EXPECT_EQ(tmpfs_mksock(sockp, 0666), 0);
    EXPECT_EQ(file_open(rp, "/tmp/.sb_pulse_sock", 0), -ENXIO);
    EXPECT_EQ(file_open(rp, "/tmp/.sb_pulse_sock", L_O_PATH | 0x10000),
              -ENOTDIR);

    int sfd = file_open(rp, "/tmp/.sb_pulse_sock", L_O_PATH);
    ASSERT(sfd >= 0);
    struct k_stat st;
    int serr = 0;
    EXPECT_EQ(file_stat_fd(rp, sfd, &st, &serr), 0);
    EXPECT_EQ((int)(st.st_mode & 0170000), 0140000); /* K_S_IFSOCK */
    uint8_t sbuf[8];
    EXPECT_EQ(file_read(rp, sfd, sbuf, sizeof(sbuf), 0), -EBADF);
    EXPECT_EQ(file_write(rp, sfd, sbuf, sizeof(sbuf), 0), -EBADF);
    EXPECT_EQ(file_getdents64(rp, sfd, sbuf, sizeof(sbuf)), -EBADF);

    EXPECT_EQ(file_reopen_fd(rp, sfd, 0, 0), -ENXIO);
    int srfd = file_reopen_fd(rp, sfd, L_O_PATH, 0);
    ASSERT(srfd >= 0);
    EXPECT_EQ(file_stat_fd(rp, srfd, &st, &serr), 0);
    EXPECT_EQ((int)(st.st_mode & 0170000), 0140000);
    file_close(rp, srfd);
    file_close(rp, sfd);
    tmpfs_unmksock(sockp);
  }

  /* pv-adverb PT_INTERP / trailing symlink -> /run/host/... across mount ns */
  {
    int ypid = process_create();
    ASSERT(ypid > 0);
    struct process *yp = process_get_pcb(ypid);
    ASSERT(yp != 0);
    yp->is_kernel_process = 1;
    yp->abi_flags |= PROC_FLAG_LINUX_ABI;
    linux_ns_slot_reset(yp);
    EXPECT_EQ(linux_ns_on_fork_flags(rp, yp, L_NS_CLONE_NEWNS), 0);

    (void)tmpfs_mkdir("/tmp/.sb_sy_host", 0755);
    (void)tmpfs_mkdir("/tmp/.sb_sy_host/usr", 0755);
    (void)tmpfs_mkdir("/tmp/.sb_sy_host/usr/lib", 0755);
    (void)tmpfs_mkdir("/tmp/.sb_sy_host/usr/lib64", 0755);
    int rfd = file_open(yp, "/tmp/.sb_sy_host/usr/lib/ld.so",
                        0x40 /* O_CREAT */ | 2 /* O_RDWR */);
    ASSERT(rfd >= 0);
    file_close(yp, rfd);
    EXPECT_EQ(tmpfs_symlink("usr/lib64", "/tmp/.sb_sy_host/lib64"), 0);
    EXPECT_EQ(tmpfs_symlink("../lib/ld.so",
                            "/tmp/.sb_sy_host/usr/lib64/ld-linux-x86-64.so.2"),
              0);

    (void)tmpfs_mkdir("/tmp/.sb_sy_ctr", 0755);
    (void)tmpfs_mkdir("/tmp/.sb_sy_ctr/lib64", 0755);
    EXPECT_EQ(tmpfs_symlink("/run/host/lib64/ld-linux-x86-64.so.2",
                            "/tmp/.sb_sy_ctr/lib64/ld-linux-x86-64.so.2"),
              0);
    EXPECT_EQ(tmpfs_symlink("/usr/loop_b", "/tmp/.sb_sy_ctr/loop_a"), 0);
    EXPECT_EQ(tmpfs_symlink("/usr/loop_a", "/tmp/.sb_sy_ctr/loop_b"), 0);

    EXPECT_EQ(linux_ns_mnt_mount_k(yp, "tmpfs", "/tmp/.sb_sy_nr", "tmpfs", 0),
              0);
    char nr_host[VFS_PATH_MAX];
    EXPECT_EQ(linux_ns_resolve_path_ex(yp, L_AT_FDCWD, "/tmp/.sb_sy_nr", 0,
                                       nr_host, sizeof(nr_host)),
              0);
    /* Create /lib64 -> usr/lib64 inside the newroot tmpfs backing dir. */
    char nr_lib64[VFS_PATH_MAX];
    int nli = 0;
    for (int i = 0; nr_host[i]; i++) nr_lib64[nli++] = nr_host[i];
    const char *lsuf = "/lib64";
    while (*lsuf) nr_lib64[nli++] = *lsuf++;
    nr_lib64[nli] = '\0';
    EXPECT_EQ(tmpfs_symlink("usr/lib64", nr_lib64), 0);

    EXPECT_EQ(linux_ns_mnt_mount_k(yp, "/tmp/.sb_sy_host",
                                   "/tmp/.sb_sy_nr/run/host", "",
                                   L_MS_BIND | L_MS_REC),
              0);
    EXPECT_EQ(linux_ns_mnt_mount_k(yp, "/tmp/.sb_sy_ctr", "/tmp/.sb_sy_nr/usr",
                                   "", L_MS_BIND | L_MS_REC),
              0);
    EXPECT_EQ(linux_ns_mnt_pivot_k(yp, "/tmp/.sb_sy_nr",
                                   "/tmp/.sb_sy_nr/oldroot"),
              0);
    EXPECT_EQ(linux_ns_mnt_umount_k(yp, "/oldroot", L_MNT_DETACH), 0);

    char outp[VFS_PATH_MAX];
    /* Follow symlinks: /lib64/ld.so -> /usr/lib64/ld.so ->
       /run/host/lib64/ld.so -> /run/host/usr/lib64/ld.so ->
       /run/host/usr/lib/ld.so -> /tmp/.sb_sy_host/usr/lib/ld.so */
    EXPECT_EQ(linux_ns_resolve_path_ex(yp, L_AT_FDCWD,
                                       "/lib64/ld-linux-x86-64.so.2",
                                       LNS_FOLLOW_SYMLINKS, outp, sizeof(outp)),
              0);
    ASSERT(sb_strstr(outp, "/tmp/.sb_sy_host/usr/lib/ld.so"));

    /* Nofollow keeps intermediate symlinks followed (/lib64 -> /usr/lib64)
       while stopping at the trailing symlink itself. */
    EXPECT_EQ(linux_ns_resolve_path_ex(yp, L_AT_FDCWD,
                                       "/lib64/ld-linux-x86-64.so.2", 0, outp,
                                       sizeof(outp)),
              0);
    ASSERT(sb_strstr(outp, "/tmp/.sb_sy_ctr/lib64/ld-linux-x86-64.so.2"));

    /* Symlink loop across container mounts returns -ELOOP. */
    EXPECT_EQ(linux_ns_resolve_path_ex(yp, L_AT_FDCWD, "/usr/loop_a",
                                       LNS_FOLLOW_SYMLINKS, outp, sizeof(outp)),
              -ELOOP);

    (void)tmpfs_unlink(nr_lib64);
    (void)tmpfs_unlink("/tmp/.sb_sy_ctr/loop_b");
    (void)tmpfs_unlink("/tmp/.sb_sy_ctr/loop_a");
    (void)tmpfs_unlink("/tmp/.sb_sy_ctr/lib64/ld-linux-x86-64.so.2");
    (void)tmpfs_rmdir("/tmp/.sb_sy_ctr/lib64");
    (void)tmpfs_rmdir("/tmp/.sb_sy_ctr");
    (void)tmpfs_unlink("/tmp/.sb_sy_host/usr/lib64/ld-linux-x86-64.so.2");
    (void)tmpfs_unlink("/tmp/.sb_sy_host/lib64");
    (void)tmpfs_unlink("/tmp/.sb_sy_host/usr/lib/ld.so");
    (void)tmpfs_rmdir("/tmp/.sb_sy_host/usr/lib64");
    (void)tmpfs_rmdir("/tmp/.sb_sy_host/usr/lib");
    (void)tmpfs_rmdir("/tmp/.sb_sy_host/usr");
    (void)tmpfs_rmdir("/tmp/.sb_sy_host");
    linux_ns_on_exit(yp);
    linux_ns_slot_reset(yp);
    yp->state = PROC_STATE_FREE;
  }

  set_current_process_pid(0, old_pid);
  linux_ns_on_exit(rp);
  linux_ns_slot_reset(rp);
  rp->state = PROC_STATE_FREE;
  tests_run++;
}

__attribute__((noinline))
static void test_sandbox_fifo_kernel(void) {
  int old_pid = cpu_current_pids[0];
  int pid1 = process_create();
  int pid2 = process_create();
  ASSERT(pid1 > 0 && pid2 > 0);
  struct process *p1 = process_get_pcb(pid1);
  struct process *p2 = process_get_pcb(pid2);
  ASSERT(p1 != 0 && p2 != 0);
  p1->is_kernel_process = 1;
  p2->is_kernel_process = 1;
  p1->state = PROC_STATE_RUNNING;
  p2->state = PROC_STATE_RUNNING;
  p1->abi_flags |= PROC_FLAG_LINUX_ABI;
  p2->abi_flags |= PROC_FLAG_LINUX_ABI;
  linux_ns_slot_reset(p1);
  linux_ns_slot_reset(p2);
  set_current_process_pid(0, pid1);

  uint64_t frames_before = frame_free_count();
  (void)tmpfs_mkdir("/tmp/.sb_fifo_test", 0755);
  EXPECT_EQ(vfs_mknod("/tmp/.sb_fifo_test/steam.pipe", L_S_IFIFO | 0600), 0);
  EXPECT_EQ(vfs_mknod("/tmp/.sb_fifo_test/steam.pipe", L_S_IFIFO | 0600),
            -EEXIST);

  struct k_stat st;
  int err = 0;
  EXPECT_EQ(file_stat_path(p1, "/tmp/.sb_fifo_test/steam.pipe", &st, &err), 0);
  EXPECT_EQ((int)(st.st_mode & 0170000), (int)K_S_IFIFO);

  /* O_PATH + O_DIRECTORY -> -ENOTDIR; O_PATH succeeds for fstat/bwrap bind. */
  EXPECT_EQ(file_open(p1, "/tmp/.sb_fifo_test/steam.pipe", L_O_PATH | 0x10000),
            -ENOTDIR);
  int opfd = file_open(p1, "/tmp/.sb_fifo_test/steam.pipe", L_O_PATH);
  ASSERT(opfd >= 0);
  EXPECT_EQ(file_stat_fd(p1, opfd, &st, &err), 0);
  EXPECT_EQ((int)(st.st_mode & 0170000), (int)K_S_IFIFO);

  /* Steam handshake: O_WRONLY|O_NONBLOCK before any reader -> -ENXIO. */
  EXPECT_EQ(file_open(p2, "/tmp/.sb_fifo_test/steam.pipe",
                      1 | K_O_NONBLOCK),
            -ENXIO);
  EXPECT_EQ(file_reopen_fd(p1, opfd, 1 | K_O_NONBLOCK, 0), -ENXIO);

  /* Reader opens O_RDONLY|O_NONBLOCK: no POLLHUP yet before any writer, EOF=0 on read. */
  int rfd = file_open(p1, "/tmp/.sb_fifo_test/steam.pipe", 0 | K_O_NONBLOCK);
  ASSERT(rfd >= 0);
  EXPECT_EQ(file_fd_type(p1, rfd), (int)FILE_TYPE_FIFO);
  EXPECT_EQ(file_stat_fd(p1, rfd, &st, &err), 0);
  EXPECT_EQ((int)(st.st_mode & 0170000), (int)K_S_IFIFO);
  int serr = 0;
  EXPECT_EQ(file_seek(p1, rfd, 0, 1, &serr), (int64_t)-1);
  EXPECT_EQ(serr, ESPIPE);

  struct k_pollfd pfd = {rfd, K_POLLIN, 0};
  EXPECT_EQ(file_poll(p1, &pfd, 1, 0), 0);
  EXPECT_EQ(pfd.revents, 0);
  char buf[64];
  EXPECT_EQ(file_read(p1, rfd, buf, sizeof(buf), 0), 0);

  /* Second process opens O_WRONLY|O_NONBLOCK -> succeeds and sends cmdline. */
  int wfd = file_reopen_fd(p1, opfd, 1 | K_O_NONBLOCK, 0);
  ASSERT(wfd >= 0);
  EXPECT_EQ(file_read(p1, rfd, buf, sizeof(buf), 0), -EAGAIN);
  const char msg[] = "'steamrt64/steam' '-noreactlogin'\n";
  EXPECT_EQ(file_write(p1, wfd, msg, (int)(sizeof(msg) - 1), 0),
            (int)(sizeof(msg) - 1));
  pfd.revents = 0;
  EXPECT_EQ(file_poll(p1, &pfd, 1, 0), 1);
  EXPECT_EQ((int)pfd.revents, K_POLLIN);
  for (int i = 0; i < (int)sizeof(buf); i++) buf[i] = 0;
  EXPECT_EQ(file_read(p1, rfd, buf, sizeof(buf), 0), (int)(sizeof(msg) - 1));
  for (int i = 0; i < (int)(sizeof(msg) - 1); i++) EXPECT_EQ(buf[i], msg[i]);

  /* dup keeps writer open; closing last writer yields POLLHUP + EOF=0. */
  int wdup = file_dup(p1, wfd);
  ASSERT(wdup >= 0);
  file_close(p1, wfd);
  EXPECT_EQ(file_read(p1, rfd, buf, sizeof(buf), 0), -EAGAIN);
  file_close(p1, wdup);
  pfd.revents = 0;
  EXPECT_EQ(file_poll(p1, &pfd, 1, 0), 1);
  EXPECT_EQ((pfd.revents & K_POLLHUP) != 0, 1);
  EXPECT_EQ(file_read(p1, rfd, buf, sizeof(buf), 0), 0);

  /* Closing last reader makes O_WRONLY|O_NONBLOCK return -ENXIO again. */
  file_close(p1, rfd);
  file_close(p1, opfd);
  EXPECT_EQ(file_open(p2, "/tmp/.sb_fifo_test/steam.pipe",
                      1 | K_O_NONBLOCK),
            -ENXIO);

  /* O_RDWR opens immediately, supports both write and read, and unlink-while-open survives. */
  int rwfd = file_open(p1, "/tmp/.sb_fifo_test/steam.pipe", 2 | K_O_NONBLOCK);
  ASSERT(rwfd >= 0);
  EXPECT_EQ(file_write(p1, rwfd, "ABCD", 4, 0), 4);
  EXPECT_EQ(vfs_unlink("/tmp/.sb_fifo_test/steam.pipe"), 0);
  int rfd2 = file_reopen_fd(p1, rwfd, 0 | K_O_NONBLOCK, 0);
  ASSERT(rfd2 >= 0);
  EXPECT_EQ(file_read(p1, rfd2, buf, 4, 0), 4);
  EXPECT_EQ(buf[0], 'A');
  EXPECT_EQ(buf[3], 'D');
  file_close(p1, rfd2);
  file_close(p1, rwfd);

  /* Recreating same path yields a fresh FIFO instance. */
  EXPECT_EQ(vfs_mknod("/tmp/.sb_fifo_test/steam.pipe", L_S_IFIFO | 0600), 0);
  EXPECT_EQ(file_open(p2, "/tmp/.sb_fifo_test/steam.pipe",
                      1 | K_O_NONBLOCK),
            -ENXIO);
  EXPECT_EQ(vfs_unlink("/tmp/.sb_fifo_test/steam.pipe"), 0);
  (void)tmpfs_rmdir("/tmp/.sb_fifo_test");

  EXPECT_EQ(frame_free_count(), frames_before);
  set_current_process_pid(0, old_pid);
  linux_ns_on_exit(p1);
  linux_ns_on_exit(p2);
  linux_ns_slot_reset(p1);
  linux_ns_slot_reset(p2);
  p1->state = PROC_STATE_FREE;
  p2->state = PROC_STATE_FREE;
  tests_run++;
}

__attribute__((noinline))
static void test_sandbox_proc_exe_kernel(void) {
  extern void set_exe_path(struct process *p, const char *path);
  int old_pid = cpu_current_pids[0];
  int rpid = process_create();
  int cpid = process_create();
  ASSERT(rpid > 0 && cpid > 0);
  struct process *rp = process_get_pcb(rpid);
  struct process *cp = process_get_pcb(cpid);
  ASSERT(rp && cp);
  rp->is_kernel_process = 1;
  cp->is_kernel_process = 1;
  rp->state = PROC_STATE_RUNNING;
  cp->state = PROC_STATE_RUNNING;
  cp->parent_pid = rpid;
  rp->abi_flags |= PROC_FLAG_LINUX_ABI;
  cp->abi_flags |= PROC_FLAG_LINUX_ABI;
  linux_ns_slot_reset(rp);
  linux_ns_slot_reset(cp);

  /* Prepare host executable + symlink inside tmpfs */
  EXPECT_EQ(tmpfs_mkdir("/tmp/.sb_exe_host", 0755), 0);
  EXPECT_EQ(tmpfs_mkdir("/tmp/.sb_exe_host/bin", 0755), 0);
  set_current_process_pid(0, rpid);
  int hfd = file_open(rp, "/tmp/.sb_exe_host/bin/steamwebhelper", 0x40 | 2);
  EXPECT_EQ(hfd >= 0 ? 0 : hfd, 0);
  if (hfd >= 0) file_close(rp, hfd);
  EXPECT_EQ(tmpfs_symlink("/proc/self/exe", "/tmp/.sb_exe_host/bin/self_reexec"),
            0);
  (void)tmpfs_mkdir("/tmp/.sb_exe_nr", 0755);
  (void)tmpfs_mkdir("/tmp/.sb_exe_nr/app", 0755);
  (void)tmpfs_mkdir("/tmp/.sb_exe_nr/proc", 0755);
  (void)tmpfs_mkdir("/tmp/.sb_exe_nr/oldroot", 0755);

  set_exe_path(rp, "/tmp/.sb_exe_host/bin/host_parent");
  EXPECT_EQ(linux_ns_on_fork_flags(rp, cp, L_NS_CLONE_NEWNS | L_NS_CLONE_NEWPID),
            0);
  EXPECT_EQ(linux_ns_getpid(cp), 1);
  set_exe_path(cp, "/tmp/.sb_exe_host/bin/steamwebhelper");

  EXPECT_EQ(linux_ns_mnt_mount_k(cp, "tmpfs", "/tmp/.sb_exe_nr", "tmpfs", 0), 0);
  EXPECT_EQ(linux_ns_mnt_mount_k(cp, "/tmp/.sb_exe_host/bin",
                                 "/tmp/.sb_exe_nr/app", "",
                                 L_MS_BIND | L_MS_REC),
            0);
  EXPECT_EQ(linux_ns_mnt_mount_k(cp, "proc", "/tmp/.sb_exe_nr/proc", "proc", 0),
            0);
  EXPECT_EQ(linux_ns_mnt_pivot_k(cp, "/tmp/.sb_exe_nr",
                                 "/tmp/.sb_exe_nr/oldroot"),
            0);
  EXPECT_EQ(linux_ns_mnt_umount_k(cp, "/oldroot", L_MNT_DETACH), 0);
  EXPECT_EQ(linux_ns_has_chroot(cp), 1);

  set_current_process_pid(0, cpid);
  char outp[VFS_PATH_MAX];

  /* Follow /proc/{self,thread-self,<vpid>}/exe inside bwrap container */
  EXPECT_EQ(linux_ns_resolve_path_ex(cp, L_AT_FDCWD, "/proc/self/exe",
                                     LNS_FOLLOW_SYMLINKS, outp, sizeof(outp)),
            0);
  ASSERT(sb_strstr(outp, "/tmp/.sb_exe_host/bin/steamwebhelper"));

  EXPECT_EQ(linux_ns_resolve_path_ex(cp, L_AT_FDCWD, "/proc/thread-self/exe",
                                     LNS_FOLLOW_SYMLINKS, outp, sizeof(outp)),
            0);
  ASSERT(sb_strstr(outp, "/tmp/.sb_exe_host/bin/steamwebhelper"));

  EXPECT_EQ(linux_ns_resolve_path_ex(cp, L_AT_FDCWD, "/proc/1/exe",
                                     LNS_FOLLOW_SYMLINKS, outp, sizeof(outp)),
            0);
  ASSERT(sb_strstr(outp, "/tmp/.sb_exe_host/bin/steamwebhelper"));

  /* Symlink inside container pointing to /proc/self/exe also resolves */
  EXPECT_EQ(linux_ns_resolve_path_ex(cp, L_AT_FDCWD, "/app/self_reexec",
                                     LNS_FOLLOW_SYMLINKS, outp, sizeof(outp)),
            0);
  ASSERT(sb_strstr(outp, "/tmp/.sb_exe_host/bin/steamwebhelper"));

  /* Dirfd-relative "self/exe" & "thread-self/exe" under /proc dirfd */
  int pfd = file_open(cp, "/proc", 0x10000 /* O_DIRECTORY */);
  ASSERT(pfd >= 0);
  EXPECT_EQ(linux_ns_resolve_path_ex(cp, pfd, "self/exe", LNS_FOLLOW_SYMLINKS,
                                     outp, sizeof(outp)),
            0);
  ASSERT(sb_strstr(outp, "/tmp/.sb_exe_host/bin/steamwebhelper"));
  EXPECT_EQ(linux_ns_resolve_path_ex(cp, pfd, "thread-self/exe",
                                     LNS_FOLLOW_SYMLINKS, outp, sizeof(outp)),
            0);
  ASSERT(sb_strstr(outp, "/tmp/.sb_exe_host/bin/steamwebhelper"));
  file_close(cp, pfd);

  /* readlink/lstat/O_NOFOLLOW mode leaves /proc/.../exe unexpanded */
  EXPECT_EQ(linux_ns_resolve_path_ex(cp, L_AT_FDCWD, "/proc/self/exe", 0, outp,
                                     sizeof(outp)),
            0);
  ASSERT(sb_strstr(outp, "/proc/self/exe"));
  EXPECT_EQ(linux_ns_resolve_path_ex(cp, L_AT_FDCWD, "/proc/thread-self/exe", 0,
                                     outp, sizeof(outp)),
            0);
  ASSERT(sb_strstr(outp, "/proc/thread-self/exe"));

  /* Subpath under magic exe link yields -ENOTDIR */
  EXPECT_EQ(linux_ns_resolve_path_ex(cp, L_AT_FDCWD, "/proc/self/exe/sub",
                                     LNS_FOLLOW_SYMLINKS, outp, sizeof(outp)),
            -ENOTDIR);
  EXPECT_EQ(linux_ns_resolve_path_ex(cp, L_AT_FDCWD, "/proc/self/exe/sub", 0,
                                     outp, sizeof(outp)),
            -ENOTDIR);

  /* Container-path reversal via linux_ns_strip_chroot -> "/app/steamwebhelper" */
  EXPECT_EQ(linux_ns_strip_chroot(cp, "/tmp/.sb_exe_host/bin/steamwebhelper",
                                  outp, sizeof(outp)),
            0);
  EXPECT_EQ(outp[0], '/');
  ASSERT(sb_strstr(outp, "/app/steamwebhelper"));

  /* Non-chrooted host process fd_subpath_base_ex handles thread-self & self */
  int exp = 0;
  EXPECT_EQ(linux_ns_resolve_fd_subpath_base_ex(rp, L_AT_FDCWD,
                                                "/proc/thread-self/exe",
                                                LNS_FOLLOW_SYMLINKS, outp,
                                                sizeof(outp), &exp),
            0);
  EXPECT_EQ(exp, 2);
  ASSERT(sb_strstr(outp, "/tmp/.sb_exe_host/bin/host_parent"));
  exp = -1;
  EXPECT_EQ(linux_ns_resolve_fd_subpath_base_ex(rp, L_AT_FDCWD,
                                                "/proc/self/exe", 0, outp,
                                                sizeof(outp), &exp),
            0);
  EXPECT_EQ(exp, 0);

  set_current_process_pid(0, old_pid);
  linux_ns_on_exit(cp);
  linux_ns_on_exit(rp);
  linux_ns_slot_reset(cp);
  linux_ns_slot_reset(rp);
  cp->state = PROC_STATE_FREE;
  rp->state = PROC_STATE_FREE;

  (void)tmpfs_unlink("/tmp/.sb_exe_host/bin/self_reexec");
  (void)tmpfs_unlink("/tmp/.sb_exe_host/bin/steamwebhelper");
  (void)tmpfs_rmdir("/tmp/.sb_exe_host/bin");
  (void)tmpfs_rmdir("/tmp/.sb_exe_host");
  (void)tmpfs_rmdir("/tmp/.sb_exe_nr/oldroot");
  (void)tmpfs_rmdir("/tmp/.sb_exe_nr/proc");
  (void)tmpfs_rmdir("/tmp/.sb_exe_nr/app");
  (void)tmpfs_rmdir("/tmp/.sb_exe_nr");
  tests_run++;
}

void linux_compat_sandbox_test_suite(void) {
  uart_puts("[UNIT] linux_compat_sandbox_test_suite\n");
  test_sandbox_cred_kernel();
  test_sandbox_ns_and_procfs_kernel();
  test_sandbox_seccomp_kernel_and_frame_leak();
  test_sandbox_mnt_ns_kernel();
  test_sandbox_fifo_kernel();
  test_sandbox_proc_exe_kernel();
}

#endif /* KERNEL_MODE_UNIT_TEST */
