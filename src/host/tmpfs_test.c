/*
 * tmpfs_test.c - host test for the compat /tmp node pool.
 *
 * The tmpfs node table used to be a fixed 8192-entry pool (TMPFS_MAX_NODES),
 * shared by /tmp, /dev/shm and /run.  A pressure-vessel run leaves hundreds
 * of files in /tmp/.mntns_*; after a few dozen runs the pool hit 100% and
 * every new file failed with ENOSPC even with plenty of free memory.  Linux
 * tmpfs defaults to a much larger per-mount inode budget.
 *
 * This test links the real src/kernel/tmpfs.c with tiny frame/VFS stubs and
 * creates 12000 directories under /tmp.  On the old 8192-node pool it fails
 * with -ENOSPC around node 8190; after the pool is raised it stays green.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "errno.h"
#include "frame.h"
#include "kmem.h"
#include "linux_compat_cred.h"
#include "lock.h"
#include "process.h"
#include "tmpfs.h"
#include "vfs.h"
#include "vm.h"

static unsigned char arena[48u * 1024u * 1024u];
static unsigned char zero_arena[64u * 1024u];

/* Frame pool: T_KVA(pa) = (void*)(DMAP_BASE + pa), so return pa = ptr - base. */
uint64_t frame_alloc_contig(int n) {
  (void)n;
  return (uint64_t)(uintptr_t)arena - (uint64_t)DMAP_BASE;
}
uint64_t frame_alloc_zeroed(void) {
  return (uint64_t)(uintptr_t)zero_arena - (uint64_t)DMAP_BASE;
}
void frame_free(uint64_t phys) { (void)phys; }
int frame_free_count(void) { return 65536; }

uint64_t hb_clock_realtime_ms(void) { return 1700000000000ull; }

uint64_t kmem_bad_va(uint64_t va, void *caller) {
  (void)caller;
  return va;
}

static struct process proc;
struct process *current_process(void) { return &proc; }
struct process *process_group(struct process *p) { return p; }

int linux_cred_get_snapshot(struct process *p, struct linux_cred *out) {
  (void)p;
  memset(out, 0, sizeof *out);
  return 0;
}
uint32_t linux_compat_umask(void) { return 022; }

void ylock_init(ylock_t *lock) { (void)lock; }
void ylock_acquire(ylock_t *lock) { (void)lock; }
void ylock_release(ylock_t *lock) { (void)lock; }
void lock_register(const void *lock, const char *name, int rank, int cls) {
  (void)lock;
  (void)name;
  (void)rank;
  (void)cls;
}

struct vfs_mount *vfs_resolve_mount(const char *abs, const char **rel) {
  (void)abs;
  if (rel) *rel = 0;
  return 0;
}
void vfs_dcache_invalidate_mount(struct vfs_mount *mnt) { (void)mnt; }
void vfs_dcache_invalidate_file(struct vfs_mount *mnt, const char *abs_path) {
  (void)mnt;
  (void)abs_path;
}
int vfs_abs_path(const char *path, char *out, int cap) {
  (void)path;
  if (out && cap > 0) out[0] = 0;
  return -1;
}
void vfs_notify_event(const char *abs_path, uint32_t events, int is_dir) {
  (void)abs_path;
  (void)events;
  (void)is_dir;
}
void vfs_notify_rename(const char *old_abs, const char *new_abs, int is_dir) {
  (void)old_abs;
  (void)new_abs;
  (void)is_dir;
}

int vm_user_read(struct process *p, uint64_t va, void *dst, int len) {
  (void)p;
  (void)va;
  (void)dst;
  (void)len;
  return -1;
}
int vm_kwrite(struct process *p, uint64_t va, const void *src, int len) {
  (void)p;
  (void)va;
  (void)src;
  (void)len;
  return -1;
}
struct vm_object *vm_object_create(int kind, uint64_t size) {
  (void)kind;
  (void)size;
  return 0;
}
void vm_object_unref(struct vm_object *o) { (void)o; }
uint64_t vm_object_peek(struct vm_object *o, uint64_t off) {
  (void)o;
  (void)off;
  return 0;
}
uint64_t vm_object_install_page(struct vm_object *o, uint64_t off, uint64_t fr) {
  (void)o;
  (void)off;
  (void)fr;
  return 0;
}
int vm_object_truncate(struct vm_object *o, uint64_t size) {
  (void)o;
  (void)size;
  return -1;
}
uint64_t vm_object_size(struct vm_object *o) {
  (void)o;
  return 0;
}
uint64_t vm_object_get_seals(struct vm_object *o) {
  (void)o;
  return 0;
}

int main(void) {
  proc.abi_flags = PROC_FLAG_LINUX_ABI;
  int made = 0;
  int first_fail = -1;
  char path[64];
  for (int i = 0; i < 12000; i++) {
    snprintf(path, sizeof path, "/tmp/node-%05d", i);
    int rc = tmpfs_mkdir(path, 0755);
    if (rc != 0) {
      first_fail = i;
      printf("FAIL: mkdir %s rc=%d after %d nodes\n", path, rc, made);
      break;
    }
    made++;
  }
  struct tmpfs_statfs sf;
  tmpfs_statfs(&sf);
  printf("tmpfs_test: made=%d first_fail=%d files_capacity=%llu live=%d\n",
         made, first_fail, (unsigned long long)sf.files, tmpfs_live_nodes());
  if (first_fail >= 0) return 1;
  if (made != 12000) return 1;
  if (tmpfs_live_nodes() < 12000) return 1;
  return 0;
}
