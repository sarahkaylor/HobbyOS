/* src/kernel/page_cache_test.c — Unified Page Cache unit tests.
 *
 * Runs inside unit_test.c on both ARM64 and x86_64 after pcache_init() and
 * vm_test_post_cache_suite().  Verifies:
 *   1. read() -> mmap() exact frame reuse (zero double-buffering)
 *   2. write() <-> mmap(MAP_SHARED) instant bidirectional coherence
 *   3. MAP_PRIVATE COW isolation & clean shared frame reuse
 *   4. pcache_truncate() shrink/grow tail zeroing & stale PTE unmap
 *   5. Dirty-only writeback on pcache_sync() + RO downgrade for re-dirtying
 *   6. pcache_evict_pages() clock sweep (evicts clean unmapped, keeps dirty/mapped)
 *   7. Concurrent PC_BUSY coalescing across threads/CPUs + blk_cache_read_into_frame
 */

#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"

#include <stdint.h>

#include "arch/cpu.h"
#include "blk_cache.h"
#include "errno.h"
#include "ext2_obj.h"
#include "ext2_vfs.h"
#include "fat16.h"
#include "file_obj.h"
#include "frame.h"
#include "fs.h"
#include "kmem.h"
#include "linux_exec.h"
#include "lock.h"
#include "page_cache.h"
#include "process.h"
#include "trap.h"
#include "vfs.h"
#include "vm.h"

extern int process_create_kernel_nowait(void (*entry)(void *), void *arg);
extern void kernel_exit(void);
extern void print_int(int val);
extern void uart_puts(const char *s);

#define PC_TEST_BACK_PAGES 8

struct pc_mock_fs {
  uint8_t disk[PC_TEST_BACK_PAGES][FRAME_SIZE];
  uint64_t disk_size;
  volatile uint32_t read_calls;
  volatile uint32_t write_calls;
  volatile int probe_during_read;
  struct vm_object *active_obj;
  volatile uint32_t mid;
  volatile uint64_t fkey;
  volatile int lock_free_verified;
  volatile uint64_t evict_during_busy;
  volatile int grow_during_write;
  volatile int grow_target;
  volatile int grow_rc;
  volatile uint32_t grow_calls;
};

static struct pc_mock_fs *g_mock_fs;
static struct vfs_fs_ops g_mock_ops;
static struct vfs_mount g_mock_mnt;
static volatile uint32_t g_mock_key_seq = 100u;

static void mock_zero(void *p, uint64_t n) {
  volatile uint8_t *d = (volatile uint8_t *)p;
  for (uint64_t i = 0; i < n; i++) d[i] = 0;
}

static int mock_read_page(struct vfs_mount *mnt, struct vfs_vnode *vn,
                          uint64_t off, void *page_buf) {
  (void)mnt;
  (void)vn;
  struct pc_mock_fs *m = g_mock_fs;
  __atomic_add_fetch(&m->read_calls, 1, __ATOMIC_RELAXED);
  if (m->probe_during_read && m->active_obj) {
    /* Prove pcache_lock is NOT held across read_page and PC_PAGE_BUSY
       protects the in-flight frame from concurrent eviction. */
    uint64_t sz = 0;
    if (pcache_lookup_size(m->mid, m->fkey, &sz) == 0 &&
        (m->active_obj->pc_meta[off / FRAME_SIZE] & PC_PAGE_BUSY)) {
      m->lock_free_verified = 1;
    }
    m->evict_during_busy = pcache_evict_pages(16);
  }
  uint64_t pidx = off / FRAME_SIZE;
  volatile uint8_t *dst = (volatile uint8_t *)page_buf;
  if (pidx >= PC_TEST_BACK_PAGES) {
    mock_zero(page_buf, FRAME_SIZE);
    return 0;
  }
  for (uint32_t i = 0; i < FRAME_SIZE; i++)
    dst[i] = m->disk[pidx][i];
  return (int)FRAME_SIZE;
}

static int mock_write_page(struct vfs_mount *mnt, struct vfs_vnode *vn,
                           uint64_t off, const void *page_buf) {
  (void)mnt;
  struct pc_mock_fs *m = g_mock_fs;
  __atomic_add_fetch(&m->write_calls, 1, __ATOMIC_RELAXED);
  uint64_t pidx = off / FRAME_SIZE;
  if (m->grow_during_write && m->active_obj) {
    /* pcache_sync_range holds PC_PAGE_BUSY on pidx with pcache_lock dropped.
       Grow frames[]/pc_meta[] across 1024/2048/4096 boundaries mid-writeback
       and verify PC_PAGE_BUSY stays coherent on the reallocated pc_meta[]. */
    int grc = vm_object_grow_cap(m->active_obj, m->grow_target, 1);
    if (grc != 0)
      m->grow_rc = grc;
    __atomic_add_fetch(&m->grow_calls, 1, __ATOMIC_RELAXED);
  }
  if (pidx >= PC_TEST_BACK_PAGES)
    return 0;
  uint64_t valid = FRAME_SIZE;
  if (vn && vn->size > off && vn->size - off < valid)
    valid = vn->size - off;
  const volatile uint8_t *src = (const volatile uint8_t *)page_buf;
  for (uint64_t i = 0; i < valid; i++)
    m->disk[pidx][i] = src[i];
  for (uint64_t i = valid; i < FRAME_SIZE; i++)
    m->disk[pidx][i] = 0;
  if (vn && vn->size > m->disk_size)
    m->disk_size = vn->size;
  return (int)valid;
}

static int mock_fs_alloc(void) {
  uint64_t pages = (sizeof(struct pc_mock_fs) + FRAME_SIZE - 1) / FRAME_SIZE;
  uint64_t phys = frame_alloc_contig((int)pages);
  if (!phys) return -1;
  g_mock_fs = (struct pc_mock_fs *)phys_to_virt(phys);
  mock_zero(g_mock_fs, pages * FRAME_SIZE);
  mock_zero(&g_mock_ops, sizeof(g_mock_ops));
  mock_zero(&g_mock_mnt, sizeof(g_mock_mnt));
  g_mock_ops.read_page = mock_read_page;
  g_mock_ops.write_page = mock_write_page;
  g_mock_mnt.id = 250;
  g_mock_mnt.ops = &g_mock_ops;
  g_mock_mnt.active = 1;
  g_mock_mnt.fs_data = g_mock_fs;
  return 0;
}

static void mock_fs_free(void) {
  if (!g_mock_fs) return;
  uint64_t pages = (sizeof(struct pc_mock_fs) + FRAME_SIZE - 1) / FRAME_SIZE;
  uint64_t phys = virt_to_phys(g_mock_fs);
  g_mock_fs = 0;
  for (uint64_t i = 0; i < pages; i++)
    frame_free(phys + i * FRAME_SIZE);
}

static int pc_test_fdt[4][MAX_OPEN_FDS];
static int pc_test_fdt_next;

static void pc_proc_init(struct process *p, struct addr_space *as, int pid) {
  volatile uint8_t *z = (volatile uint8_t *)p;
  for (unsigned i = 0; i < sizeof(*p); i++) z[i] = 0;
  p->pid = pid;
  p->state = PROC_STATE_RUNNING;
  p->open_fds = pc_test_fdt[pc_test_fdt_next++ & 3];
  for (int i = 0; i < MAX_OPEN_FDS; i++) p->open_fds[i] = -1;
  p->as = as;
}

/* 1. read() then mmap() on FAT16 shares the exact physical frame (0 extra data copies). */
static void test_pcache_read_mmap_reuse_fat16(void) {
  tests_run++;
  uart_puts("  Running test_pcache_read_mmap_reuse_fat16...\n");

  const char *fname = (fat16_part_offset() > 0) ? "/boot/PCTST1.DAT" : "/PCTST1.DAT";
  (void)vfs_unlink(fname);
  blk_cache_flush_all();
  file_obj_invalidate_all();

  struct process p1, p2;
  pc_proc_init(&p1, vm_as_create(70), 70);
  pc_proc_init(&p2, vm_as_create(71), 71);
  EXPECT_EQ((p1.as != 0 && p2.as != 0), 1);
  if (!p1.as || !p2.as) {
    if (p1.as) vm_as_teardown(p1.as);
    if (p2.as) vm_as_teardown(p2.as);
    return;
  }

  /* Create 2-page fixture file on FAT16. */
  int fdw = file_open_mode(&p1, fname, 0x40 | 0x2 | 0x200, 0644);
  EXPECT_EQ((fdw >= 0), 1);
  uint8_t pat[128];
  for (int i = 0; i < 128; i++) pat[i] = (uint8_t)(0x41 + (i & 31));
  for (int pg = 0; pg < 2; pg++) {
    uint64_t tmpf = frame_alloc_zeroed();
    ASSERT(tmpf != 0);
    volatile uint8_t *tp = (volatile uint8_t *)phys_to_virt(tmpf);
    for (int i = 0; i < FRAME_SIZE; i++) tp[i] = (uint8_t)((pg * 37 + i) & 0xFF);
    for (int i = 0; i < 128; i++) tp[i] = pat[i];
    EXPECT_EQ(file_write(&p1, fdw, (const void *)tp, FRAME_SIZE, 0), FRAME_SIZE);
    frame_free(tmpf);
  }
  file_close(&p1, fdw);
  file_obj_invalidate_all();

  int free_baseline = frame_free_count();
  int fdr1 = file_open_mode(&p1, fname, 0, 0);
  int fdr2 = file_open_mode(&p2, fname, 0, 0);
  EXPECT_EQ((fdr1 >= 0 && fdr2 >= 0), 1);

  /* read() populates page 0 into unified page cache. */
  uint8_t rbuf[128];
  EXPECT_EQ(file_read(&p1, fdr1, rbuf, 128, 0), 128);
  for (int i = 0; i < 128; i++) {
    if (rbuf[i] != pat[i]) {
      EXPECT_EQ((int)rbuf[i], (int)pat[i]);
      break;
    }
  }

  int64_t va = vm_mmap(&p2, 0, FRAME_SIZE * 2, VM_PROT_READ, VM_MAP_SHARED, fdr2, 0);
  EXPECT_EQ((va > 0), 1);
  struct vm_region *r = vm_region_find(p2.as, (uint64_t)va);
  EXPECT_EQ((r != 0 && r->obj != 0), 1);
  EXPECT_EQ((r->obj->pc_slot >= 0), 1);

  uint64_t obj_p0 = vm_object_peek(r->obj, 0);
  EXPECT_EQ((obj_p0 != 0), 1);

  /* Fault page 0 via vm_touch: MUST NOT allocate another data frame! */
  int free_before_touch = frame_free_count();
  EXPECT_EQ(vm_touch(&p2, (uint64_t)va, 8, 0), 0);
  int free_after_touch = frame_free_count();
  /* Only page-table frames (if any) may be allocated; object page 0 frame is reused! */
  uint64_t leaf0 = 0;
  EXPECT_EQ(vm_arch_walk(p2.as, (uint64_t)va, &leaf0), 0);
  EXPECT_EQ((vm_arch_leaf_phys(leaf0) == obj_p0), 1);
  EXPECT_EQ((vm_object_peek(r->obj, 0) == obj_p0), 1);
  EXPECT_EQ((free_before_touch - free_after_touch <= 4), 1);

  file_close(&p1, fdr1);
  file_close(&p2, fdr2);
  vm_as_teardown(p1.as);
  vm_as_teardown(p2.as);
  file_obj_invalidate_all();
  blk_cache_flush_all();
  (void)vfs_unlink(fname);
  (void)free_baseline;
}

/* 2. write() <-> mmap(MAP_SHARED), MAP_PRIVATE COW, truncate, dirty-only sync. */
static void test_pcache_coherence_truncate_sync(void) {
  tests_run++;
  uart_puts("  Running test_pcache_coherence_truncate_sync...\n");

  ASSERT(mock_fs_alloc() == 0);
  blk_cache_flush_all();
  file_obj_invalidate_all();
  (void)pcache_invalidate_mount(pcache_mount_id(&g_mock_mnt), 1);

  int free0 = frame_free_count();
  uint32_t mid = pcache_mount_id(&g_mock_mnt);
  uint64_t fkey = ++g_mock_key_seq;

  /* Seed 4 pages on mock disk. */
  for (int pg = 0; pg < 4; pg++) {
    for (int i = 0; i < FRAME_SIZE; i++)
      g_mock_fs->disk[pg][i] = (uint8_t)(0xA0 + pg);
  }
  g_mock_fs->disk_size = 4 * FRAME_SIZE;

  struct vm_object *obj = pcache_get(mid, fkey, &g_mock_mnt, 4 * FRAME_SIZE,
                                     VM_OBJ_EXT2, 1);
  ASSERT(obj != 0);

  struct process p1, p2;
  pc_proc_init(&p1, vm_as_create(72), 72);
  pc_proc_init(&p2, vm_as_create(73), 73);
  ASSERT(p1.as != 0 && p2.as != 0);

  /* Map obj into p1 MAP_SHARED (RW) and p2 MAP_PRIVATE (RW) cleanly. */
  EXPECT_EQ(vm_region_insert(p1.as, USER_MMAP_BASE_V2, 4 * FRAME_SIZE,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_LIB,
                             VM_MAP_SHARED, obj, 0),
            0);
  EXPECT_EQ(vm_region_insert(p2.as, USER_MMAP_BASE_V2, 4 * FRAME_SIZE,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_LIB,
                             VM_MAP_PRIVATE, obj, 0),
            0);

  /* (a) pcache_read() page 0 -> shared fault reuses exact frame, read-only PTE first. */
  uint8_t buf[64];
  EXPECT_EQ(pcache_read(obj, 0, buf, 16), 16);
  EXPECT_EQ((int)buf[0], 0xA0);
  EXPECT_EQ((int)g_mock_fs->read_calls, 1);
  uint64_t fr0 = vm_object_peek(obj, 0);
  EXPECT_EQ((fr0 != 0), 1);
  EXPECT_EQ(pcache_page_is_dirty(obj, 0), 0);

  /* Read fault on p1 MAP_SHARED + p2 MAP_PRIVATE: same frame, no extra read_page! */
  const char *why = 0;
  EXPECT_EQ(vm_handle_fault(&p1, USER_MMAP_BASE_V2, 0, 0, &why), 0);
  EXPECT_EQ(vm_handle_fault(&p2, USER_MMAP_BASE_V2, 0, 0, &why), 0);
  EXPECT_EQ((int)g_mock_fs->read_calls, 1);
  uint64_t l1 = 0, l2 = 0;
  EXPECT_EQ(vm_arch_walk(p1.as, USER_MMAP_BASE_V2, &l1), 0);
  EXPECT_EQ(vm_arch_walk(p2.as, USER_MMAP_BASE_V2, &l2), 0);
  EXPECT_EQ((vm_arch_leaf_phys(l1) == fr0), 1);
  EXPECT_EQ((vm_arch_leaf_phys(l2) == fr0), 1);
  /* Clean MAP_SHARED PTE starts read-only until first store. */
  EXPECT_EQ(vm_arch_leaf_writable(l1), 0);

  /* (b) pcache_write() on page 0 -> immediately visible in p1 & un-COW'd p2! */
  const char msg1[] = "UNIFIED_OK!";
  EXPECT_EQ(pcache_write(obj, 16, msg1, 11), 11);
  EXPECT_EQ(pcache_page_is_dirty(obj, 0), 1);
  for (int i = 0; i < 11; i++) {
    uint8_t c1 = ((const volatile uint8_t *)phys_to_virt(vm_arch_leaf_phys(l1)))[16 + i];
    uint8_t c2 = ((const volatile uint8_t *)phys_to_virt(vm_arch_leaf_phys(l2)))[16 + i];
    EXPECT_EQ((int)c1, (int)(uint8_t)msg1[i]);
    EXPECT_EQ((int)c2, (int)(uint8_t)msg1[i]);
  }

  /* (c) MAP_PRIVATE write fault on p2 breaks COW without touching page cache or p1. */
  EXPECT_EQ(vm_handle_fault(&p2, USER_MMAP_BASE_V2, 1, 0, &why), 0);
  uint64_t l2_cow = 0;
  EXPECT_EQ(vm_arch_walk(p2.as, USER_MMAP_BASE_V2, &l2_cow), 0);
  EXPECT_EQ((vm_arch_leaf_phys(l2_cow) != fr0), 1);
  ((volatile uint8_t *)phys_to_virt(vm_arch_leaf_phys(l2_cow)))[0] = 0x55;
  EXPECT_EQ(pcache_read(obj, 0, buf, 4), 4);
  EXPECT_EQ((int)buf[0], 0xA0); /* cache unchanged by MAP_PRIVATE COW write */

  /* (d) Dirty-only writeback: touch all 4 pages read-only, dirty ONLY page 2 via MAP_SHARED store fault! */
  g_mock_fs->write_calls = 0;
  EXPECT_EQ(pcache_sync(obj), 0); /* flushes page 0 */
  EXPECT_EQ((int)g_mock_fs->write_calls, 1);
  EXPECT_EQ((int)pcache_dirty_count(obj), 0);
  /* Sync downgraded p1's page 0 PTE back to read-only. */
  EXPECT_EQ(vm_arch_walk(p1.as, USER_MMAP_BASE_V2, &l1), 0);
  EXPECT_EQ(vm_arch_leaf_writable(l1), 0);

  /* Fault pages 1, 2, 3 clean in p1 MAP_SHARED, then write fault page 2 only. */
  EXPECT_EQ(vm_handle_fault(&p1, USER_MMAP_BASE_V2 + FRAME_SIZE, 0, 0, &why), 0);
  EXPECT_EQ(vm_handle_fault(&p1, USER_MMAP_BASE_V2 + 2 * FRAME_SIZE, 0, 0, &why), 0);
  EXPECT_EQ(vm_handle_fault(&p1, USER_MMAP_BASE_V2 + 3 * FRAME_SIZE, 0, 0, &why), 0);
  EXPECT_EQ(vm_handle_fault(&p1, USER_MMAP_BASE_V2 + 2 * FRAME_SIZE, 1, 0, &why), 0);
  uint64_t l1_p2 = 0;
  EXPECT_EQ(vm_arch_walk(p1.as, USER_MMAP_BASE_V2 + 2 * FRAME_SIZE, &l1_p2), 0);
  EXPECT_EQ(vm_arch_leaf_writable(l1_p2), 1);
  ((volatile uint8_t *)phys_to_virt(vm_arch_leaf_phys(l1_p2)))[7] = 0x7E;
  /* pcache_read sees the MAP_SHARED store immediately with zero extra copies. */
  uint8_t b7 = 0;
  EXPECT_EQ(pcache_read(obj, 2 * FRAME_SIZE + 7, &b7, 1), 1);
  EXPECT_EQ((int)b7, 0x7E);

  g_mock_fs->write_calls = 0;
  EXPECT_EQ(pcache_sync(obj), 0);
  EXPECT_EQ((int)g_mock_fs->write_calls, 1); /* ONLY page 2 written! */
  EXPECT_EQ((int)g_mock_fs->disk[2][7], 0x7E);

  /* (e) truncate shrink zeroes tail of page 1, drops pages 2 & 3, unmaps PTEs! */
  EXPECT_EQ(pcache_truncate(obj, FRAME_SIZE + 123), 0);
  EXPECT_EQ((int)pcache_obj_size(obj), FRAME_SIZE + 123);
  EXPECT_EQ((vm_object_peek(obj, 2 * FRAME_SIZE) == 0), 1);
  EXPECT_EQ((vm_object_peek(obj, 3 * FRAME_SIZE) == 0), 1);
  EXPECT_EQ(vm_arch_walk(p1.as, USER_MMAP_BASE_V2 + 2 * FRAME_SIZE, 0), -1);
  EXPECT_EQ(vm_arch_walk(p1.as, USER_MMAP_BASE_V2 + 3 * FRAME_SIZE, 0), -1);
  uint64_t fr1 = vm_object_peek(obj, FRAME_SIZE);
  EXPECT_EQ((fr1 != 0), 1);
  const volatile uint8_t *p1v = (const volatile uint8_t *)phys_to_virt(fr1);
  EXPECT_EQ((int)p1v[122], 0xA1);
  EXPECT_EQ((int)p1v[123], 0);
  EXPECT_EQ((int)p1v[FRAME_SIZE - 1], 0);

  /* Clean up cleanly and verify exact frame pool balance. */
  vm_as_teardown(p1.as);
  vm_as_teardown(p2.as);
  vm_object_unref(obj);
  (void)pcache_invalidate_mount(mid, 1);
  EXPECT_EQ(frame_free_count(), free0);
  mock_fs_free();
}

/* 3. Memory-pressure eviction: evicts clean unmapped, protects dirty & mapped. */
static void test_pcache_eviction_and_reclaim(void) {
  tests_run++;
  uart_puts("  Running test_pcache_eviction_and_reclaim...\n");

  ASSERT(mock_fs_alloc() == 0);
  uint32_t mid = pcache_mount_id(&g_mock_mnt);
  (void)pcache_invalidate_mount(mid, 1);
  if (ext2v_root_mount())
    (void)pcache_invalidate_mount(pcache_mount_id(ext2v_root_mount()), 0);
  (void)pcache_invalidate_mount(PCACHE_DOM_FAT16, 0);
  (void)pcache_evict_pages((uint64_t)-1);
  int free0 = frame_free_count();

  uint64_t fkey = ++g_mock_key_seq;
  for (int pg = 0; pg < 4; pg++) g_mock_fs->disk[pg][0] = (uint8_t)(0x10 + pg);
  struct vm_object *obj = pcache_get(mid, fkey, &g_mock_mnt, 4 * FRAME_SIZE,
                                     VM_OBJ_EXT2, 1);
  ASSERT(obj != 0);

  /* Populate all 4 pages via read; dirty page 1; map page 0 in p1. */
  uint8_t tmp[4];
  for (int pg = 0; pg < 4; pg++)
    EXPECT_EQ(pcache_read(obj, (uint64_t)pg * FRAME_SIZE, tmp, 1), 1);

  uint8_t dval = 0x99;
  EXPECT_EQ(pcache_write(obj, FRAME_SIZE, &dval, 1), 1); /* page 1 dirty */

  struct process p1;
  pc_proc_init(&p1, vm_as_create(74), 74);
  ASSERT(p1.as != 0);
  /* Map ONLY page 0 [0, 4096) in p1. */
  EXPECT_EQ(vm_region_insert(p1.as, USER_MMAP_BASE_V2, FRAME_SIZE,
                             VM_PROT_READ, VMK_LIB, VM_MAP_SHARED, obj, 0),
            0);
  EXPECT_EQ(vm_touch(&p1, USER_MMAP_BASE_V2, 1, 0), 0);

  uint64_t fr0 = vm_object_peek(obj, 0);
  uint64_t fr1 = vm_object_peek(obj, FRAME_SIZE);
  EXPECT_EQ((fr0 != 0 && fr1 != 0), 1);
  EXPECT_EQ((vm_object_peek(obj, 2 * FRAME_SIZE) != 0), 1);
  EXPECT_EQ((vm_object_peek(obj, 3 * FRAME_SIZE) != 0), 1);

  /* Sweep clock: pages 2 & 3 are clean and unmapped -> MUST be evicted.
   * Page 0 is mapped, page 1 is dirty -> MUST NOT be evicted! */
  uint64_t ev = pcache_evict_pages(8);
  EXPECT_EQ((ev >= 2), 1);
  EXPECT_EQ((vm_object_peek(obj, 0) == fr0), 1);
  EXPECT_EQ((vm_object_peek(obj, FRAME_SIZE) == fr1), 1);
  EXPECT_EQ((vm_object_peek(obj, 2 * FRAME_SIZE) == 0), 1);
  EXPECT_EQ((vm_object_peek(obj, 3 * FRAME_SIZE) == 0), 1);

  vm_as_teardown(p1.as);
  vm_object_unref(obj);
  (void)pcache_invalidate_mount(mid, 1);
  EXPECT_EQ(frame_free_count(), free0);
  mock_fs_free();
}

/* 4. Unlocked fill (PC_PAGE_BUSY) protection + blk_cache_read_into_frame. */
static void test_pcache_concurrent_coalesce_and_blk(void) {
  tests_run++;
  uart_puts("  Running test_pcache_concurrent_coalesce_and_blk...\n");

  /* Also exercise blk_cache_read_into_frame on boot disk sector 0. */
  blk_cache_flush_all();
  uint64_t df = frame_alloc_zeroed();
  ASSERT(df != 0);
  EXPECT_EQ(blk_cache_read_into_frame(BLK_CACHE_DEV_BOOT, 0, df, 8), 0);
  uint8_t sec0[512];
  EXPECT_EQ(blk_cache_read_dev(BLK_CACHE_DEV_BOOT, 0, sec0, 1), 0);
  const volatile uint8_t *dp = (const volatile uint8_t *)phys_to_virt(df);
  for (int i = 0; i < 64; i++) {
    if (dp[i] != sec0[i]) {
      EXPECT_EQ((int)dp[i], (int)sec0[i]);
      break;
    }
  }
  frame_free(df);
  blk_cache_flush_all();

  ASSERT(mock_fs_alloc() == 0);
  uint32_t mid = pcache_mount_id(&g_mock_mnt);
  (void)pcache_invalidate_mount(mid, 1);
  if (ext2v_root_mount())
    (void)pcache_invalidate_mount(pcache_mount_id(ext2v_root_mount()), 0);
  (void)pcache_invalidate_mount(PCACHE_DOM_FAT16, 0);
  (void)pcache_evict_pages((uint64_t)-1);
  int free0 = frame_free_count();

  g_mock_fs->disk[0][0] = 0x5A;
  g_mock_fs->disk[0][1] = 0xC3;
  uint64_t fkey = ++g_mock_key_seq;
  struct vm_object *obj = pcache_get(mid, fkey, &g_mock_mnt, FRAME_SIZE,
                                     VM_OBJ_EXT2, 1);
  ASSERT(obj != 0);

  g_mock_fs->active_obj = obj;
  g_mock_fs->mid = mid;
  g_mock_fs->fkey = fkey;
  g_mock_fs->probe_during_read = 1;
  uint64_t fr0 = 0;
  EXPECT_EQ(pcache_read_page(obj, 0, &fr0), 0);
  EXPECT_EQ((fr0 != 0), 1);
  EXPECT_EQ((int)g_mock_fs->read_calls, 1);
  EXPECT_EQ(g_mock_fs->lock_free_verified, 1);
  /* PC_PAGE_BUSY protected page 0 while read_page ran; second read hits cache. */
  uint64_t fr1 = 0;
  EXPECT_EQ(pcache_read_page(obj, 0, &fr1), 0);
  EXPECT_EQ((fr1 == fr0), 1);
  EXPECT_EQ((int)g_mock_fs->read_calls, 1);

  vm_object_unref(obj);
  (void)pcache_invalidate_mount(mid, 1);
  EXPECT_EQ(frame_free_count(), free0);
  mock_fs_free();
}

/* 5. Shared page-cached VM_OBJ_EXT2 text across address spaces + 64 KiB
 *    resident-only fault-around + mprotect(RW)/COW isolation. */
static void test_pcache_shared_ext2_text_and_fault_around(void) {
  tests_run++;
  uart_puts("  Running test_pcache_shared_ext2_text_and_fault_around...\n");
  blk_cache_flush_all();

  ASSERT(mock_fs_alloc() == 0);
  uint32_t mid = pcache_mount_id(&g_mock_mnt);
  (void)pcache_invalidate_mount(mid, 1);
  if (ext2v_root_mount())
    (void)pcache_invalidate_mount(pcache_mount_id(ext2v_root_mount()), 0);
  (void)pcache_invalidate_mount(PCACHE_DOM_FAT16, 0);
  (void)pcache_evict_pages((uint64_t)-1);
  int free0 = frame_free_count();

  for (int pg = 0; pg < 5; pg++) {
    for (int i = 0; i < FRAME_SIZE; i++)
      g_mock_fs->disk[pg][i] = (uint8_t)(0xC0 + pg);
  }
  g_mock_fs->disk_size = 5 * FRAME_SIZE;
  uint64_t fkey = ++g_mock_key_seq;
  struct vm_object *obj = pcache_get(mid, fkey, &g_mock_mnt, 5 * FRAME_SIZE,
                                     VM_OBJ_EXT2, 1);
  ASSERT(obj != 0);

  struct process p1, p2;
  pc_proc_init(&p1, vm_as_create(76), 76);
  pc_proc_init(&p2, vm_as_create(77), 77);
  ASSERT(p1.as != 0 && p2.as != 0);

  /* Map as MAP_PRIVATE | PROT_READ | PROT_EXEC (exact ELF .text shape). */
  EXPECT_EQ(vm_region_insert(p1.as, USER_MMAP_BASE_V2, 5 * FRAME_SIZE,
                             VM_PROT_READ | VM_PROT_EXEC, VMK_LIB,
                             VM_MAP_PRIVATE, obj, 0),
            0);
  EXPECT_EQ(vm_region_insert(p2.as, USER_MMAP_BASE_V2, 5 * FRAME_SIZE,
                             VM_PROT_READ | VM_PROT_EXEC, VMK_LIB,
                             VM_MAP_PRIVATE, obj, 0),
            0);

  /* Pre-populate pages 0..3 into pcache via p1 exec faults; leave page 4 cold. */
  const char *why = 0;
  for (int pg = 0; pg < 4; pg++) {
    EXPECT_EQ(vm_handle_fault(&p1, USER_MMAP_BASE_V2 + (uint64_t)pg * FRAME_SIZE,
                              0, 1 /* exec */, &why),
              0);
  }
  EXPECT_EQ((int)g_mock_fs->read_calls, 4);

  uint64_t fr[4];
  for (int pg = 0; pg < 4; pg++) {
    fr[pg] = vm_object_peek(obj, (uint64_t)pg * FRAME_SIZE);
    EXPECT_EQ((fr[pg] != 0), 1);
    uint64_t l1 = 0;
    EXPECT_EQ(vm_arch_walk(p1.as, USER_MMAP_BASE_V2 + (uint64_t)pg * FRAME_SIZE, &l1), 0);
    EXPECT_EQ((vm_arch_leaf_phys(l1) == fr[pg]), 1);
    EXPECT_EQ(vm_arch_leaf_writable(l1), 0);
  }

  /* Single exec fault on page 0 in p2 must:
   *  (a) share the EXACT same physical page-cache frames (zero private copy),
   *  (b) fault-around already-resident pages 1..3 in the same vm_lock hold,
   *  (c) perform ZERO extra disk reads and leave non-resident page 4 unmapped! */
  EXPECT_EQ(vm_handle_fault(&p2, USER_MMAP_BASE_V2, 0, 1 /* exec */, &why), 0);
  EXPECT_EQ((int)g_mock_fs->read_calls, 4);
  for (int pg = 0; pg < 4; pg++) {
    uint64_t l2 = 0;
    EXPECT_EQ(vm_arch_walk(p2.as, USER_MMAP_BASE_V2 + (uint64_t)pg * FRAME_SIZE, &l2), 0);
    EXPECT_EQ((vm_arch_leaf_phys(l2) == fr[pg]), 1);
    EXPECT_EQ(vm_arch_leaf_writable(l2), 0);
  }
  EXPECT_EQ((vm_arch_walk(p2.as, USER_MMAP_BASE_V2 + 4 * FRAME_SIZE, 0) != 0), 1);

  /* mprotect(RW) + write fault on p2 page 1 must break COW cleanly without
   * mutating the shared page-cache frame or p1's mapping. */
  EXPECT_EQ(vm_mprotect(&p2, USER_MMAP_BASE_V2 + FRAME_SIZE, FRAME_SIZE,
                        VM_PROT_READ | VM_PROT_WRITE),
            0);
  uint64_t l2_pre = 0;
  EXPECT_EQ(vm_arch_walk(p2.as, USER_MMAP_BASE_V2 + FRAME_SIZE, &l2_pre), 0);
  EXPECT_EQ(vm_arch_leaf_writable(l2_pre), 0);
  EXPECT_EQ(vm_handle_fault(&p2, USER_MMAP_BASE_V2 + FRAME_SIZE, 1, 0, &why), 0);
  uint64_t l2_cow = 0;
  EXPECT_EQ(vm_arch_walk(p2.as, USER_MMAP_BASE_V2 + FRAME_SIZE, &l2_cow), 0);
  EXPECT_EQ((vm_arch_leaf_phys(l2_cow) != fr[1]), 1);
  EXPECT_EQ(vm_arch_leaf_writable(l2_cow), 1);
  ((volatile uint8_t *)phys_to_virt(vm_arch_leaf_phys(l2_cow)))[0] = 0x33;
  uint8_t b0 = 0;
  EXPECT_EQ(pcache_read(obj, FRAME_SIZE, &b0, 1), 1);
  EXPECT_EQ((int)b0, 0xC1); /* shared cache + p1 untouched */

  vm_as_teardown(p1.as);
  vm_as_teardown(p2.as);
  vm_object_unref(obj);
  (void)pcache_invalidate_mount(mid, 1);
  EXPECT_EQ(frame_free_count(), free0);
  mock_fs_free();
}

static void test_pcache_slot_eviction_past_4096(void) {
  tests_run++;
  uart_puts("  Running test_pcache_slot_eviction_past_4096...\n");

  ASSERT(mock_fs_alloc() == 0);
  uint32_t mid = pcache_mount_id(&g_mock_mnt);
  (void)pcache_invalidate_mount(mid, 1);
  if (ext2v_root_mount())
    (void)pcache_invalidate_mount(pcache_mount_id(ext2v_root_mount()), 0);
  (void)pcache_invalidate_mount(PCACHE_DOM_FAT16, 0);
  (void)pcache_evict_pages((uint64_t)-1);
  int free0 = frame_free_count();

  for (int i = 0; i < FRAME_SIZE; i++)
    g_mock_fs->disk[0][i] = (uint8_t)(0x5A ^ (i & 0xFF));
  g_mock_fs->disk_size = FRAME_SIZE;

  /* 1. Verify empty-shell objects (nf > 0, 0 resident frames, refs == 1) are
     reaped cleanly by pcache_evict_pages() instead of skipping the reap path. */
  uint64_t shell_keys[8];
  for (int i = 0; i < 8; i++) {
    shell_keys[i] = ++g_mock_key_seq;
    struct vm_object *so =
        pcache_get(mid, shell_keys[i], &g_mock_mnt, FRAME_SIZE, VM_OBJ_EXT2, 1);
    ASSERT(so != 0);
    vm_object_unref(so);
  }
  (void)pcache_evict_pages(1);
  for (int i = 0; i < 8; i++) {
    struct vm_object *chk = pcache_lookup(mid, shell_keys[i]);
    EXPECT_EQ((chk == 0), 1);
    if (chk)
      vm_object_unref(chk);
  }

  /* 2. Fill past PCACHE_MAX_ENTRIES (4096) unique files while holding one live
     reference (refs == 2).  Every pcache_get() past 4096 must evict an idle
     slot and succeed, while keeping the live-referenced entry intact. */
  uint64_t pinned_key = ++g_mock_key_seq;
  struct vm_object *pinned =
      pcache_get(mid, pinned_key, &g_mock_mnt, FRAME_SIZE, VM_OBJ_EXT2, 1);
  ASSERT(pinned != 0);

  uint8_t b = 0;
  for (int i = 0; i < 4128; i++) {
    uint64_t fk = ++g_mock_key_seq;
    struct vm_object *o =
        pcache_get(mid, fk, &g_mock_mnt, FRAME_SIZE, VM_OBJ_EXT2, 1);
    ASSERT(o != 0);
    if ((i & 63) == 0)
      EXPECT_EQ(pcache_read(o, 0, &b, 1), 1);
    vm_object_unref(o);
  }

  struct vm_object *still_pinned = pcache_lookup(mid, pinned_key);
  EXPECT_EQ((still_pinned == pinned), 1);
  if (still_pinned)
    vm_object_unref(still_pinned);

  struct pcache_stats st;
  pcache_get_stats(&st);
  EXPECT_EQ((st.objects <= 4096ULL), 1);

  /* Release the pinned entry and sweep all cached mock entries back to 0 leak. */
  vm_object_unref(pinned);
  (void)pcache_invalidate_mount(mid, 1);
  (void)pcache_evict_pages((uint64_t)-1);
  EXPECT_EQ(frame_free_count(), free0);
  mock_fs_free();
}

static void test_linux_execve_try_compat_enomem(void) {
  tests_run++;
  uart_puts("  Running test_linux_execve_try_compat_enomem...\n");

  struct vfs_mount *rm = ext2v_root_mount();
  ASSERT(rm != 0);
  ASSERT(mock_fs_alloc() == 0);

  uint32_t mock_mid = pcache_mount_id(&g_mock_mnt);
  uint32_t root_mid = pcache_mount_id(rm);
  (void)pcache_invalidate_mount(mock_mid, 1);
  (void)pcache_invalidate_mount(root_mid, 1);
  (void)pcache_invalidate_mount(PCACHE_DOM_FAT16, 0);
  (void)pcache_evict_pages((uint64_t)-1);

  struct process p;
  struct addr_space *as = vm_as_create(76);
  ASSERT(as != 0);
  pc_proc_init(&p, as, 76);
  p.cwd[0] = '/';
  p.cwd[1] = '\0';

  const char *spath = "/pc_exec_test.sh";
  (void)vfs_unlink(spath);
  int fd = file_open_mode(&p, spath, 0x40 | 0x2 | 0x200, 0755);
  ASSERT(fd >= 0);
  const char *body = "#!/bin/sh\nexit 0\n";
  int blen = 0;
  while (body[blen])
    blen++;
  EXPECT_EQ(file_write(&p, fd, body, blen, 0), blen);
  file_close(&p, fd);

  /* Ensure the test script is flushed to ext2 and NOT resident in pcache. */
  (void)pcache_sync_mount(root_mid);
  (void)pcache_invalidate_mount(root_mid, 1);
  (void)pcache_evict_pages((uint64_t)-1);

  EXPECT_EQ(vm_region_insert(as, USER_MMAP_BASE_V2, FRAME_SIZE,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                             VM_MAP_PRIVATE, 0, 0),
            0);
  int plen = 0;
  while (spath[plen])
    plen++;
  EXPECT_EQ(vm_kwrite(&p, USER_MMAP_BASE_V2, spath, plen + 1), 0);

  /* Pin every free page-cache slot (size=0 -> zero data frames) so
     ext2v_open_exec_obj() genuinely hits -ENOMEM in pcache_get(). */
  uint64_t ptr_phys = frame_alloc_contig(8);
  ASSERT(ptr_phys != 0);
  struct vm_object **pinned = (struct vm_object **)phys_to_virt(ptr_phys);
  int npinned = 0;
  while (npinned < 4096) {
    struct vm_object *o = pcache_get(mock_mid, ++g_mock_key_seq, &g_mock_mnt,
                                     0, VM_OBJ_EXT2, 1);
    if (!o)
      break;
    pinned[npinned++] = o;
  }
  EXPECT_EQ((npinned > 0), 1);

  struct trap_frame tf;
  for (unsigned i = 0; i < sizeof(tf) / sizeof(uint64_t); i++)
    ((uint64_t *)&tf)[i] = 0;

  /* 1. Exhausted pcache -> lx_open_ext2_obj() returns -ENOMEM; try_compat MUST
     propagate -ENOMEM instead of falling back to LX_EXEC_NATIVE. */
  int rc_oom = linux_execve_try_compat(&p, &tf, USER_MMAP_BASE_V2, 0, 0);

  /* Always release pinned mock slots before assertions so a failing check
     never leaks 4096 pinned pcache entries into downstream unit tests. */
  for (int i = 0; i < npinned; i++)
    vm_object_unref(pinned[i]);
  for (int i = 0; i < 8; i++)
    frame_free(ptr_phys + (uint64_t)i * FRAME_SIZE);
  (void)pcache_invalidate_mount(mock_mid, 1);
  (void)pcache_evict_pages((uint64_t)-1);

  /* 2. Non-executable (0644) #! script on ext2 -> -EACCES, not LX_EXEC_NATIVE. */
  struct vfs_setattr sa;
  sa.valid = VFS_SA_MODE;
  sa.mode = 0644;
  sa.uid = 0;
  sa.gid = 0;
  sa.atime_sec = 0;
  sa.mtime_sec = 0;
  sa.atime_nsec = 0;
  sa.mtime_nsec = 0;
  int rc_chmod = vfs_setattr_path(spath, 1, &sa);
  int rc_eacces = linux_execve_try_compat(&p, &tf, USER_MMAP_BASE_V2, 0, 0);

  /* 3. Missing path -> -ENOENT still falls through to LX_EXEC_NATIVE. */
  const char *mpath = "/pc_exec_missing.sh";
  int mlen = 0;
  while (mpath[mlen])
    mlen++;
  int rc_kw = vm_kwrite(&p, USER_MMAP_BASE_V2, mpath, mlen + 1);
  int rc_miss = linux_execve_try_compat(&p, &tf, USER_MMAP_BASE_V2, 0, 0);

  /* Clean up all test state before asserting. */
  (void)vfs_unlink(spath);
  (void)pcache_invalidate_mount(root_mid, 1);
  (void)pcache_evict_pages((uint64_t)-1);
  p.as = 0;
  vm_as_teardown(as);
  mock_fs_free();

  EXPECT_EQ(rc_oom, -ENOMEM);
  EXPECT_EQ(rc_chmod, 0);
  EXPECT_EQ(rc_eacces, -EACCES);
  EXPECT_EQ(rc_kw, 0);
  EXPECT_EQ(rc_miss, LX_EXEC_NATIVE);
}

static void test_ext2_obj_page_and_unlink_while_mapped(void) {
  uart_puts("  Running test_ext2_obj_page_and_unlink_while_mapped...\n");
  tests_run++;

  struct vfs_mount *rm = ext2v_root_mount();
  ASSERT(rm != 0);
  uint32_t root_mid = pcache_mount_id(rm);

  /* 1. Guarded NULL ext2v_fs(): ext2_obj_page with pc_mnt==NULL must return
        0 (-EIO) without dereferencing NULL when only GPT root is mounted. */
  if (!ext2v_ext_mount()) {
    struct vm_object *no_mnt = vm_object_create(VM_OBJ_EXT2, FRAME_SIZE);
    ASSERT(no_mnt != 0);
    no_mnt->ext2_ino = 2;
    int err = 0;
    EXPECT_EQ(ext2_obj_page(no_mnt, 0, &err), (uint64_t)0);
    EXPECT_EQ(err, -EIO);
    vm_object_unref(no_mnt);
  }

  static struct process p;
  struct addr_space *as = vm_as_create(77);
  ASSERT(as != 0);
  pc_proc_init(&p, as, 77);
  p.cwd[0] = '/';
  p.cwd[1] = '\0';

  const char *pa = "/pc_unmap_a.bin";
  const char *pb = "/pc_unmap_b.bin";
  const char *pc = "/pc_unmap_c.bin";
  (void)vfs_unlink(pa);
  (void)vfs_unlink(pb);
  (void)vfs_unlink(pc);
  (void)pcache_sync_mount(root_mid);

  struct vfs_statfs sf_before;
  EXPECT_EQ(vfs_statfs_path("/", &sf_before), 0);

  /* Create 4-page file /pc_unmap_a.bin with per-page marker 0x40+pg */
  uint64_t buf_pa = frame_alloc();
  ASSERT(buf_pa != 0);
  uint8_t *pgbuf = (uint8_t *)phys_to_virt(buf_pa);

  int fd = file_open_mode(&p, pa, 0x40 | 0x2 | 0x200, 0644);
  ASSERT(fd >= 0);
  for (int pg = 0; pg < 4; pg++) {
    for (int j = 0; j < FRAME_SIZE; j++) pgbuf[j] = (uint8_t)(0x40 + pg);
    EXPECT_EQ(file_write(&p, fd, pgbuf, FRAME_SIZE, 0), FRAME_SIZE);
  }
  file_close(&p, fd);

  struct k_stat st;
  int serr = 0;
  EXPECT_EQ(file_stat_path(&p, pa, &st, &serr), 0);
  uint32_t ino_a = (uint32_t)st.st_ino;

  /* Drop pcache so pages 1..3 are truly cold on disk, then map via ext2_obj_get_mnt */
  (void)pcache_sync_mount(root_mid);
  (void)pcache_invalidate_mount(root_mid, 1);
  (void)pcache_evict_pages((uint64_t)-1);

  struct vm_object *obj_a = ext2_obj_get_mnt(rm, ino_a, 4u * FRAME_SIZE, 0);
  ASSERT(obj_a != 0);
  uint64_t phys0 = 0;
  EXPECT_EQ(pcache_fault_page(obj_a, 0, 0, &phys0), 0);
  ASSERT(phys0 != 0);
  EXPECT_EQ(((const volatile uint8_t *)phys_to_virt(phys0))[0], 0x40);
  pcache_unpin_page(obj_a, 0);

  /* Unlink while mapped (no open FD!): MUST keep blocks intact and pcache live. */
  EXPECT_EQ(vfs_unlink(pa), 0);
  EXPECT_EQ(pcache_key_in_use(root_mid, (uint64_t)ino_a), 1);

  /* Demand-fault cold page 2 via pcache_fault_page */
  uint64_t phys2 = 0;
  EXPECT_EQ(pcache_fault_page(obj_a, 2, 0, &phys2), 0);
  ASSERT(phys2 != 0);
  EXPECT_EQ(((const volatile uint8_t *)phys_to_virt(phys2))[0], 0x42);
  pcache_unpin_page(obj_a, 2);

  /* Exercise ext2_obj_page() directly via pc_mnt->ops->read_page (pc_slot=-1) */
  struct vm_object *obj_a_direct = vm_object_create(VM_OBJ_EXT2, 4u * FRAME_SIZE);
  ASSERT(obj_a_direct != 0);
  obj_a_direct->pc_mnt = rm;
  obj_a_direct->ext2_ino = ino_a;
  int oerr = 0;
  uint64_t phys3 = ext2_obj_page(obj_a_direct, 3u * FRAME_SIZE, &oerr);
  ASSERT(phys3 != 0);
  EXPECT_EQ(oerr, 0);
  EXPECT_EQ(((const volatile uint8_t *)phys_to_virt(phys3))[0], 0x43);
  vm_object_unref(obj_a_direct);

  /* 2. Rename-overwrite while mapped (/pc_unmap_c.bin -> /pc_unmap_b.bin) */
  fd = file_open_mode(&p, pb, 0x40 | 0x2 | 0x200, 0644);
  ASSERT(fd >= 0);
  for (int j = 0; j < FRAME_SIZE; j++) pgbuf[j] = 0x71;
  EXPECT_EQ(file_write(&p, fd, pgbuf, FRAME_SIZE, 0), FRAME_SIZE);
  EXPECT_EQ(file_write(&p, fd, pgbuf, FRAME_SIZE, 0), FRAME_SIZE);
  file_close(&p, fd);

  fd = file_open_mode(&p, pc, 0x40 | 0x2 | 0x200, 0644);
  ASSERT(fd >= 0);
  for (int j = 0; j < FRAME_SIZE; j++) pgbuf[j] = 0x82;
  EXPECT_EQ(file_write(&p, fd, pgbuf, FRAME_SIZE, 0), FRAME_SIZE);
  file_close(&p, fd);

  EXPECT_EQ(file_stat_path(&p, pb, &st, &serr), 0);
  uint32_t ino_b = (uint32_t)st.st_ino;
  (void)pcache_sync_mount(root_mid);
  (void)pcache_invalidate_mount(root_mid, 1);

  struct vm_object *obj_b = ext2_obj_get_mnt(rm, ino_b, 2u * FRAME_SIZE, 0);
  ASSERT(obj_b != 0);
  EXPECT_EQ(vfs_rename(pc, pb), 0);

  uint64_t phys_b1 = 0;
  EXPECT_EQ(pcache_fault_page(obj_b, 1, 0, &phys_b1), 0);
  ASSERT(phys_b1 != 0);
  EXPECT_EQ(((const volatile uint8_t *)phys_to_virt(phys_b1))[0], 0x71);
  pcache_unpin_page(obj_b, 1);

  /* Unmap (drop refs) + unlink /pc_unmap_b.bin -> statfs reaps all blocks/inos */
  vm_object_unref(obj_a);
  vm_object_unref(obj_b);
  EXPECT_EQ(vfs_unlink(pb), 0);
  (void)pcache_sync_mount(root_mid);

  struct vfs_statfs sf_after;
  EXPECT_EQ(vfs_statfs_path("/", &sf_after), 0);
  /* ext2 directory blocks are not shrunk when entries are unlinked, so
     creating three names in `/` can grow the root directory by one block on
     an image whose root dirent block was full (ARM rootfs).  The seven file
     data blocks MUST all be back; allow at most that one directory block. */
  EXPECT_EQ((int)sf_after.bfree >= (int)sf_before.bfree - 1, 1);
  EXPECT_EQ((int)sf_after.ffree, (int)sf_before.ffree);

  frame_free(buf_pa);
  (void)pcache_invalidate_mount(root_mid, 1);
  (void)pcache_evict_pages((uint64_t)-1);
  p.as = 0;
  vm_as_teardown(as);
}

struct pc_grow_smp_ctx {
  struct vm_object *obj;
  volatile int stop;
  volatile int started_workers;
  volatile int done_workers;
  volatile uint32_t sync_iters;
  volatile uint32_t fault_iters;
  volatile int bad_data;
};

static void pc_grow_sync_worker(void *arg) {
  struct pc_grow_smp_ctx *c = (struct pc_grow_smp_ctx *)arg;
  __atomic_add_fetch(&c->started_workers, 1, __ATOMIC_SEQ_CST);
  while (!__atomic_load_n(&c->stop, __ATOMIC_ACQUIRE)) {
    for (uint64_t pg = 0; pg < 8; pg++)
      pcache_mark_dirty(c->obj, pg);
    (void)pcache_sync_range(c->obj, 0, 8u * FRAME_SIZE);
    uint8_t rb[16];
    if (pcache_read(c->obj, 0, rb, sizeof(rb)) == (int64_t)sizeof(rb)) {
      if (rb[0] != 0xA0)
        __atomic_store_n(&c->bad_data, 1, __ATOMIC_RELEASE);
    }
    __atomic_add_fetch(&c->sync_iters, 1, __ATOMIC_RELAXED);
    arch_yield();
  }
  __atomic_add_fetch(&c->done_workers, 1, __ATOMIC_SEQ_CST);
  kernel_exit();
}

static void pc_grow_fault_worker(void *arg) {
  struct pc_grow_smp_ctx *c = (struct pc_grow_smp_ctx *)arg;
  __atomic_add_fetch(&c->started_workers, 1, __ATOMIC_SEQ_CST);
  uint32_t round = 0;
  while (!__atomic_load_n(&c->stop, __ATOMIC_ACQUIRE)) {
    uint64_t pg = round & 7u;
    uint64_t fr = 0;
    if (pcache_fault_page(c->obj, pg, 0, &fr) == 0) {
      const volatile uint8_t *vp = (const volatile uint8_t *)phys_to_virt(fr);
      if (vp[0] != (uint8_t)(0xA0 + pg))
        __atomic_store_n(&c->bad_data, 1, __ATOMIC_RELEASE);
      pcache_unpin_page(c->obj, pg);
    }
    (void)pcache_page_is_dirty(c->obj, pg);
    round++;
    __atomic_add_fetch(&c->fault_iters, 1, __ATOMIC_RELAXED);
    if ((round & 3u) == 0)
      arch_yield();
  }
  __atomic_add_fetch(&c->done_workers, 1, __ATOMIC_SEQ_CST);
  kernel_exit();
}

/* 9. Regression: vm_object_grow_cap / vm_object_truncate reallocating
 *    frames[] & pc_meta[] past 1024/2048/4096 pages concurrently with
 *    PC_PAGE_BUSY set/clear on SMP CPUs (lock order: pcache_lock -> vm_lock). */
static void test_pcache_grow_cap_concurrent_busy_smp(void) {
  extern volatile int scheduler_started;
#ifdef __x86_64__
  extern uint32_t smp_init_count(void);
#endif
  tests_run++;
  uart_puts("  Running test_pcache_grow_cap_concurrent_busy_smp...\n");
  blk_cache_flush_all();

  ASSERT(mock_fs_alloc() == 0);
  uint32_t mid = pcache_mount_id(&g_mock_mnt);
  (void)pcache_invalidate_mount(mid, 1);
  if (ext2v_root_mount())
    (void)pcache_invalidate_mount(pcache_mount_id(ext2v_root_mount()), 0);
  (void)pcache_invalidate_mount(PCACHE_DOM_FAT16, 0);
  (void)pcache_evict_pages((uint64_t)-1);
  int free0 = frame_free_count();

  for (int pg = 0; pg < 8; pg++) {
    for (int i = 0; i < FRAME_SIZE; i++)
      g_mock_fs->disk[pg][i] = (uint8_t)(0xA0 + pg);
  }
  g_mock_fs->disk_size = 8u * FRAME_SIZE;

  uint64_t fkey = ++g_mock_key_seq;
  struct vm_object *obj = pcache_get(mid, fkey, &g_mock_mnt, 8u * FRAME_SIZE,
                                     VM_OBJ_EXT2, 1);
  ASSERT(obj != 0);

  /* Seed pages 0..7 in pcache so PC_PAGE_BUSY is exercised across grows. */
  for (uint64_t pg = 0; pg < 8; pg++) {
    uint64_t fr = 0;
    EXPECT_EQ(pcache_read_page(obj, pg, &fr), 0);
    ASSERT(fr != 0);
  }

  static struct pc_grow_smp_ctx ctx;
  ctx.obj = obj;
  ctx.stop = 0;
  ctx.started_workers = 0;
  ctx.done_workers = 0;
  ctx.sync_iters = 0;
  ctx.fault_iters = 0;
  ctx.bad_data = 0;

  uint32_t viol_before = lockdbg_violations();
  int wpids[2] = {-1, -1};
  int launched = 0;
#ifdef __x86_64__
  int smp_cpus = (int)smp_init_count();
#else
  int smp_cpus = process_get_num_cpus();
#endif
  if (scheduler_started && smp_cpus > 1) {
    wpids[0] = process_create_kernel_nowait(pc_grow_sync_worker, &ctx);
    if (wpids[0] > 0) launched++;
    wpids[1] = process_create_kernel_nowait(pc_grow_fault_worker, &ctx);
    if (wpids[1] > 0) launched++;
    while (__atomic_load_n(&ctx.started_workers, __ATOMIC_ACQUIRE) < launched)
      cpu_relax();
  }

  /* Phase A: Re-enter vm_object_grow_cap() across 512/1024/2048/4096/4500
     boundaries FROM INSIDE mock_write_page() while PC_PAGE_BUSY is held on
     pages 0..7 with pcache_lock dropped. */
  static const int milestones[] = {512, 513, 1024, 1025, 2048, 2049, 4096, 4097, 4500};
  g_mock_fs->active_obj = obj;
  g_mock_fs->grow_rc = 0;
  g_mock_fs->grow_calls = 0;
  for (unsigned m = 0; m < sizeof(milestones) / sizeof(milestones[0]); m++) {
    uint64_t pg = m & 7u;
    pcache_mark_dirty(obj, pg);
    g_mock_fs->grow_target = milestones[m];
    g_mock_fs->grow_during_write = 1;
    EXPECT_EQ(pcache_sync_range(obj, pg * FRAME_SIZE, FRAME_SIZE), 0);
    g_mock_fs->grow_during_write = 0;
    EXPECT_EQ(g_mock_fs->grow_rc, 0);
  }
  ASSERT(g_mock_fs->grow_calls >= 9u);

  /* Phase B: Exercise pcache_truncate shrink -> grow -> shrink across
     frames[] and pc_meta[] reallocation boundaries + pcache_write. */
  uint8_t marker[16];
  for (int i = 0; i < 16; i++) marker[i] = (uint8_t)(0x50 + i);
  EXPECT_EQ(pcache_truncate(obj, 8u * FRAME_SIZE), 0);
  for (unsigned m = 0; m < sizeof(milestones) / sizeof(milestones[0]); m++) {
    uint64_t pidx = (uint64_t)(milestones[m] - 1);
    EXPECT_EQ(pcache_write(obj, pidx * FRAME_SIZE, marker, sizeof(marker)),
              (int64_t)sizeof(marker));
  }
  uint8_t mread[16];
  EXPECT_EQ(pcache_read(obj, 4499u * FRAME_SIZE, mread, sizeof(mread)),
            (int64_t)sizeof(mread));
  EXPECT_EQ((int)mread[0], 0x50);
  EXPECT_EQ((int)mread[15], 0x5F);

  EXPECT_EQ(pcache_truncate(obj, 8u * FRAME_SIZE), 0);
  EXPECT_EQ(pcache_truncate(obj, 4200u * FRAME_SIZE), 0);
  EXPECT_EQ(pcache_truncate(obj, 8u * FRAME_SIZE), 0);

  if (launched > 0) {
    __atomic_store_n(&ctx.stop, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&ctx.done_workers, __ATOMIC_ACQUIRE) < launched)
      cpu_relax();
    for (int w = 0; w < 2; w++) {
      if (wpids[w] > 0) {
        struct process *wp = process_get_pcb(wpids[w]);
        while (wp && __atomic_load_n(&wp->state, __ATOMIC_ACQUIRE) != PROC_STATE_FREE)
          cpu_relax();
      }
    }
    ASSERT(ctx.sync_iters > 0);
    ASSERT(ctx.fault_iters > 0);
  }

  EXPECT_EQ(ctx.bad_data, 0);
  EXPECT_EQ((int)lockdbg_violations(), (int)viol_before);

  /* Verify ZERO pages have PC_PAGE_BUSY or pins stuck after grows/truncates. */
  pcache_lock_acquire();
  ASSERT(obj->pc_meta != 0);
  for (int i = 0; i < obj->nr_frames; i++) {
    EXPECT_EQ((int)(obj->pc_meta[i] & (PC_PAGE_BUSY | PC_PIN_MASK)), 0);
  }
  pcache_lock_release();

  /* Final read/sync must complete immediately without spinning in pc_busy_pause. */
  EXPECT_EQ(pcache_sync(obj), 0);
  for (uint64_t pg = 0; pg < 8; pg++) {
    uint8_t rb[16];
    EXPECT_EQ(pcache_read(obj, pg * FRAME_SIZE, rb, sizeof(rb)),
              (int64_t)sizeof(rb));
    EXPECT_EQ((int)rb[0], (int)(0xA0 + pg));
  }

  vm_object_unref(obj);
  (void)pcache_invalidate_mount(mid, 1);
  EXPECT_EQ(frame_free_count(), free0);
  mock_fs_free();
}

static void pc_expect_not_cached(uint32_t mid, uint32_t ino) {
  struct vm_object *o = pcache_lookup(mid, (uint64_t)ino);
  int absent = (o == 0);
  if (o)
    vm_object_unref(o);
  EXPECT_EQ(absent, 1);
}

static void test_pcache_ext2_over_4gib_bypass(void) {
  uart_puts("  Running test_pcache_ext2_over_4gib_bypass...\n");
  tests_run++;

  struct vfs_mount *rm = ext2v_root_mount();
  if (!rm)
    return;
  uint32_t root_mid = pcache_mount_id(rm);

  static struct process p;
  pc_proc_init(&p, 0, 78);
  p.cwd[0] = '/';
  p.cwd[1] = '\0';

  const char *p_wr = "/pc_over4g_w.bin";
  const char *p_tr = "/pc_over4g_t.bin";
  const char *p_pin = "/pc_over4g_p.bin";
  const char *p_bnd = "/pc_over4g_b.bin";
  (void)vfs_unlink(p_wr);
  (void)vfs_unlink(p_tr);
  (void)vfs_unlink(p_pin);
  (void)vfs_unlink(p_bnd);

  /* 1. Start at 0 bytes, cache dirty offset-0 page in pcache, then write past
   *    VM_OBJ_MAX_BYTES (4 GiB) via seek+write AND positioned pread/pwrite:
   *    must flush + evict pcache and succeed via 64-bit ext4 without -EFBIG. */
  int fd = file_open_mode(&p, p_wr, 0x40 | 0x2 | 0x200, 0644);
  ASSERT(fd >= 0);
  uint8_t lo_w[32], hi_w[32], pr_w[32], rd[32];
  for (int i = 0; i < 32; i++) {
    lo_w[i] = (uint8_t)(0x5A ^ i);
    hi_w[i] = (uint8_t)(0xA5 ^ i);
    pr_w[i] = (uint8_t)(0xC3 ^ i);
  }
  EXPECT_EQ(file_write(&p, fd, lo_w, 32, 0), 32);

  struct k_stat st;
  int serr = 0;
  EXPECT_EQ(file_stat_fd(&p, fd, &st, &serr), 0);
  uint32_t ino_wr = (uint32_t)st.st_ino;
  struct vm_object *cached = pcache_lookup(root_mid, (uint64_t)ino_wr);
  ASSERT(cached != 0);
  /* pcache_drop_key(..., force_drop_dirty=0) must NOT discard dirty pages. */
  vm_object_unref(cached);
  pcache_drop_key(root_mid, (uint64_t)ino_wr, 0);
  cached = pcache_lookup(root_mid, (uint64_t)ino_wr);
  ASSERT(cached != 0);
  vm_object_unref(cached);

  int seek_err = 0;
  int64_t hi_off = (int64_t)(VM_OBJ_MAX_BYTES + 4096ULL);
  EXPECT_EQ((file_seek(&p, fd, hi_off, 0 /* SEEK_SET */, &seek_err) == hi_off),
            1);
  EXPECT_EQ(file_write(&p, fd, hi_w, 32, 0), 32);

  pc_expect_not_cached(root_mid, ino_wr);
  EXPECT_EQ(file_stat_fd(&p, fd, &st, &serr), 0);
  EXPECT_EQ(((uint64_t)st.st_size == VM_OBJ_MAX_BYTES + 4096ULL + 32ULL), 1);

  EXPECT_EQ((file_seek(&p, fd, 0, 0 /* SEEK_SET */, &seek_err) == 0), 1);
  EXPECT_EQ(file_read(&p, fd, rd, 32, 0), 32);
  for (int i = 0; i < 32; i++)
    EXPECT_EQ(rd[i], lo_w[i]);

  EXPECT_EQ((file_seek(&p, fd, hi_off, 0 /* SEEK_SET */, &seek_err) == hi_off),
            1);
  EXPECT_EQ(file_read(&p, fd, rd, 32, 0), 32);
  for (int i = 0; i < 32; i++)
    EXPECT_EQ(rd[i], hi_w[i]);

  /* Positioned pread/pwrite (pos != NULL) past 4 GiB. */
  int64_t pr_off = (int64_t)(VM_OBJ_MAX_BYTES + 8192ULL);
  EXPECT_EQ(file_pwrite_user(&p, fd, (uint64_t)(uintptr_t)pr_w, 32, pr_off, 0),
            32);
  pc_expect_not_cached(root_mid, ino_wr);
  EXPECT_EQ(file_pread_user(&p, fd, (uint64_t)(uintptr_t)rd, 32, pr_off, 0),
            32);
  for (int i = 0; i < 32; i++)
    EXPECT_EQ(rd[i], pr_w[i]);

  file_close(&p, fd);
  EXPECT_EQ(vfs_unlink(p_wr), 0);

  /* 2. Boundary-crossing write straddling VM_OBJ_MAX_BYTES (4 GiB - 16 .. +16). */
  int fdb = file_open_mode(&p, p_bnd, 0x40 | 0x2 | 0x200, 0644);
  ASSERT(fdb >= 0);
  EXPECT_EQ(file_write(&p, fdb, lo_w, 16, 0), 16);
  EXPECT_EQ(file_stat_fd(&p, fdb, &st, &serr), 0);
  uint32_t ino_bnd = (uint32_t)st.st_ino;
  int64_t bnd_off = (int64_t)(VM_OBJ_MAX_BYTES - 16ULL);
  EXPECT_EQ(file_pwrite_user(&p, fdb, (uint64_t)(uintptr_t)hi_w, 32, bnd_off,
                             0),
            32);
  pc_expect_not_cached(root_mid, ino_bnd);
  EXPECT_EQ(file_stat_fd(&p, fdb, &st, &serr), 0);
  EXPECT_EQ(((uint64_t)st.st_size == VM_OBJ_MAX_BYTES + 16ULL), 1);
  EXPECT_EQ(file_pread_user(&p, fdb, (uint64_t)(uintptr_t)rd, 32, bnd_off, 0),
            32);
  for (int i = 0; i < 32; i++)
    EXPECT_EQ(rd[i], hi_w[i]);
  EXPECT_EQ((file_seek(&p, fdb, 0, 0 /* SEEK_SET */, &seek_err) == 0), 1);
  EXPECT_EQ(file_read(&p, fdb, rd, 16, 0), 16);
  for (int i = 0; i < 16; i++)
    EXPECT_EQ(rd[i], lo_w[i]);
  file_close(&p, fdb);
  EXPECT_EQ(vfs_unlink(p_bnd), 0);

  /* 3. ftruncate and path truncate past VM_OBJ_MAX_BYTES while dirty in
   *    pcache: must flush + evict so on-disk size and pcache never diverge. */
  int fd2 = file_open_mode(&p, p_tr, 0x40 | 0x2 | 0x200, 0644);
  ASSERT(fd2 >= 0);
  EXPECT_EQ(file_write(&p, fd2, lo_w, 16, 0), 16);
  EXPECT_EQ(file_stat_fd(&p, fd2, &st, &serr), 0);
  uint32_t ino_tr = (uint32_t)st.st_ino;
  cached = pcache_lookup(root_mid, (uint64_t)ino_tr);
  ASSERT(cached != 0);
  vm_object_unref(cached);

  uint64_t tr_sz1 = VM_OBJ_MAX_BYTES + 8192ULL;
  EXPECT_EQ(file_ftruncate(&p, fd2, (int64_t)tr_sz1), 0);
  pc_expect_not_cached(root_mid, ino_tr);
  EXPECT_EQ(file_stat_fd(&p, fd2, &st, &serr), 0);
  EXPECT_EQ(((uint64_t)st.st_size == tr_sz1), 1);
  EXPECT_EQ((file_seek(&p, fd2, 0, 0 /* SEEK_SET */, &seek_err) == 0), 1);
  EXPECT_EQ(file_read(&p, fd2, rd, 16, 0), 16);
  for (int i = 0; i < 16; i++)
    EXPECT_EQ(rd[i], lo_w[i]);

  /* Shrink back <= 4 GiB, re-populate pcache with dirty data, then grow past
   * 4 GiB via path-based vfs_truncate(). */
  EXPECT_EQ(file_ftruncate(&p, fd2, 4096), 0);
  EXPECT_EQ((file_seek(&p, fd2, 0, 0 /* SEEK_SET */, &seek_err) == 0), 1);
  EXPECT_EQ(file_write(&p, fd2, hi_w, 16, 0), 16);
  cached = pcache_lookup(root_mid, (uint64_t)ino_tr);
  ASSERT(cached != 0);
  vm_object_unref(cached);

  uint64_t tr_sz2 = VM_OBJ_MAX_BYTES + 16384ULL;
  EXPECT_EQ(vfs_truncate(p_tr, (int64_t)tr_sz2), 0);
  pc_expect_not_cached(root_mid, ino_tr);
  EXPECT_EQ(file_stat_path(&p, p_tr, &st, &serr), 0);
  EXPECT_EQ(((uint64_t)st.st_size == tr_sz2), 1);
  EXPECT_EQ((file_seek(&p, fd2, 0, 0 /* SEEK_SET */, &seek_err) == 0), 1);
  EXPECT_EQ(file_read(&p, fd2, rd, 16, 0), 16);
  for (int i = 0; i < 16; i++)
    EXPECT_EQ(rd[i], hi_w[i]);

  file_close(&p, fd2);
  EXPECT_EQ(vfs_unlink(p_tr), 0);

  /* 4. Pinned/mmapped object (refs > 1): growing past 4 GiB must fail -EFBIG
   *    and leave pcache intact until the pin is released. */
  int fdp = file_open_mode(&p, p_pin, 0x40 | 0x2 | 0x200, 0644);
  ASSERT(fdp >= 0);
  EXPECT_EQ(file_write(&p, fdp, lo_w, 16, 0), 16);
  EXPECT_EQ(file_stat_fd(&p, fdp, &st, &serr), 0);
  uint32_t ino_pin = (uint32_t)st.st_ino;
  struct vm_object *pin = pcache_lookup(root_mid, (uint64_t)ino_pin);
  ASSERT(pin != 0); /* holds extra ref (refs == 2) */

  EXPECT_EQ(file_ftruncate(&p, fdp, (int64_t)(VM_OBJ_MAX_BYTES + 4096ULL)),
            -EFBIG);
  EXPECT_EQ(vfs_truncate(p_pin, (int64_t)(VM_OBJ_MAX_BYTES + 4096ULL)), -EFBIG);
  EXPECT_EQ(file_pwrite_user(&p, fdp, (uint64_t)(uintptr_t)hi_w, 16, hi_off, 0),
            -EFBIG);
  EXPECT_EQ(pcache_key_in_use(root_mid, (uint64_t)ino_pin), 1);

  vm_object_unref(pin);
  EXPECT_EQ(file_ftruncate(&p, fdp, (int64_t)(VM_OBJ_MAX_BYTES + 4096ULL)), 0);
  pc_expect_not_cached(root_mid, ino_pin);
  file_close(&p, fdp);
  EXPECT_EQ(vfs_unlink(p_pin), 0);
}

void page_cache_test_suite(void) {
  uart_puts("--- Running Unified Page Cache Unit Tests ---\n");
  EXPECT_EQ(pcache_is_ready(), 1);
  test_pcache_read_mmap_reuse_fat16();
  test_pcache_coherence_truncate_sync();
  test_pcache_eviction_and_reclaim();
  test_pcache_concurrent_coalesce_and_blk();
  test_pcache_shared_ext2_text_and_fault_around();
  test_pcache_slot_eviction_past_4096();
  test_linux_execve_try_compat_enomem();
  test_ext2_obj_page_and_unlink_while_mapped();
  test_pcache_grow_cap_concurrent_busy_smp();
  test_pcache_ext2_over_4gib_bypass();
}

#endif /* KERNEL_MODE_UNIT_TEST */
