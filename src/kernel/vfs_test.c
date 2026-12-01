#ifdef KERNEL_MODE_UNIT_TEST

/*
 * vfs_test.c - Unit tests for the unified Kernel VFS layer, mount table,
 * dentry cache, cross-mount redirects / -EXDEV, and multi-instance ext2.
 */

#include "unit_test.h"
#include "vfs.h"
#include "fs.h"
#include "ext2_vfs.h"
#include "ext2.h"
#include "process.h"
#include "frame.h"
#include "errno.h"

extern struct process *current_process(void);
extern int cpu_current_pids[];
extern int process_kill(int pid);

/* ---- freestanding string / memory helpers ---------------------------- */

static int vt_len(const char *s) {
  int n = 0;
  while (s && s[n]) n++;
  return n;
}

static void vt_cpy(char *dst, int cap, const char *src) {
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

static int vt_eq(const char *a, const char *b) {
  if (!a || !b) return a == b;
  int i = 0;
  while (a[i] && b[i]) {
    if (a[i] != b[i]) return 0;
    i++;
  }
  return a[i] == b[i];
}

static void vt_zero(void *p, unsigned sz) {
  volatile uint8_t *b = (volatile uint8_t *)p;
  for (unsigned i = 0; i < sz; i++) b[i] = 0;
}

static void vt_wr16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void vt_wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void vt_stat_fill(struct k_stat *st, unsigned long dev,
                         unsigned long ino, unsigned long mode, long size) {
  st->st_dev = dev;
  st->st_ino = ino;
  st->st_mode = mode;
  st->st_nlink = 1;
  st->st_uid = 0;
  st->st_gid = 0;
  st->st_rdev = 0;
  st->st_size = size;
  st->st_blksize = 512;
  st->st_blocks = (size + 511) / 512;
  st->st_atime = st->st_mtime = st->st_ctime = 0;
}

/* ==================================================================== */
/* Mock vfs_fs_ops backend                                              */
/* ==================================================================== */

#define MOCK_MAX_NODES 12
#define MOCK_DATA_MAX  256

struct mock_node {
  int used;
  int is_dir;
  int is_link;
  char rel[64];
  char target[128];
  uint8_t data[MOCK_DATA_MAX];
  uint32_t size;
  uint32_t mode;
  uint64_t ino;
};

struct mock_fs_state {
  struct mock_node nodes[MOCK_MAX_NODES];
  int open_calls;
  int close_calls;
  int read_calls;
  int write_calls;
  int pread_calls;
  int pwrite_calls;
  int stat_calls;
  int fstat_calls;
  int setattr_calls;
  int fsetattr_calls;
  int ftruncate_calls;
  int fsync_calls;
  int getdents_calls;
  int rename_calls;
  int link_calls;
  int unmount_calls;
};

static struct mock_node *mock_find(struct mock_fs_state *st, const char *rel) {
  if (!st || !rel) return 0;
  for (int i = 0; i < MOCK_MAX_NODES; i++) {
    if (st->nodes[i].used && vt_eq(st->nodes[i].rel, rel)) return &st->nodes[i];
  }
  return 0;
}

static struct mock_node *mock_alloc_node(struct mock_fs_state *st,
                                         const char *rel, int is_dir,
                                         int is_link, uint32_t mode) {
  struct mock_node *ex = mock_find(st, rel);
  if (ex) return ex;
  for (int i = 0; i < MOCK_MAX_NODES; i++) {
    if (!st->nodes[i].used) {
      vt_zero(&st->nodes[i], sizeof st->nodes[i]);
      st->nodes[i].used = 1;
      st->nodes[i].is_dir = is_dir;
      st->nodes[i].is_link = is_link;
      st->nodes[i].mode = mode;
      st->nodes[i].ino = (uint64_t)(i + 10);
      vt_cpy(st->nodes[i].rel, sizeof st->nodes[i].rel, rel);
      return &st->nodes[i];
    }
  }
  return 0;
}

static void mock_init_state(struct mock_fs_state *st) {
  vt_zero(st, sizeof *st);
  (void)mock_alloc_node(st, "/", 1, 0, 0755);
}

static int mock_unmount(struct vfs_mount *mnt) {
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  if (st) st->unmount_calls++;
  return 0;
}

static struct mock_node *mock_from_file(struct mock_fs_state *st,
                                         const struct file *f) {
  int idx = f ? f->tmpfs.node : -1;
  if (!st || idx < 0 || idx >= MOCK_MAX_NODES || !st->nodes[idx].used) return 0;
  return &st->nodes[idx];
}

static int mock_node_index(struct mock_fs_state *st, const struct mock_node *n) {
  if (!st || !n) return -1;
  return (int)(n - st->nodes);
}

static int mock_open(struct vfs_mount *mnt, const char *rel, int flags, int mode,
                     struct file *f, char *redir, int redir_cap) {
  (void)mode;
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  st->open_calls++;
  struct mock_node *n = mock_find(st, rel);
  if (!n && (flags & 0x40 /* O_CREAT */)) {
    n = mock_alloc_node(st, rel, 0, 0, 0644);
    if (!n) return -ENOSPC;
  }
  if (!n) return -ENOENT;
  if (n->is_link) {
    vt_cpy(redir, redir_cap, n->target);
    return VFS_REDIRECT;
  }
  if ((flags & 0x10000 /* O_DIRECTORY */) && !n->is_dir) return -ENOTDIR;
  if (n->is_dir) {
    f->type = FILE_TYPE_TMPFSDIR;
    f->tmpfs.ino = (uint32_t)n->ino;
    f->tmpfs.cursor = 0;
    f->tmpfs.node = mock_node_index(st, n);
  } else {
    f->type = FILE_TYPE_TMPFS;
    f->tmpfs.ino = (uint32_t)n->ino;
    f->tmpfs.cursor = 0;
    if (flags & 0x200) n->size = 0;
    f->tmpfs.node = mock_node_index(st, n);
  }
  f->open_flags = (uint32_t)flags;
  return 0;
}

static int mock_close(struct vfs_mount *mnt, struct file *f) {
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  (void)f;
  st->close_calls++;
  return 0;
}

static int mock_read(struct vfs_mount *mnt, struct file *f, void *buf,
                     int size) {
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  st->read_calls++;
  struct mock_node *n = mock_from_file(st, f);
  if (!n || size < 0) return -EINVAL;
  if (n->is_dir) return -EISDIR;
  if (f->tmpfs.cursor >= n->size) return 0;
  uint32_t avail = n->size - (uint32_t)f->tmpfs.cursor;
  uint32_t take = (uint32_t)size < avail ? (uint32_t)size : avail;
  uint8_t *dst = (uint8_t *)buf;
  for (uint32_t i = 0; i < take; i++) {
    dst[i] = n->data[f->tmpfs.cursor + i];
  }
  f->tmpfs.cursor += take;
  return (int)take;
}

static int mock_write(struct vfs_mount *mnt, struct file *f, const void *buf,
                      int size) {
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  st->write_calls++;
  struct mock_node *n = mock_from_file(st, f);
  if (!n || size < 0) return -EINVAL;
  if (n->is_dir) return -EISDIR;
  if (f->tmpfs.cursor >= MOCK_DATA_MAX) return -ENOSPC;
  uint32_t space = MOCK_DATA_MAX - (uint32_t)f->tmpfs.cursor;
  uint32_t put = (uint32_t)size < space ? (uint32_t)size : space;
  const uint8_t *src = (const uint8_t *)buf;
  for (uint32_t i = 0; i < put; i++) {
    n->data[f->tmpfs.cursor + i] = src[i];
  }
  f->tmpfs.cursor += put;
  if (f->tmpfs.cursor > n->size) n->size = (uint32_t)f->tmpfs.cursor;
  return (int)put;
}

static int mock_pread(struct vfs_mount *mnt, struct file *f, void *buf,
                      int size, int64_t off) {
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  st->pread_calls++;
  struct mock_node *n = mock_from_file(st, f);
  if (!n || size < 0 || off < 0) return -EINVAL;
  if ((uint64_t)off >= n->size) return 0;
  uint32_t avail = n->size - (uint32_t)off;
  uint32_t take = (uint32_t)size < avail ? (uint32_t)size : avail;
  uint8_t *dst = (uint8_t *)buf;
  for (uint32_t i = 0; i < take; i++) dst[i] = n->data[(uint32_t)off + i];
  return (int)take;
}

static int mock_pwrite(struct vfs_mount *mnt, struct file *f, const void *buf,
                       int size, int64_t off) {
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  st->pwrite_calls++;
  struct mock_node *n = mock_from_file(st, f);
  if (!n || size < 0 || off < 0) return -EINVAL;
  if (off >= MOCK_DATA_MAX) return -ENOSPC;
  uint32_t space = MOCK_DATA_MAX - (uint32_t)off;
  uint32_t put = (uint32_t)size < space ? (uint32_t)size : space;
  const uint8_t *src = (const uint8_t *)buf;
  for (uint32_t i = 0; i < put; i++) n->data[(uint32_t)off + i] = src[i];
  if ((uint32_t)off + put > n->size) n->size = (uint32_t)off + put;
  return (int)put;
}

static int mock_stat(struct vfs_mount *mnt, const char *rel, int follow,
                     struct k_stat *out, char *redir, int redir_cap) {
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  st->stat_calls++;
  struct mock_node *n = mock_find(st, rel);
  if (!n) return -ENOENT;
  if (n->is_link && follow) {
    vt_cpy(redir, redir_cap, n->target);
    return VFS_REDIRECT;
  }
  uint32_t fmt = n->is_link ? K_S_IFLNK : (n->is_dir ? K_S_IFDIR : K_S_IFREG);
  uint64_t sz = n->is_link ? (uint64_t)vt_len(n->target)
                           : (n->is_dir ? 0u : (uint64_t)n->size);
  vt_stat_fill(out, 0x99u + (uint32_t)mnt->id, (unsigned long)n->ino,
               fmt | (n->mode & 0777u), (long)sz);
  return 0;
}

static int mock_fstat(struct vfs_mount *mnt, struct file *f,
                      struct k_stat *out) {
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  st->fstat_calls++;
  struct mock_node *n = mock_from_file(st, f);
  if (!n) return -EBADF;
  uint32_t fmt = n->is_dir ? K_S_IFDIR : K_S_IFREG;
  vt_stat_fill(out, 0x99u + (uint32_t)mnt->id, (unsigned long)n->ino,
               fmt | (n->mode & 0777u), n->is_dir ? 0 : (long)n->size);
  return 0;
}

static int mock_setattr(struct vfs_mount *mnt, const char *rel, int follow,
                        const struct vfs_setattr *sa, char *redir,
                        int redir_cap) {
  (void)follow;
  (void)redir;
  (void)redir_cap;
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  st->setattr_calls++;
  struct mock_node *n = mock_find(st, rel);
  if (!n) return -ENOENT;
  if (sa->valid & VFS_SA_MODE) n->mode = sa->mode & 07777u;
  return 0;
}

static int mock_fsetattr(struct vfs_mount *mnt, struct file *f,
                         const struct vfs_setattr *sa) {
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  st->fsetattr_calls++;
  struct mock_node *n = mock_from_file(st, f);
  if (!n) return -EBADF;
  if (sa->valid & VFS_SA_MODE) n->mode = sa->mode & 07777u;
  return 0;
}

static int mock_mkdir(struct vfs_mount *mnt, const char *rel, int mode,
                      char *redir, int redir_cap) {
  (void)redir;
  (void)redir_cap;
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  if (mock_find(st, rel)) return -EEXIST;
  return mock_alloc_node(st, rel, 1, 0, (uint32_t)(mode & 0777)) ? 0 : -ENOSPC;
}

static int mock_rmdir(struct vfs_mount *mnt, const char *rel, char *redir,
                      int redir_cap) {
  (void)redir;
  (void)redir_cap;
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  struct mock_node *n = mock_find(st, rel);
  if (!n) return -ENOENT;
  if (!n->is_dir) return -ENOTDIR;
  n->used = 0;
  return 0;
}

static int mock_unlink(struct vfs_mount *mnt, const char *rel, char *redir,
                       int redir_cap) {
  (void)redir;
  (void)redir_cap;
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  struct mock_node *n = mock_find(st, rel);
  if (!n) return -ENOENT;
  if (n->is_dir) return -EISDIR;
  n->used = 0;
  return 0;
}

static int mock_rename(struct vfs_mount *mnt, const char *old_rel,
                       const char *new_rel, int flags) {
  (void)flags;
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  st->rename_calls++;
  struct mock_node *src = mock_find(st, old_rel);
  if (!src) return -ENOENT;
  struct mock_node *dst = mock_find(st, new_rel);
  if (dst && dst != src) dst->used = 0;
  vt_cpy(src->rel, sizeof src->rel, new_rel);
  return 0;
}

static int mock_link(struct vfs_mount *mnt, const char *old_rel,
                     const char *new_rel) {
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  st->link_calls++;
  if (!mock_find(st, old_rel)) return -ENOENT;
  if (mock_find(st, new_rel)) return -EEXIST;
  return 0;
}

static int mock_symlink(struct vfs_mount *mnt, const char *target,
                        const char *link_rel, char *redir, int redir_cap) {
  (void)redir;
  (void)redir_cap;
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  if (mock_find(st, link_rel)) return -EEXIST;
  struct mock_node *n = mock_alloc_node(st, link_rel, 0, 1, 0777);
  if (!n) return -ENOSPC;
  vt_cpy(n->target, sizeof n->target, target);
  return 0;
}

static int mock_readlink(struct vfs_mount *mnt, const char *rel, char *buf,
                         int cap, int *len_out, char *redir, int redir_cap) {
  (void)redir;
  (void)redir_cap;
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  struct mock_node *n = mock_find(st, rel);
  if (!n) return -ENOENT;
  if (!n->is_link) return -EINVAL;
  int tlen = vt_len(n->target);
  int cp = tlen < cap ? tlen : cap;
  for (int i = 0; i < cp; i++) buf[i] = n->target[i];
  *len_out = cp;
  return 0;
}

static int mock_truncate(struct vfs_mount *mnt, const char *rel, int64_t len,
                         char *redir, int redir_cap) {
  (void)redir;
  (void)redir_cap;
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  struct mock_node *n = mock_find(st, rel);
  if (!n) return -ENOENT;
  if (len < 0 || len > MOCK_DATA_MAX) return -EINVAL;
  n->size = (uint32_t)len;
  return 0;
}

static int mock_ftruncate(struct vfs_mount *mnt, struct file *f, int64_t len) {
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  st->ftruncate_calls++;
  struct mock_node *n = mock_from_file(st, f);
  if (!n || len < 0 || len > MOCK_DATA_MAX) return -EINVAL;
  n->size = (uint32_t)len;
  return 0;
}

static int mock_fsync(struct vfs_mount *mnt, struct file *f) {
  (void)f;
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  st->fsync_calls++;
  return 0;
}

static int mock_getdents64(struct vfs_mount *mnt, struct file *f, void *ubuf,
                           int bufsize) {
  struct mock_fs_state *st = (struct mock_fs_state *)mnt->fs_data;
  st->getdents_calls++;
  if (f->tmpfs.cursor != 0) return 0;
  int nlen = 1;
  int reclen = (19 + nlen + 1 + 7) & ~7;
  if (bufsize < reclen) return -EINVAL;
  uint8_t *p = (uint8_t *)ubuf;
  for (int k = 0; k < 8; k++) p[k] = (k == 0) ? 10 : 0;
  for (int k = 0; k < 8; k++) p[8 + k] = (k == 0) ? 1 : 0;
  p[16] = (uint8_t)(reclen & 0xFF);
  p[17] = (uint8_t)((reclen >> 8) & 0xFF);
  p[18] = 4; /* DT_DIR */
  p[19] = '.';
  p[20] = '\0';
  f->tmpfs.cursor = 1;
  return reclen;
}

static struct vfs_fs_ops mock_vfs_ops_rt;
static int mock_vfs_ops_ready;

static const struct vfs_fs_ops *mock_get_vfs_ops(void) {
  if (!mock_vfs_ops_ready) {
    mock_vfs_ops_rt.unmount    = mock_unmount;
    mock_vfs_ops_rt.open       = mock_open;
    mock_vfs_ops_rt.close      = mock_close;
    mock_vfs_ops_rt.read       = mock_read;
    mock_vfs_ops_rt.write      = mock_write;
    mock_vfs_ops_rt.pread      = mock_pread;
    mock_vfs_ops_rt.pwrite     = mock_pwrite;
    mock_vfs_ops_rt.stat       = mock_stat;
    mock_vfs_ops_rt.fstat      = mock_fstat;
    mock_vfs_ops_rt.setattr    = mock_setattr;
    mock_vfs_ops_rt.fsetattr   = mock_fsetattr;
    mock_vfs_ops_rt.access     = 0;
    mock_vfs_ops_rt.mkdir      = mock_mkdir;
    mock_vfs_ops_rt.rmdir      = mock_rmdir;
    mock_vfs_ops_rt.unlink     = mock_unlink;
    mock_vfs_ops_rt.rename     = mock_rename;
    mock_vfs_ops_rt.link       = mock_link;
    mock_vfs_ops_rt.symlink    = mock_symlink;
    mock_vfs_ops_rt.readlink   = mock_readlink;
    mock_vfs_ops_rt.truncate   = mock_truncate;
    mock_vfs_ops_rt.ftruncate  = mock_ftruncate;
    mock_vfs_ops_rt.fsync      = mock_fsync;
    mock_vfs_ops_rt.getdents64 = mock_getdents64;
    mock_vfs_ops_rt.read_dir   = 0;
    mock_vfs_ops_rt.chdir      = 0;
    mock_vfs_ops_rt.statfs     = 0;
    mock_vfs_ops_rt.read_image = 0;
    mock_vfs_ops_rt.read_page  = 0;
    mock_vfs_ops_rt.write_page = 0;
    mock_vfs_ops_ready = 1;
  }
  return &mock_vfs_ops_rt;
}

/* ==================================================================== */
/* Test 1: Unified mount table & longest-prefix resolution              */
/* ==================================================================== */

static void test_vfs_mount_prefix(void) {
  tests_run++;
  struct mock_fs_state s1, s2, s3, s4;
  mock_init_state(&s1);
  mock_init_state(&s2);
  mock_init_state(&s3);
  mock_init_state(&s4);

  const struct vfs_fs_ops *mops = mock_get_vfs_ops();
  struct vfs_mount *m_mnt =
      vfs_mount_register(VFS_FS_TMPFS, "/vm_top", "m1", 0, mops, &s1);
  struct vfs_mount *m_sub =
      vfs_mount_register(VFS_FS_TMPFS, "/vm_top/sub", "m2", 0, mops, &s2);
  struct vfs_mount *m_lin = vfs_mount_register(
      VFS_FS_TMPFS, "/vm_linux", "m3", VFS_MNT_LINUX_ONLY, mops, &s3);
  struct vfs_mount *m_ci = vfs_mount_register(
      VFS_FS_FAT16, "/vm_ci", "m4", VFS_MNT_CI, mops, &s4);
  ASSERT(m_mnt && m_sub && m_lin && m_ci);

  const char *rel = 0;
  struct vfs_mount *r = vfs_resolve_mount("/vm_top/file", &rel);
  ASSERT(r == m_mnt && vt_eq(rel, "/file"));

  r = vfs_resolve_mount("/vm_top/sub/deep/a", &rel);
  ASSERT(r == m_sub && vt_eq(rel, "/deep/a"));

  r = vfs_resolve_mount("/vm_top/sub", &rel);
  ASSERT(r == m_sub && vt_eq(rel, "/"));

  /* Component boundary: /vm_top2 must NOT match /vm_top. */
  r = vfs_resolve_mount("/vm_top2/file", &rel);
  ASSERT(r != m_mnt && vt_eq(rel, "/vm_top2/file"));

  /* Case-insensitive submount match. */
  r = vfs_resolve_mount("/VM_CI/Foo", &rel);
  ASSERT(r == m_ci && vt_eq(rel, "/Foo"));

  /* Linux-only mount visibility check. */
  int pid = process_create();
  ASSERT(pid > 0);
  struct process *p = process_get_pcb(pid);
  ASSERT(p != 0);
  int saved_pid = cpu_current_pids[0];
  uint64_t saved_abi = p->abi_flags;
  set_current_process_pid(0, p->pid);

  p->abi_flags = 0;
  r = vfs_resolve_mount("/vm_linux/sock", &rel);
  ASSERT(r != m_lin);

  p->abi_flags = PROC_FLAG_LINUX_ABI;
  r = vfs_resolve_mount("/vm_linux/sock", &rel);
  ASSERT(r == m_lin && vt_eq(rel, "/sock"));

  p->abi_flags = saved_abi;
  set_current_process_pid(0, saved_pid);
  process_kill(pid);

  ASSERT(vfs_mount_unregister(m_ci) == 0);
  ASSERT(vfs_mount_unregister(m_lin) == 0);
  ASSERT(vfs_mount_unregister(m_sub) == 0);
  ASSERT(vfs_mount_unregister(m_mnt) == 0);

  r = vfs_resolve_mount("/vm_top/file", &rel);
  ASSERT(r != m_mnt);
  uart_puts("[PASS] vfs: mount prefix resolution\n");
}

/* ==================================================================== */
/* Test 2: Mock vfs_fs_ops backend contract & fs.c open-fd dispatch     */
/* ==================================================================== */

static void test_vfs_mock_backend_ops(void) {
  tests_run++;
  struct mock_fs_state st;
  mock_init_state(&st);

  struct vfs_mount *mnt = vfs_mount_register(
      VFS_FS_TMPFS, "/vmock", "mock", 0, mock_get_vfs_ops(), &st);
  ASSERT(mnt != 0);

  int pid = process_create();
  ASSERT(pid > 0);
  struct process *p = process_get_pcb(pid);
  ASSERT(p != 0);
  int saved_pid = cpu_current_pids[0];
  set_current_process_pid(0, p->pid);

  int fd = file_open(p, "/vmock/hello.txt", 0x42 /* O_CREAT | O_RDWR */);
  ASSERT(fd >= 3);
  ASSERT(st.open_calls == 1);

  const char msg[] = "HelloVFS!";
  int wr = file_write(p, fd, msg, 9, 0);
  EXPECT_EQ(wr, 9);
  ASSERT(st.write_calls == 1);

  EXPECT_EQ(file_fsync(p, fd), 0);
  ASSERT(st.fsync_calls == 1);

  const char patch[] = "KERN";
  EXPECT_EQ(file_pwrite_user(p, fd, (uint64_t)(uintptr_t)patch, 4, 5, 0), 4);
  ASSERT(st.pwrite_calls == 1);

  char rbuf[16];
  vt_zero(rbuf, sizeof rbuf);
  EXPECT_EQ(file_pread_user(p, fd, (uint64_t)(uintptr_t)rbuf, 9, 0, 0), 9);
  ASSERT(st.pread_calls == 1);
  ASSERT(vt_eq(rbuf, "HelloKERN"));

  int err = 0;
  EXPECT_EQ(file_seek(p, fd, 0, 0, &err), 0);
  vt_zero(rbuf, sizeof rbuf);
  EXPECT_EQ(file_read(p, fd, rbuf, 9, 0), 9);
  ASSERT(st.read_calls == 1);
  ASSERT(vt_eq(rbuf, "HelloKERN"));

  struct k_stat kst;
  EXPECT_EQ(file_stat_fd(p, fd, &kst, &err), 0);
  EXPECT_EQ(kst.st_size, 9);
  ASSERT(st.fstat_calls >= 1);

  EXPECT_EQ(file_ftruncate(p, fd, 5), 0);
  ASSERT(st.ftruncate_calls == 1);
  EXPECT_EQ(file_stat_fd(p, fd, &kst, &err), 0);
  EXPECT_EQ(kst.st_size, 5);

  struct vfs_setattr sa;
  vt_zero(&sa, sizeof sa);
  sa.valid = VFS_SA_MODE;
  sa.mode = 0600;
  /* Validate vfs_setattr_file on open file struct */
  ASSERT(vfs_setattr_path("/vmock/hello.txt", 1, &sa) == 0);
  ASSERT(st.setattr_calls == 1);

  EXPECT_EQ(file_close(p, fd), 0);
  ASSERT(st.close_calls == 1);

  int dfd = file_open(p, "/vmock", 0x10000 /* O_DIRECTORY */);
  ASSERT(dfd >= 3);
  uint8_t dbuf[64];
  int gd = file_getdents64(p, dfd, dbuf, sizeof dbuf);
  ASSERT(gd > 0 && st.getdents_calls == 1);
  EXPECT_EQ(file_close(p, dfd), 0);

  set_current_process_pid(0, saved_pid);
  process_kill(pid);

  ASSERT(vfs_mount_unregister(mnt) == 0);
  ASSERT(st.unmount_calls == 1);
  uart_puts("[PASS] vfs: mock backend & fs.c dispatch\n");
}

/* ==================================================================== */
/* Test 3: Frame-backed vfs_dcache hit/miss/negative/invalidation       */
/* ==================================================================== */

static void test_vfs_dcache(void) {
  tests_run++;
  vfs_dcache_flush();

  struct mock_fs_state st;
  mock_init_state(&st);
  struct mock_node *n = mock_alloc_node(&st, "/alpha", 0, 0, 0644);
  ASSERT(n != 0);
  n->size = 12;

  struct vfs_mount *mnt = vfs_mount_register(
      VFS_FS_TMPFS, "/vdcache", "dcache", 0, mock_get_vfs_ops(), &st);
  ASSERT(mnt != 0);

  struct vfs_cache_stats c0, c1, c2;
  vfs_cache_stats(&c0);
  ASSERT(c0.capacity >= 1024);

  struct k_stat ks;
  /* Miss then hit for positive entry */
  ASSERT(vfs_stat("/vdcache/alpha", 1, &ks) == 0);
  EXPECT_EQ(ks.st_size, 12);
  EXPECT_EQ(st.stat_calls, 1);

  ASSERT(vfs_stat("/vdcache/alpha", 1, &ks) == 0);
  EXPECT_EQ(ks.st_size, 12);
  EXPECT_EQ(st.stat_calls, 1); /* served from dcache */

  vfs_cache_stats(&c1);
  ASSERT(c1.hits > c0.hits);
  ASSERT(c1.misses > c0.misses);

  /* Negative dentry cache miss then neg_hit */
  ASSERT(vfs_stat("/vdcache/ghost", 1, &ks) == -ENOENT);
  EXPECT_EQ(st.stat_calls, 2);
  ASSERT(vfs_stat("/vdcache/ghost", 1, &ks) == -ENOENT);
  EXPECT_EQ(st.stat_calls, 2);

  vfs_cache_stats(&c2);
  ASSERT(c2.neg_hits > c1.neg_hits);

  /* Creating /vdcache/ghost invalidates the negative entry. */
  ASSERT(vfs_mkdir("/vdcache/ghost") == 0);
  ASSERT(vfs_stat("/vdcache/ghost", 1, &ks) == 0);
  EXPECT_EQ(st.stat_calls, 3);
  ASSERT((ks.st_mode & K_S_IFMT) == K_S_IFDIR);

  /* Truncate invalidates cached size. */
  ASSERT(vfs_truncate("/vdcache/alpha", 5) == 0);
  ASSERT(vfs_stat("/vdcache/alpha", 1, &ks) == 0);
  EXPECT_EQ(ks.st_size, 5);
  EXPECT_EQ(st.stat_calls, 4);

  /* O(1) mount generation bump invalidates mount entries. */
  uint64_t g0 = mnt->gen;
  vfs_dcache_invalidate_mount(mnt);
  ASSERT(mnt->gen == g0 + 1);
  ASSERT(vfs_stat("/vdcache/alpha", 1, &ks) == 0);
  EXPECT_EQ(st.stat_calls, 5);

  vfs_cache_stats(&c2);
  ASSERT(c2.invalidations > c0.invalidations);

  ASSERT(vfs_mount_unregister(mnt) == 0);
  uart_puts("[PASS] vfs: dentry cache hit/miss/neg/invalidation\n");
}

/* ==================================================================== */
/* Test 4: Cross-mount -EXDEV & cross-mount symlink redirects           */
/* ==================================================================== */

static void test_vfs_cross_mount(void) {
  tests_run++;
  struct mock_fs_state sa, sb;
  mock_init_state(&sa);
  mock_init_state(&sb);

  struct mock_node *fa = mock_alloc_node(&sa, "/src", 0, 0, 0644);
  struct mock_node *fb = mock_alloc_node(&sb, "/target", 0, 0, 0644);
  ASSERT(fa && fb);
  fb->data[0] = 'O';
  fb->data[1] = 'K';
  fb->size = 2;

  const struct vfs_fs_ops *mops = mock_get_vfs_ops();
  struct vfs_mount *ma = vfs_mount_register(
      VFS_FS_TMPFS, "/vm_a", "a", 0, mops, &sa);
  struct vfs_mount *mb = vfs_mount_register(
      VFS_FS_TMPFS, "/vm_b", "b", 0, mops, &sb);
  ASSERT(ma && mb);

  /* Cross-mount rename and hard-link must reject with -EXDEV. */
  EXPECT_EQ(vfs_rename("/vm_a/src", "/vm_b/dst"), -EXDEV);
  EXPECT_EQ(vfs_link("/vm_a/src", "/vm_b/dst"), -EXDEV);
  EXPECT_EQ(sa.rename_calls, 0);
  EXPECT_EQ(sb.rename_calls, 0);
  EXPECT_EQ(sa.link_calls, 0);

  /* Same-mount rename works normally. */
  EXPECT_EQ(vfs_rename("/vm_a/src", "/vm_a/src2"), 0);
  EXPECT_EQ(sa.rename_calls, 1);

  /* Cross-mount symlink redirect: /vm_a/to_b -> /vm_b/target */
  EXPECT_EQ(vfs_symlink("/vm_b/target", "/vm_a/to_b"), 0);
  struct k_stat st;
  EXPECT_EQ(vfs_stat("/vm_a/to_b", 1, &st), 0);
  EXPECT_EQ(st.st_size, 2);
  /* follow=0 inspects the symlink itself on /vm_a */
  EXPECT_EQ(vfs_stat("/vm_a/to_b", 0, &st), 0);
  ASSERT((st.st_mode & K_S_IFMT) == K_S_IFLNK);

  /* 1-byte symlink target "/" must return 1 (length), never VFS_REDIRECT */
  EXPECT_EQ(vfs_symlink("/", "/vm_a/slash"), 0);
  char lbuf[16];
  vt_zero(lbuf, sizeof lbuf);
  EXPECT_EQ(vfs_readlink("/vm_a/slash", lbuf, sizeof lbuf), 1);
  ASSERT(vt_eq(lbuf, "/"));

  /* Cross-mount symlink loop returns -ELOOP */
  EXPECT_EQ(vfs_symlink("/vm_b/loop", "/vm_a/loop"), 0);
  EXPECT_EQ(vfs_symlink("/vm_a/loop", "/vm_b/loop"), 0);
  EXPECT_EQ(vfs_stat("/vm_a/loop", 1, &st), -ELOOP);

  ASSERT(vfs_mount_unregister(mb) == 0);
  ASSERT(vfs_mount_unregister(ma) == 0);
  uart_puts("[PASS] vfs: cross-mount -EXDEV & symlink redirects\n");
}

/* ==================================================================== */
/* Test 5: Multi-instance ext2 (4 concurrent RAM-backed volumes)        */
/* ==================================================================== */

#define E2_RAM_FRAMES 16 /* 64 KiB = 64 x 1 KiB blocks */

struct ram_blk_dev {
  uint8_t *base;
  uint64_t pa;
};

static int ram_dev_read(void *ctx, uint64_t sector, void *buf, uint32_t n) {
  struct ram_blk_dev *d = (struct ram_blk_dev *)ctx;
  if (!d || (sector + n) * 512ULL > (uint64_t)E2_RAM_FRAMES * 4096ULL)
    return -1;
  const uint8_t *src = d->base + sector * 512ULL;
  uint8_t *dst = (uint8_t *)buf;
  for (uint64_t i = 0; i < (uint64_t)n * 512ULL; i++) dst[i] = src[i];
  return 0;
}

static int ram_dev_write(void *ctx, uint64_t sector, const void *buf,
                         uint32_t n) {
  struct ram_blk_dev *d = (struct ram_blk_dev *)ctx;
  if (!d || (sector + n) * 512ULL > (uint64_t)E2_RAM_FRAMES * 4096ULL)
    return -1;
  uint8_t *dst = d->base + sector * 512ULL;
  const uint8_t *src = (const uint8_t *)buf;
  for (uint64_t i = 0; i < (uint64_t)n * 512ULL; i++) dst[i] = src[i];
  return 0;
}

static int format_mini_ext2(struct ram_blk_dev *d) {
  d->pa = frame_alloc_contig(E2_RAM_FRAMES);
  if (!d->pa) return -ENOMEM;
  d->base = (uint8_t *)phys_to_virt(d->pa);
  vt_zero(d->base, E2_RAM_FRAMES * 4096U);

  /* Block 1 (offset 1024): superblock */
  uint8_t *sb = d->base + 1024;
  vt_wr32(sb + 0, 32);      /* s_inodes_count */
  vt_wr32(sb + 4, 64);      /* s_blocks_count */
  vt_wr32(sb + 8, 0);       /* s_r_blocks_count */
  vt_wr32(sb + 12, 54);     /* s_free_blocks_count (blocks 1..9 used) */
  vt_wr32(sb + 16, 22);     /* s_free_inodes_count (inodes 1..10 reserved) */
  vt_wr32(sb + 20, 1);      /* s_first_data_block */
  vt_wr32(sb + 24, 0);      /* s_log_block_size = 0 (1024B) */
  vt_wr32(sb + 32, 8192);   /* s_blocks_per_group */
  vt_wr32(sb + 40, 32);     /* s_inodes_per_group */
  vt_wr16(sb + 56, 0xEF53); /* s_magic */
  vt_wr32(sb + 76, 1);      /* s_rev_level */
  vt_wr32(sb + 84, 11);     /* s_first_ino */
  vt_wr16(sb + 88, 128);    /* s_inode_size */
  vt_wr32(sb + 96, 0x02);   /* s_feature_incompat = FILETYPE */

  /* Block 2 (offset 2048): block group descriptor 0 */
  uint8_t *gd = d->base + 2048;
  vt_wr32(gd + 0, 3);  /* bg_block_bitmap */
  vt_wr32(gd + 4, 4);  /* bg_inode_bitmap */
  vt_wr32(gd + 8, 5);  /* bg_inode_table (blocks 5..8) */
  vt_wr16(gd + 12, 54);
  vt_wr16(gd + 14, 22);
  vt_wr16(gd + 16, 1); /* bg_used_dirs_count */

  /* Block 3 (offset 3072): block bitmap (bits 0..8 = blocks 1..9 allocated) */
  uint8_t *bb = d->base + 3072;
  bb[0] = 0xFF;
  bb[1] = 0x01;

  /* Block 4 (offset 4096): inode bitmap (inodes 1..10 allocated) */
  uint8_t *ib = d->base + 4096;
  ib[0] = 0xFF;
  ib[1] = 0x03;

  /* Block 5..8 (offset 5120): root inode (#2 at index 1 * 128 = 128) */
  uint8_t *ri = d->base + 5120 + 128;
  vt_wr16(ri + 0, 0x41ED); /* S_IFDIR | 0755 */
  vt_wr32(ri + 4, 1024);   /* i_size */
  vt_wr16(ri + 26, 2);     /* i_links_count */
  vt_wr32(ri + 28, 2);     /* i_blocks (in 512B units) */
  vt_wr32(ri + 40, 9);     /* i_block[0] */

  /* Block 9 (offset 9216): root directory entries "." and ".." */
  uint8_t *rd = d->base + 9216;
  vt_wr32(rd + 0, 2);
  vt_wr16(rd + 4, 12);
  rd[6] = 1;
  rd[7] = 2; /* FT_DIR */
  rd[8] = '.';

  vt_wr32(rd + 12, 2);
  vt_wr16(rd + 16, 1012);
  rd[18] = 2;
  rd[19] = 2; /* FT_DIR */
  rd[20] = '.';
  rd[21] = '.';
  return 0;
}

static void test_vfs_multi_ext2(void) {
  tests_run++;
  int pid = process_create();
  ASSERT(pid > 0);
  struct process *p = process_get_pcb(pid);
  ASSERT(p != 0);
  uint64_t frames_before = frame_free_count();

  static const char mpts[4][8] = {"/e2m0", "/e2m1", "/e2m2", "/e2m3"};
  struct ram_blk_dev devs[4];
  struct vfs_mount *mnts[4];
  vt_zero(devs, sizeof devs);
  vt_zero(mnts, sizeof mnts);

  for (int i = 0; i < 4; i++) {
    ASSERT(format_mini_ext2(&devs[i]) == 0);
    struct ext2_dev d;
    vt_zero(&d, sizeof d);
    d.ctx = &devs[i];
    d.read = ram_dev_read;
    d.write = ram_dev_write;
    d.nsectors = E2_RAM_FRAMES * 8U;
    mnts[i] = ext2v_mount_dev(mpts[i], "ramdisk", &d, 0, 32, 0);
    ASSERT(mnts[i] != 0);
  }

  int saved_pid = cpu_current_pids[0];
  set_current_process_pid(0, p->pid);

  /* Write distinct payloads to each of the 4 concurrent ext2 mounts. */
  for (int i = 0; i < 4; i++) {
    char path[32];
    vt_cpy(path, sizeof path, mpts[i]);
    int l = vt_len(path);
    path[l++] = '/';
    path[l++] = 'f';
    path[l++] = (char)('0' + i);
    path[l] = '\0';

    int fd = file_open(p, path, 0x42 /* O_CREAT | O_RDWR */);
    ASSERT(fd >= 3);
    char payload[8] = {'E', '2', '_', (char)('0' + i), '\0'};
    EXPECT_EQ(file_write(p, fd, payload, 4, 0), 4);
    EXPECT_EQ(file_close(p, fd), 0);
  }

  /* Verify independent contents on every mount + cross-ext2 symlink redirect. */
  for (int i = 0; i < 4; i++) {
    char path[32];
    vt_cpy(path, sizeof path, mpts[i]);
    int l = vt_len(path);
    path[l++] = '/';
    path[l++] = 'f';
    path[l++] = (char)('0' + i);
    path[l] = '\0';

    int fd = file_open(p, path, 0);
    ASSERT(fd >= 3);
    char buf[8];
    vt_zero(buf, sizeof buf);
    EXPECT_EQ(file_read(p, fd, buf, 4, 0), 4);
    ASSERT(buf[0] == 'E' && buf[1] == '2' && buf[2] == '_' &&
           buf[3] == (char)('0' + i));
    EXPECT_EQ(file_close(p, fd), 0);
  }

  EXPECT_EQ(vfs_rename("/e2m0/f0", "/e2m1/f0"), -EXDEV);
  EXPECT_EQ(vfs_symlink("/e2m2/f2", "/e2m0/jump2"), 0);
  int jfd = file_open(p, "/e2m0/jump2", 0);
  ASSERT(jfd >= 3);
  char jbuf[8];
  vt_zero(jbuf, sizeof jbuf);
  EXPECT_EQ(file_read(p, jfd, jbuf, 4, 0), 4);
  ASSERT(vt_eq(jbuf, "E2_2"));
  EXPECT_EQ(file_close(p, jfd), 0);

  set_current_process_pid(0, saved_pid);

  for (int i = 0; i < 4; i++) {
    ASSERT(vfs_mount_unregister(mnts[i]) == 0);
    for (uint32_t k = 0; k < E2_RAM_FRAMES; k++) {
      frame_free(devs[i].pa + (uint64_t)k * 4096ULL);
    }
  }

  /* No frame leaks across mounting & unmounting 4 ext2 instances + ramdisks. */
  EXPECT_EQ(frame_free_count(), frames_before);
  process_kill(pid);
  uart_puts("[PASS] vfs: multi-instance ext2 (4 concurrent mounts)\n");
}

void vfs_test_suite(void) {
  uart_puts("\n--- VFS & Dentry Cache Tests ---\n");
  test_vfs_mount_prefix();
  test_vfs_mock_backend_ops();
  test_vfs_dcache();
  test_vfs_cross_mount();
  test_vfs_multi_ext2();
}

#endif /* KERNEL_MODE_UNIT_TEST */
