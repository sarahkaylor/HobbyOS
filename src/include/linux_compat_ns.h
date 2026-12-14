#ifndef HOBBYOS_LINUX_COMPAT_NS_H
#define HOBBYOS_LINUX_COMPAT_NS_H

#include <stdint.h>

/*
 * Layer-1 Linux Sandbox: User / PID / Network namespaces, unshare(2),
 * chroot(2), and /proc/self/{status,uid_map,gid_map,setgroups} + /proc/sys
 * virtual files (Gate C6b).
 *
 * Pure core functions (lns_*) compile both in freestanding HobbyOS kernels
 * (x86_64 and ARM64) and in host-side differential tests (-DHOST_TEST).
 */

#define LINUX_ID_MAP_MAX       5
#define LINUX_NS_MAX_USER      512
#define LINUX_NS_MAX_PID       512
#define LINUX_NS_MAX_NET       512
#define LINUX_NS_MAX_CHROOT    512
#define LINUX_NS_MAX_MNT       64
#define LINUX_MNT_MAX_ENTRIES  2048
#define LINUX_MNT_CHUNK_ENTS   16
#define LINUX_MNT_NUM_CHUNKS \
  ((LINUX_MNT_MAX_ENTRIES + LINUX_MNT_CHUNK_ENTS - 1) / LINUX_MNT_CHUNK_ENTS)
#define LINUX_MNT_CHUNK_PAGES  5
#define LINUX_MNT_PATH_MAX     512
#define LINUX_PID_NS_MAX_DEPTH 8
#define LINUX_NS_PATH_MAX      1024
#define LINUX_OVERFLOW_ID      65534u

/* Linux clone(2) / unshare(2) namespace bits */
#define L_NS_CLONE_FS          0x00000200ULL
#define L_NS_CLONE_FILES       0x00000400ULL
#define L_NS_CLONE_NEWNS       0x00020000ULL
#define L_NS_CLONE_SYSVSEM     0x00040000ULL
#define L_NS_CLONE_NEWCGROUP   0x02000000ULL
#define L_NS_CLONE_NEWUTS      0x04000000ULL
#define L_NS_CLONE_NEWIPC      0x08000000ULL
#define L_NS_CLONE_NEWUSER     0x10000000ULL
#define L_NS_CLONE_NEWPID      0x20000000ULL
#define L_NS_CLONE_NEWNET      0x40000000ULL

#define L_SETGROUPS_UNSET 0
#define L_SETGROUPS_ALLOW 1
#define L_SETGROUPS_DENY  2

struct lns_id_extent {
  uint32_t ns_id;
  uint32_t host_id;
  uint32_t count;
};

struct lns_id_map {
  uint32_t count;
  uint8_t written;
  struct lns_id_extent ext[LINUX_ID_MAP_MAX];
};

struct lns_user_ns {
  int active;
  int refcount;
  int parent_id;
  int level;
  uint32_t owner_kuid;
  uint32_t owner_kgid;
  uint8_t setgroups; /* L_SETGROUPS_* */
  struct lns_id_map uid_map;
  struct lns_id_map gid_map;
};

struct lns_pid_ns {
  int active;
  int refcount;
  int parent_id;
  int level;
  int user_ns_id;
  int next_vpid;
  int init_host_pid;
  uint8_t dead;
};

struct lns_net_ns {
  int active;
  int refcount;
  int user_ns_id;
};

/* ---- Mount namespace (Wave 2: CLONE_NEWNS / mount / pivot_root / umount2) ---- */

#define L_MS_RDONLY      (1ULL << 0)
#define L_MS_NOSUID      (1ULL << 1)
#define L_MS_NODEV       (1ULL << 2)
#define L_MS_NOEXEC      (1ULL << 3)
#define L_MS_SYNCHRONOUS (1ULL << 4)
#define L_MS_REMOUNT     (1ULL << 5)
#define L_MS_MANDLOCK    (1ULL << 6)
#define L_MS_DIRSYNC     (1ULL << 7)
#define L_MS_NOATIME     (1ULL << 10)
#define L_MS_NODIRATIME  (1ULL << 11)
#define L_MS_BIND        (1ULL << 12)
#define L_MS_MOVE        (1ULL << 13)
#define L_MS_REC         (1ULL << 14)
#define L_MS_SILENT      (1ULL << 15)
#define L_MS_UNBINDABLE  (1ULL << 17)
#define L_MS_PRIVATE     (1ULL << 18)
#define L_MS_SLAVE       (1ULL << 19)
#define L_MS_SHARED      (1ULL << 20)
#define L_MS_RELATIME    (1ULL << 21)
#define L_MS_STRICTATIME (1ULL << 24)
#define L_MS_LAZYTIME    (1ULL << 25)
#define L_MS_MGC_MSK     0xFFFF0000ULL
#define L_MS_MGC_VAL     0xC0ED0000ULL

#define L_MNT_FORCE       1
#define L_MNT_DETACH      2
#define L_MNT_EXPIRE      4
#define L_UMOUNT_NOFOLLOW 8

#ifndef L_AT_EMPTY_PATH
#define L_AT_EMPTY_PATH   0x1000u
#endif
#ifndef L_AT_RECURSIVE
#define L_AT_RECURSIVE    0x8000u
#endif

#define L_MOUNT_ATTR_RDONLY      0x00000001ULL
#define L_MOUNT_ATTR_NOSUID      0x00000002ULL
#define L_MOUNT_ATTR_NODEV       0x00000004ULL
#define L_MOUNT_ATTR_NOEXEC      0x00000008ULL
#define L_MOUNT_ATTR__ATIME      0x00000070ULL
#define L_MOUNT_ATTR_RELATIME    0x00000000ULL
#define L_MOUNT_ATTR_NOATIME     0x00000010ULL
#define L_MOUNT_ATTR_STRICTATIME 0x00000020ULL
#define L_MOUNT_ATTR_NODIRATIME  0x00000080ULL
#define L_MOUNT_ATTR_IDMAP       0x00100000ULL
#define L_MOUNT_ATTR_NOSYMFOLLOW 0x00200000ULL

#define LNS_PROP_PRIVATE    0
#define LNS_PROP_SLAVE      1
#define LNS_PROP_SHARED     2
#define LNS_PROP_UNBINDABLE 3

struct lns_mount_attr {
  uint64_t attr_set;
  uint64_t attr_clr;
  uint64_t propagation;
  uint64_t userns_fd;
};

struct lns_mnt_ent {
  uint8_t active;
  uint8_t rdonly;
  uint8_t is_tmpfs;
  uint8_t is_proc;
  uint8_t is_file_bind;
  uint8_t prop;
  uint8_t stacked_old_root;
  uint8_t pad0;
  uint32_t mnt_flags;
  uint32_t mnt_id;
  uint32_t parent_id;
  char dst[LINUX_MNT_PATH_MAX];
  char src[LINUX_MNT_PATH_MAX];
};

struct lns_mnt_ns {
  int active;
  int refcount;
  int user_ns_id;
  uint8_t modified;
  uint8_t has_ro;
  uint32_t next_seq;
  uint32_t next_mnt_id;
  uint32_t mnt_gen;
  uint64_t backing_pa;
  int backing_pages;
  int count;
  int alloc_chunks;
  uint64_t chunk_pa[LINUX_MNT_NUM_CHUNKS];
  struct lns_mnt_ent *chunks[LINUX_MNT_NUM_CHUNKS];
};

static inline const struct lns_mnt_ent *lns_mnt_ent_at(
    const struct lns_mnt_ns *ns, int idx) {
  if (!ns || idx < 0 || idx >= ns->count || idx >= LINUX_MNT_MAX_ENTRIES)
    return 0;
  int c = idx / LINUX_MNT_CHUNK_ENTS;
  if (c >= ns->alloc_chunks || !ns->chunks[c]) return 0;
  return &ns->chunks[c][idx % LINUX_MNT_CHUNK_ENTS];
}

/* ---- Pure host-testable core helpers ------------------------------------ */

/* ID map lookup / parse / render */
void lns_user_ns_init_root(struct lns_user_ns *u);
void lns_user_ns_init_child(struct lns_user_ns *u, int parent_id, int level,
                            uint32_t owner_kuid, uint32_t owner_kgid);
uint32_t lns_map_from_host(const struct lns_id_map *m, uint32_t host_id,
                           int is_init_ns);
int lns_map_to_host(const struct lns_id_map *m, uint32_t ns_id,
                    uint32_t *host_out, int is_init_ns);
int lns_map_render(const struct lns_id_map *m, int is_init_ns, char *out,
                   int cap);
int lns_map_write(struct lns_user_ns *target,
                  const struct lns_user_ns *parent, int parent_is_init,
                  int is_gid, int writer_has_cap_in_parent,
                  uint32_t writer_euid_or_egid, const char *buf, int len);
int lns_setgroups_write(struct lns_user_ns *u, const char *buf, int len);
int lns_setgroups_render(const struct lns_user_ns *u, char *out, int cap);

/* Chroot path resolution & confinement (no escape via .., /, or symlinks) */
int lns_chroot_contains(const char *chroot_root, const char *host_abs);
int lns_chroot_strip(const char *chroot_root, const char *host_abs, char *out,
                     int cap);
int lns_chroot_resolve(const char *chroot_root, const char *host_cwd,
                       const char *user_path, char *host_out, int cap);
int lns_chroot_resolve_dirfd(const char *chroot_root,
                             const char *dir_host_path, const char *user_path,
                             char *host_out, int cap);
int lns_chroot_symlink(const char *chroot_root, const char *link_host_path,
                       const char *link_target, char *host_out, int cap);

/* Network namespace isolation checks */
int lns_is_loopback_v4(uint32_t ip_be);
int lns_is_loopback_v6(const uint8_t addr[16]);
int lns_net_check_connect_v4(int net_ns_id, uint32_t ip_be);
int lns_net_check_connect_v6(int net_ns_id, const uint8_t addr[16]);
int lns_net_check_bind_v4(int net_ns_id, uint32_t ip_be);
int lns_net_check_bind_v6(int net_ns_id, const uint8_t addr[16]);

/* Mount namespace pure core helpers */
void lns_mnt_ns_init_root(struct lns_mnt_ns *ns);
void lns_mnt_ns_destroy(struct lns_mnt_ns *ns);
void lns_mnt_ns_copy(struct lns_mnt_ns *dst, const struct lns_mnt_ns *src,
                     int user_ns_id);
int lns_mnt_resolve(const struct lns_mnt_ns *ns, const char *ns_abs,
                    char *host_out, int cap,
                    const struct lns_mnt_ent **ent_out);
int lns_mnt_resolve_anchor(const struct lns_mnt_ns *ns, uint32_t mnt_id,
                           const char *rel, char *ns_out, int cap);
int lns_mnt_reverse(const struct lns_mnt_ns *ns, const char *host_abs,
                    char *ns_out, int cap);
int lns_mnt_is_ro(const struct lns_mnt_ns *ns, const char *ns_abs);
int lns_mnt_mount(struct lns_mnt_ns *ns, int nsid, const char *ns_cwd,
                  const char *ns_src_in, const char *ns_dst_in,
                  const char *fstype, uint64_t flags, int src_is_file,
                  const char *host_src_override, char *new_tmpfs_host_out,
                  int new_tmpfs_cap);
int lns_mnt_pivot_root(struct lns_mnt_ns *ns, char *ns_cwd, int cwd_cap,
                       const char *new_root, const char *put_old,
                       int old_dir_exists_ok);
int lns_mnt_umount2(struct lns_mnt_ns *ns, const char *ns_cwd,
                    const char *host_cwd, const char *target, int flags);
int lns_mnt_setattr(struct lns_mnt_ns *ns, const char *ns_target,
                    uint32_t at_flags, uint64_t attr_set, uint64_t attr_clr,
                    uint64_t propagation);
int lns_mnt_render_mountinfo_line(const struct lns_mnt_ent *e, char *out,
                                  int cap);
int lns_parse_fd_subpath(const char *path, int self_vpid, int *fd_out,
                         const char **subpath_out);
int lns_parse_proc_magic_link(const char *path, int *vpid_out,
                              int *is_root_out, int *has_sub_out,
                              const char **subpath_out);

#ifndef HOST_TEST
/* ---- Kernel process-table & syscall integration hooks -------------------- */
struct process;
struct trap_frame;

void linux_ns_slot_reset(struct process *p);
void linux_ns_on_clone(struct process *creator, struct process *thr);
void linux_ns_on_exec_transfer(struct process *old_cur, struct process *leader);
int linux_ns_on_fork_flags(struct process *parent, struct process *child,
                           uint64_t clone_flags);
void linux_ns_on_exit(struct process *grp);

/* Atomic namespace reservation for fork/clone so pool exhaustion or nesting
   depth limits NEVER fail open into the parent namespace under SMP races. */
struct linux_ns_prealloc {
  int valid;
  int consumed;
  int want_user;
  int want_pid;
  int want_net;
  int want_mnt;
  int share_fs;
  int user_ns_id;
  int pid_ns_id;
  int net_ns_id;
  int mnt_ns_id;
};

int linux_ns_clone_prepare(struct process *parent, uint64_t clone_flags,
                           struct linux_ns_prealloc *out);
void linux_ns_clone_abort(struct linux_ns_prealloc *pa);
int linux_ns_on_fork_commit(struct process *parent, struct process *child,
                            struct linux_ns_prealloc *pa);

/* Preflight check before fork/clone with namespace flags (privilege, dead pidns,
   nesting depth, and pool slot availability). */
int linux_ns_clone_preflight(struct process *parent, uint64_t clone_flags);

/* User namespace ID & capability helpers (called by linux_compat_cred.c). */
uint32_t linux_ns_from_kuid(struct process *p, uint32_t kuid);
uint32_t linux_ns_from_kgid(struct process *p, uint32_t kgid);
int linux_ns_to_kuid(struct process *p, uint32_t uid, uint32_t *kuid_out);
int linux_ns_to_kgid(struct process *p, uint32_t gid, uint32_t *kgid_out);
uint32_t linux_ns_root_kuid(struct process *p);
int linux_ns_in_init_userns(struct process *p);
int linux_ns_setgroups_denied(struct process *p);
int linux_ns_same_or_descendant_userns(struct process *caller,
                                       struct process *target);

/* PID namespace translation helpers. */
int linux_ns_getpid(struct process *p);
int linux_ns_gettid(struct process *p);
int linux_ns_getppid(struct process *p);
int linux_ns_vpid_in_caller(struct process *caller, struct process *target);
int linux_ns_resolve_pid(struct process *caller, int vpid);
int linux_ns_in_root_pidns(struct process *p);
int linux_ns_is_descendant_pidns(struct process *caller, struct process *target);

/* Network namespace helpers (called by linux_compat_fd.c & netlink). */
int linux_ns_net_id(struct process *p);
int linux_ns_net_check_bind(struct process *p, int proto, int is_v6,
                            uint32_t ip_be, const uint8_t ip6[16],
                            uint16_t port_host);
void linux_ns_net_record_bind(struct process *p, int proto, uint16_t port_host);
int linux_ns_net_check_peer(struct process *p, int proto, int is_v6,
                            uint32_t ip_be, const uint8_t ip6[16],
                            uint16_t port_host);

/* Chroot & mount-ns helpers (called by compat path handlers & VFS). */
#define LNS_FOLLOW_SYMLINKS 2
int linux_ns_has_chroot(struct process *p);
int linux_ns_has_real_chroot(struct process *p);
int linux_ns_get_chroot(struct process *p, char *out, int cap);
int linux_ns_resolve_path(struct process *p, int dirfd, const char *user_path,
                          char *host_abs, int cap);
int linux_ns_resolve_path_ex(struct process *p, int dirfd, const char *user_path,
                             int follow_magic, char *host_abs, int cap);
int linux_ns_resolve_path_mnt(struct process *p, int dirfd,
                              const char *user_path, int follow_magic,
                              char *host_abs, int cap, uint32_t *mnt_id_out,
                              char *mnt_rel_out, int mnt_rel_cap);
int linux_ns_mnt_anchor_for_ns_path(struct process *p, const char *ns_path,
                                    uint32_t *mnt_id_out, char *rel_out,
                                    int rel_cap);
int linux_ns_fd_readlink_path(struct process *caller, struct process *target,
                              int fd, char *out, int cap);
int linux_ns_mnt_mount_k(struct process *p, const char *ns_src,
                         const char *ns_dst, const char *fstype,
                         uint64_t flags);
int linux_ns_mnt_pivot_k(struct process *p, const char *new_root,
                         const char *put_old);
int linux_ns_mnt_umount_k(struct process *p, const char *target, int flags);
int linux_ns_resolve_fd_subpath_base(struct process *p, int dirfd,
                                     const char *user_path, char *ns_or_abs,
                                     int cap, int *expanded_out);
int linux_ns_resolve_fd_subpath_base_ex(struct process *p, int dirfd,
                                        const char *user_path, int follow_magic,
                                        char *ns_or_abs, int cap,
                                        int *expanded_out);
int linux_ns_proc_root_target(struct process *caller, struct process *target,
                              char *out, int cap);
int linux_ns_check_ro(struct process *p, struct trap_frame *tf, uint64_t nr);
int linux_ns_chroot_allows(struct process *p, const char *host_abs);
int linux_ns_chroot_symlink(struct process *p, const char *link_host_path,
                            const char *link_target, char *host_out, int cap);
int linux_ns_strip_chroot(struct process *p, const char *host_abs, char *out,
                          int cap);
void linux_ns_sync_fs_cwd(struct process *p, const char *new_cwd);
void linux_ns_cap_dirfd_begin(struct process *p, int dirfd,
                              const char *user_path, char *buf, int cap);
void linux_ns_cap_dirfd_end(struct process *p);

/* Virtual /proc sandbox files (status, uid_map, gid_map, setgroups, /proc/sys). */
int linux_compat_procfs_is_file(struct process *p, const char *path);
int linux_compat_procfs_is_dir(struct process *p, const char *path);
int linux_compat_procfs_read(struct process *p, const char *path,
                             uint32_t *cursor, char *ubuf, int size);
int linux_compat_procfs_write(struct process *p, const char *path,
                              const void *buf, int size);
#endif /* !HOST_TEST */

#endif /* HOBBYOS_LINUX_COMPAT_NS_H */
