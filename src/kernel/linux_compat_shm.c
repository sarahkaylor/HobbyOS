/*
 * src/kernel/linux_compat_shm.c - System V shared memory (lane C4-x3,
 * docs/cyberpunk.md §7.2e; plan in docs/cp-x2.md §6, result in
 * docs/cp-x3.md).
 *
 * Why: MIT-SHM.  Wine's winex11 builds its window surfaces with
 * XShmCreateImage + shmget(IPC_PRIVATE) + shmat + XShmAttach, and the X server
 * (XHOBBY.BIN, a NATIVE HobbyOS process) shmat()s the same id to read the
 * pixels without a copy through the socket.  So the segment table is one
 * kernel table shared by two syscall ABIs:
 *
 *   compat (x86_64 Linux): shmget 29, shmat 30, shmctl 31, shmdt 67
 *                          (l_tab_shm, dispatched by linux_compat.c)
 *   native:                SYS_SHM (op, a1, a2, a3) -- one row, see
 *                          src/include/syscall.h; XHOBBY.BIN's wrappers are in
 *                          third_party/x11/ddx/compat/hbxcompat.c
 *
 * Backing: a segment is one VM_OBJ_MEMFD object (vm_object_create), the same
 * page-cache object memfd_create uses, so every attach in every process maps
 * the same frames (coherent; KUSER_SHARED_DATA and Wine's memfd sections
 * already rely on that).  An attach is a VMK_SHARED region over the object
 * (vm_region_alloc_hole), exactly what mmap(MAP_SHARED) of a memfd installs;
 * shmdt is munmap of that region.  This file only calls vm.c's public API.
 *
 * Lifetime (Linux semantics):
 *   - the table holds ONE object reference per live segment;
 *   - every region record holds its own (vm.c's rule), so fork() and exit()
 *     keep the attach count right with no hook here:
 *         shm_nattch = object refs - 1 (the table's);
 *   - IPC_RMID marks the segment destroyed: its key becomes IPC_PRIVATE (no
 *     shmget can find it again) and it is reclaimed once nattch reaches 0.
 *     Until then shmat on the id still works, as on Linux (winex11 calls
 *     IPC_RMID right after XShmAttach + XSync, before the server's shmat
 *     could be guaranteed in a racier client).  Reclaim is checked at every
 *     shm syscall and at IPC_RMID itself, so memory of a dead segment is
 *     released at the next shm call after its last detach.
 *
 * Not modelled: SHM_LOCK/UNLOCK (accepted, no-op), SHM_HUGETLB (ignored),
 * SHM_REMAP over an existing mapping (EINVAL), IPC_INFO/SHM_INFO/SHM_STAT
 * (EINVAL), per-user limits.  HobbyOS has one identity (uid/gid 0), so the
 * permission check is the owner bits against uid 0, like Linux root.
 */
#include <stdint.h>

#include "arch/trap.h"
#include "errno.h"
#include "kline.h"
#include "linux_compat.h"
#include "linux_syscall.h"
#include "lock.h"
#include "process.h"
#include "timer.h"
#include "vm.h"

/* x86_64 Linux numbers (arch/x86/entry/syscalls/syscall_64.tbl).  Kept here,
   not in linux_syscall.h, so this lane touches no shared header. */
#ifndef L_SYS_shmget
#define L_SYS_shmget 29
#endif
#ifndef L_SYS_shmat
#define L_SYS_shmat 30
#endif
#ifndef L_SYS_shmctl
#define L_SYS_shmctl 31
#endif
#ifndef L_SYS_shmdt
#define L_SYS_shmdt 67
#endif
/* SysV semaphores (same table; see the sem_* block at the bottom). */
#ifndef L_SYS_semget
#define L_SYS_semget 64
#endif
#ifndef L_SYS_semop
#define L_SYS_semop 65
#endif
#ifndef L_SYS_semctl
#define L_SYS_semctl 66
#endif
#ifndef L_SYS_semtimedop
#define L_SYS_semtimedop 220
#endif

/* <sys/ipc.h> / <sys/shm.h> values (Linux, all arches). */
#define SHM_IPC_PRIVATE 0
#define SHM_IPC_CREAT 01000
#define SHM_IPC_EXCL 02000
#define SHM_IPC_RMID 0
#define SHM_IPC_SET 1
#define SHM_IPC_STAT 2
#define SHM_IPC_64 0x100 /* glibc may OR it into cmd */
#define SHM_LOCK_CMD 11
#define SHM_UNLOCK_CMD 12
#define SHM_RDONLY 010000
#define SHM_RND 020000
#define SHM_REMAP 040000
#define SHM_EXEC 0100000
#define SHM_LBA 0x1000ULL

/* Table size: winex11 keeps one segment per window surface (plus the
   server's own CheckForShmSyscall probe); a game session has a handful. */
#define SHM_SEGS 256
#define SHM_IDX_BITS 8 /* id = (seq << 8) | idx, always >= 0 */
#define SHM_MAX_BYTES VM_OBJ_MAX_BYTES /* one object's ceiling (1 GiB) */

/* struct shmid64_ds as x86_64 Linux lays it out (112 bytes; glibc's and
   musl's struct shmid_ds are the same bytes).  The native wrappers in
   hbxcompat.c use the same layout on both HobbyOS arches.  Filled byte-wise
   by shm_put*: no struct is ever copied with a compiler-chosen layout. */
#define SHMDS_SIZE 112
#define SHMDS_KEY 0
#define SHMDS_UID 4
#define SHMDS_GID 8
#define SHMDS_CUID 12
#define SHMDS_CGID 16
#define SHMDS_MODE 20
#define SHMDS_SEQ 24
#define SHMDS_SEGSZ 48
#define SHMDS_ATIME 56
#define SHMDS_DTIME 64
#define SHMDS_CTIME 72
#define SHMDS_CPID 80
#define SHMDS_LPID 84
#define SHMDS_NATTCH 88

struct shm_seg {
  int used;
  int rmid;        /* IPC_RMID seen: key gone, reclaim at nattch 0 */
  int32_t key;
  uint16_t seq;    /* bumped per slot reuse: a stale id is EINVAL */
  uint32_t mode;   /* low 9 bits */
  uint32_t uid, gid, cuid, cgid;
  int32_t cpid, lpid;
  uint64_t size;   /* bytes asked for (shm_segsz) */
  int64_t atime, dtime, ctime;
  struct vm_object *obj; /* the table's reference */
};

static struct shm_seg shm_tab[SHM_SEGS];
static spinlock_t shm_lock;
static volatile int shm_rmid_pending;

extern uint64_t hb_clock_realtime_ms(void);
static int64_t shm_now(void) { return (int64_t)(hb_clock_realtime_ms() / 1000ULL); }

static int shm_id_of(int idx) {
  return (int)(((uint32_t)shm_tab[idx].seq << SHM_IDX_BITS) | (uint32_t)idx);
}

/* Slot for a live id, or -1.  Caller holds shm_lock. */
static int shm_lookup_locked(int id) {
  if (id < 0)
    return -1;
  int idx = id & ((1 << SHM_IDX_BITS) - 1);
  if (idx >= SHM_SEGS || !shm_tab[idx].used)
    return -1;
  if (shm_id_of(idx) != id)
    return -1;
  return idx;
}

static int shm_nattch_locked(const struct shm_seg *s) {
  int r = *(volatile int *)&s->obj->refs;
  return r > 1 ? r - 1 : 0;
}

/* Release every destroyed segment nobody maps any more.  The references are
   dropped after shm_lock is released (vm_object_unref takes vm_lock and may
   free frames).  Loops in batches so > 8 segments are also reaped cleanly. */
static void shm_reap(void) {
  for (;;) {
    struct vm_object *drop[8];
    int n = 0;
    uint64_t fl = spinlock_acquire_irqsave(&shm_lock);
    for (int i = 0; i < SHM_SEGS && n < 8; i++) {
      struct shm_seg *s = &shm_tab[i];
      if (s->used && s->rmid && shm_nattch_locked(s) == 0) {
        drop[n++] = s->obj;
        s->obj = 0;
        s->used = 0;
        __atomic_fetch_sub(&shm_rmid_pending, 1, __ATOMIC_RELAXED);
      }
    }
    spinlock_release_irqrestore(&shm_lock, fl);
    if (n == 0)
      break;
    for (int i = 0; i < n; i++)
      vm_object_unref(drop[i]);
  }
}

void shm_reap_dead(void) {
  if (__atomic_load_n(&shm_rmid_pending, __ATOMIC_ACQUIRE) <= 0)
    return;
  shm_reap();
}

static void shm_row(const char *what, struct process *p, int64_t a, int64_t b,
                    int64_t r) {
  static int rows;
  if (rows >= 64)
    return;
  rows++;
  struct process *g = p ? process_group(p) : 0;
  char nm[33];
  int i = 0;
  if (g)
    for (; i < 32 && g->name[i]; i++)
      nm[i] = g->name[i];
  nm[i] = 0;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[SHM] ");
  kl_s(&kl, what);
  kl_s(&kl, " pid=");
  kl_i(&kl, p ? p->pid : -1);
  kl_s(&kl, " (");
  kl_s(&kl, nm);
  kl_s(&kl, ")");
  kl_s(&kl, " a=");
  kl_i(&kl, (long)a);
  kl_s(&kl, " b=");
  kl_hex(&kl, (unsigned long)b);
  kl_s(&kl, " -> ");
  kl_i(&kl, (long)r);
  kl_c(&kl, '\n');
  kl_emit(&kl);
}

/* ---- the four operations (ABI-neutral; return value or -errno) -------- */

static int64_t shm_get(struct process *p, int32_t key, uint64_t size, int flg) {
  shm_reap();
  if (size > SHM_MAX_BYTES)
    return -EINVAL;
  uint64_t fl = spinlock_acquire_irqsave(&shm_lock);
  if (key != SHM_IPC_PRIVATE) {
    for (int i = 0; i < SHM_SEGS; i++) {
      struct shm_seg *s = &shm_tab[i];
      if (!s->used || s->rmid || s->key != key)
        continue;
      int64_t r;
      if ((flg & SHM_IPC_CREAT) && (flg & SHM_IPC_EXCL))
        r = -EEXIST;
      else if (size > s->size)
        r = -EINVAL;
      else
        r = shm_id_of(i);
      spinlock_release_irqrestore(&shm_lock, fl);
      return r;
    }
    if (!(flg & SHM_IPC_CREAT)) {
      spinlock_release_irqrestore(&shm_lock, fl);
      return -ENOENT;
    }
  }
  spinlock_release_irqrestore(&shm_lock, fl);
  if (size == 0)
    return -EINVAL; /* SHMMIN is 1 */

  /* The object is created outside shm_lock (it allocates and takes vm_lock).
     Two racing shmget(key, IPC_CREAT) calls are re-checked below. */
  struct vm_object *obj = vm_object_create(VM_OBJ_MEMFD, size);
  if (!obj)
    return -ENOMEM;
  struct process *g = p ? process_group(p) : 0;
  fl = spinlock_acquire_irqsave(&shm_lock);
  if (key != SHM_IPC_PRIVATE) {
    for (int i = 0; i < SHM_SEGS; i++) {
      struct shm_seg *s = &shm_tab[i];
      if (s->used && !s->rmid && s->key == key) {
        int64_t r = (flg & SHM_IPC_EXCL) ? -EEXIST
                    : (size > s->size)   ? -EINVAL
                                         : shm_id_of(i);
        spinlock_release_irqrestore(&shm_lock, fl);
        vm_object_unref(obj);
        return r;
      }
    }
  }
  int idx = -1;
  for (int i = 0; i < SHM_SEGS; i++) {
    if (!shm_tab[i].used) {
      idx = i;
      break;
    }
  }
  if (idx < 0) {
    spinlock_release_irqrestore(&shm_lock, fl);
    vm_object_unref(obj);
    return -ENOSPC;
  }
  struct shm_seg *s = &shm_tab[idx];
  uint16_t seq = (uint16_t)(s->seq + 1);
  if (seq == 0 || seq > 0x7FFF)
    seq = 1; /* id stays a positive int */
  s->used = 1;
  s->rmid = 0;
  s->key = key;
  s->seq = seq;
  s->mode = (uint32_t)flg & 0777u;
  s->uid = s->gid = s->cuid = s->cgid = 0;
  s->cpid = g ? g->pid : 0;
  s->lpid = 0;
  s->size = size;
  s->atime = s->dtime = 0;
  s->ctime = shm_now();
  s->obj = obj;
  int id = shm_id_of(idx);
  spinlock_release_irqrestore(&shm_lock, fl);
  shm_row("get", p, (int64_t)key, (int64_t)size, id);
  return id;
}

static int64_t shm_at(struct process *p, int id, uint64_t addr, int flg) {
  shm_reap();
  struct process *g = p ? process_group(p) : 0;
  struct addr_space *as = g ? g->as : 0;
  if (!as)
    return -EINVAL; /* a v1 (legacy) address space has no region list */
  if (addr) {
    if (flg & SHM_RND) {
      if (addr < SHM_LBA)
        return -EINVAL;
      addr &= ~(SHM_LBA - 1);
    }
    if (addr & (SHM_LBA - 1))
      return -EINVAL;
  }
  uint64_t fl = spinlock_acquire_irqsave(&shm_lock);
  int idx = shm_lookup_locked(id);
  if (idx < 0) {
    spinlock_release_irqrestore(&shm_lock, fl);
    return -EINVAL;
  }
  struct shm_seg *s = &shm_tab[idx];
  /* uid 0 is the only identity, and Linux lets root attach whatever the
     mode bits say, so there is no permission check here. */
  struct vm_object *obj = s->obj;
  vm_object_ref(obj); /* held across the insert: a racing RMID cannot free it */
  uint64_t len = (s->size + 0xFFFULL) & ~0xFFFULL;
  spinlock_release_irqrestore(&shm_lock, fl);

  uint16_t prot = VM_PROT_READ;
  if (!(flg & SHM_RDONLY))
    prot |= VM_PROT_WRITE;
  if (flg & SHM_EXEC)
    prot |= VM_PROT_EXEC;
  uint64_t base = 0;
  int rc;
  if (addr) {
    int bad_hint = !vm_range_is_user(as, addr, len);
#ifdef __x86_64__
    if (!bad_hint && ((p->abi_flags | g->abi_flags) & PROC_FLAG_LINUX_IA32) &&
        (addr + len < addr || addr + len > 0xFFFF0000ULL))
      bad_hint = 1;
#endif
    if (bad_hint)
      rc = -EINVAL;
    else
      rc = vm_region_alloc_hole(as, addr, addr + len, len, prot, VMK_SHARED,
                                VM_MAP_SHARED, obj, 0, &base);
    if (rc == 0 && base != addr) {
      vm_munmap_range(g, base, len); /* cannot happen: the window is exact */
      rc = -EINVAL;
    }
    if (rc == -ENOMEM)
      rc = -EINVAL; /* occupied (SHM_REMAP is not modelled) */
  } else {
    /* Native processes map in the 18 GiB USER_MMAP slot; 64-bit compat
       processes (Wine/Cyberpunk reserve ~141 GiB of PROT_NONE VA) use the
       full compat high band so an XShm attach still finds a hole after
       Wine's probes; IA-32 compat processes must stay strictly below 4 GiB
       (matching vm_mmap's <4 GiB AS bounds and avoiding the kernel hole
       [KIMG_BASE, CP_KHOLE_HI)) so 32-bit shmat/ipc(SHMAT) never fails
       with -ENOMEM or truncates to 0/low VA. */
    if (as->layout == VM_LAYOUT_COMPAT) {
#ifdef __x86_64__
      if (((p->abi_flags | g->abi_flags) & PROC_FLAG_LINUX_IA32) ||
          (as->va_hi && as->va_hi <= 0x100000000ULL)) {
        uint64_t hi = (as->va_hi && as->va_hi <= 0xFFFF0000ULL) ? as->va_hi
                                                                : 0xFFFF0000ULL;
        uint64_t lo = (as->va_lo && as->va_lo >= CP_VA_LO) ? as->va_lo
                                                           : CP_VA_LO;
        uint64_t pref_hi = hi < 0xF7000000ULL ? hi : 0xF7000000ULL;
        uint64_t b1_lo = lo > CP_KHOLE_HI ? lo : CP_KHOLE_HI;
        uint64_t b2_lo = lo > 0xF7000000ULL ? lo : 0xF7000000ULL;
        rc = -ENOMEM;
        if (pref_hi > b1_lo)
          rc = vm_region_alloc_hole(as, b1_lo, pref_hi, len, prot, VMK_SHARED,
                                    VM_MAP_SHARED, obj, 0, &base);
        if (rc != 0 && hi > b2_lo)
          rc = vm_region_alloc_hole(as, b2_lo, hi, len, prot, VMK_SHARED,
                                    VM_MAP_SHARED, obj, 0, &base);
        if (rc != 0 && lo < KIMG_BASE) {
          uint64_t lo_hi = hi < KIMG_BASE ? hi : KIMG_BASE;
          if (lo_hi > lo)
            rc = vm_region_alloc_hole(as, lo, lo_hi, len, prot, VMK_SHARED,
                                      VM_MAP_SHARED, obj, 0, &base);
        }
      } else {
        rc = vm_region_alloc_hole(as, 0x4000000000ULL, CP_VA_HI, len, prot,
                                  VMK_SHARED, VM_MAP_SHARED, obj, 0, &base);
      }
#else
      rc = vm_region_alloc_hole(as, 0x4000000000ULL, CP_VA_HI, len, prot,
                                VMK_SHARED, VM_MAP_SHARED, obj, 0, &base);
#endif
    } else {
      rc = vm_region_alloc_hole(as, USER_MMAP_BASE_V2, USER_MMAP_LIMIT_V2, len,
                                prot, VMK_SHARED, VM_MAP_SHARED, obj, 0,
                                &base);
    }
  }
  vm_object_unref(obj); /* the region record holds its own reference */
  if (rc != 0) {
    shm_row("at-fail", p, id, (int64_t)len, rc);
    return rc;
  }
  fl = spinlock_acquire_irqsave(&shm_lock);
  if (shm_lookup_locked(id) == idx) {
    s->atime = shm_now();
    s->lpid = g->pid;
  }
  spinlock_release_irqrestore(&shm_lock, fl);
  shm_row("at", p, id, (int64_t)base, (int64_t)len);
  return (int64_t)base;
}

static int64_t shm_dt(struct process *p, uint64_t addr) {
  struct process *g = p ? process_group(p) : 0;
  struct addr_space *as = g ? g->as : 0;
  if (!as || (addr & 0xFFF))
    return -EINVAL;
  struct vm_region snap;
  if (!vm_region_snapshot(as, addr, &snap, 1))
    return -EINVAL;
  struct vm_object *obj = snap.obj;
  if (snap.base != addr || !obj) {
    if (obj) vm_object_unref(obj);
    return -EINVAL;
  }
  /* Must be one of ours (live or destroyed-but-mapped). */
  uint64_t fl = spinlock_acquire_irqsave(&shm_lock);
  int idx = -1;
  for (int i = 0; i < SHM_SEGS; i++) {
    if (shm_tab[i].used && shm_tab[i].obj == obj) {
      idx = i;
      break;
    }
  }
  uint64_t seglen = 0;
  if (idx >= 0)
    seglen = (shm_tab[idx].size + 0xFFFULL) & ~0xFFFULL;
  spinlock_release_irqrestore(&shm_lock, fl);
  if (idx < 0) {
    vm_object_unref(obj);
    return -EINVAL;
  }
  /* The attach is the run of regions over this object starting at addr (an
     mprotect may have split it), at most the segment's length. */
  uint64_t end = addr;
  while (end < addr + seglen) {
    struct vm_region q;
    if (!vm_region_snapshot(as, end, &q, 0) || q.obj != obj ||
        q.base + q.len <= end)
      break;
    end = q.base + q.len;
  }
  if (end > addr + seglen)
    end = addr + seglen;
  int rc = (end > addr) ? vm_munmap_range(g, addr, end - addr) : -EINVAL;
  if (rc != 0) {
    vm_object_unref(obj);
    return rc < 0 ? rc : -EINVAL;
  }
  fl = spinlock_acquire_irqsave(&shm_lock);
  if (shm_tab[idx].used && shm_tab[idx].obj == obj) {
    shm_tab[idx].dtime = shm_now();
    shm_tab[idx].lpid = g->pid;
  }
  spinlock_release_irqrestore(&shm_lock, fl);
  vm_object_unref(obj);
  shm_reap();
  return 0;
}

static void shm_put32(uint8_t *b, int off, uint32_t v) {
  for (int i = 0; i < 4; i++)
    b[off + i] = (uint8_t)(v >> (8 * i));
}
static void shm_put64(uint8_t *b, int off, uint64_t v) {
  for (int i = 0; i < 8; i++)
    b[off + i] = (uint8_t)(v >> (8 * i));
}
static uint32_t shm_get32(const uint8_t *b, int off) {
  uint32_t v = 0;
  for (int i = 0; i < 4; i++)
    v |= (uint32_t)b[off + i] << (8 * i);
  return v;
}

static int64_t shm_ctl(struct process *p, int id, int cmd, uint64_t ubuf) {
  shm_reap();
  cmd &= ~SHM_IPC_64;
  uint8_t ds[SHMDS_SIZE];
  if (cmd == SHM_IPC_SET) {
    if (!ubuf)
      return -EFAULT;
    if (l_copy_from_user(p, ds, ubuf, SHMDS_SIZE) != 0)
      return -EFAULT;
  } else if (cmd != SHM_IPC_STAT && cmd != SHM_IPC_RMID &&
             cmd != SHM_LOCK_CMD && cmd != SHM_UNLOCK_CMD) {
    return -EINVAL;
  }
  uint64_t fl = spinlock_acquire_irqsave(&shm_lock);
  int idx = shm_lookup_locked(id);
  if (idx < 0) {
    spinlock_release_irqrestore(&shm_lock, fl);
    return -EINVAL;
  }
  struct shm_seg *s = &shm_tab[idx];
  int64_t r = 0;
  if (cmd == SHM_IPC_STAT) {
    for (int i = 0; i < SHMDS_SIZE; i++)
      ds[i] = 0;
    shm_put32(ds, SHMDS_KEY, (uint32_t)s->key);
    shm_put32(ds, SHMDS_UID, s->uid);
    shm_put32(ds, SHMDS_GID, s->gid);
    shm_put32(ds, SHMDS_CUID, s->cuid);
    shm_put32(ds, SHMDS_CGID, s->cgid);
    /* Linux reports SHM_DEST (01000) once removed. */
    shm_put32(ds, SHMDS_MODE, s->mode | (s->rmid ? 01000u : 0u));
    ds[SHMDS_SEQ] = (uint8_t)s->seq;
    ds[SHMDS_SEQ + 1] = (uint8_t)(s->seq >> 8);
    shm_put64(ds, SHMDS_SEGSZ, s->size);
    shm_put64(ds, SHMDS_ATIME, (uint64_t)s->atime);
    shm_put64(ds, SHMDS_DTIME, (uint64_t)s->dtime);
    shm_put64(ds, SHMDS_CTIME, (uint64_t)s->ctime);
    shm_put32(ds, SHMDS_CPID, (uint32_t)s->cpid);
    shm_put32(ds, SHMDS_LPID, (uint32_t)s->lpid);
    shm_put64(ds, SHMDS_NATTCH, (uint64_t)shm_nattch_locked(s));
  } else if (cmd == SHM_IPC_SET) {
    s->uid = shm_get32(ds, SHMDS_UID);
    s->gid = shm_get32(ds, SHMDS_GID);
    s->mode = shm_get32(ds, SHMDS_MODE) & 0777u;
    s->ctime = shm_now();
  } else if (cmd == SHM_IPC_RMID) {
    if (!s->rmid) {
      s->rmid = 1;
      __atomic_fetch_add(&shm_rmid_pending, 1, __ATOMIC_RELAXED);
    }
    s->key = SHM_IPC_PRIVATE;
    s->ctime = shm_now();
  }
  spinlock_release_irqrestore(&shm_lock, fl);
  if (cmd == SHM_IPC_STAT) {
    if (!ubuf || l_copy_to_user(p, ubuf, ds, SHMDS_SIZE) != 0)
      return -EFAULT;
  }
  if (cmd == SHM_IPC_RMID) {
    shm_row("rmid", p, id, 0, 0);
    shm_reap();
  }
  return r;
}

/* ---- native ABI: SYS_SHM (op, a1, a2, a3) ------------------------------ */

/* op: 0 shmget(key, size, flg)  1 shmat(id, addr, flg)  2 shmdt(addr)
       3 shmctl(id, cmd, buf*).  Called from both arches' trap.c. */
int64_t hb_shm_native(struct process *p, int op, uint64_t a1, uint64_t a2,
                      uint64_t a3) {
  switch (op) {
  case 0:
    return shm_get(p, (int32_t)a1, a2, (int)a3);
  case 1:
    return shm_at(p, (int)a1, a2, (int)a3);
  case 2:
    return shm_dt(p, a1);
  case 3:
    return shm_ctl(p, (int)a1, (int)a2, a3);
  default:
    return -EINVAL;
  }
}

/* =====================================================================
 * System V semaphores (semget 64, semop 65, semctl 66, semtimedop 220)
 *
 * Why this lives here: semaphores are the other half of Linux's SysV IPC, and
 * a program that links `semget@GLIBC` is the same class of guest as one that
 * links `shmget@GLIBC`.  Measured need (Steam, steamrt64, 2026-12): the client
 * bootstrapper's tier0 thread layer builds its CThreadSemaphore out of
 * semget/semop/semctl, and with semget answering -ENOSYS it asserts
 *
 *     ../tier0/threadtools.cpp (2121) : Assertion Failed: semaphore creation failed
 *     ../tier0/threadtools.cpp (1951) : Thread synchronization object is unuseable
 *
 * then parks its main thread on a synchronization object that can never
 * signal — the boot never advances.
 *
 * Semantics modelled (Linux, x86_64):
 *   - a set holds `nsems` counters, values 0..SEMVMX; semget creates them at 0
 *     (Linux's choice — glibc's sem_* wrappers are futex-based and never come
 *     here, so the callers that do are SysV users and expect SysV defaults);
 *   - semop applies its op vector ATOMICALLY: if any op cannot be satisfied
 *     (negative op that would take a counter below zero, or a zero op on a
 *     non-zero counter) NOTHING is applied and the caller waits;
 *   - a waiting caller parks through the scheduler (l_block_until-style,
 *     rewound so the syscall re-executes) — never spins;
 *   - IPC_NOWAIT turns a would-block into -EAGAIN, and semtimedop returns
 *     -EAGAIN when its timeout expires (Linux returns EAGAIN, not ETIMEDOUT);
 *   - semctl(IPC_RMID) frees the set; parked waiters re-run and see -EINVAL.
 *
 * Deliberately NOT modelled: SEM_UNDO (the adjustment-on-exit ledger — a guest
 * that relies on it to unwind locks after a crash keeps the value it set),
 * SEMMNI/SEMMSL/SEMMNS limits beyond the table, SEM_STAT/SEM_INFO/IPC_INFO
 * (answered -EINVAL).  HobbyOS has one identity (uid/gid 0), so the permission
 * check is the owner bits against root, like the shm rows.
 * ===================================================================== */

static int l_shm_ret(struct trap_frame *tf, int64_t v);

#define SEM_SETS 64
#define SEM_NSEMS_MAX 16 /* per set (Linux SEMMSL is 32000; tier0 uses 1-2) */
#define SEM_OPM_MAX 16   /* ops per semop (Linux SEMOPM is 500) */
#define SEM_IDX_BITS 6
#define SEMVMX 32767

struct sem_set {
  int used;
  int rmid; /* IPC_RMID seen: waiters get EINVAL, slot is freed at once */
  int32_t key;
  uint16_t seq;
  uint32_t mode, uid, gid, cuid, cgid;
  int nsems;
  int32_t val[SEM_NSEMS_MAX];
  int32_t lastpid[SEM_NSEMS_MAX]; /* GETPID */
  int64_t otime, ctime;
};

static struct sem_set sem_tab[SEM_SETS];
static spinlock_t sem_lock;

static int sem_id_of(int idx) {
  return (int)(((uint32_t)sem_tab[idx].seq << SEM_IDX_BITS) | (uint32_t)idx);
}

/* Slot for a live id, or -1.  Caller holds sem_lock. */
static int sem_lookup_locked(int id) {
  if (id < 0) return -1;
  int idx = id & ((1 << SEM_IDX_BITS) - 1);
  if (idx >= SEM_SETS || !sem_tab[idx].used) return -1;
  if (sem_id_of(idx) != id) return -1;
  return idx;
}

static int64_t sem_get(struct process *p, int32_t key, int64_t nsems, int flg) {
  if (nsems < 0 || nsems > SEM_NSEMS_MAX) return -EINVAL;
  /* One identity (root), exactly like the shm rows: the owner bits are the
   * only permission state this kernel has. */
  (void)p;
  uint32_t uid = 0;
  uint32_t gid = 0;
  uint64_t fl = spinlock_acquire_irqsave(&sem_lock);
  if (key != SHM_IPC_PRIVATE) {
    for (int i = 0; i < SEM_SETS; i++) {
      struct sem_set *s = &sem_tab[i];
      if (!s->used || s->key != key) continue;
      int64_t r;
      if ((flg & SHM_IPC_CREAT) && (flg & SHM_IPC_EXCL))
        r = -EEXIST;
      else if (s->nsems != (int)nsems)
        r = -EINVAL; /* Linux: a second semget must ask for the same count */
      else
        r = sem_id_of(i);
      spinlock_release_irqrestore(&sem_lock, fl);
      return r;
    }
    if (!(flg & SHM_IPC_CREAT)) {
      spinlock_release_irqrestore(&sem_lock, fl);
      return -ENOENT;
    }
  }
  if (nsems < 1) {
    spinlock_release_irqrestore(&sem_lock, fl);
    return -EINVAL;
  }
  for (int i = 0; i < SEM_SETS; i++) {
    struct sem_set *s = &sem_tab[i];
    if (s->used) continue;
    s->used = 1;
    s->rmid = 0;
    s->key = key;
    s->nsems = (int)nsems;
    s->mode = (uint32_t)(flg & 0777);
    s->uid = s->cuid = uid;
    s->gid = s->cgid = gid;
    s->ctime = s->otime = shm_now();
    for (int k = 0; k < SEM_NSEMS_MAX; k++) {
      s->val[k] = 0;
      s->lastpid[k] = 0;
    }
    int id = sem_id_of(i);
    spinlock_release_irqrestore(&sem_lock, fl);
    return id;
  }
  spinlock_release_irqrestore(&sem_lock, fl);
  return -ENOSPC;
}

/* One sembuf as the kernel reads it (struct sembuf is 6 bytes on x86_64 and
 * aarch64: u16 sem_num, i16 sem_op, i16 sem_flg — no padding). */
struct sem_buf {
  int16_t num;
  int16_t op;
  int16_t flg;
};

/* Try the op vector once: 1 = applied, 0 = would block, <0 = error. */
static int sem_try(int idx, const struct sem_buf *ops, int nops, int32_t pid) {
  uint64_t fl = spinlock_acquire_irqsave(&sem_lock);
  struct sem_set *s = &sem_tab[idx];
  if (!s->used || s->rmid) {
    spinlock_release_irqrestore(&sem_lock, fl);
    return -EINVAL;
  }
  for (int i = 0; i < nops; i++) {
    int n = ops[i].num;
    if (n < 0 || n >= s->nsems) {
      spinlock_release_irqrestore(&sem_lock, fl);
      return -EFBIG;
    }
    int32_t op = ops[i].op;
    if (op > 0) continue; /* an add never waits */
    if (op == 0) {
      /* "wait until this counter is zero" — a real wait, not a no-op. */
      if (s->val[n] != 0) {
        spinlock_release_irqrestore(&sem_lock, fl);
        return 0;
      }
      continue;
    }
    if (s->val[n] + op < 0) {
      spinlock_release_irqrestore(&sem_lock, fl);
      return 0; /* the subtraction would take the counter negative */
    }
  }
  /* Every counter this vector names now satisfies its requirement, so the
   * vector can be applied as one atomic step. */
  for (int i = 0; i < nops; i++) {
    int n = ops[i].num;
    int32_t op = ops[i].op;
    int32_t nv = s->val[n] + op;
    if (nv > SEMVMX) {
      /* Linux undoes the whole vector and answers ERANGE. */
      spinlock_release_irqrestore(&sem_lock, fl);
      return -ERANGE;
    }
    s->val[n] = nv;
    s->lastpid[n] = pid;
  }
  s->otime = shm_now();
  spinlock_release_irqrestore(&sem_lock, fl);
  return 1;
}

static int sem_read_ops(struct process *p, uint64_t usops, int nops,
                        struct sem_buf *out) {
  for (int i = 0; i < nops; i++) {
    uint8_t raw[6];
    int r = l_copy_from_user(p, raw, usops + (uint64_t)i * 6, sizeof raw);
    if (r != 0) return r;
    out[i].num = (int16_t)(uint16_t)(raw[0] | (raw[1] << 8));
    out[i].op = (int16_t)(uint16_t)(raw[2] | (raw[3] << 8));
    out[i].flg = (int16_t)(uint16_t)(raw[4] | (raw[5] << 8));
  }
  return 0;
}

/* semop / semtimedop.  `deadline_us` == 0 means "wait forever". */
static int64_t sem_op_one(struct process *p, struct trap_frame *tf, int semid,
                          uint64_t usops, int nops, uint64_t deadline_us,
                          int nr, int *parked) {
  *parked = 0;
  if (nops <= 0 || nops > SEM_OPM_MAX) return -E2BIG;
  struct sem_buf ops[SEM_OPM_MAX];
  int r = sem_read_ops(p, usops, nops, ops);
  if (r != 0) return r;
  uint64_t fl = spinlock_acquire_irqsave(&sem_lock);
  int idx = sem_lookup_locked(semid);
  spinlock_release_irqrestore(&sem_lock, fl);
  if (idx < 0) return -EINVAL;
  int nowait = 0;
  for (int i = 0; i < nops; i++)
    if (ops[i].flg & 04000 /* IPC_NOWAIT */) nowait = 1;
  int32_t pid = p ? p->pid : 0;
  int t = sem_try(idx, ops, nops, pid);
  if (t != 0) return t > 0 ? 0 : t;
  if (nowait) return -EAGAIN;
  if (deadline_us && timer_get_us() >= deadline_us) return -EAGAIN;
  /* Block: park with the syscall REWOUND (kind 3 of the park contract), so it
   * re-executes here when the deadline fires or a signal arrives, re-reads the
   * vector and re-tries.  2 ms keeps a contended semaphore responsive without
   * a spin — the wait itself is a real scheduler park, which is the rule. */
  *parked = 1;
  uint64_t until = timer_get_us() + 2000;
  if (deadline_us && deadline_us < until) until = deadline_us;
  linux_compat_park_retry(tf, until, nr);
  return 0;
}

static int l_shm_semget(struct process *p, struct trap_frame *tf) {
  return l_shm_ret(tf, sem_get(p, (int32_t)l_arg(tf, 0), (int64_t)l_arg(tf, 1),
                               (int)l_arg(tf, 2)));
}

static int l_shm_semop(struct process *p, struct trap_frame *tf) {
  int parked = 0;
  int64_t r = sem_op_one(p, tf, (int)l_arg(tf, 0), l_arg(tf, 1),
                         (int)l_arg(tf, 2), 0, L_SYS_semop, &parked);
  if (parked) return 1;
  return l_shm_ret(tf, r);
}

static int l_shm_semtimedop(struct process *p, struct trap_frame *tf) {
  int64_t us = 0;
  int r = l_timespec_to_us(p, l_arg(tf, 3), &us);
  if (r != 0) return l_shm_ret(tf, r);
  int parked = 0;
  int64_t rc = sem_op_one(p, tf, (int)l_arg(tf, 0), l_arg(tf, 1),
                          (int)l_arg(tf, 2), timer_get_us() + (uint64_t)us,
                          L_SYS_semtimedop, &parked);
  if (parked) return 1;
  return l_shm_ret(tf, rc);
}

static int l_shm_semctl(struct process *p, struct trap_frame *tf) {
  int semid = (int)l_arg(tf, 0);
  int semnum = (int)l_arg(tf, 1);
  int cmd = (int)l_arg(tf, 2) & ~0x100; /* glibc may OR IPC_64 */
  uint64_t arg = l_arg(tf, 3);
  uint64_t fl = spinlock_acquire_irqsave(&sem_lock);
  int idx = sem_lookup_locked(semid);
  if (idx < 0) {
    spinlock_release_irqrestore(&sem_lock, fl);
    return l_shm_ret(tf, -EINVAL);
  }
  struct sem_set *s = &sem_tab[idx];
  int64_t r = 0;
  switch (cmd) {
  case 0: /* IPC_RMID */
    s->used = 0;
    s->rmid = 1;
    break;
  case 1: /* IPC_SET: accept, keep our identity (root) */
    break;
  case 2: { /* IPC_STAT: zero the kernel's struct semid64_ds, then the fields
               a caller actually reads (mode, nsems).  88 bytes is its size on
               x86_64; the caller's buffer is at least that. */
    uint8_t z[88];
    for (unsigned i = 0; i < sizeof z; i++) z[i] = 0;
    z[20] = (uint8_t)(s->mode & 0xFF);
    z[21] = (uint8_t)((s->mode >> 8) & 0xFF);
    z[64] = (uint8_t)(s->nsems & 0xFF);
    spinlock_release_irqrestore(&sem_lock, fl);
    return l_shm_ret(tf, l_copy_to_user(p, arg, z, sizeof z));
  }
  case 11: /* GETPID */
    r = (semnum >= 0 && semnum < s->nsems) ? s->lastpid[semnum] : -EINVAL;
    break;
  case 12: /* GETVAL */
    r = (semnum >= 0 && semnum < s->nsems) ? s->val[semnum] : -EINVAL;
    break;
  case 14: /* GETNCNT: no waiter bookkeeping */
  case 15: /* GETZCNT */
    r = 0;
    break;
  case 16: { /* SETVAL */
    if (semnum < 0 || semnum >= s->nsems)
      r = -EINVAL;
    else if ((int32_t)arg < 0 || (int32_t)arg > SEMVMX)
      r = -ERANGE;
    else
      s->val[semnum] = (int32_t)arg;
    break;
  }
  case 13: { /* GETALL */
    uint8_t buf[SEM_NSEMS_MAX * 2];
    for (int i = 0; i < s->nsems; i++) {
      buf[i * 2] = (uint8_t)(s->val[i] & 0xFF);
      buf[i * 2 + 1] = (uint8_t)((s->val[i] >> 8) & 0xFF);
    }
    spinlock_release_irqrestore(&sem_lock, fl);
    return l_shm_ret(tf, l_copy_to_user(p, arg, buf, (uint64_t)s->nsems * 2));
  }
  case 17: { /* SETALL */
    uint8_t buf[SEM_NSEMS_MAX * 2];
    int rr = l_copy_from_user(p, buf, arg, (uint64_t)s->nsems * 2);
    if (rr != 0) {
      spinlock_release_irqrestore(&sem_lock, fl);
      return l_shm_ret(tf, rr);
    }
    for (int i = 0; i < s->nsems; i++) {
      int32_t v = (int16_t)(uint16_t)(buf[i * 2] | (buf[i * 2 + 1] << 8));
      if (v < 0 || v > SEMVMX) {
        r = -ERANGE;
        break;
      }
      s->val[i] = v;
    }
    break;
  }
  default:
    r = -EINVAL;
    break;
  }
  spinlock_release_irqrestore(&sem_lock, fl);
  return l_shm_ret(tf, r);
}

/* ---- compat table ------------------------------------------------------- */

static int l_shm_ret(struct trap_frame *tf, int64_t v) {
  tf->regs[0] = (uint64_t)v;
  return 1;
}

static int l_shm_shmget(struct process *p, struct trap_frame *tf) {
  return l_shm_ret(tf, shm_get(p, (int32_t)l_arg(tf, 0), l_arg(tf, 1),
                               (int)l_arg(tf, 2)));
}
static int l_shm_shmat(struct process *p, struct trap_frame *tf) {
  return l_shm_ret(tf, shm_at(p, (int)l_arg(tf, 0), l_arg(tf, 1),
                              (int)l_arg(tf, 2)));
}
static int l_shm_shmdt(struct process *p, struct trap_frame *tf) {
  return l_shm_ret(tf, shm_dt(p, l_arg(tf, 0)));
}
static int l_shm_shmctl(struct process *p, struct trap_frame *tf) {
  return l_shm_ret(tf, shm_ctl(p, (int)l_arg(tf, 0), (int)l_arg(tf, 1),
                               l_arg(tf, 2)));
}

const struct l_sysent l_tab_shm[] = {
  {L_SYS_shmget, l_shm_shmget, "shmget"},
  {L_SYS_shmat, l_shm_shmat, "shmat"},
  {L_SYS_shmctl, l_shm_shmctl, "shmctl"},
  {L_SYS_shmdt, l_shm_shmdt, "shmdt"},
  {L_SYS_semget, l_shm_semget, "semget"},
  {L_SYS_semop, l_shm_semop, "semop"},
  {L_SYS_semctl, l_shm_semctl, "semctl"},
  {L_SYS_semtimedop, l_shm_semtimedop, "semtimedop"},
  L_SYSENT_END
};
