/*
 * src/kernel/linux_compat_cred.c — Linux per-task credentials, capabilities,
 * no_new_privs, and DAC permission checks (Gate C6a).
 *
 * Pure state-machine routines (lcred_*) compile both into the kernel (x86_64
 * and ARM64) and into host differential tests (-DHOST_TEST).  The x86_64
 * compat syscall table (l_tab_cred[]) and process-keyed wrappers live below
 * the pure core.
 */

#include "linux_compat_cred.h"

#ifdef HOST_TEST
#include <errno.h>
#include <stddef.h>
#else
#include "errno.h"
#include "fs.h"
#include "linux_compat.h"
#include "linux_syscall.h"
#include "lock.h"
#include "process.h"
#endif

/* ---- Pure Linux credential state machine -------------------------------- */

void lcred_init_root(struct linux_cred *c) {
  if (!c) return;
  uint8_t *b = (uint8_t *)c;
  for (unsigned i = 0; i < sizeof(*c); i++) b[i] = 0;
  c->cap_effective = LINUX_CAP_FULL_MASK;
  c->cap_permitted = LINUX_CAP_FULL_MASK;
  c->cap_inheritable = 0;
  c->cap_bounding = LINUX_CAP_FULL_MASK;
  c->cap_ambient = 0;
  c->no_new_privs = 0;
  c->keepcaps = 0;
  c->dumpable = 1;
  c->initialized = 1;
}

int lcred_capable(const struct linux_cred *c, int cap) {
  if (!c || cap < 0 || cap > LINUX_CAP_LAST_CAP) return 0;
  return (int)((c->cap_effective >> cap) & 1ULL);
}

int lcred_in_group(const struct linux_cred *c, uint32_t gid) {
  if (!c) return 0;
  for (uint32_t i = 0; i < c->ngroups && i < LINUX_NGROUPS_MAX; i++) {
    if (c->groups[i] == gid) return 1;
  }
  return 0;
}

/* Linux kernel/capability.c + security/commoncap.c cap_emulate_setxuid():
 * Apply capability drops/restores on uid/euid/suid transitions. */
static void lcred_emulate_setxuid(struct linux_cred *c, uint32_t old_uid,
                                  uint32_t old_euid, uint32_t old_suid,
                                  uint32_t root_kuid) {
  int had_root = (root_kuid != (uint32_t)-1) &&
                 (old_uid == root_kuid || old_euid == root_kuid ||
                  old_suid == root_kuid);
  int has_root = (root_kuid != (uint32_t)-1) &&
                 (c->uid == root_kuid || c->euid == root_kuid ||
                  c->suid == root_kuid);
  if (had_root && !has_root) {
    if (!c->keepcaps) {
      c->cap_permitted = 0;
      c->cap_effective = 0;
    }
    c->cap_ambient = 0;
  }
  if (root_kuid != (uint32_t)-1) {
    if (old_euid == root_kuid && c->euid != root_kuid) {
      c->cap_effective = 0;
    } else if (old_euid != root_kuid && c->euid == root_kuid) {
      c->cap_effective = c->cap_permitted;
    }
  }
}

static void lcred_emulate_setfsuid(struct linux_cred *c, uint32_t old_fsuid,
                                   uint32_t root_kuid) {
  if (root_kuid == (uint32_t)-1) return;
  if (old_fsuid == root_kuid && c->fsuid != root_kuid) {
    c->cap_effective &= ~L_CAP_FS_MASK;
  } else if (old_fsuid != root_kuid && c->fsuid == root_kuid) {
    c->cap_effective |= (c->cap_permitted & L_CAP_FS_MASK);
  }
}

int lcred_setuid_ns(struct linux_cred *c, uint32_t kuid, uint32_t root_kuid) {
  if (!c || kuid == (uint32_t)-1) return -EINVAL;
  uint32_t old_uid = c->uid, old_euid = c->euid, old_suid = c->suid;
  if (lcred_capable(c, L_CAP_SETUID)) {
    c->uid = kuid;
    c->euid = kuid;
    c->suid = kuid;
    c->fsuid = kuid;
  } else if (kuid == c->uid || kuid == c->suid) {
    c->euid = kuid;
    c->fsuid = kuid;
  } else {
    return -EPERM;
  }
  lcred_emulate_setxuid(c, old_uid, old_euid, old_suid, root_kuid);
  return 0;
}

int lcred_setgid_ns(struct linux_cred *c, uint32_t kgid) {
  if (!c || kgid == (uint32_t)-1) return -EINVAL;
  if (lcred_capable(c, L_CAP_SETGID)) {
    c->gid = kgid;
    c->egid = kgid;
    c->sgid = kgid;
    c->fsgid = kgid;
  } else if (kgid == c->gid || kgid == c->sgid) {
    c->egid = kgid;
    c->fsgid = kgid;
  } else {
    return -EPERM;
  }
  return 0;
}

int lcred_setreuid_ns(struct linux_cred *c, uint32_t ruid, uint32_t euid,
                      uint32_t root_kuid) {
  if (!c) return -EINVAL;
  uint32_t old_uid = c->uid, old_euid = c->euid, old_suid = c->suid;
  int priv = lcred_capable(c, L_CAP_SETUID);
  uint32_t new_uid = old_uid;
  uint32_t new_euid = old_euid;
  uint32_t new_suid = old_suid;

  if (ruid != (uint32_t)-1) {
    if (!priv && ruid != old_uid && ruid != old_euid) return -EPERM;
    new_uid = ruid;
  }
  if (euid != (uint32_t)-1) {
    if (!priv && euid != old_uid && euid != old_euid && euid != old_suid)
      return -EPERM;
    new_euid = euid;
  }
  if (ruid != (uint32_t)-1 || (euid != (uint32_t)-1 && euid != old_uid)) {
    new_suid = new_euid;
  }
  c->uid = new_uid;
  c->euid = new_euid;
  c->suid = new_suid;
  c->fsuid = new_euid;
  lcred_emulate_setxuid(c, old_uid, old_euid, old_suid, root_kuid);
  return 0;
}

int lcred_setregid_ns(struct linux_cred *c, uint32_t rgid, uint32_t egid) {
  if (!c) return -EINVAL;
  uint32_t old_gid = c->gid, old_egid = c->egid, old_sgid = c->sgid;
  int priv = lcred_capable(c, L_CAP_SETGID);
  uint32_t new_gid = old_gid;
  uint32_t new_egid = old_egid;
  uint32_t new_sgid = old_sgid;

  if (rgid != (uint32_t)-1) {
    if (!priv && rgid != old_gid && rgid != old_egid) return -EPERM;
    new_gid = rgid;
  }
  if (egid != (uint32_t)-1) {
    if (!priv && egid != old_gid && egid != old_egid && egid != old_sgid)
      return -EPERM;
    new_egid = egid;
  }
  if (rgid != (uint32_t)-1 || (egid != (uint32_t)-1 && egid != old_gid)) {
    new_sgid = new_egid;
  }
  c->gid = new_gid;
  c->egid = new_egid;
  c->sgid = new_sgid;
  c->fsgid = new_egid;
  return 0;
}

int lcred_setresuid_ns(struct linux_cred *c, uint32_t ruid, uint32_t euid,
                       uint32_t suid, uint32_t root_kuid) {
  if (!c) return -EINVAL;
  uint32_t old_uid = c->uid, old_euid = c->euid, old_suid = c->suid;
  int priv = lcred_capable(c, L_CAP_SETUID);

  if (!priv) {
    if (ruid != (uint32_t)-1 && ruid != old_uid && ruid != old_euid &&
        ruid != old_suid)
      return -EPERM;
    if (euid != (uint32_t)-1 && euid != old_uid && euid != old_euid &&
        euid != old_suid)
      return -EPERM;
    if (suid != (uint32_t)-1 && suid != old_uid && suid != old_euid &&
        suid != old_suid)
      return -EPERM;
  }
  if (ruid != (uint32_t)-1) c->uid = ruid;
  if (euid != (uint32_t)-1) c->euid = euid;
  if (suid != (uint32_t)-1) c->suid = suid;
  c->fsuid = c->euid;
  lcred_emulate_setxuid(c, old_uid, old_euid, old_suid, root_kuid);
  return 0;
}

int lcred_setresgid_ns(struct linux_cred *c, uint32_t rgid, uint32_t egid,
                       uint32_t sgid) {
  if (!c) return -EINVAL;
  uint32_t old_gid = c->gid, old_egid = c->egid, old_sgid = c->sgid;
  int priv = lcred_capable(c, L_CAP_SETGID);

  if (!priv) {
    if (rgid != (uint32_t)-1 && rgid != old_gid && rgid != old_egid &&
        rgid != old_sgid)
      return -EPERM;
    if (egid != (uint32_t)-1 && egid != old_gid && egid != old_egid &&
        egid != old_sgid)
      return -EPERM;
    if (sgid != (uint32_t)-1 && sgid != old_gid && sgid != old_egid &&
        sgid != old_sgid)
      return -EPERM;
  }
  if (rgid != (uint32_t)-1) c->gid = rgid;
  if (egid != (uint32_t)-1) c->egid = egid;
  if (sgid != (uint32_t)-1) c->sgid = sgid;
  c->fsgid = c->egid;
  return 0;
}

uint32_t lcred_setfsuid_ns(struct linux_cred *c, uint32_t fsuid,
                           uint32_t root_kuid) {
  if (!c) return 0;
  uint32_t old = c->fsuid;
  if (fsuid == (uint32_t)-1) return old;
  if (fsuid == c->uid || fsuid == c->euid || fsuid == c->suid ||
      fsuid == c->fsuid || lcred_capable(c, L_CAP_SETUID)) {
    c->fsuid = fsuid;
    lcred_emulate_setfsuid(c, old, root_kuid);
  }
  return old;
}

uint32_t lcred_setfsgid_ns(struct linux_cred *c, uint32_t fsgid) {
  if (!c) return 0;
  uint32_t old = c->fsgid;
  if (fsgid == (uint32_t)-1) return old;
  if (fsgid == c->gid || fsgid == c->egid || fsgid == c->sgid ||
      fsgid == c->fsgid || lcred_capable(c, L_CAP_SETGID)) {
    c->fsgid = fsgid;
  }
  return old;
}

int lcred_setgroups(struct linux_cred *c, int size, const uint32_t *kgids,
                    int setgroups_denied) {
  if (!c) return -EINVAL;
  if (size < 0 || size > LINUX_NGROUPS_MAX) return -EINVAL;
  if (setgroups_denied) return -EPERM;
  if (!lcred_capable(c, L_CAP_SETGID)) return -EPERM;
  c->ngroups = (uint32_t)size;
  for (int i = 0; i < size; i++) {
    c->groups[i] = kgids[i];
  }
  for (int i = size; i < LINUX_NGROUPS_MAX; i++) {
    c->groups[i] = 0;
  }
  return 0;
}

/* Linux security/commoncap.c cap_capset():
 * 1. Cannot raise inheritable bits outside (old.inheritable | old.permitted)
 *    unless CAP_SETPCAP is effective, and NEVER outside
 *    (old.inheritable | old.bounding).
 * 2. Cannot raise permitted bits outside old.permitted.
 * 3. Effective must be a subset of new permitted. */
int lcred_capset(struct linux_cred *c, uint64_t eff, uint64_t prm,
                 uint64_t inh) {
  if (!c) return -EINVAL;
  eff &= LINUX_CAP_FULL_MASK;
  prm &= LINUX_CAP_FULL_MASK;
  inh &= LINUX_CAP_FULL_MASK;

  if (!lcred_capable(c, L_CAP_SETPCAP)) {
    if ((inh & ~(c->cap_inheritable | c->cap_permitted)) != 0) return -EPERM;
  }
  if ((inh & ~(c->cap_inheritable | c->cap_bounding)) != 0) return -EPERM;
  if ((prm & ~c->cap_permitted) != 0) return -EPERM;
  if ((eff & ~prm) != 0) return -EPERM;

  c->cap_effective = eff;
  c->cap_permitted = prm;
  c->cap_inheritable = inh;
  c->cap_ambient &= (prm & inh);
  return 0;
}

int lcred_prctl_capbset_read(const struct linux_cred *c, uint64_t cap) {
  if (!c || cap > (uint64_t)LINUX_CAP_LAST_CAP) return -EINVAL;
  return (int)((c->cap_bounding >> cap) & 1ULL);
}

int lcred_prctl_capbset_drop(struct linux_cred *c, uint64_t cap) {
  if (!c) return -EINVAL;
  if (!lcred_capable(c, L_CAP_SETPCAP)) return -EPERM;
  if (cap > (uint64_t)LINUX_CAP_LAST_CAP) return -EINVAL;
  c->cap_bounding &= ~(1ULL << cap);
  return 0;
}

int lcred_prctl_set_keepcaps(struct linux_cred *c, uint64_t val) {
  if (!c || (val != 0 && val != 1)) return -EINVAL;
  c->keepcaps = (uint8_t)val;
  return 0;
}

int lcred_prctl_get_keepcaps(const struct linux_cred *c) {
  return c ? (int)c->keepcaps : 0;
}

int lcred_prctl_set_no_new_privs(struct linux_cred *c, uint64_t a2,
                                 uint64_t a3, uint64_t a4, uint64_t a5) {
  if (!c || a2 != 1 || a3 != 0 || a4 != 0 || a5 != 0) return -EINVAL;
  c->no_new_privs = 1;
  return 0;
}

int lcred_prctl_get_no_new_privs(const struct linux_cred *c, uint64_t a2,
                                 uint64_t a3, uint64_t a4, uint64_t a5) {
  if (!c || a2 != 0 || a3 != 0 || a4 != 0 || a5 != 0) return -EINVAL;
  return (int)c->no_new_privs;
}

void lcred_on_exec(struct linux_cred *c, uint32_t file_mode, uint32_t file_uid,
                   uint32_t file_gid, uint32_t root_kuid, int honor_suid) {
  if (!c) return;
  uint32_t old_euid = c->euid;
  uint32_t old_egid = c->egid;

  /* S_ISUID / S_ISGID are suppressed when no_new_privs is set (Linux bprm). */
  if (honor_suid && !c->no_new_privs) {
    if (file_mode & 04000u) { /* S_ISUID */
      c->euid = file_uid;
      c->fsuid = file_uid;
    }
    if ((file_mode & 02000u) && (file_mode & 00010u)) { /* S_ISGID + S_IXGRP */
      c->egid = file_gid;
      c->fsgid = file_gid;
    }
  }
  c->suid = c->euid;
  c->sgid = c->egid;

  if (c->euid != old_euid || c->egid != old_egid) {
    c->cap_ambient = 0;
    c->dumpable = 0;
  }

  /* Linux cap_bprm_creds_from_file: root retains bounding set; non-root gets
     only ambient caps (0 for normal non-root binaries). */
  int is_root_uid = (root_kuid != (uint32_t)-1) && (c->uid == root_kuid);
  int is_root_euid = (root_kuid != (uint32_t)-1) && (c->euid == root_kuid);
  if (is_root_uid || is_root_euid) {
    c->cap_permitted = c->cap_bounding;
    c->cap_effective = is_root_euid ? c->cap_permitted : 0;
  } else {
    c->cap_permitted = c->cap_ambient;
    c->cap_effective = c->cap_ambient;
  }
  c->keepcaps = 0;
  /* no_new_privs is NEVER cleared across execve. */
}

void lcred_enter_userns(struct linux_cred *c) {
  if (!c) return;
  c->cap_effective = LINUX_CAP_FULL_MASK;
  c->cap_permitted = LINUX_CAP_FULL_MASK;
  c->cap_inheritable = 0;
  c->cap_bounding = LINUX_CAP_FULL_MASK;
  c->cap_ambient = 0;
}

int lcred_check_perm(const struct linux_cred *c, uint32_t file_mode,
                     uint32_t file_uid, uint32_t file_gid, int want_rwx,
                     int use_real_ids, int in_init_userns) {
  if (!c) return 0;
  want_rwx &= 7;
  if (want_rwx == 0) return 0; /* F_OK */

  uint32_t u = use_real_ids ? c->uid : c->fsuid;
  uint32_t g = use_real_ids ? c->gid : c->fsgid;
  int is_dir = (file_mode & 0170000u) == 0040000u;

  /* Host-level capability override applies ONLY in init_user_ns (userns-local
     CAP_DAC_OVERRIDE must NEVER bypass host root file permissions!). */
  if (in_init_userns) {
    if (lcred_capable(c, L_CAP_DAC_OVERRIDE)) {
      /* On Linux, even CAP_DAC_OVERRIDE needs at least one +x bit for
         executing a regular file. */
      if (!is_dir && (want_rwx & L_CRED_X_OK) && !(file_mode & 0111u))
        return -EACCES;
      return 0;
    }
    if (lcred_capable(c, L_CAP_DAC_READ_SEARCH)) {
      if (is_dir && !(want_rwx & L_CRED_W_OK)) return 0;
      if (!is_dir && want_rwx == L_CRED_R_OK) return 0;
    }
  }

  uint32_t bits;
  if (u == file_uid) {
    bits = (file_mode >> 6) & 7u;
  } else if (g == file_gid || lcred_in_group(c, file_gid)) {
    bits = (file_mode >> 3) & 7u;
  } else {
    bits = file_mode & 7u;
  }

  if (((int)bits & want_rwx) == want_rwx) return 0;
  return -EACCES;
}

int lcred_can_signal(const struct linux_cred *sender,
                     const struct linux_cred *target, int sig,
                     int sender_capable_in_target_ns) {
  (void)sig;
  if (!sender || !target) return 0;
  if (sender_capable_in_target_ns) return 1;
  if (sender->euid == target->suid || sender->euid == target->uid ||
      sender->uid == target->suid || sender->uid == target->uid) {
    return 1;
  }
  return 0;
}

/* ========================================================================= */
/* Kernel integration & x86_64 Linux syscall table                           */
/* ========================================================================= */
#ifndef HOST_TEST

/* Weak namespace translation hooks (defined in linux_compat_ns.c in Phase C6b).
   When absent, identity mapping in init_user_ns is used. */
extern uint32_t linux_ns_from_kuid(struct process *p, uint32_t kuid)
    __attribute__((weak));
extern uint32_t linux_ns_from_kgid(struct process *p, uint32_t kgid)
    __attribute__((weak));
extern int linux_ns_to_kuid(struct process *p, uint32_t uid, uint32_t *kuid_out)
    __attribute__((weak));
extern int linux_ns_to_kgid(struct process *p, uint32_t gid, uint32_t *kgid_out)
    __attribute__((weak));
extern uint32_t linux_ns_root_kuid(struct process *p) __attribute__((weak));
extern int linux_ns_in_init_userns(struct process *p) __attribute__((weak));
extern int linux_ns_setgroups_denied(struct process *p) __attribute__((weak));
extern int linux_ns_same_or_descendant_userns(struct process *caller,
                                              struct process *target)
    __attribute__((weak));
extern int linux_ns_resolve_pid(struct process *caller, int vpid)
    __attribute__((weak));

static struct linux_cred g_creds[MAX_PROCESSES];
static spinlock_t g_cred_lock;
static volatile int g_cred_lock_ready;

static void cred_lock_init_once(void) {
  if (__atomic_load_n(&g_cred_lock_ready, __ATOMIC_ACQUIRE)) return;
  static volatile int state;
  int expect = 0;
  if (__atomic_compare_exchange_n(&state, &expect, 1, 0, __ATOMIC_ACQ_REL,
                                  __ATOMIC_ACQUIRE)) {
    spinlock_init(&g_cred_lock);
    lock_register(&g_cred_lock, "linux_cred_lock", 66, LOCK_CLASS_PROCESS);
    __atomic_store_n(&g_cred_lock_ready, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&state, 2, __ATOMIC_RELEASE);
  } else {
    while (__atomic_load_n(&state, __ATOMIC_ACQUIRE) != 2)
      ;
  }
}

static int cred_slot_of(struct process *p) {
  if (!p || p->pid <= 0 || p->pid >= MAX_PROCESSES) return -1;
  return p->pid;
}

/* Caller holds g_cred_lock.  Ensures slot is initialized for this PCB gen. */
static struct linux_cred *cred_ensure_locked(struct process *p) {
  int slot = cred_slot_of(p);
  if (slot < 0) return 0;
  uint32_t seq = process_slot_seq(slot);
  struct linux_cred *c = &g_creds[slot];
  if (!c->initialized || c->slot_seq != seq) {
    lcred_init_root(c);
    c->slot_seq = seq;
  }
  return c;
}

static uint32_t cred_root_kuid(struct process *p) {
  return linux_ns_root_kuid ? linux_ns_root_kuid(p) : 0u;
}

void linux_cred_slot_reset(struct process *p) {
  cred_lock_init_once();
  int slot = cred_slot_of(p);
  if (slot < 0) return;
  uint32_t seq = process_slot_seq(slot);
  spinlock_acquire(&g_cred_lock);
  lcred_init_root(&g_creds[slot]);
  g_creds[slot].slot_seq = seq;
  spinlock_release(&g_cred_lock);
}

void linux_cred_on_fork(struct process *parent, struct process *child) {
  cred_lock_init_once();
  int ps = cred_slot_of(parent);
  int cs = cred_slot_of(child);
  if (ps < 0 || cs < 0) return;
  uint32_t cseq = process_slot_seq(cs);
  spinlock_acquire(&g_cred_lock);
  struct linux_cred *pc = cred_ensure_locked(parent);
  if (pc) {
    g_creds[cs] = *pc;
    g_creds[cs].slot_seq = cseq;
    g_creds[cs].initialized = 1;
  }
  spinlock_release(&g_cred_lock);
}

void linux_cred_on_clone(struct process *creator, struct process *thr) {
  linux_cred_on_fork(creator, thr);
}

void linux_cred_on_exec_transfer(struct process *old_cur,
                                 struct process *leader) {
  if (!old_cur || !leader || old_cur == leader) return;
  /* Transfer the calling secondary thread's full credentials (including
     per-thread no_new_privs!) onto the group leader before linux_cred_on_exec
     evaluates S_ISUID/S_ISGID. */
  linux_cred_on_fork(old_cur, leader);
}

void linux_cred_on_exec(struct process *p, uint32_t file_mode,
                        uint32_t file_uid, uint32_t file_gid) {
  cred_lock_init_once();
  if (!p) return;
  uint32_t rkuid = cred_root_kuid(p);
  int honor_suid = linux_ns_in_init_userns ? linux_ns_in_init_userns(p) : 1;
  spinlock_acquire(&g_cred_lock);
  struct linux_cred *c = cred_ensure_locked(p);
  if (c) lcred_on_exec(c, file_mode, file_uid, file_gid, rkuid, honor_suid);
  spinlock_release(&g_cred_lock);
}

void linux_cred_enter_userns(struct process *p) {
  cred_lock_init_once();
  if (!p) return;
  spinlock_acquire(&g_cred_lock);
  struct linux_cred *c = cred_ensure_locked(p);
  if (c) lcred_enter_userns(c);
  spinlock_release(&g_cred_lock);
}

void linux_cred_get_ids(struct process *p, uint32_t *uid_out,
                        uint32_t *gid_out) {
  cred_lock_init_once();
  uint32_t u = 0, g = 0;
  if (p) {
    spinlock_acquire(&g_cred_lock);
    struct linux_cred *c = cred_ensure_locked(p);
    if (c) {
      u = c->euid;
      g = c->egid;
    }
    spinlock_release(&g_cred_lock);
  }
  if (uid_out) *uid_out = u;
  if (gid_out) *gid_out = g;
}

int linux_cred_get_snapshot(struct process *p, struct linux_cred *out) {
  cred_lock_init_once();
  if (!out) return -EINVAL;
  if (!p) {
    lcred_init_root(out);
    return 0;
  }
  spinlock_acquire(&g_cred_lock);
  struct linux_cred *c = cred_ensure_locked(p);
  if (c)
    *out = *c;
  else
    lcred_init_root(out);
  spinlock_release(&g_cred_lock);
  return 0;
}

int linux_cred_capable(struct process *p, int cap) {
  struct linux_cred snap;
  linux_cred_get_snapshot(p, &snap);
  return lcred_capable(&snap, cap);
}

int linux_cred_has_no_new_privs(struct process *p) {
  struct linux_cred snap;
  linux_cred_get_snapshot(p, &snap);
  return snap.no_new_privs != 0;
}

void linux_cred_set_no_new_privs_task(struct process *p) {
  cred_lock_init_once();
  if (!p) return;
  spinlock_acquire(&g_cred_lock);
  struct linux_cred *c = cred_ensure_locked(p);
  if (c) c->no_new_privs = 1;
  spinlock_release(&g_cred_lock);
}

void linux_cred_set_no_new_privs_if_seq(struct process *p,
                                        uint32_t expected_seq) {
  cred_lock_init_once();
  int slot = cred_slot_of(p);
  if (slot < 0) return;
  spinlock_acquire(&g_cred_lock);
  if (process_slot_seq(slot) == expected_seq) {
    struct linux_cred *c = cred_ensure_locked(p);
    if (c) c->no_new_privs = 1;
  }
  spinlock_release(&g_cred_lock);
}

int linux_cred_check_perm(struct process *p, const struct k_stat *st,
                          int want_rwx, int use_real_ids) {
  if (!p || !st) return 0;
  struct linux_cred snap;
  linux_cred_get_snapshot(p, &snap);
  int in_init = linux_ns_in_init_userns ? linux_ns_in_init_userns(p) : 1;
  return lcred_check_perm(&snap, st->st_mode, st->st_uid, st->st_gid, want_rwx,
                          use_real_ids, in_init);
}

int linux_cred_open_check(struct process *p, const char *abs_path, int flags) {
  if (!p || !abs_path) return 0;
  struct linux_cred snap;
  linux_cred_get_snapshot(p, &snap);
  int in_init = linux_ns_in_init_userns ? linux_ns_in_init_userns(p) : 1;
  /* Fast path: host root with CAP_DAC_OVERRIDE bypasses read/write DAC. */
  if (in_init && lcred_capable(&snap, L_CAP_DAC_OVERRIDE)) return 0;

  /* O_PATH opens do not access file contents; Linux skips file R/W DAC. */
  if (flags & 010000000 /* L_O_PATH */) return 0;

  int acc = flags & 3;
  int want = 0;
  if (acc == 0)
    want = L_CRED_R_OK;
  else if (acc == 1)
    want = L_CRED_W_OK;
  else if (acc == 2)
    want = L_CRED_R_OK | L_CRED_W_OK;
  if (flags & 01000 /* O_TRUNC */) want |= L_CRED_W_OK;
  if (want == 0) return 0;

  struct k_stat st;
  int follow = (flags & 0400000 /* O_NOFOLLOW */) ? 0 : 1;
  int rc = vfs_stat(abs_path, follow, &st);
  if (rc == 0) {
    return lcred_check_perm(&snap, st.st_mode, st.st_uid, st.st_gid, want, 0,
                            in_init);
  }
  /* New file creation with O_CREAT: check parent directory W+X. */
  if (rc == -ENOENT && (flags & 0100 /* O_CREAT */)) {
    char parent[VFS_PATH_MAX];
    int last_slash = -1;
    int len = 0;
    while (abs_path[len] && len < VFS_PATH_MAX - 1) {
      if (abs_path[len] == '/') last_slash = len;
      parent[len] = abs_path[len];
      len++;
    }
    if (last_slash <= 0) {
      parent[0] = '/';
      parent[1] = '\0';
    } else {
      parent[last_slash] = '\0';
    }
    if (vfs_stat(parent, 1, &st) == 0) {
      return lcred_check_perm(&snap, st.st_mode, st.st_uid, st.st_gid,
                              L_CRED_W_OK | L_CRED_X_OK, 0, in_init);
    }
  }
  return 0;
}

int linux_cred_can_signal(struct process *sender, struct process *target,
                          int sig) {
  if (!sender || !target) return 1;
  if (process_group(sender) == process_group(target)) return 1;
  struct linux_cred sc, tc;
  linux_cred_get_snapshot(sender, &sc);
  linux_cred_get_snapshot(target, &tc);
  int cap_ok = lcred_capable(&sc, L_CAP_KILL);
  if (cap_ok && linux_ns_same_or_descendant_userns) {
    cap_ok = linux_ns_same_or_descendant_userns(sender, target);
  }
  return lcred_can_signal(&sc, &tc, sig, cap_ok);
}

int linux_cred_prctl(struct process *p, int op, uint64_t a2, uint64_t a3,
                     uint64_t a4, uint64_t a5, int64_t *ret_out) {
  cred_lock_init_once();
  if (!p || !ret_out) return 0;
  switch (op) {
  case L_PR_GET_DUMPABLE: {
    struct linux_cred snap;
    linux_cred_get_snapshot(p, &snap);
    *ret_out = snap.dumpable;
    return 1;
  }
  case L_PR_SET_DUMPABLE: {
    if (a2 != 0 && a2 != 1) {
      *ret_out = -EINVAL;
      return 1;
    }
    spinlock_acquire(&g_cred_lock);
    struct linux_cred *c = cred_ensure_locked(p);
    if (c) c->dumpable = (uint8_t)a2;
    spinlock_release(&g_cred_lock);
    *ret_out = 0;
    return 1;
  }
  case L_PR_GET_KEEPCAPS: {
    struct linux_cred snap;
    linux_cred_get_snapshot(p, &snap);
    *ret_out = lcred_prctl_get_keepcaps(&snap);
    return 1;
  }
  case L_PR_SET_KEEPCAPS: {
    spinlock_acquire(&g_cred_lock);
    struct linux_cred *c = cred_ensure_locked(p);
    int r = lcred_prctl_set_keepcaps(c, a2);
    spinlock_release(&g_cred_lock);
    *ret_out = r;
    return 1;
  }
  case L_PR_CAPBSET_READ: {
    struct linux_cred snap;
    linux_cred_get_snapshot(p, &snap);
    *ret_out = lcred_prctl_capbset_read(&snap, a2);
    return 1;
  }
  case L_PR_CAPBSET_DROP: {
    spinlock_acquire(&g_cred_lock);
    struct linux_cred *c = cred_ensure_locked(p);
    int r = lcred_prctl_capbset_drop(c, a2);
    spinlock_release(&g_cred_lock);
    *ret_out = r;
    return 1;
  }
  case L_PR_SET_NO_NEW_PRIVS: {
    spinlock_acquire(&g_cred_lock);
    struct linux_cred *c = cred_ensure_locked(p);
    int r = lcred_prctl_set_no_new_privs(c, a2, a3, a4, a5);
    spinlock_release(&g_cred_lock);
    *ret_out = r;
    return 1;
  }
  case L_PR_GET_NO_NEW_PRIVS: {
    struct linux_cred snap;
    linux_cred_get_snapshot(p, &snap);
    *ret_out = lcred_prctl_get_no_new_privs(&snap, a2, a3, a4, a5);
    return 1;
  }
  default:
    return 0;
  }
}

#if defined(__x86_64__) || defined(__aarch64__)

static uint32_t cred_from_kuid(struct process *p, uint32_t kuid) {
  return linux_ns_from_kuid ? linux_ns_from_kuid(p, kuid) : kuid;
}

static uint32_t cred_from_kgid(struct process *p, uint32_t kgid) {
  return linux_ns_from_kgid ? linux_ns_from_kgid(p, kgid) : kgid;
}

static int cred_to_kuid(struct process *p, uint32_t uid, uint32_t *out) {
  if (uid == (uint32_t)-1) {
    *out = (uint32_t)-1;
    return 0;
  }
  if (linux_ns_to_kuid) return linux_ns_to_kuid(p, uid, out);
  *out = uid;
  return 0;
}

static int cred_to_kgid(struct process *p, uint32_t gid, uint32_t *out) {
  if (gid == (uint32_t)-1) {
    *out = (uint32_t)-1;
    return 0;
  }
  if (linux_ns_to_kgid) return linux_ns_to_kgid(p, gid, out);
  *out = gid;
  return 0;
}

static int l_cred_ret(struct trap_frame *tf, int64_t v) {
  tf->regs[0] = (uint64_t)v;
  return 1;
}

static int l_cred_getuid(struct process *p, struct trap_frame *tf) {
  struct linux_cred snap;
  linux_cred_get_snapshot(p, &snap);
  return l_cred_ret(tf, (int64_t)(uint64_t)cred_from_kuid(p, snap.uid));
}

static int l_cred_geteuid(struct process *p, struct trap_frame *tf) {
  struct linux_cred snap;
  linux_cred_get_snapshot(p, &snap);
  return l_cred_ret(tf, (int64_t)(uint64_t)cred_from_kuid(p, snap.euid));
}

static int l_cred_getgid(struct process *p, struct trap_frame *tf) {
  struct linux_cred snap;
  linux_cred_get_snapshot(p, &snap);
  return l_cred_ret(tf, (int64_t)(uint64_t)cred_from_kgid(p, snap.gid));
}

static int l_cred_getegid(struct process *p, struct trap_frame *tf) {
  struct linux_cred snap;
  linux_cred_get_snapshot(p, &snap);
  return l_cred_ret(tf, (int64_t)(uint64_t)cred_from_kgid(p, snap.egid));
}

static int l_cred_setuid(struct process *p, struct trap_frame *tf) {
  cred_lock_init_once();
  uint32_t uid = (uint32_t)l_arg(tf, 0);
  uint32_t kuid = 0;
  if (uid == (uint32_t)-1 || cred_to_kuid(p, uid, &kuid) != 0)
    return l_cred_ret(tf, -EINVAL);
  uint32_t rkuid = cred_root_kuid(p);
  spinlock_acquire(&g_cred_lock);
  struct linux_cred *c = cred_ensure_locked(p);
  int r = lcred_setuid_ns(c, kuid, rkuid);
  spinlock_release(&g_cred_lock);
  return l_cred_ret(tf, r);
}

static int l_cred_setgid(struct process *p, struct trap_frame *tf) {
  cred_lock_init_once();
  uint32_t gid = (uint32_t)l_arg(tf, 0);
  uint32_t kgid = 0;
  if (gid == (uint32_t)-1 || cred_to_kgid(p, gid, &kgid) != 0)
    return l_cred_ret(tf, -EINVAL);
  spinlock_acquire(&g_cred_lock);
  struct linux_cred *c = cred_ensure_locked(p);
  int r = lcred_setgid_ns(c, kgid);
  spinlock_release(&g_cred_lock);
  return l_cred_ret(tf, r);
}

static int l_cred_setreuid(struct process *p, struct trap_frame *tf) {
  cred_lock_init_once();
  uint32_t ruid = (uint32_t)l_arg(tf, 0);
  uint32_t euid = (uint32_t)l_arg(tf, 1);
  uint32_t kruid = 0, keuid = 0;
  if (cred_to_kuid(p, ruid, &kruid) != 0 || cred_to_kuid(p, euid, &keuid) != 0)
    return l_cred_ret(tf, -EINVAL);
  uint32_t rkuid = cred_root_kuid(p);
  spinlock_acquire(&g_cred_lock);
  struct linux_cred *c = cred_ensure_locked(p);
  int r = lcred_setreuid_ns(c, kruid, keuid, rkuid);
  spinlock_release(&g_cred_lock);
  return l_cred_ret(tf, r);
}

static int l_cred_setregid(struct process *p, struct trap_frame *tf) {
  cred_lock_init_once();
  uint32_t rgid = (uint32_t)l_arg(tf, 0);
  uint32_t egid = (uint32_t)l_arg(tf, 1);
  uint32_t krgid = 0, kegid = 0;
  if (cred_to_kgid(p, rgid, &krgid) != 0 || cred_to_kgid(p, egid, &kegid) != 0)
    return l_cred_ret(tf, -EINVAL);
  spinlock_acquire(&g_cred_lock);
  struct linux_cred *c = cred_ensure_locked(p);
  int r = lcred_setregid_ns(c, krgid, kegid);
  spinlock_release(&g_cred_lock);
  return l_cred_ret(tf, r);
}

static int l_cred_setresuid(struct process *p, struct trap_frame *tf) {
  cred_lock_init_once();
  uint32_t ruid = (uint32_t)l_arg(tf, 0);
  uint32_t euid = (uint32_t)l_arg(tf, 1);
  uint32_t suid = (uint32_t)l_arg(tf, 2);
  uint32_t kruid = 0, keuid = 0, ksuid = 0;
  if (cred_to_kuid(p, ruid, &kruid) != 0 ||
      cred_to_kuid(p, euid, &keuid) != 0 ||
      cred_to_kuid(p, suid, &ksuid) != 0)
    return l_cred_ret(tf, -EINVAL);
  uint32_t rkuid = cred_root_kuid(p);
  spinlock_acquire(&g_cred_lock);
  struct linux_cred *c = cred_ensure_locked(p);
  int r = lcred_setresuid_ns(c, kruid, keuid, ksuid, rkuid);
  spinlock_release(&g_cred_lock);
  return l_cred_ret(tf, r);
}

static int l_cred_getresuid(struct process *p, struct trap_frame *tf) {
  uint64_t ur = l_arg(tf, 0), ue = l_arg(tf, 1), us = l_arg(tf, 2);
  if (!ur || !ue || !us) return l_cred_ret(tf, -EFAULT);
  struct linux_cred snap;
  linux_cred_get_snapshot(p, &snap);
  uint32_t r = cred_from_kuid(p, snap.uid);
  uint32_t e = cred_from_kuid(p, snap.euid);
  uint32_t s = cred_from_kuid(p, snap.suid);
  if (l_copy_to_user(p, ur, &r, 4) != 0 || l_copy_to_user(p, ue, &e, 4) != 0 ||
      l_copy_to_user(p, us, &s, 4) != 0)
    return l_cred_ret(tf, -EFAULT);
  return l_cred_ret(tf, 0);
}

static int l_cred_setresgid(struct process *p, struct trap_frame *tf) {
  cred_lock_init_once();
  uint32_t rgid = (uint32_t)l_arg(tf, 0);
  uint32_t egid = (uint32_t)l_arg(tf, 1);
  uint32_t sgid = (uint32_t)l_arg(tf, 2);
  uint32_t krgid = 0, kegid = 0, ksgid = 0;
  if (cred_to_kgid(p, rgid, &krgid) != 0 ||
      cred_to_kgid(p, egid, &kegid) != 0 ||
      cred_to_kgid(p, sgid, &ksgid) != 0)
    return l_cred_ret(tf, -EINVAL);
  spinlock_acquire(&g_cred_lock);
  struct linux_cred *c = cred_ensure_locked(p);
  int r = lcred_setresgid_ns(c, krgid, kegid, ksgid);
  spinlock_release(&g_cred_lock);
  return l_cred_ret(tf, r);
}

static int l_cred_getresgid(struct process *p, struct trap_frame *tf) {
  uint64_t ur = l_arg(tf, 0), ue = l_arg(tf, 1), us = l_arg(tf, 2);
  if (!ur || !ue || !us) return l_cred_ret(tf, -EFAULT);
  struct linux_cred snap;
  linux_cred_get_snapshot(p, &snap);
  uint32_t r = cred_from_kgid(p, snap.gid);
  uint32_t e = cred_from_kgid(p, snap.egid);
  uint32_t s = cred_from_kgid(p, snap.sgid);
  if (l_copy_to_user(p, ur, &r, 4) != 0 || l_copy_to_user(p, ue, &e, 4) != 0 ||
      l_copy_to_user(p, us, &s, 4) != 0)
    return l_cred_ret(tf, -EFAULT);
  return l_cred_ret(tf, 0);
}

static int l_cred_setfsuid(struct process *p, struct trap_frame *tf) {
  cred_lock_init_once();
  uint32_t uid = (uint32_t)l_arg(tf, 0);
  uint32_t kuid = (uint32_t)-1;
  int mapped = (uid != (uint32_t)-1 && cred_to_kuid(p, uid, &kuid) == 0);
  uint32_t rkuid = cred_root_kuid(p);
  spinlock_acquire(&g_cred_lock);
  struct linux_cred *c = cred_ensure_locked(p);
  uint32_t old =
      lcred_setfsuid_ns(c, mapped ? kuid : (uint32_t)-1, rkuid);
  spinlock_release(&g_cred_lock);
  return l_cred_ret(tf, (int64_t)(uint64_t)cred_from_kuid(p, old));
}

static int l_cred_setfsgid(struct process *p, struct trap_frame *tf) {
  cred_lock_init_once();
  uint32_t gid = (uint32_t)l_arg(tf, 0);
  uint32_t kgid = (uint32_t)-1;
  int mapped = (gid != (uint32_t)-1 && cred_to_kgid(p, gid, &kgid) == 0);
  spinlock_acquire(&g_cred_lock);
  struct linux_cred *c = cred_ensure_locked(p);
  uint32_t old = lcred_setfsgid_ns(c, mapped ? kgid : (uint32_t)-1);
  spinlock_release(&g_cred_lock);
  return l_cred_ret(tf, (int64_t)(uint64_t)cred_from_kgid(p, old));
}

static int l_cred_getgroups(struct process *p, struct trap_frame *tf) {
  int size = (int)l_argi(tf, 0);
  uint64_t ulist = l_arg(tf, 1);
  if (size < 0) return l_cred_ret(tf, -EINVAL);
  struct linux_cred snap;
  linux_cred_get_snapshot(p, &snap);
  if (size == 0) return l_cred_ret(tf, (int64_t)snap.ngroups);
  if ((uint32_t)size < snap.ngroups) return l_cred_ret(tf, -EINVAL);
  if (snap.ngroups > 0) {
    if (!ulist) return l_cred_ret(tf, -EFAULT);
    uint32_t out[LINUX_NGROUPS_MAX];
    for (uint32_t i = 0; i < snap.ngroups; i++) {
      out[i] = cred_from_kgid(p, snap.groups[i]);
    }
    if (l_copy_to_user(p, ulist, out, (uint64_t)snap.ngroups * 4ULL) != 0)
      return l_cred_ret(tf, -EFAULT);
  }
  return l_cred_ret(tf, (int64_t)snap.ngroups);
}

static int l_cred_setgroups(struct process *p, struct trap_frame *tf) {
  cred_lock_init_once();
  int size = (int)l_argi(tf, 0);
  uint64_t ulist = l_arg(tf, 1);
  if (size < 0 || size > LINUX_NGROUPS_MAX) return l_cred_ret(tf, -EINVAL);
  uint32_t raw[LINUX_NGROUPS_MAX];
  uint32_t kgids[LINUX_NGROUPS_MAX];
  if (size > 0) {
    if (!ulist) return l_cred_ret(tf, -EFAULT);
    if (l_copy_from_user(p, raw, ulist, (uint64_t)size * 4ULL) != 0)
      return l_cred_ret(tf, -EFAULT);
    for (int i = 0; i < size; i++) {
      if (raw[i] == (uint32_t)-1 || cred_to_kgid(p, raw[i], &kgids[i]) != 0)
        return l_cred_ret(tf, -EINVAL);
    }
  }
  int denied = linux_ns_setgroups_denied ? linux_ns_setgroups_denied(p) : 0;
  spinlock_acquire(&g_cred_lock);
  struct linux_cred *c = cred_ensure_locked(p);
  int r = lcred_setgroups(c, size, kgids, denied);
  spinlock_release(&g_cred_lock);
  return l_cred_ret(tf, r);
}

static int l_cred_cap_nstructs(uint32_t ver) {
  if (ver == L_LINUX_CAPABILITY_VERSION_1) return 1;
  if (ver == L_LINUX_CAPABILITY_VERSION_2 ||
      ver == L_LINUX_CAPABILITY_VERSION_3)
    return 2;
  return 0;
}

static int l_cred_capget(struct process *p, struct trap_frame *tf) {
  uint64_t uhdr = l_arg(tf, 0);
  uint64_t udata = l_arg(tf, 1);
  if (!uhdr) return l_cred_ret(tf, -EFAULT);
  struct l_cap_header hdr;
  if (l_copy_from_user(p, &hdr, uhdr, sizeof hdr) != 0)
    return l_cred_ret(tf, -EFAULT);

  int nst = l_cred_cap_nstructs(hdr.version);
  if (nst == 0) {
    uint32_t v3 = L_LINUX_CAPABILITY_VERSION_3;
    if (l_copy_to_user(p, uhdr, &v3, sizeof v3) != 0)
      return l_cred_ret(tf, -EFAULT);
    return l_cred_ret(tf, udata ? -EINVAL : 0);
  }
  if (!udata) return l_cred_ret(tf, 0);
  if (hdr.pid < 0) return l_cred_ret(tf, -EINVAL);

  struct process *target = p;
  if (hdr.pid != 0) {
    int hpid = linux_ns_resolve_pid ? linux_ns_resolve_pid(p, hdr.pid) : hdr.pid;
    if (hpid <= 0) return l_cred_ret(tf, -ESRCH);
    target = process_get_pcb(hpid);
    if (!target || target->state == PROC_STATE_FREE ||
        target->state == PROC_STATE_EXITED ||
        target->state == PROC_STATE_THREAD_DONE)
      return l_cred_ret(tf, -ESRCH);
  }

  struct linux_cred snap;
  linux_cred_get_snapshot(target, &snap);
  struct l_cap_data out[2];
  out[0].effective = (uint32_t)(snap.cap_effective & 0xFFFFFFFFu);
  out[0].permitted = (uint32_t)(snap.cap_permitted & 0xFFFFFFFFu);
  out[0].inheritable = (uint32_t)(snap.cap_inheritable & 0xFFFFFFFFu);
  out[1].effective = (uint32_t)((snap.cap_effective >> 32) & 0xFFFFFFFFu);
  out[1].permitted = (uint32_t)((snap.cap_permitted >> 32) & 0xFFFFFFFFu);
  out[1].inheritable = (uint32_t)((snap.cap_inheritable >> 32) & 0xFFFFFFFFu);
  if (l_copy_to_user(p, udata, out, (uint64_t)nst * sizeof(struct l_cap_data)) != 0)
    return l_cred_ret(tf, -EFAULT);
  return l_cred_ret(tf, 0);
}

static int l_cred_capset(struct process *p, struct trap_frame *tf) {
  cred_lock_init_once();
  uint64_t uhdr = l_arg(tf, 0);
  uint64_t udata = l_arg(tf, 1);
  if (!uhdr || !udata) return l_cred_ret(tf, -EFAULT);
  struct l_cap_header hdr;
  if (l_copy_from_user(p, &hdr, uhdr, sizeof hdr) != 0)
    return l_cred_ret(tf, -EFAULT);

  int nst = l_cred_cap_nstructs(hdr.version);
  if (nst == 0) {
    uint32_t v3 = L_LINUX_CAPABILITY_VERSION_3;
    (void)l_copy_to_user(p, uhdr, &v3, sizeof v3);
    return l_cred_ret(tf, -EINVAL);
  }
  if (hdr.pid != 0) {
    int hpid = linux_ns_resolve_pid ? linux_ns_resolve_pid(p, hdr.pid) : hdr.pid;
    if (hpid != p->pid) return l_cred_ret(tf, -EPERM);
  }

  struct l_cap_data in[2];
  in[0].effective = in[0].permitted = in[0].inheritable = 0;
  in[1].effective = in[1].permitted = in[1].inheritable = 0;
  if (l_copy_from_user(p, in, udata,
                       (uint64_t)nst * sizeof(struct l_cap_data)) != 0)
    return l_cred_ret(tf, -EFAULT);

  uint64_t eff = (uint64_t)in[0].effective | ((uint64_t)in[1].effective << 32);
  uint64_t prm = (uint64_t)in[0].permitted | ((uint64_t)in[1].permitted << 32);
  uint64_t inh =
      (uint64_t)in[0].inheritable | ((uint64_t)in[1].inheritable << 32);

  spinlock_acquire(&g_cred_lock);
  struct linux_cred *c = cred_ensure_locked(p);
  int r = lcred_capset(c, eff, prm, inh);
  spinlock_release(&g_cred_lock);
  return l_cred_ret(tf, r);
}

const struct l_sysent l_tab_cred[] = {
    {L_SYS_getuid, l_cred_getuid, "getuid"},
    {L_SYS_geteuid, l_cred_geteuid, "geteuid"},
    {L_SYS_getgid, l_cred_getgid, "getgid"},
    {L_SYS_getegid, l_cred_getegid, "getegid"},
    {L_SYS_setuid, l_cred_setuid, "setuid"},
    {L_SYS_setgid, l_cred_setgid, "setgid"},
    {L_SYS_setreuid, l_cred_setreuid, "setreuid"},
    {L_SYS_setregid, l_cred_setregid, "setregid"},
    {L_SYS_setresuid, l_cred_setresuid, "setresuid"},
    {L_SYS_getresuid, l_cred_getresuid, "getresuid"},
    {L_SYS_setresgid, l_cred_setresgid, "setresgid"},
    {L_SYS_getresgid, l_cred_getresgid, "getresgid"},
    {L_SYS_setfsuid, l_cred_setfsuid, "setfsuid"},
    {L_SYS_setfsgid, l_cred_setfsgid, "setfsgid"},
    {L_SYS_getgroups, l_cred_getgroups, "getgroups"},
    {L_SYS_setgroups, l_cred_setgroups, "setgroups"},
    {L_SYS_capget, l_cred_capget, "capget"},
    {L_SYS_capset, l_cred_capset, "capset"},
    L_SYSENT_END,
};

#endif /* __x86_64__ */
#endif /* !HOST_TEST */
