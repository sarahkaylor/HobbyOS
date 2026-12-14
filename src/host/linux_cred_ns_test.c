/*
 * src/host/linux_cred_ns_test.c — Host-side differential & negative security
 * test suite for Gate C6a (Credentials/Capabilities/DAC) and Gate C6b
 * (User/PID/Network Namespaces & Chroot).
 *
 * Compiles the REAL kernel implementation units:
 *   src/kernel/linux_compat_cred.c  (-DHOST_TEST)
 *   src/kernel/linux_compat_ns.c    (-DHOST_TEST)
 * directly on macOS and Linux hosts.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "linux_compat_cred.h"
#include "linux_compat_ns.h"

#define CAP_BIT(b) (1ULL << (b))

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (cond) {                                                                \
      g_pass++;                                                                \
    } else {                                                                   \
      g_fail++;                                                                \
      fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));        \
    }                                                                          \
  } while (0)

#define CHECK_EQ(got, want, msg)                                               \
  do {                                                                         \
    long long _g = (long long)(got);                                           \
    long long _w = (long long)(want);                                          \
    if (_g == _w) {                                                            \
      g_pass++;                                                                \
    } else {                                                                   \
      g_fail++;                                                                \
      fprintf(stderr, "FAIL [%s:%d]: %s (got=%lld want=%lld)\n", __FILE__,     \
              __LINE__, (msg), _g, _w);                                        \
    }                                                                          \
  } while (0)

#define CHECK_STREQ(got, want, msg)                                            \
  do {                                                                         \
    if (strcmp((got), (want)) == 0) {                                          \
      g_pass++;                                                                \
    } else {                                                                   \
      g_fail++;                                                                \
      fprintf(stderr, "FAIL [%s:%d]: %s (got='%s' want='%s')\n", __FILE__,     \
              __LINE__, (msg), (got), (want));                                 \
    }                                                                          \
  } while (0)

/* ========================================================================= */
/* Part A: Credentials, Capabilities, no_new_privs, S_ISUID/S_ISGID, DAC     */
/* ========================================================================= */

static void test_cred_root_and_drop(void) {
  struct linux_cred c;
  lcred_init_root(&c);
  CHECK_EQ(c.uid, 0, "root init uid=0");
  CHECK_EQ(c.euid, 0, "root init euid=0");
  CHECK_EQ(c.suid, 0, "root init suid=0");
  CHECK_EQ(c.fsuid, 0, "root init fsuid=0");
  CHECK_EQ(c.cap_effective, LINUX_CAP_FULL_MASK, "root has all effective caps");
  CHECK_EQ(c.cap_permitted, LINUX_CAP_FULL_MASK, "root has all permitted caps");
  CHECK_EQ(c.cap_bounding, LINUX_CAP_FULL_MASK, "root has full bounding set");
  CHECK_EQ(c.no_new_privs, 0, "root starts no_new_privs=0");
  CHECK_EQ(c.dumpable, 1, "root starts dumpable=1");

  /* Root drops to uid=1000 via setuid(1000): all caps must drop! */
  CHECK_EQ(lcred_setuid_ns(&c, 1000, 0), 0, "root setuid(1000) succeeds");
  CHECK_EQ(c.uid, 1000, "uid=1000 after drop");
  CHECK_EQ(c.euid, 1000, "euid=1000 after drop");
  CHECK_EQ(c.suid, 1000, "suid=1000 after drop");
  CHECK_EQ(c.fsuid, 1000, "fsuid=1000 after drop");
  CHECK_EQ(c.cap_effective, 0, "effective caps dropped on uid 0 -> 1000");
  CHECK_EQ(c.cap_permitted, 0, "permitted caps dropped when keepcaps=0");
  CHECK_EQ(c.cap_ambient, 0, "ambient caps cleared");
  CHECK_EQ(lcred_capable(&c, L_CAP_SYS_ADMIN), 0, "no CAP_SYS_ADMIN after drop");
  CHECK_EQ(lcred_capable(&c, L_CAP_SYS_CHROOT), 0, "no CAP_SYS_CHROOT after drop");

  /* NEGATIVE: unprivileged uid=1000 cannot re-escalate to uid 0! */
  CHECK_EQ(lcred_setuid_ns(&c, 0, 0), -EPERM, "NEG: uid=1000 setuid(0) -> -EPERM");
  CHECK_EQ(lcred_setreuid_ns(&c, 0, (uint32_t)-1, 0), -EPERM,
           "NEG: uid=1000 setreuid(0, -1) -> -EPERM");
  CHECK_EQ(lcred_setresuid_ns(&c, 0, 0, 0, 0), -EPERM,
           "NEG: uid=1000 setresuid(0,0,0) -> -EPERM");
  CHECK_EQ(lcred_setresuid_ns(&c, (uint32_t)-1, 0, (uint32_t)-1, 0), -EPERM,
           "NEG: uid=1000 setresuid(-1,0,-1) -> -EPERM");
  CHECK_EQ(c.uid, 1000, "uid still 1000 after failed escalation");
  CHECK_EQ(c.euid, 1000, "euid still 1000 after failed escalation");

  /* NEGATIVE: uid=1000 cannot change gid to arbitrary 1000 or setgroups! */
  CHECK_EQ(lcred_setgid_ns(&c, 1000), -EPERM,
           "NEG: unpriv setgid(1000) when gid=0 -> -EPERM");
  uint32_t grps[2] = {1000, 42};
  CHECK_EQ(lcred_setgroups(&c, 2, grps, 0), -EPERM,
           "NEG: unpriv setgroups -> -EPERM");

  /* NEGATIVE: uid=1000 cannot raise capabilities via capset! */
  CHECK_EQ(lcred_capset(&c, CAP_BIT(L_CAP_SYS_ADMIN), 0, 0), -EPERM,
           "NEG: capset raising eff without prm -> -EPERM");
  CHECK_EQ(lcred_capset(&c, 0, CAP_BIT(L_CAP_NET_RAW), 0), -EPERM,
           "NEG: capset raising prm -> -EPERM");
  CHECK_EQ(lcred_capset(&c, 0, 0, CAP_BIT(L_CAP_CHOWN)), -EPERM,
           "NEG: capset raising inh without CAP_SETPCAP -> -EPERM");
}

static void test_cred_keepcaps_and_capbset(void) {
  struct linux_cred c;
  lcred_init_root(&c);

  /* PR_SET_KEEPCAPS retains cap_permitted across 0 -> 1000 drop, clears eff. */
  CHECK_EQ(lcred_prctl_set_keepcaps(&c, 1), 0, "PR_SET_KEEPCAPS(1)");
  CHECK_EQ(lcred_prctl_get_keepcaps(&c), 1, "PR_GET_KEEPCAPS == 1");
  CHECK_EQ(lcred_setresuid_ns(&c, 1000, 1000, 1000, 0), 0,
           "root setresuid(1000) w/ keepcaps");
  CHECK_EQ(c.cap_effective, 0, "effective caps still cleared even with keepcaps");
  CHECK_EQ(c.cap_permitted, LINUX_CAP_FULL_MASK,
           "permitted caps kept with keepcaps=1");

  /* Now process may legitimately raise a permitted cap into effective set. */
  uint64_t want = CAP_BIT(L_CAP_NET_BIND_SERVICE);
  CHECK_EQ(lcred_capset(&c, want, want, 0), 0,
           "capset raising subset of prm succeeds");
  CHECK_EQ(c.cap_effective, want, "effective now holds CAP_NET_BIND_SERVICE");
  CHECK_EQ(c.cap_permitted, want, "permitted narrowed to CAP_NET_BIND_SERVICE");

  /* NEGATIVE: cannot re-add dropped cap back to permitted! */
  CHECK_EQ(lcred_capset(&c, want, CAP_BIT(L_CAP_SYS_ADMIN), 0), -EPERM,
           "NEG: cannot re-raise dropped permitted cap");

  /* PR_CAPBSET_READ / PR_CAPBSET_DROP */
  lcred_init_root(&c);
  CHECK_EQ(lcred_prctl_capbset_read(&c, 0), 1, "capbset_read(0) == 1");
  CHECK_EQ(lcred_prctl_capbset_read(&c, LINUX_CAP_LAST_CAP), 1,
           "capbset_read(LAST_CAP) == 1");
  /* Chrome probes PR_CAPBSET_READ up to 48 expecting -EINVAL past LAST_CAP! */
  for (uint32_t cap = LINUX_CAP_LAST_CAP + 1; cap <= 48; cap++) {
    CHECK_EQ(lcred_prctl_capbset_read(&c, cap), -EINVAL,
             "capbset_read(>LAST_CAP) -> -EINVAL");
  }
  CHECK_EQ(lcred_prctl_capbset_drop(&c, L_CAP_SYS_ADMIN), 0,
           "root drops CAP_SYS_ADMIN from bset");
  CHECK_EQ(lcred_prctl_capbset_read(&c, L_CAP_SYS_ADMIN), 0,
           "CAP_SYS_ADMIN now 0 in bset");

  /* NEGATIVE: without CAP_SETPCAP cannot drop from bset */
  c.cap_effective &= ~CAP_BIT(L_CAP_SETPCAP);
  CHECK_EQ(lcred_prctl_capbset_drop(&c, L_CAP_CHOWN), -EPERM,
           "NEG: capbset_drop without CAP_SETPCAP -> -EPERM");

  /* PR_SET_NO_NEW_PRIVS / PR_GET_NO_NEW_PRIVS */
  CHECK_EQ(lcred_prctl_set_no_new_privs(&c, 0, 0, 0, 0), -EINVAL,
           "NEG: PR_SET_NO_NEW_PRIVS(0) -> -EINVAL");
  CHECK_EQ(lcred_prctl_set_no_new_privs(&c, 1, 0, 0, 0), 0,
           "PR_SET_NO_NEW_PRIVS(1) succeeds");
  CHECK_EQ(lcred_prctl_get_no_new_privs(&c, 0, 0, 0, 0), 1,
           "PR_GET_NO_NEW_PRIVS == 1");
}

static void test_cred_exec_suid_and_no_new_privs(void) {
  struct linux_cred c;
  lcred_init_root(&c);
  CHECK_EQ(lcred_setgid_ns(&c, 1000), 0, "setgid(1000)");
  CHECK_EQ(lcred_setuid_ns(&c, 1000, 0), 0, "setuid(1000)");

  /* Case 1: Normal uid=1000 execs S_ISUID root:root (04755) binary -> euid=0! */
  struct linux_cred c1 = c;
  lcred_on_exec(&c1, 0104755u, 0, 0, 0, 1);
  CHECK_EQ(c1.uid, 1000, "S_ISUID exec preserves ruid=1000");
  CHECK_EQ(c1.euid, 0, "S_ISUID exec elevates euid=0");
  CHECK_EQ(c1.suid, 0, "S_ISUID exec sets suid=0");
  CHECK_EQ(c1.fsuid, 0, "S_ISUID exec sets fsuid=0");
  CHECK_EQ(c1.cap_effective, c1.cap_bounding,
           "S_ISUID root exec grants bounding caps");
  CHECK_EQ(c1.dumpable, 0, "S_ISUID exec clears dumpable");

  /* Case 2 (NEGATIVE): with no_new_privs=1, S_ISUID + S_ISGID MUST BE IGNORED! */
  struct linux_cred c2 = c;
  c2.no_new_privs = 1;
  lcred_on_exec(&c2, 0106755u, 0, 0, 0, 1);
  CHECK_EQ(c2.uid, 1000, "no_new_privs: uid stays 1000");
  CHECK_EQ(c2.euid, 1000, "NEG: no_new_privs suppresses S_ISUID (euid stays 1000)");
  CHECK_EQ(c2.egid, 1000, "NEG: no_new_privs suppresses S_ISGID (egid stays 1000)");
  CHECK_EQ(c2.cap_effective, 0, "NEG: no_new_privs grants zero caps");

  /* Case 3: S_ISGID (02755) without no_new_privs elevates egid=42 */
  struct linux_cred c3 = c;
  lcred_on_exec(&c3, 0102755u, 0, 42, 0, 1);
  CHECK_EQ(c3.euid, 1000, "S_ISGID only does not change euid");
  CHECK_EQ(c3.egid, 42, "S_ISGID elevates egid=42");
  CHECK_EQ(c3.sgid, 42, "S_ISGID sets sgid=42");
}

static void test_cred_dac_and_signal_isolation(void) {
  struct linux_cred root_c, user_c, user2_c, userns_c;
  lcred_init_root(&root_c);

  lcred_init_root(&user_c);
  uint32_t sup[1] = {42};
  CHECK_EQ(lcred_setgroups(&user_c, 1, sup, 0), 0, "root sets supp group 42");
  CHECK_EQ(lcred_setgid_ns(&user_c, 1000), 0, "setgid(1000)");
  CHECK_EQ(lcred_setuid_ns(&user_c, 1000, 0), 0, "setuid(1000)");

  lcred_init_root(&user2_c);
  CHECK_EQ(lcred_setgid_ns(&user2_c, 2000), 0, "setgid(2000)");
  CHECK_EQ(lcred_setuid_ns(&user2_c, 2000, 0), 0, "setuid(2000)");

  /* Root (in init userns) can read/write 0600 root:root */
  CHECK_EQ(lcred_check_perm(&root_c, 0100600u, 0, 0, L_CRED_R_OK | L_CRED_W_OK,
                            0, 1),
           0, "init-userns root reads/writes 0600 root:root");

  /* NEGATIVE: uid=1000 CANNOT read or write 0600 root:root! */
  CHECK_EQ(lcred_check_perm(&user_c, 0100600u, 0, 0, L_CRED_R_OK, 0, 1),
           -EACCES, "NEG: uid=1000 denied read on 0600 root:root");
  CHECK_EQ(lcred_check_perm(&user_c, 0100600u, 0, 0, L_CRED_W_OK, 0, 1),
           -EACCES, "NEG: uid=1000 denied write on 0600 root:root");

  /* uid=1000 can read 0644 root:root, CANNOT write it */
  CHECK_EQ(lcred_check_perm(&user_c, 0100644u, 0, 0, L_CRED_R_OK, 0, 1), 0,
           "uid=1000 reads 0644 root:root");
  CHECK_EQ(lcred_check_perm(&user_c, 0100644u, 0, 0, L_CRED_W_OK, 0, 1),
           -EACCES, "NEG: uid=1000 denied write on 0644 root:root");

  /* Supplementary group 42 grants read on 0640 root:42, denies write */
  CHECK_EQ(lcred_check_perm(&user_c, 0100640u, 0, 42, L_CRED_R_OK, 0, 1), 0,
           "supp group 42 reads 0640 root:42");
  CHECK_EQ(lcred_check_perm(&user_c, 0100640u, 0, 42, L_CRED_W_OK, 0, 1),
           -EACCES, "NEG: supp group 42 denied write on 0640 root:42");

  /* CRITICAL NEGATIVE: child userns with FULL caps MUST NOT bypass host 0600 root:root! */
  userns_c = user_c;
  lcred_enter_userns(&userns_c);
  CHECK_EQ(userns_c.cap_effective, LINUX_CAP_FULL_MASK,
           "child userns grants full caps inside namespace");
  CHECK_EQ(lcred_check_perm(&userns_c, 0100600u, 0, 0, L_CRED_R_OK, 0,
                            0 /* NOT init userns! */),
           -EACCES,
           "NEG: child userns CAP_DAC_OVERRIDE CANNOT read host 0600 root:root!");
  CHECK_EQ(lcred_check_perm(&userns_c, 0100600u, 0, 0, L_CRED_W_OK, 0, 0),
           -EACCES,
           "NEG: child userns CAP_DAC_OVERRIDE CANNOT write host 0600 root:root!");
  /* Still owns its own host-uid=1000 files! */
  CHECK_EQ(lcred_check_perm(&userns_c, 0100600u, 1000, 1000,
                            L_CRED_R_OK | L_CRED_W_OK, 0, 0),
           0, "child userns uid=1000 can still access own 0600 file");

  /* Signal permission checks */
  CHECK_EQ(lcred_can_signal(&user_c, &root_c, 15, 0), 0,
           "NEG: uid=1000 cannot signal uid=0");
  CHECK_EQ(lcred_can_signal(&user_c, &user2_c, 9, 0), 0,
           "NEG: uid=1000 cannot signal uid=2000");
  CHECK_EQ(lcred_can_signal(&user_c, &user_c, 15, 0), 1,
           "uid=1000 can signal same uid");
  CHECK_EQ(lcred_can_signal(&root_c, &user_c, 9, 1), 1,
           "root with CAP_KILL can signal uid=1000");
}

/* ========================================================================= */
/* Part B: User Namespaces (uid_map / gid_map / setgroups)                   */
/* ========================================================================= */

static void test_userns_maps_and_cve_2014_8989(void) {
  struct lns_user_ns init_ns, child_ns, grand_ns;
  uint32_t hout = 0;
  lns_user_ns_init_root(&init_ns);
  lns_user_ns_init_child(&child_ns, 0, 1, 1000, 1000);

  /* Unmapped IDs translate to overflowuid/gid (65534) */
  CHECK_EQ(lns_map_from_host(&child_ns.uid_map, 1000, 0), LINUX_OVERFLOW_ID,
           "unmapped uid -> 65534");
  CHECK_EQ(lns_map_to_host(&child_ns.uid_map, 0, &hout, 0), -1,
           "unmapped ns uid -> -1");

  /* NEGATIVE (CVE-2014-8989): unprivileged gid_map write BEFORE setgroups="deny" -> -EPERM! */
  const char *gmap = "0 1000 1\n";
  CHECK_EQ(lns_map_write(&child_ns, &init_ns, 1, 1 /* is_gid */,
                         0 /* unpriv */, 1000, gmap, (int)strlen(gmap)),
           -EPERM, "NEG (CVE-2014-8989): unpriv gid_map before setgroups deny -> -EPERM");

  /* Write "deny\n" to setgroups (returns bytes written = 5) */
  CHECK_EQ(lns_setgroups_write(&child_ns, "deny\n", 5), 5,
           "setgroups write 'deny' succeeds");
  CHECK_EQ(child_ns.setgroups, L_SETGROUPS_DENY, "setgroups == L_SETGROUPS_DENY");
  /* NEGATIVE: irreversible! */
  CHECK_EQ(lns_setgroups_write(&child_ns, "allow\n", 6), -EPERM,
           "NEG: setgroups 'allow' after 'deny' -> -EPERM");

  /* Now unprivileged gid_map "0 1000 1\n" succeeds (returns 9 bytes)! */
  CHECK_EQ(lns_map_write(&child_ns, &init_ns, 1, 1, 0, 1000, gmap, (int)strlen(gmap)),
           (int)strlen(gmap), "unpriv gid_map after setgroups deny succeeds");

  /* NEGATIVE: unprivileged uid_map mapping foreign uid 0 or count > 1 -> -EPERM! */
  CHECK_EQ(lns_map_write(&child_ns, &init_ns, 1, 0, 0, 1000, "0 0 1\n", 6),
           -EPERM, "NEG: unpriv uid_map mapping host uid 0 -> -EPERM");
  CHECK_EQ(lns_map_write(&child_ns, &init_ns, 1, 0, 0, 1000, "0 1000 2\n", 9),
           -EPERM, "NEG: unpriv uid_map with count=2 -> -EPERM");

  /* Valid unprivileged uid_map "0 1000 1\n" succeeds! */
  CHECK_EQ(lns_map_write(&child_ns, &init_ns, 1, 0, 0, 1000, "0 1000 1\n", 9),
           9, "unpriv uid_map '0 1000 1' succeeds");
  CHECK_EQ(lns_map_from_host(&child_ns.uid_map, 1000, 0), 0,
           "host uid 1000 -> ns uid 0");
  CHECK_EQ(lns_map_to_host(&child_ns.uid_map, 0, &hout, 0), 0,
           "ns uid 0 maps to host");
  CHECK_EQ(hout, 1000, "ns uid 0 -> host uid 1000");
  CHECK_EQ(lns_map_from_host(&child_ns.uid_map, 0, 0), LINUX_OVERFLOW_ID,
           "host uid 0 remains unmapped (65534) inside child userns");

  /* NEGATIVE: write-once enforcement! */
  CHECK_EQ(lns_map_write(&child_ns, &init_ns, 1, 0, 1 /* even priv! */, 1000,
                         "0 1000 1\n", 9),
           -EPERM, "NEG: second write to uid_map -> -EPERM");
  CHECK_EQ(lns_map_write(&child_ns, &init_ns, 1, 1, 1, 1000, "0 1000 1\n", 9),
           -EPERM, "NEG: second write to gid_map -> -EPERM");

  /* Nested grandchild userns translates cleanly through parent userns -> host! */
  lns_user_ns_init_child(&grand_ns, 1, 2, 1000, 1000);
  CHECK_EQ(lns_map_write(&grand_ns, &child_ns, 0, 0, 0, 0 /* euid in child_ns */,
                         "100 0 1\n", 8),
           8, "nested userns uid_map '100 0 1' succeeds");
  CHECK_EQ(lns_map_from_host(&grand_ns.uid_map, 1000, 0), 100,
           "nested userns: host 1000 -> grandchild 100");
  CHECK_EQ(lns_map_to_host(&grand_ns.uid_map, 100, &hout, 0), 0,
           "nested userns: grandchild 100 maps to host");
  CHECK_EQ(hout, 1000, "nested userns: grandchild 100 -> host 1000");

  /* Privileged multi-extent map + overlap rejection */
  struct lns_user_ns priv_ns;
  lns_user_ns_init_child(&priv_ns, 0, 1, 0, 0);
  const char *bad_overlap = "0 1000 10\n5 2000 10\n";
  CHECK_EQ(lns_map_write(&priv_ns, &init_ns, 1, 0, 1, 0, bad_overlap,
                         (int)strlen(bad_overlap)),
           -EINVAL, "NEG: overlapping uid_map extents -> -EINVAL");
  const char *good_multi = "0 1000 10\n10 2000 10\n";
  CHECK_EQ(lns_map_write(&priv_ns, &init_ns, 1, 0, 1, 0, good_multi,
                         (int)strlen(good_multi)),
           (int)strlen(good_multi), "privileged multi-extent uid_map succeeds");
  CHECK_EQ(lns_map_to_host(&priv_ns.uid_map, 15, &hout, 0), 0,
           "second extent maps 15");
  CHECK_EQ(hout, 2005, "second extent translates 15 -> 2005");
}

/* ========================================================================= */
/* Part C: Chroot Confinement & Escape Prevention                            */
/* ========================================================================= */

static void test_chroot_escape_prevention(void) {
  char out[256];

  /* Basic chroot path translation */
  CHECK_EQ(lns_chroot_resolve("/tmp/jail", "/tmp/jail", "/foo/bar", out, sizeof(out)),
           0, "chroot abs resolve /foo/bar");
  CHECK_STREQ(out, "/tmp/jail/foo/bar", "chroot /foo/bar -> /tmp/jail/foo/bar");

  CHECK_EQ(lns_chroot_resolve("/tmp/jail", "/tmp/jail", "/", out, sizeof(out)),
           0, "chroot abs resolve /");
  CHECK_STREQ(out, "/tmp/jail", "chroot / -> /tmp/jail");

  /* NEGATIVE: '..' traversal attacks MUST clamp at chroot root! */
  CHECK_EQ(lns_chroot_resolve("/tmp/jail", "/tmp/jail", "/../../../etc/passwd",
                              out, sizeof(out)),
           0, "chroot /../../../etc/passwd clamps");
  CHECK_STREQ(out, "/tmp/jail/etc/passwd",
              "NEG: /../../../etc/passwd confined inside /tmp/jail");
  CHECK(lns_chroot_contains("/tmp/jail", out) == 1, "clamped path is inside jail");

  CHECK_EQ(lns_chroot_resolve("/tmp/jail", "/tmp/jail/a/b",
                              "../../../../../../etc/shadow", out, sizeof(out)),
           0, "chroot relative ../../../../../../etc/shadow clamps");
  CHECK_STREQ(out, "/tmp/jail/etc/shadow",
              "NEG: relative .. escape confined inside /tmp/jail");

  /* NEGATIVE: absolute & relative symlink escape re-rooting! */
  CHECK_EQ(lns_chroot_symlink("/tmp/jail", "/tmp/jail/escape", "/etc/passwd",
                              out, sizeof(out)),
           0, "chroot abs symlink re-roots");
  CHECK_STREQ(out, "/tmp/jail/etc/passwd",
              "NEG: absolute symlink -> /etc/passwd stays inside /tmp/jail");

  CHECK_EQ(lns_chroot_symlink("/tmp/jail", "/tmp/jail/sub/esc",
                              "../../../etc/passwd", out, sizeof(out)),
           0, "chroot rel symlink clamps");
  CHECK_STREQ(out, "/tmp/jail/etc/passwd",
              "NEG: relative symlink ../../../etc/passwd stays inside /tmp/jail");

  /* NEGATIVE: prefix boundary attack (/tmp/jail2 must NOT match /tmp/jail!) */
  CHECK_EQ(lns_chroot_contains("/tmp/jail", "/tmp/jail"), 1, "jail root allowed");
  CHECK_EQ(lns_chroot_contains("/tmp/jail", "/tmp/jail/ok"), 1, "jail child allowed");
  CHECK_EQ(lns_chroot_contains("/tmp/jail", "/tmp/jail2/secret"), 0,
           "NEG: /tmp/jail2/secret rejected by /tmp/jail boundary check");
  CHECK_EQ(lns_chroot_contains("/tmp/jail", "/etc/passwd"), 0,
           "NEG: /etc/passwd rejected by /tmp/jail");
  CHECK_EQ(lns_chroot_contains("/tmp/jail", "/"), 0,
           "NEG: / rejected by /tmp/jail");

  /* Chrome's real chroot("/proc/self/fdinfo/") pattern */
  CHECK_EQ(lns_chroot_resolve("/proc/self/fdinfo", "/proc/self/fdinfo", "/",
                              out, sizeof(out)),
           0, "Chrome chroot('/proc/self/fdinfo') resolves '/'");
  CHECK_STREQ(out, "/proc/self/fdinfo", "Chrome chroot '/' -> /proc/self/fdinfo");
  CHECK_EQ(lns_chroot_resolve("/proc/self/fdinfo", "/proc/self/fdinfo",
                              "/etc/passwd", out, sizeof(out)),
           0, "Chrome chroot resolves /etc/passwd inside jail");
  CHECK_STREQ(out, "/proc/self/fdinfo/etc/passwd",
              "Chrome chroot /etc/passwd -> /proc/self/fdinfo/etc/passwd");
  CHECK_EQ(lns_chroot_strip("/proc/self/fdinfo", "/proc/self/fdinfo", out, sizeof(out)),
           0, "getcwd strip succeeds inside Chrome chroot");
  CHECK_STREQ(out, "/", "getcwd strip returns '/' inside Chrome chroot");
  CHECK_EQ(lns_chroot_strip("/tmp/jail", "/tmp/jail/sub/dir", out, sizeof(out)),
           0, "getcwd strip succeeds for /sub/dir");
  CHECK_STREQ(out, "/sub/dir", "getcwd strip returns '/sub/dir'");

  /* Pre-chroot capability dirfd (Chrome Zygote open("/proc") before chroot) */
  CHECK_EQ(lns_chroot_resolve_dirfd("/proc/self/fdinfo", "/proc", "self/fd",
                                    out, sizeof(out)),
           0, "cap dirfd /proc + 'self/fd' resolves");
  CHECK_STREQ(out, "/proc/self/fd", "cap dirfd /proc + 'self/fd' -> /proc/self/fd");
  CHECK_EQ(lns_chroot_resolve_dirfd("/proc/self/fdinfo", "/proc", "self/task",
                                    out, sizeof(out)),
           0, "cap dirfd /proc + 'self/task' resolves");
  CHECK_STREQ(out, "/proc/self/task", "cap dirfd /proc + 'self/task' -> /proc/self/task");
  CHECK_EQ(lns_chroot_resolve_dirfd("/proc/self/fdinfo", "/proc", "../etc/passwd",
                                    out, sizeof(out)),
           -ENOENT, "NEG: cap dirfd /proc refuses '..' escaping above dirfd");
  CHECK_EQ(lns_chroot_resolve_dirfd("/proc/self/fdinfo", "/proc", "/etc/passwd",
                                    out, sizeof(out)),
           0, "NEG: cap dirfd absolute '/etc/passwd' stays confined in chroot");
  CHECK_STREQ(out, "/proc/self/fdinfo/etc/passwd",
              "NEG: cap dirfd absolute '/etc/passwd' -> /proc/self/fdinfo/etc/passwd");
}

/* ========================================================================= */
/* Part D: Network Namespace Isolation                                       */
/* ========================================================================= */

static uint32_t ipv4_be(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
  return (uint32_t)a | ((uint32_t)b << 8) | ((uint32_t)c << 16) |
         ((uint32_t)d << 24);
}

static void test_netns_isolation(void) {
  uint8_t v6_lo[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
  uint8_t v6_any[16] = {0};
  uint8_t v6_ext[16] = {0x20, 0x01, 0x48, 0x60, 0x48, 0x60, 0, 0,
                        0,    0,    0,    0,    0,    0,    0x88, 0x88};

  /* Root netns (id=0): external traffic and binds allowed */
  CHECK_EQ(lns_net_check_bind_v4(0, ipv4_be(10, 0, 2, 15)), 0,
           "root netns bind external IPv4 allowed");
  CHECK_EQ(lns_net_check_connect_v4(0, ipv4_be(8, 8, 8, 8)), 0,
           "root netns peer external IPv4 allowed");
  CHECK_EQ(lns_net_check_connect_v6(0, v6_ext), 0,
           "root netns peer external IPv6 allowed");

  /* Isolated netns (id=1): loopback allowed, external DENIED! */
  CHECK_EQ(lns_net_check_bind_v4(1, ipv4_be(127, 0, 0, 1)), 0,
           "isolated netns bind 127.0.0.1 allowed");
  CHECK_EQ(lns_net_check_bind_v4(1, ipv4_be(0, 0, 0, 0)), 0,
           "isolated netns bind 0.0.0.0 allowed");
  CHECK_EQ(lns_net_check_bind_v6(1, v6_lo), 0,
           "isolated netns bind ::1 allowed");
  CHECK_EQ(lns_net_check_bind_v6(1, v6_any), 0,
           "isolated netns bind :: allowed");
  CHECK_EQ(lns_net_check_connect_v4(1, ipv4_be(127, 0, 0, 1)), 0,
           "isolated netns peer 127.0.0.1 allowed");
  CHECK_EQ(lns_net_check_connect_v6(1, v6_lo), 0,
           "isolated netns peer ::1 allowed");

  /* NEGATIVE: external binds and connections MUST FAIL! */
  CHECK_EQ(lns_net_check_bind_v4(1, ipv4_be(10, 0, 2, 15)),
           -EADDRNOTAVAIL, "NEG: isolated netns bind 10.0.2.15 -> -EADDRNOTAVAIL");
  CHECK_EQ(lns_net_check_bind_v6(1, v6_ext), -EADDRNOTAVAIL,
           "NEG: isolated netns bind external IPv6 -> -EADDRNOTAVAIL");
  CHECK_EQ(lns_net_check_connect_v4(1, ipv4_be(8, 8, 8, 8)), -ENETUNREACH,
           "NEG: isolated netns connect 8.8.8.8 -> -ENETUNREACH");
  CHECK_EQ(lns_net_check_connect_v4(1, ipv4_be(10, 0, 2, 2)), -ENETUNREACH,
           "NEG: isolated netns connect host gateway 10.0.2.2 -> -ENETUNREACH");
  CHECK_EQ(lns_net_check_connect_v6(1, v6_ext), -ENETUNREACH,
           "NEG: isolated netns connect external IPv6 -> -ENETUNREACH");
}

/* ========================================================================= */
/* Part E: Mount namespace & srt-bwrap/bwrap sequence + /proc/self/fd/<N>/sub */
/* ========================================================================= */

static void test_mnt_ns_bwrap_and_ro(void) {
  static struct lns_mnt_ns root_ns, ns1, ns2;
  lns_mnt_ns_init_root(&root_ns);
  lns_mnt_ns_copy(&ns1, &root_ns, 1);

  char host_out[LINUX_MNT_PATH_MAX];
  char tmpfs_dir[LINUX_MNT_PATH_MAX];
  char ns_cwd[LINUX_MNT_PATH_MAX];
  const struct lns_mnt_ent *ent = 0;

  /* 1. mount(NULL, "/", NULL, MS_REC | MS_SILENT | MS_SLAVE, NULL) */
  CHECK_EQ(lns_mnt_mount(&ns1, 1, "/", "", "/", "",
                         L_MS_REC | L_MS_SILENT | L_MS_SLAVE, 0,
                         0, tmpfs_dir, sizeof(tmpfs_dir)),
           0, "bwrap step 1: MS_SLAVE | MS_REC on /");
  CHECK_EQ(lns_mnt_ent_at(&ns1, 0)->prop, LNS_PROP_SLAVE,
           "/ prop updated to SLAVE");

  /* 2. mount("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, NULL) */
  CHECK_EQ(lns_mnt_mount(&ns1, 1, "/", "tmpfs", "/tmp", "tmpfs",
                         L_MS_NOSUID | L_MS_NODEV, 0, 0, tmpfs_dir,
                         sizeof(tmpfs_dir)),
           0, "bwrap step 2: mount tmpfs at /tmp");
  CHECK_EQ(strcmp(tmpfs_dir, "/tmp/.mntns_1_1"), 0,
           "tmpfs isolated backing /tmp/.mntns_1_1");

  /* 3. chdir("/tmp") & self-bind newroot/newroot */
  snprintf(ns_cwd, sizeof(ns_cwd), "/tmp");
  CHECK_EQ(lns_mnt_mount(&ns1, 1, ns_cwd, "newroot", "newroot", "",
                         L_MS_MGC_VAL | L_MS_BIND | L_MS_REC | L_MS_SILENT, 0,
                         0, 0, 0),
           0, "bwrap step 3: self-bind newroot/newroot");
  CHECK_EQ(lns_mnt_resolve(&ns1, "/tmp/newroot/etc", host_out,
                           sizeof(host_out), &ent),
           0, "resolve inside self-bound newroot");
  CHECK_EQ(strcmp(host_out, "/tmp/.mntns_1_1/newroot/etc"), 0,
           "self-bound newroot resolves into tmpfs backing");

  /* 4. pivot_root("/tmp", "oldroot") */
  CHECK_EQ(lns_mnt_pivot_root(&ns1, ns_cwd, sizeof(ns_cwd), "/tmp", "oldroot",
                              1),
           0, "bwrap step 4: pivot_root(/tmp, oldroot)");
  CHECK_EQ(strcmp(ns_cwd, "/"), 0, "pivot_root updates cwd /tmp -> /");
  CHECK_EQ(lns_mnt_resolve(&ns1, "/oldroot/usr/bin/true", host_out,
                           sizeof(host_out), &ent),
           0, "oldroot/usr/bin/true resolves to host /usr/bin/true");
  CHECK_EQ(strcmp(host_out, "/usr/bin/true"), 0,
           "oldroot host path preserved");

  /* 5. ro-bind /oldroot/usr -> /newroot/usr + remount RO + proc + devpts */
  CHECK_EQ(lns_mnt_mount(&ns1, 1, "/", "/oldroot/usr", "/newroot/usr", "",
                         L_MS_MGC_VAL | L_MS_BIND | L_MS_REC, 0, 0, 0, 0),
           0, "bwrap step 5a: bind /oldroot/usr -> /newroot/usr");
  CHECK_EQ(lns_mnt_mount(&ns1, 1, "/", "none", "/newroot/usr", "",
                         L_MS_REMOUNT | L_MS_BIND | L_MS_RDONLY | L_MS_NOSUID,
                         0, 0, 0, 0),
           0, "bwrap step 5b: remount /newroot/usr MS_RDONLY");
  CHECK_EQ(lns_mnt_is_ro(&ns1, "/newroot/usr/bin/true"), 1,
           "/newroot/usr/bin/true is rdonly");
  CHECK_EQ(lns_mnt_is_ro(&ns1, "/newroot/etc/foo"), 0,
           "/newroot/etc/foo is writable");

  CHECK_EQ(lns_mnt_mount(&ns1, 1, "/", "oldroot/proc", "/newroot/proc", "",
                         L_MS_BIND | L_MS_REC, 0, 0, 0, 0),
           0, "bwrap step 5c: bind oldroot/proc -> /newroot/proc");
  CHECK_EQ(lns_mnt_mount(&ns1, 1, "/", "devpts", "/newroot/dev/pts", "devpts",
                         L_MS_NOSUID | L_MS_NOEXEC, 0, 0, tmpfs_dir,
                         sizeof(tmpfs_dir)),
           0, "bwrap step 5d: mount devpts at /newroot/dev/pts");
  CHECK_EQ(strcmp(tmpfs_dir, "/tmp/.mntns_1_2"), 0,
           "devpts backing /tmp/.mntns_1_2");
  CHECK_EQ(lns_mnt_mount(&ns1, 1, "/", "/oldroot/etc/resolv.conf",
                         "/newroot/etc/resolv.conf", "", L_MS_BIND, 1, 0, 0, 0),
           0, "bwrap step 5e: file bind mount resolv.conf");
  CHECK_EQ(lns_mnt_resolve(&ns1, "/newroot/etc/resolv.conf", host_out,
                           sizeof(host_out), &ent),
           0, "file bind resolves exact file");
  CHECK_EQ(strcmp(host_out, "/etc/resolv.conf"), 0,
           "file bind target host /etc/resolv.conf");
  CHECK_EQ(lns_mnt_resolve(&ns1, "/newroot/etc/resolv.conf/sub", host_out,
                           sizeof(host_out), &ent),
           -ENOTDIR, "NEG: file bind rejects child traversal (-ENOTDIR)");

  /* 6. umount2("/oldroot", MNT_DETACH) */
  CHECK_EQ(lns_mnt_umount2(&ns1, "/", "/tmp/.mntns_1_1", "/oldroot",
                           L_MNT_DETACH),
           0, "bwrap step 6: umount2(/oldroot, MNT_DETACH)");
  CHECK_EQ(lns_mnt_resolve(&ns1, "/oldroot/usr", host_out, sizeof(host_out),
                           &ent),
           0, "detached /oldroot no longer reaches host /usr");
  CHECK_EQ(strcmp(host_out, "/tmp/.mntns_1_1/oldroot/usr"), 0,
           "/oldroot now hits underlying tmpfs dir");
  CHECK_EQ(lns_mnt_resolve(&ns1, "/newroot/usr/bin/true", host_out,
                           sizeof(host_out), &ent),
           0, "/newroot/usr survives umount2(/oldroot)");
  CHECK_EQ(strcmp(host_out, "/usr/bin/true"), 0,
           "/newroot/usr still resolves to host /usr/bin/true");

  /* 7. chdir("/newroot") + pivot_root(".", ".") + umount2(".", MNT_DETACH) */
  snprintf(ns_cwd, sizeof(ns_cwd), "/newroot");
  CHECK_EQ(lns_mnt_pivot_root(&ns1, ns_cwd, sizeof(ns_cwd), ".", ".", 1), 0,
           "bwrap step 7a: pivot_root(., .)");
  CHECK_EQ(strcmp(ns_cwd, "/"), 0, "pivot_root(., .) updates cwd to /");
  CHECK_EQ(lns_mnt_umount2(&ns1, ns_cwd, "/tmp/.mntns_1_1", ".", L_MNT_DETACH),
           0, "bwrap step 7b: umount2(., MNT_DETACH) pops stacked oldroot");

  CHECK_EQ(lns_mnt_resolve(&ns1, "/usr/bin/true", host_out, sizeof(host_out),
                           &ent),
           0, "final container /usr/bin/true -> /usr/bin/true");
  CHECK_EQ(strcmp(host_out, "/usr/bin/true"), 0,
           "final container host_src == /usr/bin/true");
  CHECK_EQ(lns_mnt_is_ro(&ns1, "/usr/bin/true"), 1,
           "final container /usr/bin/true enforces -EROFS");
  CHECK_EQ(lns_mnt_is_ro(&ns1, "/dev/pts/0"), 0,
           "final container /dev/pts is rw");
  CHECK_EQ(lns_mnt_resolve(&ns1, "/proc/self/mountinfo", host_out,
                           sizeof(host_out), &ent),
           0, "final container /proc/self/mountinfo resolves");
  CHECK_EQ(strcmp(host_out, "/proc/self/mountinfo"), 0,
           "/proc/self/mountinfo -> host /proc/self/mountinfo");

  /* 8. mount_setattr toggle RDONLY */
  CHECK_EQ(lns_mnt_setattr(&ns1, "/usr", L_AT_EMPTY_PATH | L_AT_RECURSIVE, 0,
                           L_MOUNT_ATTR_RDONLY, 0),
           0, "mount_setattr clear RDONLY");
  CHECK_EQ(lns_mnt_is_ro(&ns1, "/usr/bin/true"), 0,
           "/usr writable after RDONLY cleared");
  CHECK_EQ(lns_mnt_setattr(&ns1, "/usr", L_AT_EMPTY_PATH | L_AT_RECURSIVE,
                           L_MOUNT_ATTR_RDONLY | L_MOUNT_ATTR_NOSUID, 0, 0),
           0, "mount_setattr set RDONLY|NOSUID");
  CHECK_EQ(lns_mnt_is_ro(&ns1, "/usr/bin/true"), 1,
           "/usr rdonly restored by mount_setattr");

  /* 9. mountinfo rendering & copy-on-fork */
  char mline[1200];
  int mfound = 0;
  for (int i = 0; i < ns1.count; i++) {
    const struct lns_mnt_ent *me = lns_mnt_ent_at(&ns1, i);
    if (me && me->active && strcmp(me->dst, "/usr") == 0) {
      int ml = lns_mnt_render_mountinfo_line(me, mline, sizeof(mline));
      CHECK(ml > 0, "mountinfo line rendered for /usr");
      CHECK(strstr(mline, " /usr ro,") != 0,
            "mountinfo /usr line reports ro,");
      mfound = 1;
    }
  }
  CHECK_EQ(mfound, 1, "found /usr entry in mountinfo");

  lns_mnt_ns_copy(&ns2, &ns1, 2);
  CHECK_EQ(ns2.count, ns1.count, "ns copy preserves mount count");
  CHECK_EQ(lns_mnt_is_ro(&ns2, "/usr/bin/true"), 1, "ns copy preserves ro");
  CHECK_EQ(lns_mnt_setattr(&ns2, "/usr", L_AT_EMPTY_PATH, 0,
                           L_MOUNT_ATTR_RDONLY, 0),
           0, "ns2 mount_setattr clear ro");
  CHECK_EQ(lns_mnt_is_ro(&ns1, "/usr/bin/true"), 1,
           "parent ns1 unaffected by child ns2 mount_setattr");

  /* 10. /proc/self/fd/<N>/<subpath> parser */
  int pfd = -1;
  const char *sub = 0;
  CHECK_EQ(lns_parse_fd_subpath("/proc/self/fd/5/uid_map", 42, &pfd, &sub), 1,
           "parse /proc/self/fd/5/uid_map");
  CHECK_EQ(pfd, 5, "parsed fd == 5");
  CHECK_EQ(strcmp(sub, "uid_map"), 0, "parsed subpath == uid_map");

  CHECK_EQ(lns_parse_fd_subpath("/proc/42/fd/7/gid_map", 42, &pfd, &sub), 1,
           "parse /proc/42/fd/7/gid_map for self=42");
  CHECK_EQ(pfd, 7, "parsed fd == 7");
  CHECK_EQ(strcmp(sub, "gid_map"), 0, "parsed subpath == gid_map");

  CHECK_EQ(lns_parse_fd_subpath("/proc/99/fd/7/gid_map", 42, &pfd, &sub), 0,
           "NEG: foreign /proc/99/fd/... rejected");
  CHECK_EQ(lns_parse_fd_subpath("/dev/fd/3/sub/a", 42, &pfd, &sub), 1,
           "parse /dev/fd/3/sub/a");
  CHECK_EQ(pfd, 3, "parsed /dev/fd fd == 3");
  CHECK_EQ(strcmp(sub, "sub/a"), 0, "parsed /dev/fd subpath == sub/a");
  CHECK_EQ(lns_parse_fd_subpath("/proc/self/fd/5", 42, &pfd, &sub), 0,
           "bare /proc/self/fd/5 without subpath not treated as fd subpath");
  CHECK_EQ(lns_parse_fd_subpath("/proc/self/fd/5/", 42, &pfd, &sub), 0,
           "trailing slash only /proc/self/fd/5/ not treated as subpath");

  /* 11. /proc/{self,<pid>}/{root,cwd}[/<subpath>] magic link parser */
  int mvpid = -1, is_root = -1, has_sub = -1;
  const char *msub = 0;
  CHECK_EQ(lns_parse_proc_magic_link("/proc/self/root", &mvpid, &is_root,
                                     &has_sub, &msub),
           1, "parse bare /proc/self/root");
  CHECK_EQ(mvpid, 0, "/proc/self/root vpid == 0");
  CHECK_EQ(is_root, 1, "/proc/self/root is_root == 1");
  CHECK_EQ(has_sub, 0, "/proc/self/root has_sub == 0");
  CHECK_EQ(strcmp(msub, ""), 0, "/proc/self/root sub == ''");

  CHECK_EQ(lns_parse_proc_magic_link("/proc/self/root/", &mvpid, &is_root,
                                     &has_sub, &msub),
           1, "parse trailing-slash /proc/self/root/");
  CHECK_EQ(has_sub, 1, "/proc/self/root/ has_sub == 1 (follows)");
  CHECK_EQ(strcmp(msub, ""), 0, "/proc/self/root/ sub == ''");

  CHECK_EQ(lns_parse_proc_magic_link("/proc/self/root/etc/os-release", &mvpid,
                                     &is_root, &has_sub, &msub),
           1, "parse /proc/self/root/etc/os-release");
  CHECK_EQ(mvpid, 0, "self root sub vpid == 0");
  CHECK_EQ(is_root, 1, "self root sub is_root == 1");
  CHECK_EQ(has_sub, 1, "self root sub has_sub == 1");
  CHECK_EQ(strcmp(msub, "etc/os-release"), 0, "sub == etc/os-release");

  CHECK_EQ(lns_parse_proc_magic_link("/proc/self/cwd/../tmp", &mvpid, &is_root,
                                     &has_sub, &msub),
           1, "parse /proc/self/cwd/../tmp before .. collapse");
  CHECK_EQ(is_root, 0, "/proc/self/cwd is_root == 0");
  CHECK_EQ(has_sub, 1, "/proc/self/cwd/../tmp has_sub == 1");
  CHECK_EQ(strcmp(msub, "../tmp"), 0, "sub == ../tmp");

  CHECK_EQ(lns_parse_proc_magic_link("/proc/42/root/usr/bin", &mvpid, &is_root,
                                     &has_sub, &msub),
           1, "parse /proc/42/root/usr/bin");
  CHECK_EQ(mvpid, 42, "vpid == 42");
  CHECK_EQ(is_root, 1, "is_root == 1");
  CHECK_EQ(has_sub, 1, "has_sub == 1");
  CHECK_EQ(strcmp(msub, "usr/bin"), 0, "sub == usr/bin");

  CHECK_EQ(lns_parse_proc_magic_link("/proc/42/cwd", &mvpid, &is_root,
                                     &has_sub, &msub),
           1, "parse bare /proc/42/cwd");
  CHECK_EQ(mvpid, 42, "vpid == 42");
  CHECK_EQ(is_root, 0, "is_root == 0");
  CHECK_EQ(has_sub, 0, "has_sub == 0");

  CHECK_EQ(lns_parse_proc_magic_link("/proc/0/root", &mvpid, &is_root,
                                     &has_sub, &msub),
           0, "NEG: /proc/0/root rejected");
  CHECK_EQ(lns_parse_proc_magic_link("/proc/self/rootfs", &mvpid, &is_root,
                                     &has_sub, &msub),
           0, "NEG: /proc/self/rootfs rejected");
  CHECK_EQ(lns_parse_proc_magic_link("/proc/self/fd/3", &mvpid, &is_root,
                                     &has_sub, &msub),
           0, "NEG: /proc/self/fd/3 not magic root/cwd");
  CHECK_EQ(lns_parse_proc_magic_link("/proc/self/ns/mnt", &mvpid, &is_root,
                                     &has_sub, &msub),
           0, "NEG: /proc/self/ns/mnt not magic root/cwd");

  CHECK_EQ(lns_parse_proc_magic_link("/proc/self/exe", &mvpid, &is_root,
                                     &has_sub, &msub),
           1, "parse /proc/self/exe");
  CHECK_EQ(mvpid, 0, "/proc/self/exe vpid == 0");
  CHECK_EQ(is_root, 2, "/proc/self/exe is_root == 2 (exe)");
  CHECK_EQ(has_sub, 0, "/proc/self/exe has_sub == 0");

  CHECK_EQ(lns_parse_proc_magic_link("/proc/thread-self/exe", &mvpid, &is_root,
                                     &has_sub, &msub),
           1, "parse /proc/thread-self/exe");
  CHECK_EQ(mvpid, 0, "/proc/thread-self/exe vpid == 0");
  CHECK_EQ(is_root, 2, "/proc/thread-self/exe is_root == 2");
  CHECK_EQ(has_sub, 0, "/proc/thread-self/exe has_sub == 0");

  CHECK_EQ(lns_parse_proc_magic_link("/proc/thread-self/root/usr/bin", &mvpid,
                                     &is_root, &has_sub, &msub),
           1, "parse /proc/thread-self/root/usr/bin");
  CHECK_EQ(mvpid, 0, "thread-self root vpid == 0");
  CHECK_EQ(is_root, 1, "thread-self root is_root == 1");
  CHECK_EQ(has_sub, 1, "thread-self root has_sub == 1");
  CHECK_EQ(strcmp(msub, "usr/bin"), 0, "thread-self root sub == usr/bin");

  CHECK_EQ(lns_parse_proc_magic_link("/proc/thread-self/cwd", &mvpid, &is_root,
                                     &has_sub, &msub),
           1, "parse /proc/thread-self/cwd");
  CHECK_EQ(mvpid, 0, "thread-self cwd vpid == 0");
  CHECK_EQ(is_root, 0, "thread-self cwd is_root == 0");
  CHECK_EQ(has_sub, 0, "thread-self cwd has_sub == 0");

  CHECK_EQ(lns_parse_proc_magic_link("/proc/42/exe", &mvpid, &is_root,
                                     &has_sub, &msub),
           1, "parse /proc/42/exe");
  CHECK_EQ(mvpid, 42, "/proc/42/exe vpid == 42");
  CHECK_EQ(is_root, 2, "/proc/42/exe is_root == 2");
  CHECK_EQ(has_sub, 0, "/proc/42/exe has_sub == 0");

  CHECK_EQ(lns_parse_proc_magic_link("/proc/self/exe/sub", &mvpid, &is_root,
                                     &has_sub, &msub),
           1, "parse /proc/self/exe/sub (has_sub caught by expander)");
  CHECK_EQ(is_root, 2, "/proc/self/exe/sub is_root == 2");
  CHECK_EQ(has_sub, 1, "/proc/self/exe/sub has_sub == 1");

  CHECK_EQ(lns_parse_proc_magic_link("/proc/self/exes", &mvpid, &is_root,
                                     &has_sub, &msub),
           0, "NEG: /proc/self/exes rejected");

  CHECK_EQ(lns_parse_fd_subpath("/proc/self/fd/20/lib/x86_64-linux-gnu/vdpau",
                                42, &pfd, &sub),
           1, "parse capsule-capture-libs /proc/self/fd/20/lib/... path");
  CHECK_EQ(pfd, 20, "parsed capsule-capture-libs fd == 20");
  CHECK_EQ(strcmp(sub, "lib/x86_64-linux-gnu/vdpau"), 0,
           "parsed capsule-capture-libs subpath");

  /* srt-bwrap /oldroot mount-anchor test:
   * Bind /home -> /newroot/run/host/home AND /newroot/home, then pivot_root
   * ("/newroot", "oldroot"). Opening /oldroot + openat(oldroot_fd, "home/hobby")
   * stays anchored on the oldroot mount so readlink returns "/oldroot/home/hobby"
   * rather than "/run/host/home/hobby" or "/home/hobby". */
  {
    static struct lns_mnt_ns ns2;
    const struct lns_mnt_ent *ent2 = 0;
    char tmp_dir2[128];
    char cwd2[128];
    char ns_joined[256];
    char host2[256];
    char rel2[256];
    uint32_t oldroot_id = 0;

    lns_mnt_ns_init_root(&ns2);
    snprintf(cwd2, sizeof(cwd2), "/");
    CHECK_EQ(lns_mnt_mount(&ns2, 2, cwd2, "tmpfs", "/newroot", "tmpfs", 0, 0,
                           0, tmp_dir2, sizeof(tmp_dir2)),
             0, "anchor: mount tmpfs /newroot");
    CHECK_EQ(lns_mnt_mount(&ns2, 2, cwd2, "/home", "/newroot/run/host/home",
                           "", L_MS_BIND | L_MS_REC, 0, 0, 0, 0),
             0, "anchor: bind /home -> /newroot/run/host/home");
    CHECK_EQ(lns_mnt_mount(&ns2, 2, cwd2, "/home", "/newroot/home", "",
                           L_MS_BIND | L_MS_REC, 0, 0, 0, 0),
             0, "anchor: bind /home -> /newroot/home");
    CHECK_EQ(lns_mnt_pivot_root(&ns2, cwd2, sizeof(cwd2), "/newroot",
                                "/newroot/oldroot", 1),
             0, "anchor: pivot_root(/newroot, /newroot/oldroot)");

    CHECK_EQ(lns_mnt_resolve(&ns2, "/oldroot", host2, sizeof(host2), &ent2), 0,
             "anchor: resolve /oldroot");
    CHECK_EQ(strcmp(host2, "/"), 0, "anchor: /oldroot host == /");
    CHECK(ent2 != 0, "anchor: ent2 != NULL");
    oldroot_id = ent2 ? ent2->mnt_id : 0;
    CHECK(oldroot_id != 0, "anchor: /oldroot has nonzero mnt_id");

    CHECK_EQ(lns_mnt_resolve_anchor(&ns2, oldroot_id, "", ns_joined,
                                    sizeof(ns_joined)),
             0, "anchor: /oldroot resolves back via mnt_id");
    CHECK_EQ(strcmp(ns_joined, "/oldroot"), 0,
             "anchor: /oldroot ns path == /oldroot");

    CHECK_EQ(lns_mnt_resolve(&ns2, "/oldroot/home/hobby", host2, sizeof(host2),
                             &ent2),
             0, "anchor: resolve /oldroot/home/hobby");
    CHECK_EQ(strcmp(host2, "/home/hobby"), 0,
             "anchor: /oldroot/home/hobby host == /home/hobby");
    CHECK(ent2 != 0, "anchor: ent2 != NULL for subpath");
    CHECK_EQ(ent2 ? ent2->mnt_id : 0, oldroot_id,
             "anchor: /oldroot/home/hobby stays on oldroot mnt_id");

    size_t dlen = ent2 ? strlen(ent2->dst) : 0;
    snprintf(rel2, sizeof(rel2), "%s",
             &"/oldroot/home/hobby"[dlen == 1 ? 0 : dlen]);
    CHECK_EQ(lns_mnt_resolve_anchor(&ns2, ent2 ? ent2->mnt_id : 0, rel2,
                                    ns_joined, sizeof(ns_joined)),
             0, "anchor: resolve_anchor returns /oldroot/home/hobby");
    CHECK_EQ(strcmp(ns_joined, "/oldroot/home/hobby"), 0,
             "anchor: readlink returns /oldroot/home/hobby (not /run/host/home)");
    lns_mnt_ns_destroy(&ns2);
  }

  /* High-count (>256) bwrap bind-mount stress test (600 binds + pivot + umount) */
  {
    static struct lns_mnt_ns ns3;
    const struct lns_mnt_ent *ent3 = 0;
    char tmp_dir3[128], cwd3[128], dst3[128], src3[128], host3[256];
    lns_mnt_ns_init_root(&ns3);
    snprintf(cwd3, sizeof(cwd3), "/");
    CHECK_EQ(lns_mnt_mount(&ns3, 3, cwd3, "tmpfs", "/newroot", "tmpfs", 0, 0,
                           0, tmp_dir3, sizeof(tmp_dir3)),
             0, "scale: mount tmpfs /newroot");
    for (int i = 0; i < 600; i++) {
      snprintf(src3, sizeof(src3), "/usr/lib/libfoo_%d.so", i);
      snprintf(dst3, sizeof(dst3), "/newroot/overrides/lib/libfoo_%d.so", i);
      int mr = lns_mnt_mount(&ns3, 3, cwd3, src3, dst3, "",
                             L_MS_BIND | L_MS_RDONLY, 1, 0, 0, 0);
      if (mr != 0) {
        CHECK_EQ(mr, 0, "scale: 600 file bind mount failed early");
        break;
      }
    }
    CHECK(ns3.count >= 605, "scale: mount table holds >600 entries");
    CHECK_EQ(lns_mnt_pivot_root(&ns3, cwd3, sizeof(cwd3), "/newroot",
                                "/newroot/oldroot", 1),
             0, "scale: pivot_root after 600 mounts");
    CHECK_EQ(lns_mnt_resolve(&ns3, "/overrides/lib/libfoo_599.so", host3,
                             sizeof(host3), &ent3),
             0, "scale: resolve 600th mount after pivot_root");
    CHECK_EQ(strcmp(host3, "/usr/lib/libfoo_599.so"), 0,
             "scale: 600th mount resolves to host path");
    CHECK_EQ(lns_mnt_mount(&ns3, 3, cwd3, "/oldroot/run/user/1000/pulse/native",
                           "/run/user/1000/pulse/native", "", L_MS_BIND, 1, 0,
                           0, 0),
             0, "file bind /oldroot/run/user/1000/pulse/native into container");
    CHECK_EQ(lns_mnt_umount2(&ns3, cwd3, "/", "/oldroot", L_MNT_DETACH), 0,
             "scale: umount2(/oldroot, MNT_DETACH)");
    CHECK_EQ(lns_mnt_resolve(&ns3, "/overrides/lib/libfoo_599.so", host3,
                             sizeof(host3), &ent3),
             0, "scale: 600th mount survives umount2(/oldroot)");
    CHECK_EQ(lns_mnt_resolve(&ns3, "/run/user/1000/pulse/native", host3,
                             sizeof(host3), &ent3),
             0, "resolve bind-mounted pulse socket after umount2(/oldroot)");
    CHECK_EQ(strcmp(host3, "/run/user/1000/pulse/native"), 0,
             "bind-mounted pulse socket maps to host socket");
    CHECK_EQ(lns_mnt_resolve(&ns3, "/run/user/1000/pulse/native/sub", host3,
                             sizeof(host3), &ent3),
             -ENOTDIR, "NEG: file-bind pulse socket rejects child traversal");
    CHECK_EQ(lns_mnt_mount(&ns3, 3, cwd3, "/oldroot", "/run/host", "",
                           L_MS_BIND | L_MS_REC, 0, 0, 0, 0),
             0, "bind /oldroot -> /run/host (wait: detached, test on fresh ns4)");
    lns_mnt_ns_destroy(&ns3);
  }
  {
    static struct lns_mnt_ns ns4;
    const struct lns_mnt_ent *ent4 = 0;
    char tmp_dir4[128], cwd4[128], host4[256], tgt4[256];
    lns_mnt_ns_init_root(&ns4);
    snprintf(cwd4, sizeof(cwd4), "/");
    CHECK_EQ(lns_mnt_mount(&ns4, 4, cwd4, "tmpfs", "/newroot", "tmpfs", 0, 0,
                           0, tmp_dir4, sizeof(tmp_dir4)),
             0, "pv-interp: mount tmpfs /newroot");
    CHECK_EQ(lns_mnt_mount(&ns4, 4, cwd4, "/", "/newroot/run/host", "",
                           L_MS_BIND | L_MS_REC, 0, 0, 0, 0),
             0, "pv-interp: bind / -> /newroot/run/host");
    CHECK_EQ(lns_mnt_mount(&ns4, 4, cwd4, "/pv-rt/usr", "/newroot/usr", "",
                           L_MS_BIND | L_MS_REC, 0, 0, 0, 0),
             0, "pv-interp: bind /pv-rt/usr -> /newroot/usr");
    CHECK_EQ(lns_mnt_mount(&ns4, 4, cwd4, "/host/cef/steamwebhelper",
                           "/newroot/app/steamwebhelper", "", L_MS_BIND, 1, 0,
                           0, 0),
             0, "pv-exe: file-bind host exe to /newroot/app/steamwebhelper");
    CHECK_EQ(lns_mnt_pivot_root(&ns4, cwd4, sizeof(cwd4), "/newroot",
                                "/newroot/oldroot", 1),
             0, "pv-interp: pivot_root");
    CHECK_EQ(lns_mnt_umount2(&ns4, cwd4, "/", "/oldroot", L_MNT_DETACH), 0,
             "pv-interp: umount2(/oldroot)");
    CHECK_EQ(lns_mnt_resolve(&ns4, "/usr/lib64/ld-linux-x86-64.so.2", host4,
                             sizeof(host4), &ent4),
             0, "pv-interp: resolve container ld.so symlink path");
    CHECK_EQ(strcmp(host4, "/pv-rt/usr/lib64/ld-linux-x86-64.so.2"), 0,
             "pv-interp: container symlink lives in /pv-rt/usr");
    CHECK_EQ(lns_chroot_symlink("/", "/usr/lib64/ld-linux-x86-64.so.2",
                                "/run/host/lib64/ld-linux-x86-64.so.2", tgt4,
                                sizeof(tgt4)),
             0, "pv-interp: reroot /run/host target in ns coords");
    CHECK_EQ(lns_mnt_resolve(&ns4, tgt4, host4, sizeof(host4), &ent4), 0,
             "pv-interp: resolve /run/host/lib64/ld.so -> host /lib64/ld.so");
    CHECK_EQ(strcmp(host4, "/lib64/ld-linux-x86-64.so.2"), 0,
             "pv-interp: final host path is /lib64/ld-linux-x86-64.so.2");

    /* Reverse host exe path back to container path for readlink(/proc/self/exe) */
    char rev4[256];
    CHECK_EQ(lns_mnt_reverse(&ns4, "/host/cef/steamwebhelper", rev4, sizeof(rev4)),
             0, "pv-exe: reverse host exe path inside mnt_ns");
    CHECK_EQ(strcmp(rev4, "/app/steamwebhelper"), 0,
             "pv-exe: reversed exe path is /app/steamwebhelper");
    CHECK_EQ(lns_mnt_resolve(&ns4, rev4, host4, sizeof(host4), &ent4), 0,
             "pv-exe: resolve /app/steamwebhelper -> host path");
    CHECK_EQ(strcmp(host4, "/host/cef/steamwebhelper"), 0,
             "pv-exe: resolved host path matches /host/cef/steamwebhelper");
    lns_mnt_ns_destroy(&ns4);
  }
  lns_mnt_ns_destroy(&root_ns);
  lns_mnt_ns_destroy(&ns1);
  lns_mnt_ns_destroy(&ns2);
}

int main(void) {
  test_cred_root_and_drop();
  test_cred_keepcaps_and_capbset();
  test_cred_exec_suid_and_no_new_privs();
  test_cred_dac_and_signal_isolation();
  test_userns_maps_and_cve_2014_8989();
  test_chroot_escape_prevention();
  test_netns_isolation();
  test_mnt_ns_bwrap_and_ro();

  printf("linux_cred_ns_test_host: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
