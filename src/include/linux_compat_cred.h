#ifndef HOBBYOS_LINUX_COMPAT_CRED_H
#define HOBBYOS_LINUX_COMPAT_CRED_H

#include <stdint.h>

/*
 * Linux credentials, capabilities, and no_new_privs (Gate C6a).
 *
 * Pure core functions (lcred_*) compile both in freestanding HobbyOS kernels
 * (x86_64 and ARM64) and in host-side differential tests (-DHOST_TEST).
 * Process-keyed kernel hooks and syscall handlers live in linux_compat_cred.c.
 */

#define LINUX_NGROUPS_MAX 32
#define LINUX_CAP_LAST_CAP 40
#define LINUX_CAP_FULL_MASK ((1ULL << (LINUX_CAP_LAST_CAP + 1)) - 1ULL)

/* Linux UAPI capability numbers (uapi/linux/capability.h) */
#define L_CAP_CHOWN              0
#define L_CAP_DAC_OVERRIDE       1
#define L_CAP_DAC_READ_SEARCH    2
#define L_CAP_FOWNER             3
#define L_CAP_FSETID             4
#define L_CAP_KILL               5
#define L_CAP_SETGID             6
#define L_CAP_SETUID             7
#define L_CAP_SETPCAP            8
#define L_CAP_LINUX_IMMUTABLE    9
#define L_CAP_NET_BIND_SERVICE  10
#define L_CAP_NET_BROADCAST     11
#define L_CAP_NET_ADMIN         12
#define L_CAP_NET_RAW           13
#define L_CAP_IPC_LOCK          14
#define L_CAP_IPC_OWNER         15
#define L_CAP_SYS_MODULE        16
#define L_CAP_SYS_RAWIO         17
#define L_CAP_SYS_CHROOT        18
#define L_CAP_SYS_PTRACE        19
#define L_CAP_SYS_PACCT         20
#define L_CAP_SYS_ADMIN         21
#define L_CAP_SYS_BOOT          22
#define L_CAP_SYS_NICE          23
#define L_CAP_SYS_RESOURCE      24
#define L_CAP_SYS_TIME          25
#define L_CAP_SYS_TTY_CONFIG    26
#define L_CAP_MKNOD             27
#define L_CAP_LEASE             28
#define L_CAP_AUDIT_WRITE       29
#define L_CAP_AUDIT_CONTROL     30
#define L_CAP_SETFCAP           31
#define L_CAP_MAC_OVERRIDE      32
#define L_CAP_MAC_ADMIN         33
#define L_CAP_SYSLOG            34
#define L_CAP_WAKE_ALARM        35
#define L_CAP_BLOCK_SUSPEND     36
#define L_CAP_AUDIT_READ        37
#define L_CAP_PERFMON           38
#define L_CAP_BPF               39
#define L_CAP_CHECKPOINT_RESTORE 40

/* Linux UAPI capget/capset versions */
#define L_LINUX_CAPABILITY_VERSION_1 0x19980330u
#define L_LINUX_CAPABILITY_VERSION_2 0x20071026u
#define L_LINUX_CAPABILITY_VERSION_3 0x20080522u

/* Filesystem-related effective capability mask cleared when fsuid leaves 0 */
#define L_CAP_FS_MASK                                                          \
  ((1ULL << L_CAP_CHOWN) | (1ULL << L_CAP_DAC_OVERRIDE) |                      \
   (1ULL << L_CAP_DAC_READ_SEARCH) | (1ULL << L_CAP_FOWNER) |                  \
   (1ULL << L_CAP_FSETID) | (1ULL << L_CAP_LINUX_IMMUTABLE) |                  \
   (1ULL << L_CAP_MKNOD) | (1ULL << L_CAP_MAC_OVERRIDE))

/* Access check masks matching POSIX R_OK / W_OK / X_OK */
#define L_CRED_X_OK 1
#define L_CRED_W_OK 2
#define L_CRED_R_OK 4

struct l_cap_header {
  uint32_t version;
  int32_t pid;
};

struct l_cap_data {
  uint32_t effective;
  uint32_t permitted;
  uint32_t inheritable;
};

/* Per-task Linux credential state.  IDs are stored in host (init_user_ns)
   coordinates (kuid/kgid) and translated at syscall boundaries. */
struct linux_cred {
  uint32_t uid;
  uint32_t euid;
  uint32_t suid;
  uint32_t fsuid;
  uint32_t gid;
  uint32_t egid;
  uint32_t sgid;
  uint32_t fsgid;
  uint32_t ngroups;
  uint32_t groups[LINUX_NGROUPS_MAX];
  uint64_t cap_effective;
  uint64_t cap_permitted;
  uint64_t cap_inheritable;
  uint64_t cap_bounding;
  uint64_t cap_ambient;
  uint8_t no_new_privs;
  uint8_t keepcaps;
  uint8_t dumpable;
  uint8_t initialized;
  uint32_t slot_seq;
};

/* ---- Pure Linux credential state machine (host-testable) ----------------- */

void lcred_init_root(struct linux_cred *c);
int lcred_capable(const struct linux_cred *c, int cap);
int lcred_in_group(const struct linux_cred *c, uint32_t gid);

/* root_kuid is the host uid mapped to uid 0 in the caller's current userns
   (0 in init_user_ns; (uint32_t)-1 if uid 0 is unmapped in a child userns). */
int lcred_setuid_ns(struct linux_cred *c, uint32_t kuid, uint32_t root_kuid);
int lcred_setgid_ns(struct linux_cred *c, uint32_t kgid);
int lcred_setreuid_ns(struct linux_cred *c, uint32_t ruid, uint32_t euid,
                      uint32_t root_kuid);
int lcred_setregid_ns(struct linux_cred *c, uint32_t rgid, uint32_t egid);
int lcred_setresuid_ns(struct linux_cred *c, uint32_t ruid, uint32_t euid,
                       uint32_t suid, uint32_t root_kuid);
int lcred_setresgid_ns(struct linux_cred *c, uint32_t rgid, uint32_t egid,
                       uint32_t sgid);
uint32_t lcred_setfsuid_ns(struct linux_cred *c, uint32_t fsuid,
                           uint32_t root_kuid);
uint32_t lcred_setfsgid_ns(struct linux_cred *c, uint32_t fsgid);

int lcred_setgroups(struct linux_cred *c, int size, const uint32_t *kgids,
                    int setgroups_denied);
int lcred_capset(struct linux_cred *c, uint64_t eff, uint64_t prm,
                 uint64_t inh);

int lcred_prctl_capbset_read(const struct linux_cred *c, uint64_t cap);
int lcred_prctl_capbset_drop(struct linux_cred *c, uint64_t cap);
int lcred_prctl_set_keepcaps(struct linux_cred *c, uint64_t val);
int lcred_prctl_get_keepcaps(const struct linux_cred *c);
int lcred_prctl_set_no_new_privs(struct linux_cred *c, uint64_t a2,
                                 uint64_t a3, uint64_t a4, uint64_t a5);
int lcred_prctl_get_no_new_privs(const struct linux_cred *c, uint64_t a2,
                                 uint64_t a3, uint64_t a4, uint64_t a5);

/* Apply Linux execve credential transitions (S_ISUID/S_ISGID honored unless
   no_new_privs is set; capabilities recalculated). */
void lcred_on_exec(struct linux_cred *c, uint32_t file_mode, uint32_t file_uid,
                   uint32_t file_gid, uint32_t root_kuid, int honor_suid);

/* Grant full capabilities inside a newly entered user namespace. */
void lcred_enter_userns(struct linux_cred *c);

/* DAC permission check against host inode mode/uid/gid.
   in_init_userns: 1 if caller is in init_user_ns (CAP_DAC_OVERRIDE applies to
   host files); 0 if in a child userns (userns-local caps do NOT bypass host
   inode DAC!).  Returns 0 or -EACCES. */
int lcred_check_perm(const struct linux_cred *c, uint32_t file_mode,
                     uint32_t file_uid, uint32_t file_gid, int want_rwx,
                     int use_real_ids, int in_init_userns);

/* Check whether sender may send signal `sig` to target (Linux check_kill_permission). */
int lcred_can_signal(const struct linux_cred *sender,
                     const struct linux_cred *target, int sig,
                     int sender_capable_in_target_ns);

#ifndef HOST_TEST
/* ---- Kernel process-table integration hooks ------------------------------ */
struct process;
struct trap_frame;
struct k_stat;

void linux_cred_slot_reset(struct process *p);
void linux_cred_on_fork(struct process *parent, struct process *child);
void linux_cred_on_clone(struct process *creator, struct process *thr);
void linux_cred_on_exec_transfer(struct process *old_cur,
                                 struct process *leader);
void linux_cred_on_exec(struct process *p, uint32_t file_mode,
                        uint32_t file_uid, uint32_t file_gid);
void linux_cred_enter_userns(struct process *p);

/* Helper for SO_PEERCRED / SCM_CREDENTIALS / /proc/self/status. */
void linux_cred_get_ids(struct process *p, uint32_t *uid_out,
                        uint32_t *gid_out);
int linux_cred_get_snapshot(struct process *p, struct linux_cred *out);

int linux_cred_capable(struct process *p, int cap);
int linux_cred_has_no_new_privs(struct process *p);
void linux_cred_set_no_new_privs_task(struct process *p);
void linux_cred_set_no_new_privs_if_seq(struct process *p,
                                        uint32_t expected_seq);
int linux_cred_check_perm(struct process *p, const struct k_stat *st,
                          int want_rwx, int use_real_ids);
int linux_cred_open_check(struct process *p, const char *abs_path, int flags);
int linux_cred_can_signal(struct process *sender, struct process *target,
                          int sig);

/* prctl hook: returns 1 if handled (writing *ret_out), 0 if not a cred op. */
int linux_cred_prctl(struct process *p, int op, uint64_t a2, uint64_t a3,
                     uint64_t a4, uint64_t a5, int64_t *ret_out);
#endif /* !HOST_TEST */

#endif /* HOBBYOS_LINUX_COMPAT_CRED_H */
