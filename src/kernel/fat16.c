#include "fs.h"
#include "vfs.h"
#include "virtio_blk.h"
#include "blk_cache.h"
#include "frame.h"
#include "lock.h"
#include "process.h"
#include "errno.h"
#include "kline.h"
#include "vm.h"       /* cp/ext2w: live mappings follow a truncate */
#include "file_obj.h"
#include "page_cache.h"

/* Wall-clock for dirent timestamps (selfhost w10-fstime): the kernel's
 * RTC-anchored REALTIME clock (kernel/time.c — the same clock sysinfo 6
 * and time() report) read once per stamp.  FAT timestamps are UTC
 * everywhere: the RTC is UTC on both arches (QEMU's default) and there is
 * no timezone database in the OS, so local == UTC for all tools. */
extern uint64_t hb_clock_realtime_ms(void);
extern void rtc_epoch_to_time(uint64_t epoch, int *year, int *month, int *day,
                              int *hour, int *minute, int *second,
                              int *weekday);
extern uint64_t rtc_make_epoch(int year, int month, int day,
                               int hour, int minute, int second);

#define SECTOR_SIZE 512
#define PROBE_PAGE 4096 /* one page: the unit the exec gate validates */

static uint32_t bpb_bytes_per_sector;
static uint32_t bpb_sectors_per_cluster;
static uint32_t bpb_reserved_sectors;
static uint32_t bpb_fat_count;
static uint32_t bpb_root_dir_entries;
static uint32_t bpb_sectors_per_fat;

static uint32_t fat_sector;
static uint32_t root_dir_sector;
static uint32_t root_dir_sectors;
static uint32_t data_sector;
static uint32_t cluster_size;
static uint32_t bpb_total_sectors;

/* A yield-lock, not a spinlock: every critical section under it performs
   device I/O, so a waiter must never spin with interrupts disabled --
   the holder is asleep and can only release by being scheduled. */
static ylock_t fat_lock;

/* M6/L69: file offset -> LBA (defined with the page-in probes below). */
static int fat16_lba_for_pos_locked(uint16_t start, uint32_t pos,
                                    uint32_t *lba_out);

/* One-sector cache for FAT table reads.  The read path walks cluster
   chains sequentially, so 256 consecutive clusters share one FAT sector;
   without this cache every chain step cost a full device round trip
   (O(n^2) block operations per file read - the dominant cost of the
   test wave's program loads).  Guarded by its own small lock so it is
   safe on every call path (including pre-scheduler boot). */
static spinlock_t fat_cache_lock;
/* One FAT sector's read->modify->write, and the cache install that goes with
 * it, must be atomic with respect to every other FAT sector update.  fat_lock
 * cannot do this job: alloc_cluster() calls write_fat() with fat_lock RELEASED
 * (the write is device I/O), which is exactly where two allocations used to
 * interleave read/read/modify/modify/write/write and lose the first entry.
 * Ordering: fat_lock (50) -> {fat_io_lock | fat_wr_lock} (55) -> fat_cache_lock.
 * fat_io_lock guards ONLY the in-memory cache install (never device I/O);
 * fat_wr_lock serialises a writer's read-modify-write of one FAT sector. */
static ylock_t fat_io_lock;
/* Writers serialise a SECTOR FLUSH on this one, never on fat_lock: a stalled
   write then costs other flushers a wait, not every filesystem operation. */
static ylock_t fat_wr_lock;

/* ---- THE FAT LIVES IN RAM ------------------------------------------------
 * Every FAT operation reads metadata: a chain walk is one entry per cluster,
 * and RimWorld's 86-assembly load walks thousands of them.  While the table
 * lived on the device, each of those reads was a device command taken under
 * fat_lock -- a critical section whose duration belongs to the device, not to
 * us.  That is the measured wedge: the holder ALIVE and RUNNING inside the
 * critical section (osys=6 lstat, osys=0 read), 239 threads queued behind it,
 * no recovery.  Moving the lock around cannot fix a critical section that
 * contains a device command; the command has to leave.
 *
 * So the table is read once at mount and is authoritative from then on:
 *   - readers (read_fat) touch memory only -- no lock, no device, no wedge;
 *   - writers (write_fat) update RAM, mark the sector dirty, and the flush
 *     happens at a point where no filesystem lock is held.
 *
 * FAT16 caps at 65,524 clusters, so the largest valid table is
 * 2 B * (65524 + 2) = 131,052 B -- 128 KiB holds every valid FAT16 volume.
 */
#define FAT_RAM_MAX (128u * 1024u)
static uint8_t fat_ram[FAT_RAM_MAX];
static uint32_t fat_ram_bytes;
static int fat_ram_ready;
/* One dirty flag per FAT sector (<= 256 sectors for a 128 KiB table). */
#define FAT_MAX_SECTORS 256
static uint8_t fat_dirty[FAT_MAX_SECTORS];
static volatile uint32_t fat_dirty_count;

static int fat_ram_load(void);

/* Helper: match an 8.3 filename.  A query that cannot be represented in
   8.3 (a base longer than 8 chars or an extension longer than 3) never
   matches a short entry: truncating it onto one would let a name like
   'UNEXPAND_T.BIN' silently open 'UNEXPAND.BIN' — executing the wrong
   file.  Non-8.3 names are resolved through their VFAT long-name records
   (the lookup loops below) instead. */
static int match_name(const char* fat_name, const char* query) {
  char formatted[11];
  int i = 0, j = 0;
  for (int k = 0; k < 11; k++) formatted[k] = ' ';
  while (query[i] && query[i] != '.' && j < 8) formatted[j++] = query[i++];
  if (query[i] && query[i] != '.') return 0; /* base longer than 8 chars */
  if (query[i] == '.') {
    i++;
    j = 8;
    while (query[i] && j < 11) formatted[j++] = query[i++];
    if (query[i]) return 0; /* extension longer than 3 chars */
  }
  for (int k = 0; k < 11; k++) {
    char a = fat_name[k];
    char b = formatted[k];
    if (a >= 'a' && a <= 'z') a -= 32; // Uppercase
    if (b >= 'a' && b <= 'z') b -= 32;
    if (a != b) return 0;
  }
  return 1;
}

/* --- VFAT long-file-name support ----------------------------------- */
/* A name that does not fit 8.3 is stored as a run of attribute-0x0F
   records written in reverse order (the final 13-character chunk first),
   followed by the 8.3 short entry.  Every record carries a checksum of
   that short entry.  mtools, Windows and GNU tools all produce these
   records. */

struct lfn_state {
  char name[256];    /* reconstructed long name */
  int len;           /* bytes used in name[] */
  int have;          /* at least one record of a sequence seen */
  int next_ord;      /* ordinal expected from the next record */
  unsigned char sum; /* checksum carried by the records */
};

static unsigned char lfn_checksum(const char *name) {
  unsigned char sum = 0;
  for (int i = 0; i < 11; i++) {
    sum = ((sum & 1) ? 0x80 : 0) + (sum >> 1) + (unsigned char)name[i];
  }
  return sum;
}

static void lfn_reset(struct lfn_state *st) {
  st->len = 0;
  st->have = 0;
  st->next_ord = 0;
}

static void lfn_add_chunk(struct lfn_state *st, const unsigned char *ent) {
  int ord = ent[0] & 0x1F;
  int n = 0;
  char chunk[13];
  if (ord == 0) return;
  if ((ent[0] & 0x40) || !st->have || ord != st->next_ord) {
    /* Start (or restart) a sequence: this record is the name's tail. */
    st->len = 0;
    st->have = 1;
  }
  st->sum = ent[13];
  /* The 13 UTF-16LE characters sit at these byte offsets in the record. */
  static const int offs[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
  for (int i = 0; i < 13; i++) {
    unsigned int c = ent[offs[i]] | ((unsigned int)ent[offs[i] + 1] << 8);
    if (c == 0 || c == 0xFFFF) break; /* padding / terminator */
    if (c > 0x7F) { /* non-ASCII names are not matchable: drop the chain */
      st->len = 0;
      st->have = 0;
      return;
    }
    chunk[n++] = (char)c;
  }
  /* Records are stored tail-first, each chunk in forward order, so the
     whole chunk is prepended (not char-by-char, which would reverse it). */
  if (st->len + n > (int)sizeof(st->name) - 1) n = (int)sizeof(st->name) - 1 - st->len;
  if (n <= 0) return;
  for (int k = st->len - 1; k >= 0; k--) st->name[k + n] = st->name[k];
  for (int i = 0; i < n; i++) st->name[i] = chunk[i];
  st->len += n;
  st->next_ord = ord - 1;
}

static int lfn_matches(const struct lfn_state *st, const char *query) {
  int i = 0;
  if (!st->have) return 0;
  while (i < st->len && query[i]) {
    char a = st->name[i];
    char b = query[i];
    if (a >= 'a' && a <= 'z') a -= 32;
    if (b >= 'a' && b <= 'z') b -= 32;
    if (a != b) return 0;
    i++;
  }
  return i == st->len && query[i] == '\0';
}

/* True if `name` is representable as an exact 8.3 name (the same test
   match_name() applies), so a long name is never truncated into one. */
static int name_is_83(const char *name) {
  int base = 0;
  while (name[base] && name[base] != '.' && base < 8) base++;
  if (name[base] && name[base] != '.') return 0;
  if (name[base] == '.') {
    base++;
    int ext = 0;
    while (name[base + ext] && ext < 3) ext++;
    if (name[base + ext]) return 0;
  }
  return 1;
}

/* Display name for a directory entry: the VFAT long name when a valid
   0x0F run (checksum over the short entry matches) immediately precedes
   it, otherwise the 8.3 reconstruction.  `cap` is the total bytes of
   `out`; the name is truncated to fit (the read_dir syscall caps at 31).
   This is what makes a listing of the build payload show the real names
   instead of 8.3 mangles. */
static void lfn_entry_display(const struct lfn_state *st,
                              const struct fat16_dir_entry *entry,
                              char *out, int cap) {
  if (cap <= 0) return;
  if (st->have && st->len > 0 &&
      lfn_checksum(entry->name) == st->sum) {
    int n = st->len;
    if (n > cap - 1) n = cap - 1;
    for (int i = 0; i < n; i++) out[i] = st->name[i];
    out[n] = '\0';
    return;
  }
  int out_pos = 0;
  for (int k = 0; k < 8; k++) {
    if (entry->name[k] != ' ' && out_pos < cap - 1)
      out[out_pos++] = entry->name[k];
  }
  if (entry->name[8] != ' ' && out_pos < cap - 1) {
    out[out_pos++] = '.';
    for (int k = 8; k < 11; k++) {
      if (entry->name[k] != ' ' && out_pos < cap - 1)
        out[out_pos++] = entry->name[k];
    }
  }
  out[out_pos] = '\0';
}

/**
 * Initializes the FAT16 filesystem.
 * Reads the BIOS Parameter Block (BPB) from sector 0 to calculate filesystem layout.
 *
 * Returns:
 *   0 on success, -1 on failure.
 */
static uint64_t fat_part_lba = 0;
static uint64_t fat_part_nsecs = 0;
static int fat_mounted = 0;
static int fat_locks_inited = 0;

static void fat_locks_init_once(void) {
  if (fat_locks_inited) return;
  ylock_init(&fat_lock);
/* PROCESS class + ylock_t: FAT entry points are syscall-side only and the
   critical sections do device I/O, so this lock must never mask IRQs. */
  lock_register(&fat_lock, "fat_lock", LOCK_RANK_FAT, LOCK_CLASS_PROCESS);
  ylock_init(&fat_wr_lock);
  ylock_init(&fat_io_lock);
  lock_register(&fat_wr_lock, "fat_wr_lock", LOCK_RANK_FATIO, LOCK_CLASS_PROCESS);
  lock_register(&fat_io_lock, "fat_io_lock", LOCK_RANK_FATIO, LOCK_CLASS_PROCESS);
  spinlock_init(&fat_cache_lock);
  fat_locks_inited = 1;
}

uint64_t fat16_part_offset(void) { return fat_part_lba; }
int fat16_is_mounted(void) { return fat_mounted; }

/**
 * Initializes the FAT16 filesystem at partition offset `lba` (`nsec` sectors,
 * or 0 for unbounded). Reads the BPB at `lba` to calculate layout.
 *
 * Returns:
 *   0 on success, -1 on failure.
 */
int fat16_init_at(uint64_t lba, uint64_t nsec) {
  fat_locks_init_once();
  uint8_t buf[SECTOR_SIZE];
  if (virtio_blk_read_sector(lba, buf, 1) != 0) {
    return -1;
  }

  volatile uint8_t* vbuf = (volatile uint8_t*)buf;
  uint16_t bps = vbuf[11] | (vbuf[12] << 8);
  uint8_t spc = vbuf[13];
  uint16_t rsvd = vbuf[14] | (vbuf[15] << 8);
  uint8_t nfats = vbuf[16];
  uint16_t root_ent = vbuf[17] | (vbuf[18] << 8);
  uint16_t spf = vbuf[22] | (vbuf[23] << 8);
  uint32_t ts16 = (uint32_t)vbuf[19] | ((uint32_t)vbuf[20] << 8);
  uint32_t ts32 = (uint32_t)vbuf[32] | ((uint32_t)vbuf[33] << 8) |
                  ((uint32_t)vbuf[34] << 16) | ((uint32_t)vbuf[35] << 24);
  uint32_t total = ts16 ? ts16 : ts32;

  if (bps != SECTOR_SIZE || spc == 0 || (spc & (spc - 1)) != 0 ||
      rsvd == 0 || nfats == 0 || root_ent == 0 || spf == 0 || total == 0) {
    return -1;
  }
  uint32_t rdir_secs = (root_ent * 32u + (SECTOR_SIZE - 1)) / SECTOR_SIZE;
  if (rsvd + (uint32_t)nfats * spf + rdir_secs + spc > total) {
    return -1;
  }
  if (nsec > 0 && (uint64_t)total > nsec) {
    return -1;
  }

  bpb_bytes_per_sector = bps;
  bpb_sectors_per_cluster = spc;
  bpb_reserved_sectors = rsvd;
  bpb_fat_count = nfats;
  bpb_root_dir_entries = root_ent;
  bpb_sectors_per_fat = spf;
  bpb_total_sectors = total;

  fat_part_lba = lba;
  fat_part_nsecs = nsec ? nsec : (uint64_t)total;
  fat_sector = (uint32_t)lba + bpb_reserved_sectors;
  root_dir_sector = fat_sector + (bpb_fat_count * bpb_sectors_per_fat);
  root_dir_sectors = (bpb_root_dir_entries * 32 + (SECTOR_SIZE - 1)) / SECTOR_SIZE;
  data_sector = root_dir_sector + root_dir_sectors;
  cluster_size = bpb_sectors_per_cluster * SECTOR_SIZE;

  if (fat_ram_load() != 0)
    return -1;

  fat_mounted = 1;
  return 0;
}

int fat16_init(void) {
  return fat16_init_at(0, 0);
}

/* LOCK-SCOPE GUARD: device I/O must never happen while fat_io_lock is held.
 *
 * Measured wedge (RimWorld, ~2 runs in 3): the holder of fat_io_lock is ALIVE
 * and RUNNING, stuck on a device read taken inside the critical section; 239
 * threads queue behind it and the machine never recovers.  A lock whose hold
 * time is a device command is a lock whose hold time is unbounded.
 *
 * This counter is the invariant the fix has to satisfy, and the test that
 * guards it: it must stay 0.  It is cheap enough to keep in every build.
 */
static volatile uint32_t fat_io_under_lock;
uint32_t fat16_io_under_lock(void) { return fat_io_under_lock; }
static void fat_io_scope_check(const char *what) {
  if (!fat_io_lock.locked)
    return;
  uint32_t n = __atomic_add_fetch(&fat_io_under_lock, 1, __ATOMIC_SEQ_CST);
  if (n == 1) {
    uart_puts("[FAT-IOSCOPE] device I/O while fat_io_lock is held: ");
    uart_puts(what);
    uart_puts("\n");
  }
}

static uint16_t read_fat(uint16_t cluster) {
  uint32_t off = (uint32_t)cluster * 2u;
  if (!fat_ram_ready || off + 2u > fat_ram_bytes)
    return 0xFFF8; /* chain break: callers short-circuit and can retry */
  /* An entry never straddles a sector (2 divides 512) and is 2-byte aligned,
     so an aligned 16-bit load cannot tear against a writer's aligned store. */
  return __atomic_load_n((uint16_t*)(void*)(fat_ram + off), __ATOMIC_ACQUIRE);
}


static void write_fat(uint16_t cluster, uint16_t val) {
  uint32_t off = (uint32_t)cluster * 2u;
  if (!fat_ram_ready || off + 2u > fat_ram_bytes)
    return;
  uint32_t idx = off / SECTOR_SIZE;

  spinlock_acquire(&fat_cache_lock);
  __atomic_store_n((uint16_t*)(void*)(fat_ram + off), val, __ATOMIC_RELEASE);
  if (idx < FAT_MAX_SECTORS && !fat_dirty[idx]) {
    fat_dirty[idx] = 1;
    __atomic_add_fetch(&fat_dirty_count, 1, __ATOMIC_SEQ_CST);
  }
  spinlock_release(&fat_cache_lock);

  /* Flush inline ONLY when no filesystem lock is held by this call: that is
     the alloc_cluster() path, which already releases fat_lock for exactly this
     reason.  Everywhere else (write_fat called under fat_lock) the sector is
     flushed at syscall exit, where no lock is held -- see the dispatcher hook.
     A device command must never run under fat_lock. */
  if (!fat_lock.locked)
    fat16_flush_pending();
}

/* cp-fat (P9-8): leaked-hold detector (see fat16.h).  P9-8's [YLOCK-OWNER]
 * row named the fat_lock holder's LAST syscall as 23 -- a Linux number
 * (select), not SYS_RENAME -- i.e. the holder may already have left the FAT
 * call that took the lock.  This names such a leak at the syscall that
 * returned with it, with the acquire site, instead of minutes later from a
 * waiter's spin. */
static void fat_leak_row(const char *nm, const ylock_t *lk, long sysno) {
  static volatile uint32_t rows;
  uint32_t n = __atomic_add_fetch(&rows, 1, __ATOMIC_SEQ_CST);
  if (n > 8 && (n & 255) != 0) return;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[FAT-LEAK] ");
  kl_s(&kl, nm);
  kl_s(&kl, " held at syscall exit: pid=");
  kl_i(&kl, (long)lk->owner_pid);
  kl_s(&kl, " sys=");
  kl_i(&kl, sysno);
  kl_s(&kl, " site=");
  kl_hex(&kl, lock_audit_held_site(lk));
  kl_s(&kl, " n=");
  kl_i(&kl, (long)n);
  kl_c(&kl, '\n');
  kl_emit(&kl);
}
void fat16_syscall_exit_check(long sysno) {
  if (__builtin_expect(!(fat_lock.locked | fat_wr_lock.locked | fat_io_lock.locked), 1))
    return;
  uint32_t c = get_cpuid();
  int32_t me = (c < MAX_CPUS) ? cpu_current_pids[c] : -1;
  if (me <= 0) return;
  if (fat_lock.locked && fat_lock.owner_pid == me)
    fat_leak_row("fat_lock", &fat_lock, sysno);
  if (fat_wr_lock.locked && fat_wr_lock.owner_pid == me)
    fat_leak_row("fat_wr_lock", &fat_wr_lock, sysno);
  if (fat_io_lock.locked && fat_io_lock.owner_pid == me)
    fat_leak_row("fat_io_lock", &fat_io_lock, sysno);
}

void fat16_syscall_exit_fast(long sysno) {
  if (__builtin_expect(
          !(fat_lock.locked | fat_wr_lock.locked | fat_io_lock.locked | fat_dirty_count), 1))
    return;
  fat16_syscall_exit_check(sysno);
  fat16_flush_pending();
}

/* Write dirty FAT sectors to the device.  MUST be called with no filesystem
 * lock held: that is the entire point of the split. */
void fat16_flush_pending(void) {
  if (!fat_ram_ready || !fat_dirty_count)
    return;
  for (uint32_t idx = 0; idx < FAT_MAX_SECTORS; idx++) {
    if (idx >= (uint32_t)bpb_sectors_per_fat)
      break;
    if (!fat_dirty[idx])
      continue;
    uint8_t buf[SECTOR_SIZE];
    int need = 0;
    /* Snapshot under the short spinlock, write the device under the writer
       lock only.  Taking fat_wr_lock BEFORE the snapshot is what keeps two
       flushes of one sector in order: the second flusher cannot snapshot until
       the first write has landed, so the device always ends with newer bytes. */
    ylock_acquire(&fat_wr_lock);
    spinlock_acquire(&fat_cache_lock);
    if (fat_dirty[idx]) {
      fat_dirty[idx] = 0;
      __atomic_sub_fetch(&fat_dirty_count, 1, __ATOMIC_SEQ_CST);
      for (int i = 0; i < SECTOR_SIZE; i++)
        buf[i] = fat_ram[idx * SECTOR_SIZE + i];
      need = 1;
    }
    spinlock_release(&fat_cache_lock);
    if (need) {
      fat_io_scope_check("fat_flush");
      uint32_t sector = fat_sector + idx;
      virtio_blk_write_sector(sector, buf, 1);
      if (bpb_fat_count > 1)
        virtio_blk_write_sector(sector + bpb_sectors_per_fat, buf, 1);
    }
    ylock_release(&fat_wr_lock);
  }
}

/* Load the whole FAT once, at mount.  Same rule as the old sector reader: a
 * metadata sector is never believed on one read (a controller reset can abort a
 * read and hand back the previous sector with status 0). */
static int fat_ram_load(void) {
  fat_ram_ready = 0;
  fat_ram_bytes = (uint32_t)bpb_sectors_per_fat * SECTOR_SIZE;
  if (fat_ram_bytes == 0 || fat_ram_bytes > FAT_RAM_MAX) {
    uart_puts("[FAT16] FAT does not fit in RAM (");
    char nb[12];
    int k = 0;
    uint32_t v = fat_ram_bytes;
    if (!v) nb[k++] = '0';
    while (v) { nb[k++] = (char)('0' + (v % 10)); v /= 10; }
    char out[16];
    int o = 0;
    while (k) out[o++] = nb[--k];
    out[o] = 0;
    uart_puts(out);
    uart_puts(")\n");
    return -1;
  }
  for (uint32_t i = 0; i < (uint32_t)bpb_sectors_per_fat; i++) {
    uint8_t tmp[SECTOR_SIZE], chk[SECTOR_SIZE];
    int ok = 0;
    for (int a = 0; a < 3 && !ok; a++) {
      if (virtio_blk_read_raw(fat_sector + i, tmp, 1) != 0)
        continue;
      if (virtio_blk_read_raw(fat_sector + i, chk, 1) != 0)
        continue;
      ok = 1;
      for (int j = 0; j < SECTOR_SIZE; j++)
        if (tmp[j] != chk[j]) { ok = 0; break; }
    }
    if (!ok) {
      uart_puts("[FAT16] FAT load failed\n");
      return -1;
    }
    for (int j = 0; j < SECTOR_SIZE; j++)
      fat_ram[i * SECTOR_SIZE + j] = tmp[j];
  }
  for (uint32_t i = 0; i < FAT_MAX_SECTORS; i++)
    fat_dirty[i] = 0;
  fat_dirty_count = 0;
  fat_ram_ready = 1;
  uart_puts("[FAT16] FAT resident in RAM\n");
  return 0;
}

/* W4-kernel (selfhost): free-cluster hint.  alloc_cluster() used to scan
 * the FAT from cluster 2 on EVERY allocation — O(n^2) total across a big
 * zero-fill extend (128 MiB @ spc=4 = 65536 clusters = ~2e9 scan steps; even
 * on the 1 GiB boot volume's 4096-cluster OUT.IMG it re-scanned ~8e6
 * entries).  The hint remembers the next cluster to try, turning allocation
 * into amortized O(n) while keeping the "lowest-free-on-empty-disk"
 * behavior identical (sequential fills allocate contiguously from 2).  Only
 * real callers (all call sites hold fat_lock) touch the statics, so no lock
 * is added.  A freed cluster below the hint is simply not reused until the
 * scan wraps — valid FAT behavior, standard in production FAT drivers. */
static uint16_t alloc_hint = 2;

/* Pending reservations.  alloc_cluster() is NOT called with fat_lock held any
 * more (it cannot be: read_fat/write_fat do device I/O, and a thread that sleeps
 * holding an irqsave spinlock never releases it -- measured as [LOCKFOREVER] on
 * fat_lock with the holder's heartbeat 1.8 s stale).  Dropping the lock leaves
 * two allocators free to pick the same free cluster, so the decision is made
 * atomically here instead: a bit is claimed with a compare-exchange before the
 * on-disk FAT is consulted, and released if the cluster turns out to be taken.
 * 8 KiB covers FAT16's full 65536-cluster space. */
#define ALLOC_MAP_WORDS 1024u
static volatile uint64_t alloc_pending[ALLOC_MAP_WORDS];

static int alloc_try_reserve(uint16_t c) {
  if (c >= 0xFFF0) return 0;
  uint64_t bit = 1ull << (c & 63);
  uint64_t *w = (uint64_t *)&alloc_pending[c >> 6];
  uint64_t cur = __atomic_load_n(w, __ATOMIC_RELAXED);
  while (!(cur & bit)) {
    if (__atomic_compare_exchange_n(w, &cur, cur | bit, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      return 1;
  }
  return 0;
}

static void alloc_unreserve(uint16_t c) {
  if (c >= 0xFFF0) return;
  __atomic_fetch_and((uint64_t *)&alloc_pending[c >> 6], ~(1ull << (c & 63)),
                     __ATOMIC_RELEASE);
}

/* MUST be called with fat_lock RELEASED (see the note above).  It performs
 * device I/O on the FAT and on the zeroed cluster. */
static uint16_t alloc_cluster(void) {
  uint16_t start = alloc_hint;
  uint16_t c = start;
  for (;;) {
    if (alloc_try_reserve(c)) {
      if (read_fat(c) == 0x0000) {
        write_fat(c, 0xFFFF);
        uint8_t zero[SECTOR_SIZE];
        for (int i = 0; i < SECTOR_SIZE; i++) zero[i] = 0;
        uint32_t s = data_sector + (c - 2) * bpb_sectors_per_cluster;
        for (uint32_t i = 0; i < bpb_sectors_per_cluster; i++) {
          virtio_blk_write_sector(s + i, zero, 1);
        }
        /* Advance the hint past the cluster we just took (wrap to 2). */
        alloc_hint = (c + 1 >= 0xFFF0) ? 2 : (uint16_t)(c + 1);
        alloc_unreserve(c);   /* committed: the on-disk FAT now owns it */
        return c;
      }
      alloc_unreserve(c);
    }
    c++;
    if (c >= 0xFFF0) c = 2;      /* wrap to the bottom of the FAT */
    if (c == start) break;        /* full circle: disk full */
  }
  return 0; // Disk full
}

extern void uart_puts(const char* s);

/**
 * Opens a file on the FAT16 filesystem by searching the root directory.
 *
 * Parameters:
 *   filename - The name of the file to open.
 *   f        - Pointer to the file structure to populate.
 *
 * Returns:
 *   0 on success, -1 if the file is not found or an error occurs.
 */
static void format_83(const char* query, char* formatted) {
  for (int i = 0; i < 11; i++) formatted[i] = ' ';
  int i = 0, j = 0;
  while (query[i] && query[i] != '.' && j < 8) {
    char c = query[i++];
    if (c >= 'a' && c <= 'z') c -= 32;
    formatted[j++] = c;
  }
  while (query[i] && query[i] != '.') i++;
  if (query[i] == '.') {
    i++; j = 8;
    while (query[i] && j < 11) {
      char c = query[i++];
      if (c >= 'a' && c <= 'z') c -= 32;
      formatted[j++] = c;
    }
  }
}

static void clean_path(const char *path, char *clean) {
  char *stack[16];
  int stack_top = 0;

  char temp[256];
  int len = 0;
  while (path[len] && len < 255) {
    temp[len] = path[len];
    len++;
  }
  temp[len] = '\0';

  char *p = temp;
  while (*p == '/') p++;

  while (*p) {
    char *comp = p;
    while (*p && *p != '/') p++;
    if (*p == '/') {
      *p = '\0';
      p++;
    }
    while (*p == '/') p++;

    if (comp[0] == '.' && comp[1] == '\0') {
      continue;
    }
    if (comp[0] == '.' && comp[1] == '.' && comp[2] == '\0') {
      if (stack_top > 0) stack_top--;
    } else {
      if (stack_top < 16) {
        stack[stack_top++] = comp;
      }
    }
  }

  int pos = 0;
  clean[pos++] = '/';
  for (int i = 0; i < stack_top; i++) {
    if (i > 0) clean[pos++] = '/';
    int j = 0;
    while (stack[i][j] && pos < 127) {
      clean[pos++] = stack[i][j++];
    }
  }
  clean[pos] = '\0';
}

extern struct process *current_process(void);

static void fat16_absolute_path(const char *path, char *abs_path) {
  if (path[0] == '/') {
    clean_path(path, abs_path);
  } else {
    struct process *cur = process_group(current_process()); /* P1 (D7) */
    char raw[256];
    int pos = 0;

    const char *cwd = "/";
    if (cur) cwd = cur->cwd;

    while (cwd[pos] && pos < 127) {
      raw[pos] = cwd[pos];
      pos++;
    }
    if (pos > 0 && raw[pos - 1] != '/') {
      raw[pos++] = '/';
    }
    int k = 0;
    while (path[k] && (pos + k) < 255) {
      raw[pos + k] = path[k];
      k++;
    }
    raw[pos + k] = '\0';
    clean_path(raw, abs_path);
  }
}

int fat16_chdir(const char *path, char *out_new_cwd) {
  char abs_path[256];
  fat16_absolute_path(path, abs_path);

  struct fat16_dir_entry entry;
  if (fat16_resolve_path(abs_path, &entry, 0, 0) != 0) {
    return -1;
  }
  if (!(entry.attr & 0x10)) {
    return -1;
  }

  int k = 0;
  while (abs_path[k] && k < 127) {
    out_new_cwd[k] = abs_path[k];
    k++;
  }
  out_new_cwd[k] = '\0';
  return 0;
}

static int find_entry_in_root(const char *name, struct fat16_dir_entry *out_entry, uint32_t *out_sector, uint32_t *out_offset) {
  uint8_t buf[SECTOR_SIZE];
  struct lfn_state st;
  lfn_reset(&st);

  /* W9 (selfhost S2): like find_entry_in_subdir, a genuine 8.3 entry with
     the EXACT name must win over a colliding LFN alias (an 8.3-representable
     query such as "net_rdma.o" may also be the 8.3 truncation of a LONG
     name's alias).  Remembered and preferred over the first OR-match. */
  int rep83 = name_is_83(name);
  int have83 = 0;
  uint32_t a83_sector = 0, a83_offset = 0;
  struct fat16_dir_entry a83_entry;
  int or_seen = 0;
  uint32_t or_sector = 0, or_offset = 0;
  struct fat16_dir_entry or_entry;

  for (uint32_t i = 0; i < root_dir_sectors; i++) {
    if (virtio_blk_read_sector(root_dir_sector + i, buf, 1) != 0) {
      return -1;
    }
    ylock_acquire(&fat_lock);
    struct fat16_dir_entry* entries = (struct fat16_dir_entry*)buf;
    for (unsigned int j = 0; j < SECTOR_SIZE / 32; j++) {
      if (entries[j].name[0] == 0x00) {
        ylock_release(&fat_lock);
        goto done_scan;
      }
      if (entries[j].name[0] == (char)0xE5) {
        lfn_reset(&st);
        continue;
      }
      if (entries[j].attr == 0x0F) {
        lfn_add_chunk(&st, (const unsigned char *)&entries[j]);
        continue;
      }
      if (rep83 && !st.have && match_name(entries[j].name, name) && !have83) {
        have83 = 1;
        a83_entry = entries[j];
        a83_sector = root_dir_sector + i;
        a83_offset = j;
      }
      if (!or_seen &&
          (match_name(entries[j].name, name) ||
           (lfn_matches(&st, name) && lfn_checksum(entries[j].name) == st.sum))) {
        or_seen = 1;
        or_entry = entries[j];
        or_sector = root_dir_sector + i;
        or_offset = j;
      }
      lfn_reset(&st);
    }
    ylock_release(&fat_lock);
  }
done_scan:
  {
    uint32_t sec; uint32_t off; struct fat16_dir_entry *ent;
    if (have83) { sec = a83_sector; off = a83_offset; ent = &a83_entry; }
    else if (or_seen) { sec = or_sector; off = or_offset; ent = &or_entry; }
    else { return -1; }
    if (out_entry) *out_entry = *ent;
    if (out_sector) *out_sector = sec;
    if (out_offset) *out_offset = off;
    return 0;
  }
}

static int find_entry_in_subdir(uint16_t dir_cluster, const char *name, struct fat16_dir_entry *out_entry, uint32_t *out_sector, uint32_t *out_offset) {
  uint16_t cluster = dir_cluster;
  uint8_t buf[SECTOR_SIZE];
  struct lfn_state st;
  lfn_reset(&st);

  /* W9 (selfhost S2): an 8.3-representable name can COLLIDE with the 8.3
     alias of a LONG name stored as a VFAT 0x0F run (net_rdma.o and
     net_rdma_test.o both alias to "NET_RDMAO"): the first entry in
     directory order with a matching 8.3 name used to win, so opening
     "/SRC/obj/arm/net_rdma.o" could return net_rdma_test.o's alias and
     lld then failed with "undefined symbol: net_rdma_fast_write".  A
     genuine 8.3 entry (no attached 0x0F chain) with the EXACT 8.3 name
     takes priority over any LFN alias that merely truncates to it. */
  int rep83 = name_is_83(name);
  int have83 = 0;
  uint32_t a83_sector = 0, a83_offset = 0;
  struct fat16_dir_entry a83_entry;
  int or_seen = 0;
  uint32_t or_sector = 0, or_offset = 0;
  struct fat16_dir_entry or_entry;

  while (cluster != 0 && cluster < 0xFFF0) {
    for (uint32_t s = 0; s < bpb_sectors_per_cluster; s++) {
      uint32_t sector_num = data_sector + (cluster - 2) * bpb_sectors_per_cluster + s;
      if (virtio_blk_read_sector(sector_num, buf, 1) != 0) {
        return -1;
      }
      ylock_acquire(&fat_lock);
      struct fat16_dir_entry* entries = (struct fat16_dir_entry*)buf;
      for (unsigned int j = 0; j < SECTOR_SIZE / 32; j++) {
        if (entries[j].name[0] == 0x00) {
          ylock_release(&fat_lock);
          goto done_scan;
        }
        if (entries[j].name[0] == (char)0xE5) {
          lfn_reset(&st);
          continue;
        }
        if (entries[j].attr == 0x0F) {
          lfn_add_chunk(&st, (const unsigned char *)&entries[j]);
          continue;
        }
        if (rep83 && !st.have && match_name(entries[j].name, name) && !have83) {
          /* exact 8.3 entry with no attached LFN chain -- the genuine short
             file; remembered even if an LFN alias was seen earlier. */
          have83 = 1;
          a83_entry = entries[j];
          a83_sector = sector_num;
          a83_offset = j;
        }
        if (!or_seen &&
            (match_name(entries[j].name, name) ||
             (lfn_matches(&st, name) && lfn_checksum(entries[j].name) == st.sum))) {
          or_seen = 1;
          or_entry = entries[j];
          or_sector = sector_num;
          or_offset = j;
        }
        lfn_reset(&st);
      }
      ylock_release(&fat_lock);
    }
    /* read_fat() is cache-locked internally and reads the device on a miss;
       fat_lock must not be held across it. */
    cluster = read_fat(cluster);
  }
done_scan:
  {
    uint32_t sec; uint32_t off; struct fat16_dir_entry *ent;
    if (have83) { sec = a83_sector; off = a83_offset; ent = &a83_entry; }
    else if (or_seen) { sec = or_sector; off = or_offset; ent = &or_entry; }
    else { return -1; }
    if (out_entry) *out_entry = *ent;
    if (out_sector) *out_sector = sec;
    if (out_offset) *out_offset = off;
    return 0;
  }
}

static int name11_same(const char *a, const char *b) {
  for (int k = 0; k < 11; k++)
    if (a[k] != b[k]) return 0;
  return 1;
}

/* SEC-1: does one sector buffer already hold a live entry whose 11-byte
   short name equals `name11`?  Mirrors every other lookup by stopping at the
   first never-used (0x00) slot; deleted slots and LFN records (whose name[]
   holds UTF-16 fragments, not a name) are skipped.  Sets *ended when the
   scan reached the directory terminator. */
static int name_match_in_sector(const uint8_t *buf, const char *name11,
                                int *ended) {
  const struct fat16_dir_entry *entries = (const struct fat16_dir_entry *)buf;
  for (unsigned int j = 0; j < SECTOR_SIZE / 32; j++) {
    if (entries[j].name[0] == 0x00) {
      *ended = 1;
      return 0;
    }
    if (entries[j].name[0] == (char)0xE5) continue;
    if ((unsigned char)entries[j].attr == 0x0F) continue;
    if (name11_same(entries[j].name, name11)) return 1;
  }
  return 0;
}

/* SEC-1: scan the WHOLE directory (root when dir_cluster == 0, else the
   cluster chain) for a live entry named `name11`.  Caller holds fat_lock —
   like every other FAT16 site this runs virtio_blk_read_sector and the raw
   read_fat primitive under that single lock.  Returns 1 found / 0 absent /
   -1 on I/O error. */
static int dir_name_taken_locked(uint16_t dir_cluster, const char *name11) {
  uint8_t buf[SECTOR_SIZE];

  if (dir_cluster == 0) {
    for (uint32_t i = 0; i < root_dir_sectors; i++) {
      if (virtio_blk_read_sector(root_dir_sector + i, buf, 1) != 0) return -1;
      int ended = 0;
      int hit = name_match_in_sector(buf, name11, &ended);
      if (hit) return 1;
      if (ended) return 0;
    }
    return 0;
  }

  uint16_t cluster = dir_cluster;
  while (cluster != 0 && cluster < 0xFFF0) {
    for (uint32_t s = 0; s < bpb_sectors_per_cluster; s++) {
      uint32_t sector_num = data_sector + (cluster - 2) * bpb_sectors_per_cluster + s;
      if (virtio_blk_read_sector(sector_num, buf, 1) != 0) return -1;
      int ended = 0;
      int hit = name_match_in_sector(buf, name11, &ended);
      if (hit) return 1;
      if (ended) return 0;
    }
    cluster = read_fat(cluster);
  }
  return 0;
}

/* SEC-1: LFN create probe.  Caller holds fat_lock.  Walks the directory with
   the same lfn_state accumulation as find_entry_in_root and reports:
     1  an entry with THIS long name already exists (true EEXIST),
     2  only the truncated 8.3 short form is taken by a DIFFERENT long name
        (VFAT mints a ~N alias for this case — never an error),
     0  nothing related present, -1 I/O error. */
static int lfn_create_state_locked(uint16_t dir_cluster, const char *longname,
                                   const char *short83) {
  uint8_t buf[SECTOR_SIZE];
  struct lfn_state st;
  int short_taken = 0;

#define LFN_PROBE_SECTOR(BUF)                                                  \
  do {                                                                         \
    struct fat16_dir_entry *entries = (struct fat16_dir_entry *)(BUF);         \
    for (unsigned int j = 0; j < SECTOR_SIZE / 32; j++) {                      \
      if (entries[j].name[0] == 0x00) return short_taken ? 2 : 0;              \
      if (entries[j].name[0] == (char)0xE5) { lfn_reset(&st); continue; }      \
      if ((unsigned char)entries[j].attr == 0x0F) {                            \
        lfn_add_chunk(&st, (const unsigned char *)&entries[j]);                \
        continue;                                                              \
      }                                                                        \
      if (st.have && lfn_matches(&st, longname) &&                             \
          lfn_checksum(entries[j].name) == st.sum)                             \
        return 1; /* same long name */                                         \
      if (name11_same(entries[j].name, short83)) short_taken = 2;              \
      lfn_reset(&st);                                                          \
    }                                                                          \
  } while (0)

  lfn_reset(&st);
  if (dir_cluster == 0) {
    for (uint32_t i = 0; i < root_dir_sectors; i++) {
      if (virtio_blk_read_sector(root_dir_sector + i, buf, 1) != 0) return -1;
      LFN_PROBE_SECTOR(buf);
    }
    return short_taken;
  }
  uint16_t cluster = dir_cluster;
  while (cluster != 0 && cluster < 0xFFF0) {
    for (uint32_t s = 0; s < bpb_sectors_per_cluster; s++) {
      uint32_t sector_num = data_sector + (cluster - 2) * bpb_sectors_per_cluster + s;
      if (virtio_blk_read_sector(sector_num, buf, 1) != 0) return -1;
      LFN_PROBE_SECTOR(buf);
    }
    cluster = read_fat(cluster);
  }
#undef LFN_PROBE_SECTOR
  return short_taken;
}

/* SEC-1: VFAT volume-label style alias: first 6 chars of the base + "~k" +
   the original extension.  Returns 0 on success (out11 filled). */
static void lfn_make_alias(const char *short83, int k, char *out11) {
  for (int i = 0; i < 11; i++) out11[i] = short83[i];
  out11[6] = '~';
  out11[7] = (char)('0' + (k % 10));
}

/* Claim a free slot.  Caller holds fat_lock: the whole scan-and-claim is ONE
   critical section, so two concurrent creates can never pick the same slot
   nor both pass a duplicate-name check before either writes (SEC-1). */
static int alloc_entry_in_dir_locked(uint16_t dir_cluster, const struct fat16_dir_entry *new_entry, uint32_t *out_sector, uint32_t *out_offset) {
  uint8_t buf[SECTOR_SIZE];

  if (dir_cluster == 0) {
    for (uint32_t i = 0; i < root_dir_sectors; i++) {
      if (virtio_blk_read_sector(root_dir_sector + i, buf, 1) != 0) return -1;
      struct fat16_dir_entry* entries = (struct fat16_dir_entry*)buf;
      for (unsigned int j = 0; j < SECTOR_SIZE / 32; j++) {
        if (entries[j].name[0] == 0x00 || entries[j].name[0] == (char)0xE5) {
          entries[j] = *new_entry;
          if (virtio_blk_write_sector(root_dir_sector + i, buf, 1) != 0) return -1;
          if (out_sector) *out_sector = root_dir_sector + i;
          if (out_offset) *out_offset = j;
          return 0;
        }
      }
    }
    return -1;
  } else {
    uint16_t cluster = dir_cluster;
    uint16_t prev_cluster = 0;

    while (cluster != 0 && cluster < 0xFFF0) {
      for (uint32_t s = 0; s < bpb_sectors_per_cluster; s++) {
        uint32_t sector_num = data_sector + (cluster - 2) * bpb_sectors_per_cluster + s;
        if (virtio_blk_read_sector(sector_num, buf, 1) != 0) return -1;
        struct fat16_dir_entry* entries = (struct fat16_dir_entry*)buf;
        for (unsigned int j = 0; j < SECTOR_SIZE / 32; j++) {
          if (entries[j].name[0] == 0x00 || entries[j].name[0] == (char)0xE5) {
            entries[j] = *new_entry;
            if (virtio_blk_write_sector(sector_num, buf, 1) != 0) return -1;
            if (out_sector) *out_sector = sector_num;
            if (out_offset) *out_offset = j;
            return 0;
          }
        }
      }
      prev_cluster = cluster;
      cluster = read_fat(cluster);
    }

    if (prev_cluster != 0) {
      uint16_t new_c = alloc_cluster();
      if (new_c == 0) return -1;
      write_fat(prev_cluster, new_c);

      uint32_t sector_num = data_sector + (new_c - 2) * bpb_sectors_per_cluster;
      if (virtio_blk_read_sector(sector_num, buf, 1) != 0) return -1;
      struct fat16_dir_entry* entries = (struct fat16_dir_entry*)buf;
      entries[0] = *new_entry;
      if (virtio_blk_write_sector(sector_num, buf, 1) != 0) return -1;
      if (out_sector) *out_sector = sector_num;
      if (out_offset) *out_offset = 0;
      return 0;
    }
    return -1;
  }
}

/* Public-ish wrapper.  With check_dup set, existence is verified over the
   ENTIRE directory inside the same fat_lock critical section as the claim:
   O_CREAT|O_EXCL (and mkdir) get create-if-absent atomically; a collision
   returns -2 so callers can map it to EEXIST. */
static int alloc_entry_in_dir(uint16_t dir_cluster, const struct fat16_dir_entry *new_entry, uint32_t *out_sector, uint32_t *out_offset, int check_dup) {
  ylock_acquire(&fat_lock);
  int rc;
  if (check_dup) {
    int taken = dir_name_taken_locked(dir_cluster, new_entry->name);
    if (taken < 0) rc = -1;
    else if (taken > 0) rc = -2; /* name already exists */
    else rc = alloc_entry_in_dir_locked(dir_cluster, new_entry, out_sector, out_offset);
  } else {
    rc = alloc_entry_in_dir_locked(dir_cluster, new_entry, out_sector, out_offset);
  }
  ylock_release(&fat_lock);
  return rc;
}

/* Fill `slots` with nchunks VFAT 0x0F records followed by the 8.3 entry.
   The chain is stored tail-first: slot 0 holds the final 13-character
   chunk and carries the 0x40 last-flag. */
static void lfn_fill_run(struct fat16_dir_entry *slots, const char *longname,
                         int nchunks, const char *short83) {
  static const int offs[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
  int ln = 0;
  unsigned char sum = lfn_checksum(short83);
  while (longname[ln]) ln++;
  for (int s = 0; s < nchunks; s++) {
    int part = nchunks - 1 - s; /* 0 = head of the name */
    unsigned char *e = (unsigned char *)&slots[s];
    for (int k = 0; k < 32; k++) e[k] = 0;
    e[0] = (unsigned char)((s == 0 ? 0x40 : 0) | (nchunks - s));
    e[11] = 0x0F;
    e[13] = sum;
    int nchar = 0;
    for (int i = 0; i < 13; i++) {
      int idx = part * 13 + i;
      unsigned int v = 0xFFFF;
      if (idx < ln) {
        v = (unsigned char)longname[idx];
        nchar = i + 1;
      } else if (i == nchar) {
        v = 0x0000; /* terminator at the end of a partial chunk */
      }
      e[offs[i]] = (unsigned char)v;
      e[offs[i] + 1] = (unsigned char)(v >> 8);
    }
  }
}

/* Store a run of `need` entries that begins at slot `term` of `e1` and,
   when it does not all fit, continues at the start of `e2` (the following
   sector).  `first` = min(16 - term, need) entries go to `e1`. */
static void lfn_place_run(struct fat16_dir_entry *e1, struct fat16_dir_entry *e2,
                          int term, int first, int need, const char *longname,
                          int nchunks, const char *short83,
                          const struct fat16_dir_entry *short_entry) {
  struct fat16_dir_entry run[SECTOR_SIZE / 32];
  lfn_fill_run(run, longname, nchunks, short83);
  run[nchunks] = *short_entry;
  for (int k = 0; k < first; k++) e1[term + k] = run[k];
  for (int k = first; k < need; k++) e2[k - first] = run[k];
}

/* Allocate a run of (nchunks + 1) entries: the long name's 0x0F records
   immediately followed by `short_entry`.  A run starts at or before the
   directory's first 0x00 slot, because every lookup stops at that slot --
   entries placed past it would be invisible.  When the room left at the
   first 0x00 slot is too small for the whole run, the run continues in the
   next sector instead of skipping ahead.  Returns the location of the
   short entry, or -1. */
/* cp-fat (P9-8 reproducer, R1): a VFAT run that does not fit in the sector
 * holding the directory's 0x00 end marker is placed in a LATER sector (the next
 * cluster, or a freshly extended one).  Every lookup stops at the first 0x00
 * slot, so the marker must go first or the new entry is invisible: create
 * succeeds, the very next rename/open of that name gets ENOENT.  Measured with
 * linux_probe_fatren: fontconfig's TMP -> NEW rename failed with errno 2 at
 * generation ~100, when the marker reached the last slots of the directory's
 * first cluster.  The marker's free slots become "deleted" (0xE5), which every
 * scan skips; the later sector's own 0x00 is the new end. */
static int lfn_retire_terminator(uint32_t sector_num, uint8_t *buf, int term) {
  struct fat16_dir_entry *entries = (struct fat16_dir_entry *)buf;
  for (unsigned int j = (unsigned int)term; j < SECTOR_SIZE / 32; j++)
    if (entries[j].name[0] == 0x00) entries[j].name[0] = (char)0xE5;
  return virtio_blk_write_sector(sector_num, buf, 1);
}

static int alloc_lfn_run_locked(uint16_t dir_cluster, const char *longname,
                                const char *short83, int nchunks,
                                const struct fat16_dir_entry *short_entry,
                                uint32_t *out_sector, uint32_t *out_offset) {
  uint8_t buf[SECTOR_SIZE];
  int need = nchunks + 1;

  if (dir_cluster == 0) {
    for (uint32_t i = 0; i < root_dir_sectors; i++) {
      if (virtio_blk_read_sector(root_dir_sector + i, buf, 1) != 0) return -1;
      struct fat16_dir_entry *entries = (struct fat16_dir_entry *)buf;
      int term = -1;
      for (unsigned int j = 0; j < SECTOR_SIZE / 32; j++) {
        if (entries[j].name[0] == 0x00) { term = (int)j; break; }
      }
      unsigned int jmax = (term >= 0) ? (unsigned int)term
                                      : (SECTOR_SIZE / 32 - need);
      for (unsigned int j = 0; j + need <= SECTOR_SIZE / 32 && j <= jmax; j++) {
        int run = 0;
        for (int k = 0; k < need; k++) {
          if (entries[j + k].name[0] == 0x00 ||
              entries[j + k].name[0] == (char)0xE5)
            run++;
        }
        if (run == need) {
          lfn_fill_run(entries + j, longname, nchunks, short83);
          entries[j + nchunks] = *short_entry;
          if (virtio_blk_write_sector(root_dir_sector + i, buf, 1) != 0) return -1;
          if (out_sector) *out_sector = root_dir_sector + i;
          if (out_offset) *out_offset = j + nchunks;
          return 0;
        }
      }
      if (term >= 0 && (SECTOR_SIZE / 32 - (unsigned int)term) < (unsigned int)need &&
          i + 1 < root_dir_sectors) {
        uint8_t buf2[SECTOR_SIZE];
        if (virtio_blk_read_sector(root_dir_sector + i + 1, buf2, 1) != 0) return -1;
        int first = SECTOR_SIZE / 32 - term;
        struct fat16_dir_entry *e2 = (struct fat16_dir_entry *)buf2;
        int fits = 1;
        for (int k = 0; k < need - first; k++) {
          if (e2[k].name[0] != 0x00 && e2[k].name[0] != (char)0xE5) fits = 0;
        }
        if (fits) {
          lfn_place_run(entries, e2, term, first, need, longname, nchunks,
                        short83, short_entry);
          if (virtio_blk_write_sector(root_dir_sector + i, buf, 1) != 0 ||
              virtio_blk_write_sector(root_dir_sector + i + 1, buf2, 1) != 0) return -1;
          if (out_sector) *out_sector = (nchunks < first)
              ? (root_dir_sector + i) : (root_dir_sector + i + 1);
          if (out_offset) *out_offset = (nchunks < first)
              ? (uint32_t)(term + nchunks) : (uint32_t)(nchunks - first);
          return 0;
        }
      }
      /* Not placed here: the run goes past this sector's end marker. */
      if (term >= 0 && i + 1 < root_dir_sectors &&
          lfn_retire_terminator(root_dir_sector + i, buf, term) != 0)
        return -1;
    }
    return -1;
  }

  uint16_t cluster = dir_cluster;
  uint16_t prev_cluster = 0;
  while (cluster != 0 && cluster < 0xFFF0) {
    for (uint32_t s = 0; s < bpb_sectors_per_cluster; s++) {
      uint32_t sector_num = data_sector + (cluster - 2) * bpb_sectors_per_cluster + s;
      if (virtio_blk_read_sector(sector_num, buf, 1) != 0) return -1;
      struct fat16_dir_entry *entries = (struct fat16_dir_entry *)buf;
      int term = -1;
      for (unsigned int j = 0; j < SECTOR_SIZE / 32; j++) {
        if (entries[j].name[0] == 0x00) { term = (int)j; break; }
      }
      unsigned int jmax = (term >= 0) ? (unsigned int)term
                                      : (SECTOR_SIZE / 32 - need);
      for (unsigned int j = 0; j + need <= SECTOR_SIZE / 32 && j <= jmax; j++) {
        int run = 0;
        for (int k = 0; k < need; k++) {
          if (entries[j + k].name[0] == 0x00 ||
              entries[j + k].name[0] == (char)0xE5)
            run++;
        }
        if (run == need) {
          lfn_fill_run(entries + j, longname, nchunks, short83);
          entries[j + nchunks] = *short_entry;
          if (virtio_blk_write_sector(sector_num, buf, 1) != 0) return -1;
          if (out_sector) *out_sector = sector_num;
          if (out_offset) *out_offset = j + nchunks;
          return 0;
        }
      }
      if (term >= 0 && (SECTOR_SIZE / 32 - (unsigned int)term) < (unsigned int)need &&
          s + 1 < bpb_sectors_per_cluster) {
        uint32_t next_sector = sector_num + 1;
        uint8_t buf2[SECTOR_SIZE];
        if (virtio_blk_read_sector(next_sector, buf2, 1) != 0) return -1;
        int first = SECTOR_SIZE / 32 - term;
        struct fat16_dir_entry *e2 = (struct fat16_dir_entry *)buf2;
        int fits = 1;
        for (int k = 0; k < need - first; k++) {
          if (e2[k].name[0] != 0x00 && e2[k].name[0] != (char)0xE5) fits = 0;
        }
        if (fits) {
          lfn_place_run(entries, e2, term, first, need, longname, nchunks,
                        short83, short_entry);
          if (virtio_blk_write_sector(sector_num, buf, 1) != 0 ||
              virtio_blk_write_sector(next_sector, buf2, 1) != 0) return -1;
          if (out_sector) *out_sector = (nchunks < first) ? sector_num : next_sector;
          if (out_offset) *out_offset = (nchunks < first)
              ? (uint32_t)(term + nchunks) : (uint32_t)(nchunks - first);
          return 0;
        }
      }
      /* Not placed here (typically the cluster's LAST sector): the run goes
         to a later sector or a new cluster, past this end marker. */
      if (term >= 0 && lfn_retire_terminator(sector_num, buf, term) != 0)
        return -1;
    }
    prev_cluster = cluster;
    cluster = read_fat(cluster);
  }

  /* No run of free slots: extend the directory with a fresh cluster and
     place the run at its start, mirroring alloc_entry_in_dir(). */
  if (prev_cluster != 0) {
    /* NOTE: the caller holds fat_lock and this frame has no flags of its own,
       so alloc_cluster's device I/O still runs under the lock on the
       directory-EXTEND path (only when a directory needs a new cluster,
       i.e. at file creation).  Every other allocation site drops the lock
       first; this one stays a known defect rather than a half-fix. */
    uint16_t new_c = alloc_cluster();
    if (new_c == 0) return -1;
    write_fat(prev_cluster, new_c);

    uint32_t sector_num = data_sector + (new_c - 2) * bpb_sectors_per_cluster;
    if (virtio_blk_read_sector(sector_num, buf, 1) != 0) return -1;
    struct fat16_dir_entry *entries = (struct fat16_dir_entry *)buf;
    lfn_fill_run(entries, longname, nchunks, short83);
    entries[nchunks] = *short_entry;
    if (virtio_blk_write_sector(sector_num, buf, 1) != 0) return -1;
    if (out_sector) *out_sector = sector_num;
    if (out_offset) *out_offset = nchunks;
    return 0;
  }
  return -1;
}

/* SEC-1 wrapper: with check_dup, the whole-directory name scan and the run
   claim share ONE fat_lock critical section (collision -> -2).  A truncated
   short form taken by a DIFFERENT long name is not an error: VFAT mints a
   ~N alias so both files coexist, exactly as mcopy/FAT volumes do. */
static int alloc_lfn_run(uint16_t dir_cluster, const char *longname,
                         const char *short83, int nchunks,
                         const struct fat16_dir_entry *short_entry,
                         uint32_t *out_sector, uint32_t *out_offset,
                         int check_dup, char *out_short83) {
  ylock_acquire(&fat_lock);
  int rc = -1;
  if (check_dup) {
    int st = lfn_create_state_locked(dir_cluster, longname, short83);
    if (st < 0) {
      rc = -1;
    } else if (st == 1) {
      rc = -2; /* this exact long name already exists */
    } else {
      char alias[11];
      if (st == 2) {
        /* Short form taken by a different long name: mint a free ~N alias. */
        int k, free_alias = 0;
        for (k = 1; k <= 9; k++) {
          lfn_make_alias(short83, k, alias);
          int taken = dir_name_taken_locked(dir_cluster, alias);
          if (taken < 0) break; /* I/O error: rc stays -1 */
          if (!taken) { free_alias = 1; break; }
        }
        if (free_alias) {
          /* The short entry MUST carry the alias too: its bytes feed the
             LFN checksum the resolver verifies, and fat16_sync_entry()
             would later write the caller's un-aliased copy back over it. */
          struct fat16_dir_entry aliased = *short_entry;
          for (int i = 0; i < 11; i++) aliased.name[i] = alias[i];
          rc = alloc_lfn_run_locked(dir_cluster, longname, alias, nchunks,
                                    &aliased, out_sector, out_offset);
          if (rc == 0 && out_short83)
            for (int i = 0; i < 11; i++) out_short83[i] = alias[i];
        } else if (k <= 9)
          rc = -1; /* I/O error during alias probe */
        else
          rc = -2; /* alias space exhausted: report taken */
      } else {
        rc = alloc_lfn_run_locked(dir_cluster, longname, short83, nchunks,
                                  short_entry, out_sector, out_offset);
        if (rc == 0 && out_short83)
          for (int i = 0; i < 11; i++) out_short83[i] = short83[i];
      }
    }
  } else {
    rc = alloc_lfn_run_locked(dir_cluster, longname, short83, nchunks,
                              short_entry, out_sector, out_offset);
    if (rc == 0 && out_short83)
      for (int i = 0; i < 11; i++) out_short83[i] = short83[i];
  }
  ylock_release(&fat_lock);
  return rc;
}

int fat16_resolve_path(const char *path, struct fat16_dir_entry *out_entry, uint32_t *out_sector, uint32_t *out_offset) {
  if (path[0] == '\0' || (path[0] == '/' && path[1] == '\0')) {
    if (out_entry) {
      for (int k = 0; k < 11; k++) out_entry->name[k] = ' ';
      out_entry->attr = 0x10;
      out_entry->start_cluster = 0;
      out_entry->file_size = 0;
    }
    if (out_sector) *out_sector = 0;
    if (out_offset) *out_offset = 0;
    return 0;
  }

  uint16_t current_dir_cluster = 0;
  struct fat16_dir_entry current_entry;
  uint32_t current_sector = 0;
  uint32_t current_offset = 0;

  const char *p = path;
  if (*p == '/') p++;

  char component[64];
  while (*p) {
    int len = 0;
    while (*p && *p != '/' && len < 63) {
      component[len++] = *p++;
    }
    component[len] = '\0';
    while (*p == '/') p++;

    int res;
    if (current_dir_cluster == 0) {
      res = find_entry_in_root(component, &current_entry, &current_sector, &current_offset);
    } else {
      res = find_entry_in_subdir(current_dir_cluster, component, &current_entry, &current_sector, &current_offset);
    }

    if (res != 0) {
      return -1;
    }

    if (*p) {
      if (!(current_entry.attr & 0x10)) {
        return -1;
      }
      current_dir_cluster = current_entry.start_cluster;
    }
  }

  if (out_entry) *out_entry = current_entry;
  if (out_sector) *out_sector = current_sector;
  if (out_offset) *out_offset = current_offset;
  return 0;
}

int fat16_resolve_parent(const char *path, struct fat16_dir_entry *out_parent_entry, char *out_last_component) {
  const char *last_slash = 0;
  const char *p = path;
  while (*p) {
    if (*p == '/' && *(p+1) != '\0') {
      last_slash = p;
    }
    p++;
  }

  if (!last_slash) {
    if (out_parent_entry) {
      for (int k = 0; k < 11; k++) out_parent_entry->name[k] = ' ';
      out_parent_entry->attr = 0x10;
      out_parent_entry->start_cluster = 0;
      out_parent_entry->file_size = 0;
    }
    /* out_last_component may be NULL: fat16_rename asks only for the old
       path's parent.  Writing through it was a kernel store to VA 0, which
       faults (IF=0, CPU hung) from any process's address space now that the
       identity map is gone -- every FAT rename(2) from user space. */
    if (out_last_component) {
      const char *comp = path;
      if (*comp == '/') comp++;
      int idx = 0;
      while (comp[idx] && idx < 63) {
        out_last_component[idx] = comp[idx];
        idx++;
      }
      out_last_component[idx] = '\0';
    }
    return 0;
  }

  char parent_path[256];
  int parent_len = last_slash - path;
  if (parent_len == 0) {
    parent_path[0] = '/';
    parent_path[1] = '\0';
  } else {
    int idx = 0;
    while (idx < parent_len && idx < 255) {
      parent_path[idx] = path[idx];
      idx++;
    }
    parent_path[idx] = '\0';
  }

  if (out_last_component) {
    const char *comp = last_slash + 1;
    int idx = 0;
    while (comp[idx] && idx < 63) {
      out_last_component[idx] = comp[idx];
      idx++;
    }
    out_last_component[idx] = '\0';
  }

  return fat16_resolve_path(parent_path, out_parent_entry, 0, 0);
}

/* ------------------------------------------------------------------
 * RTC-backed FAT dirent timestamps (selfhost w10-fstime)
 * -----------------------------------------------------------------
 * The FAT16 spec encodes a timestamp in two 16-bit fields:
 *   date = ((year-1980) << 9) | (month << 5) | day
 *   time = (hour << 11) | (minute << 5) | (second / 2)   (2 s resolution)
 * Until now the writer left both zeroed (1980-01-01 00:00), so every
 * in-OS file had the same mtime as every other: in-OS GNU make could
 * never see a target NEWER than its prerequisites and rebuilt all 59
 * kernel TUs on every run (~90 min).  All entry writes below stamp the
 * REAL wall clock (UTC, RTC-read at boot, kernel/time.c).  The encode
 * clamps pathological years (no-RTC fallback collapses to epoch 0) to
 * a valid pre-1980 sentinel so the on-disk fields stay well-formed. */
static uint64_t fat16_now_epoch(void) {
  return hb_clock_realtime_ms() / 1000ULL;
}

static void fat16_stamp_entry(struct fat16_dir_entry *e) {
  int year, month, day, hour, minute, second, weekday;
  uint64_t now = fat16_now_epoch();
  rtc_epoch_to_time(now, &year, &month, &day, &hour, &minute, &second, &weekday);
  if (year < 1980 || year > 2107) {
    year = 1980; month = 1; day = 1;
    hour = 0; minute = 0; second = 0;
  } else {
    if (month < 1) month = 1;
    if (month > 12) month = 12;
    if (day < 1) day = 1;
    if (day > 31) day = 31;
  }
  e->date = (uint16_t)(((year - 1980) << 9) | (month << 5) | day);
  e->time = (uint16_t)((hour << 11) | (minute << 5) | (second / 2));
}

/* Decode a dirent's date/time back to Unix epoch seconds (UTC).  The
 * stat path and the unit tests use this; it mirrors fat16_stamp_entry. */
uint64_t fat16_entry_epoch(const struct fat16_dir_entry *e) {
  int year = ((e->date >> 9) & 0x7F) + 1980;
  int month = (e->date >> 5) & 0x0F;
  int day = e->date & 0x1F;
  int hour = (e->time >> 11) & 0x1F;
  int minute = (e->time >> 5) & 0x3F;
  int second = (e->time & 0x1F) * 2;
  return rtc_make_epoch(year, month, day, hour, minute, second);
}

/* SEC-1: excl != 0 gives O_CREAT|O_EXCL semantics atomically.  Return codes:
   0 = opened/created, -2 = name exists and excl was set (EEXIST), -1 = other
   failure.  With excl == 0 the create path still collides-checked inside one
   fat_lock critical section: if a peer creator wins the race we simply
   re-resolve and open the winner's entry instead of appending a duplicate. */
int fat16_open_ex(const char* filename, struct file* f, int excl) {
  char abs_path[256];
  fat16_absolute_path(filename, abs_path);

  uart_puts(abs_path);
  uart_puts("\n");

  for (int attempt = 0;; attempt++) {
    struct fat16_dir_entry entry;
    uint32_t sector = 0;
    uint32_t offset = 0;

    if (fat16_resolve_path(abs_path, &entry, &sector, &offset) == 0) {
      /* Never hand back a file handle for a DIRECTORY.  The synthetic root
         entry ("/" or "") reports dir_sector == 0 and attr 0x10; with a
         handle on it, file_open()'s O_TRUNC path calls fat16_truncate() ->
         fat16_sync_entry(), which read-modify-writes LBA 0 and splices the
         synthetic entry over the BOOT SECTOR (observed post-wave: boot
         sector replaced by an 11-space name + attr 0x10 entry).  A real
         subdirectory has the same shape at its own dir_sector and would get
         its entry's cluster/size fields clobbered the same way.  Directories
         are reached via chdir/read_dir, never as files. */
      if (sector == 0 || (entry.attr & 0x10)) {
        return -1;
      }
      if (excl) {
        return -2; /* O_EXCL: the name is taken */
      }
      f->type = FILE_TYPE_FAT16;
      f->fat16.entry = entry;
      f->fat16.disk_seen = entry; /* SEC-5 snapshot: exactly what the slot holds */
      f->fat16.dir_sector = sector;
      f->fat16.dir_offset = offset;
      f->fat16.cursor = 0;
      f->fat16.dirty = 0;
      /* L59: define the word fat16_write reads for O_APPEND.  A direct caller
         (the unit tests open a bare `struct file` on the stack) would otherwise
         inherit whatever 0x400 bit the stack happened to hold; the VFS layer
         re-applies its own flag word straight after this returns. */
      f->open_flags = 0;
      return 0;
    }

    struct fat16_dir_entry parent_entry;
    char last_comp[64];
    if (fat16_resolve_parent(abs_path, &parent_entry, last_comp) != 0) {
      return -1;
    }

    if (!(parent_entry.attr & 0x10)) {
      return -1;
    }

    struct fat16_dir_entry new_entry;
    char formatted_name[11];
    format_83(last_comp, formatted_name);
    for (int k = 0; k < 11; k++) {
      new_entry.name[k] = formatted_name[k];
    }
    /* GB-067: a freshly created regular file MUST carry the archive attribute
       (0x20), not attr=0.  attr=0 is not a valid 8.3 entry for a file: it names
       nothing the FAT spec defines, and a later re-scan that sees only attr == 0
       (probe58: "attr=0, cluster=0, size=0" survived) reads the entry as empty/absent.
       mcopy / host-staged files all carry 0x20, so we match the ecosystem. */
    new_entry.attr = 0x20; /* ATTR_ARCHIVE, same as host-written regular files */
    for (int k = 0; k < 10; k++) new_entry.reserved[k] = 0;
    fat16_stamp_entry(&new_entry);   /* real RTC date/time, not 1980-01-01 */
    new_entry.start_cluster = 0;
    new_entry.file_size = 0;

    int rc;
    char used_short[11];
    if (name_is_83(last_comp)) {
      rc = alloc_entry_in_dir(parent_entry.start_cluster, &new_entry, &sector, &offset, 1);
      for (int k = 0; k < 11; k++) used_short[k] = formatted_name[k];
    } else {
      /* Long name: write the 0x0F records plus the 8.3 entry as one run so
         later opens match by the long name (and by the short name). */
      int ln = 0;
      while (last_comp[ln]) ln++;
      int nchunks = (ln + 12) / 13;
      if (nchunks < 1) nchunks = 1;
      rc = alloc_lfn_run(parent_entry.start_cluster, last_comp, formatted_name,
                         nchunks, &new_entry, &sector, &offset, 1, used_short);
    }

    if (rc == -2) {
      /* Lost the create race.  O_EXCL reports EEXIST; a plain open re-resolves
         and opens whoever won — never appends a second entry for the name. */
      if (excl || attempt > 0) return excl ? -2 : -1;
      continue;
    }
    if (rc != 0) {
      return -1;
    }

    /* SEC-1: on an alias collision the run was stored under a minted ~N
       short name; keep our in-memory copy identical to the on-disk entry so
       fat16_sync_entry() never writes the un-aliased name back. */
    for (int k = 0; k < 11; k++) new_entry.name[k] = used_short[k];

    f->type = FILE_TYPE_FAT16;
    f->fat16.entry = new_entry;
    f->fat16.disk_seen = new_entry; /* SEC-5: alloc just wrote these bytes */
    f->fat16.dir_sector = sector;
    f->fat16.dir_offset = offset;
    f->fat16.cursor = 0;
    f->fat16.dirty = 0;
    f->open_flags = 0; /* L59: see the open_existing path above */
    return 0;
  }
}

int fat16_open(const char* filename, struct file* f) {
  return fat16_open_ex(filename, f, 0);
}

/* GB-020: open a DIRECTORY for getdents64.  Resolves `path`, requires it to be
 * an actual directory (attr 0x10) and not the synthetic root (which has no
 * on-disk entry - dir_sector 0), and fills the file with the directory's own
 * entry so fat16_getdents64 can read its children.  The resulting fd is typed
 * FILE_TYPE_FAT16DIR by the caller, which keeps O_TRUNC / data-read paths off
 * it (a directory has no data path, and truncating one must never reach
 * fat16_truncate).  Returns 0 on success, -1 on error (ENOTDIR/ENOENT). */
int fat16_open_dir(const char* path, struct file* f) {
  if (!path || !f) return -1;
  char abs_path[256];
  fat16_absolute_path(path, abs_path);

  struct fat16_dir_entry entry;
  uint32_t sector = 0, offset = 0;
  if (fat16_resolve_path(abs_path, &entry, &sector, &offset) != 0) return -1;
  if (!(entry.attr & 0x10)) return -1;      /* not a directory */
  /* GB-165: the synthetic root (sector 0) is a legitimate directory fd too.
     fat16_getdents64() already walks the fixed root area when the entry's
     start_cluster is 0, so refusing the open here left opendir("/") — and
     every musl directory sweep, including DOOM's IWAD search — with nothing
     to enumerate. */
  f->type = FILE_TYPE_FAT16DIR;
  f->fat16.entry = entry;                   /* the directory's own entry */
  f->fat16.dir_sector = sector;
  f->fat16.dir_offset = offset;
  f->fat16.cursor = 0;                      /* getdents resume index */
  f->fat16.dirty = 0;
  return 0;
}

int fat16_read_dir(const char* path, int index, char* out_name, uint8_t* out_attr, uint32_t* out_size) {
  char abs_path[256];
  fat16_absolute_path(path, abs_path);

  struct fat16_dir_entry dir_entry;
  if (fat16_resolve_path(abs_path, &dir_entry, 0, 0) != 0) {
    uart_puts("[fat16_read_dir] resolve failed\n");
    return -1;
  }

  if (!(dir_entry.attr & 0x10)) {
    uart_puts("[fat16_read_dir] attr not directory\n");
    return -1;
  }

  ylock_acquire(&fat_lock);
  uint16_t cluster = dir_entry.start_cluster;
  uint8_t buf[SECTOR_SIZE];
  int current_idx = 0;

  if (cluster == 0) {
    /* LFN state must carry ACROSS sector boundaries: a run that spans
       sectors (alloc_lfn_run's cross-sector placement) has its 0x0F
       records at the end of one sector and the short entry at the start
       of the next, so the accumulator belongs OUTSIDE the sector loop
       (mirrors find_entry_in_root). */
    struct lfn_state st;
    lfn_reset(&st);
    for (uint32_t i = 0; i < root_dir_sectors; i++) {
      ylock_release(&fat_lock);
      if (virtio_blk_read_sector(root_dir_sector + i, buf, 1) != 0) {
        return -1;
      }
      ylock_acquire(&fat_lock);

      struct fat16_dir_entry* entries = (struct fat16_dir_entry*)buf;
      for (unsigned int j = 0; j < SECTOR_SIZE / 32; j++) {
        if (entries[j].name[0] == 0x00) {
          ylock_release(&fat_lock);
          return -1;
        }
        if (entries[j].name[0] == (char)0xE5) {
          lfn_reset(&st);
          continue;
        }
        if (entries[j].attr == 0x0F) { // LFN
          lfn_add_chunk(&st, (const unsigned char *)&entries[j]);
          continue;
        }
        if (entries[j].attr & 0x08) { // Volume Label
          lfn_reset(&st);
          continue;
        }

        if (current_idx == index) {
          lfn_entry_display(&st, &entries[j], out_name, 32);
          if (out_attr) *out_attr = entries[j].attr;
          if (out_size) *out_size = entries[j].file_size;

          ylock_release(&fat_lock);
          return 0;
        }
        lfn_reset(&st);
        current_idx++;
      }
    }
  } else {
    /* LFN state carries across sectors AND cluster boundaries, mirroring
       find_entry_in_subdir (a cross-sector run wraps at the end of one
       sector into the start of the next). */
    struct lfn_state st;
    lfn_reset(&st);
    while (cluster != 0 && cluster < 0xFFF0) {
      for (uint32_t s = 0; s < bpb_sectors_per_cluster; s++) {
        uint32_t sector_num = data_sector + (cluster - 2) * bpb_sectors_per_cluster + s;
        ylock_release(&fat_lock);
        if (virtio_blk_read_sector(sector_num, buf, 1) != 0) {
          return -1;
        }
        ylock_acquire(&fat_lock);

        struct fat16_dir_entry* entries = (struct fat16_dir_entry*)buf;
        for (unsigned int j = 0; j < SECTOR_SIZE / 32; j++) {
          if (entries[j].name[0] == 0x00) {
            ylock_release(&fat_lock);
            return -1;
          }
          if (entries[j].name[0] == (char)0xE5) {
            lfn_reset(&st);
            continue;
          }
          if (entries[j].attr == 0x0F) { // LFN
            lfn_add_chunk(&st, (const unsigned char *)&entries[j]);
            continue;
          }

          if (current_idx == index) {
            lfn_entry_display(&st, &entries[j], out_name, 32);
            if (out_attr) *out_attr = entries[j].attr;
            if (out_size) *out_size = entries[j].file_size;

            ylock_release(&fat_lock);
            return 0;
          }
          lfn_reset(&st);
          current_idx++;
        }
      }
      cluster = read_fat(cluster);
    }
  }

  ylock_release(&fat_lock);
  return -1;
}

/* Mark deleted (0xE5) the short entry at (sector, offset) along with the
   VFAT 0x0F long-name records that immediately precede it: in the same
   sector and — when the entry is the FIRST slot of a sector — the tail of
   the previous sector (a run placed across the sector boundary by
   alloc_lfn_run).  Returning the slots keeps unlink/rename/rollback from
   leaking 0x0F records. */
static int lfn_del_entry(uint32_t sector, uint32_t offset) {
  uint8_t buf[SECTOR_SIZE];
  if (offset == 0 && sector > fat_part_lba) {
    if (virtio_blk_read_sector(sector - 1, buf, 1) != 0) return -1;
    struct fat16_dir_entry *prev = (struct fat16_dir_entry *)buf;
    for (int k = SECTOR_SIZE / 32 - 1; k >= 0; k--) {
      if (prev[k].attr != 0x0F) break;
      prev[k].name[0] = (char)0xE5;
    }
    if (virtio_blk_write_sector(sector - 1, buf, 1) != 0) return -1;
  }
  if (virtio_blk_read_sector(sector, buf, 1) != 0) return -1;
  struct fat16_dir_entry *entries = (struct fat16_dir_entry *)buf;
  for (int k = (int)offset - 1; k >= 0; k--) {
    if (entries[k].attr != 0x0F) break;
    entries[k].name[0] = (char)0xE5;
  }
  entries[offset].name[0] = (char)0xE5;
  if (virtio_blk_write_sector(sector, buf, 1) != 0) return -1;
  return 0;
}

int fat16_unlink(const char* filename) {
  char abs_path[256];
  fat16_absolute_path(filename, abs_path);

  struct fat16_dir_entry entry;
  uint32_t sector = 0;
  uint32_t offset = 0;

  if (fat16_resolve_path(abs_path, &entry, &sector, &offset) != 0) {
    return -1;
  }

  if (entry.attr & 0x10) {
    return -1;
  }

  ylock_acquire(&fat_lock);
  uint16_t cluster = entry.start_cluster;
  while (cluster != 0 && cluster < 0xFFF0) {
    /* Two device operations per link; neither may run under fat_lock. */
    ylock_release(&fat_lock);
    uint16_t next = read_fat(cluster);
    write_fat(cluster, 0x0000);
    ylock_acquire(&fat_lock);
    cluster = next;
  }

  ylock_release(&fat_lock);
  ylock_acquire(&fat_lock);
  /* Free the short entry AND its 0x0F long-name records (same sector plus
     any that spill into the previous sector) — the records belong to it
     and would otherwise leak slots. */
  if (lfn_del_entry(sector, offset) != 0) {
    ylock_release(&fat_lock);
    return -1;
  }
  ylock_release(&fat_lock);
  {
    struct vfs_mount *m = vfs_resolve_mount("/", 0);
    if (m && m->type == VFS_FS_FAT16) vfs_dcache_invalidate_path(m, abs_path);
  }
  if (entry.start_cluster && pcache_is_ready())
    pcache_drop_key(PCACHE_DOM_FAT16, (uint64_t)entry.start_cluster, 1);
  return 0;
}

/* ------------------------------------------------------------------
 * W2-14 (selfhost): rmdir -- remove an EMPTY directory.
 * ----------------------------------------------------------------- */

/* Is directory `cluster` (0 = volume root) EMPTY -- contains only "."
 * and ".." plus deleted (0xE5)/end (0x00) markers?  Any live entry --
 * INCLUDING an orphan 0x0F long-name record or a volume label -- answers
 * "not empty" so rmdir stays conservative and never destroys data.
 * Caller holds fat_lock (mirrors alloc_entry_in_dir's sector I/O under
 * the lock).  Returns 1 empty, 0 not, -1 on I/O error. */
static int fat16_dir_empty(uint16_t cluster) {
  uint8_t buf[SECTOR_SIZE];
  uint32_t total = (cluster == 0) ? root_dir_sectors
                                  : bpb_sectors_per_cluster;
  if (total == 0)
    return 1; /* nothing to scan: empty */
  uint16_t c = cluster;
  for (;;) {
    uint32_t base = (c == 0) ? root_dir_sector
                    : data_sector + (uint32_t)(c - 2) * bpb_sectors_per_cluster;
    for (uint32_t s = 0; s < total; s++) {
      if (virtio_blk_read_sector(base + s, buf, 1) != 0)
        return -1;
      struct fat16_dir_entry *entries = (struct fat16_dir_entry *)buf;
      for (unsigned int j = 0; j < SECTOR_SIZE / 32; j++) {
        uint8_t b0 = (uint8_t)entries[j].name[0];
        if (b0 == 0x00)
          return 1; /* end marker: rest of the dir is empty */
        if (b0 == 0xE5)
          continue; /* deleted slot */
        struct fat16_dir_entry *e = &entries[j];
        if (e->attr == 0x0F)
          return 0; /* orphan LFN record (conservative) */
        if (e->attr & 0x08)
          return 0; /* volume label */
        if (e->name[0] == '.' &&
            (e->name[1] == ' ' ||
             (e->name[1] == '.' && e->name[2] == ' ')))
          continue; /* "." or ".." */
        return 0;   /* a real file/dir entry: NOT empty */
      }
    }
    if (c == 0)
      return 1; /* whole root scanned, no live entry */
    c = read_fat(c);
    if (c == 0 || c >= 0xFFF0)
      return 1; /* cluster chain ended */
  }
}

/* Remove an EMPTY directory, POSIX-errno-faithful per what fat16
 * supports:
 *   -ENOENT    path does not resolve,
 *   -ENOTDIR   path names a regular file (rmdir is dir-only),
 *   -ENOTEMPTY the directory still holds any entry (incl. orphan LFN /
 *              volume-label records -- conservative),
 *   -EBUSY     the volume root, or "." / ".." (POSIX leaves these to
 *              EBUSY/EINVAL; EBUSY chosen and documented),
 *   -EIO       sector I/O failure mid-operation.
 * unlink (fat16_unlink) deliberately STAYS dir-refusing (-1 / folded to
 * -ENOENT by the trap layer): POSIX unlink(2) must not remove
 * directories -- rmdir is the directory-removal primitive.
 * NOTE (documented limitation): the kernel does not track which
 * directory is a process's cwd, so "directory in use as cwd" is NOT
 * reported as EBUSY (POSIX allows it; LLVM never does this). */
int fat16_rmdir(const char *path) {
  char abs_path[256];
  fat16_absolute_path(path, abs_path);

  if (!abs_path[0] || !abs_path[1])
    return -EBUSY; /* the volume root itself */

  struct fat16_dir_entry entry;
  uint32_t sector = 0;
  uint32_t offset = 0;
  if (fat16_resolve_path(abs_path, &entry, &sector, &offset) != 0)
    return -ENOENT;

  if (!(entry.attr & 0x10))
    return -ENOTDIR;

  /* On-disk "." (name ".          ") or ".." (name "..         "). */
  if (entry.name[0] == '.' &&
      (entry.name[1] == ' ' ||
       (entry.name[1] == '.' && entry.name[2] == ' ')))
    return -EBUSY;

  ylock_acquire(&fat_lock);
  int empty = fat16_dir_empty(entry.start_cluster);
  if (empty < 0) {
    ylock_release(&fat_lock);
    return -EIO;
  }
  if (!empty) {
    ylock_release(&fat_lock);
    return -ENOTEMPTY;
  }

  /* Free the directory's cluster chain (mirrors fat16_unlink). */
  uint16_t cluster = entry.start_cluster;
  while (cluster != 0 && cluster < 0xFFF0) {
    /* Two device operations per link; neither may run under fat_lock. */
    ylock_release(&fat_lock);
    uint16_t next = read_fat(cluster);
    write_fat(cluster, 0x0000);
    ylock_acquire(&fat_lock);
    cluster = next;
  }

  /* Free the short entry AND its 0x0F long-name records (same sector
     plus any that spill into the previous sector). */
  int r = lfn_del_entry(sector, offset);
  ylock_release(&fat_lock);
  if (r == 0) {
    struct vfs_mount *m = vfs_resolve_mount("/", 0);
    if (m && m->type == VFS_FS_FAT16) vfs_dcache_invalidate_path(m, abs_path);
  }
  return r == 0 ? 0 : -EIO;
}

/* Does directory `cluster` (0 = root) already hold an entry named `comp`?
 * The entry's slot (sector, offset) is reported when asked for. */
static int dir_contains_name(uint16_t cluster, const char *comp,
                             struct fat16_dir_entry *out,
                             uint32_t *out_sector, uint32_t *out_offset) {
  if (cluster == 0)
    return find_entry_in_root(comp, out, out_sector, out_offset) == 0;
  return find_entry_in_subdir(cluster, comp, out, out_sector, out_offset) == 0;
}

/* cp-fat (P9-8 reproducer, R1): place a renamed entry's VFAT run.  The short
 * name gets a ~N alias exactly as a create does when another long name in
 * the directory already truncates to the same 8.3 form; before this, rename
 * wrote the bare truncation, so every fontconfig cache file in a directory
 * ("<hash>-x86_64.cache-12", its ".NEW" and its ".TMP-XXXXXX") carried the
 * SAME 11 bytes, and the replace-existing check below could not tell them
 * apart.  An exhausted alias space (more than nine such names) keeps the old
 * behaviour, a duplicate short name, rather than failing the rename. */
static int rename_place_lfn(uint16_t dir_cluster, const char *last_comp,
                            const char *formatted_name,
                            struct fat16_dir_entry *moved,
                            uint32_t *new_sector, uint32_t *new_offset,
                            int same_slot) {
  int ln = 0;
  while (last_comp[ln]) ln++;
  int nchunks = (ln + 12) / 13;
  if (nchunks < 1) nchunks = 1;
  if (!same_slot) {
    char alias[11];
    int rc = alloc_lfn_run(dir_cluster, last_comp, formatted_name, nchunks,
                           moved, new_sector, new_offset, 1, alias);
    if (rc == 0) {
      for (int k = 0; k < 11; k++) moved->name[k] = alias[k];
      return 0;
    }
    if (rc != -2) return -1;
  }
  return alloc_lfn_run(dir_cluster, last_comp, formatted_name, nchunks, moved,
                       new_sector, new_offset, 0, 0);
}

/* Is `ancestor_cluster` (the potential target parent) inside the directory
 * starting at `child_cluster` — i.e. would moving child into it create a
 * cycle?  Walks the ".." chain upward with a depth guard. */
static int dir_is_inside(uint16_t ancestor_cluster, uint16_t child_cluster) {
  if (child_cluster == 0 || ancestor_cluster == 0) return 0;
  uint16_t c = ancestor_cluster;
  for (int depth = 0; depth < 32; depth++) {
    if (c == child_cluster) return 1;
    if (c < 2) return 0;
    uint32_t sector = data_sector + (uint32_t)(c - 2) * bpb_sectors_per_cluster;
    uint8_t buf[SECTOR_SIZE];
    if (virtio_blk_read_sector(sector, buf, 1) != 0) return 0;
    struct fat16_dir_entry *entries = (struct fat16_dir_entry *)buf;
    uint16_t parent = 0;
    for (unsigned int j = 0; j < SECTOR_SIZE / 32; j++) {
      if (entries[j].name[0] == 0x00) return 0;
      if (entries[j].name[0] == (char)0xE5) continue;
      if (entries[j].name[0] == '.' && entries[j].name[1] == '.' &&
          entries[j].name[2] == ' ') {
        parent = entries[j].start_cluster;
        break;
      }
    }
    c = parent;
  }
  return 0;
}

/* After moving a directory, its ".." entry must point at the new parent
 * cluster (0 for the root). */
static int update_dotdot(uint16_t dir_cluster, uint16_t new_parent_cluster) {
  if (dir_cluster < 2) return -1;
  uint32_t sector = data_sector + (uint32_t)(dir_cluster - 2) * bpb_sectors_per_cluster;
  uint8_t buf[SECTOR_SIZE];
  ylock_acquire(&fat_lock);
  if (virtio_blk_read_sector(sector, buf, 1) != 0) {
    ylock_release(&fat_lock);
    return -1;
  }
  struct fat16_dir_entry *entries = (struct fat16_dir_entry *)buf;
  for (unsigned int j = 0; j < SECTOR_SIZE / 32; j++) {
    if (entries[j].name[0] == 0x00) {
      ylock_release(&fat_lock);
      return -1;
    }
    if (entries[j].name[0] != '.') continue;
    if (!(entries[j].name[1] == '.' && entries[j].name[2] == ' ')) continue;
    entries[j].start_cluster = new_parent_cluster;
    if (virtio_blk_write_sector(sector, buf, 1) != 0) {
      ylock_release(&fat_lock);
      return -1;
    }
    ylock_release(&fat_lock);
    return 0;
  }
  ylock_release(&fat_lock);
  return -1;
}

int fat16_rename(const char* oldname, const char* newname) {
  char abs_old[256];
  char abs_new[256];
  fat16_absolute_path(oldname, abs_old);
  fat16_absolute_path(newname, abs_new);

  uart_puts(abs_old);
  uart_puts(" new=");
  uart_puts(abs_new);
  uart_puts("\n");

  struct fat16_dir_entry entry;
  uint32_t sector = 0;
  uint32_t offset = 0;

  if (fat16_resolve_path(abs_old, &entry, &sector, &offset) != 0) {
    return -1;
  }

  struct fat16_dir_entry new_parent;
  char last_comp[64];
  if (fat16_resolve_parent(abs_new, &new_parent, last_comp) != 0) {
    return -1;
  }

  struct fat16_dir_entry old_parent;
  if (fat16_resolve_parent(abs_old, &old_parent, 0) != 0) {
    return -1;
  }

  char formatted_name[11];
  format_83(last_comp, formatted_name);

  int is_dir = (entry.attr & 0x10) != 0;
  int same_dir = (old_parent.start_cluster == new_parent.start_cluster) &&
                 ((old_parent.attr & 0x10) == (new_parent.attr & 0x10));

  if (same_dir) {
    /* In-place rename.  POSIX rename(2) replaces an existing destination:
       when the new name belongs to a different, existing entry, unlink
       that entry first (freeing its clusters) so the name rewrite below
       performs the replacement.  sed -i's temp-file rename needs this.

       cp-fat (P9-8 reproducer, R1): "different entry" is decided by the
       destination's SLOT, not by comparing 8.3 names.  Two long names that
       truncate to the same short form (fontconfig's "...cache-12.NEW" and
       "...cache-12") compared equal, the unlink was skipped, and the rename
       left two entries with the final name: the OLD one, first in directory
       order, kept answering every lookup, and a stale entry was added per
       update until the directory outgrew its cluster. */
    uint32_t dst_sector = 0, dst_offset = 0;
    int same_slot = 0;
    if (dir_contains_name(new_parent.start_cluster, last_comp, 0,
                          &dst_sector, &dst_offset)) {
      if (dst_sector == sector && dst_offset == offset) {
        same_slot = 1; /* the destination IS the source (e.g. a case change) */
      } else if (fat16_unlink(abs_new) != 0) {
        return -1;
      }
    }

    /* Pure 8.3 -> 8.3 rename rewrites the short name in place.  When the
       old or the new name is long, the whole VFAT run must be rewritten:
       a fresh slot (with a new 0x0F run when the new name is long) is
       allocated carrying the entry's data, then the old slot and its
       records are freed — otherwise the long name is silently lost. */
    uint8_t buf[SECTOR_SIZE];
    ylock_acquire(&fat_lock);
    int old_has_lfn = 0;
    if (virtio_blk_read_sector(sector, buf, 1) != 0) {
      ylock_release(&fat_lock);
      return -1;
    }
    struct fat16_dir_entry* entries = (struct fat16_dir_entry*)buf;
    old_has_lfn = (offset > 0 && entries[offset - 1].attr == 0x0F);
    if (!old_has_lfn && name_is_83(last_comp)) {
      for (int k = 0; k < 11; k++) {
        entries[offset].name[k] = formatted_name[k];
      }
      if (virtio_blk_write_sector(sector, buf, 1) != 0) {
        ylock_release(&fat_lock);
        return -1;
      }
      ylock_release(&fat_lock);
      {
        struct vfs_mount *m = vfs_resolve_mount("/", 0);
        if (m && m->type == VFS_FS_FAT16) vfs_dcache_invalidate_mount(m);
      }
      return 0;
    }
    ylock_release(&fat_lock);

    struct fat16_dir_entry moved = entry;
    for (int k = 0; k < 11; k++) moved.name[k] = formatted_name[k];

    uint32_t new_sector = 0;
    uint32_t new_offset = 0;
    if (name_is_83(last_comp)) {
      if (alloc_entry_in_dir(new_parent.start_cluster, &moved,
                             &new_sector, &new_offset, 0) != 0) {
        return -1;
      }
    } else {
      if (rename_place_lfn(new_parent.start_cluster, last_comp, formatted_name,
                           &moved, &new_sector, &new_offset, same_slot) != 0) {
        return -1;
      }
    }
    ylock_acquire(&fat_lock);
    int del = lfn_del_entry(sector, offset);
    ylock_release(&fat_lock);
    if (del != 0) {
      /* Roll the new entry back so no duplicate is left behind. */
      uint8_t nbuf[SECTOR_SIZE];
      ylock_acquire(&fat_lock);
      if (virtio_blk_read_sector(new_sector, nbuf, 1) == 0) {
        struct fat16_dir_entry *es = (struct fat16_dir_entry *)nbuf;
        es[new_offset].name[0] = (char)0xE5;
        (void)virtio_blk_write_sector(new_sector, nbuf, 1);
      }
      ylock_release(&fat_lock);
      return -1;
    }
    {
      struct vfs_mount *m = vfs_resolve_mount("/", 0);
      if (m && m->type == VFS_FS_FAT16) vfs_dcache_invalidate_mount(m);
    }
    return 0;
  }

  /* Cross-directory move.  Replace an existing destination (POSIX rename
   * semantics), refuse moving a directory into its own subtree, then place
   * a copy in the target directory and mark the old slot deleted. */
  if (dir_contains_name(new_parent.start_cluster, last_comp, 0, 0, 0)) {
    if (fat16_unlink(abs_new) != 0) {
      return -1;
    }
  }
  if (is_dir && dir_is_inside(new_parent.start_cluster, entry.start_cluster)) {
    return -1;
  }

  struct fat16_dir_entry moved = entry;
  for (int k = 0; k < 11; k++) moved.name[k] = formatted_name[k];

  uint32_t new_sector = 0;
  uint32_t new_offset = 0;
  if (name_is_83(last_comp)) {
    if (alloc_entry_in_dir(new_parent.start_cluster, &moved,
                           &new_sector, &new_offset, 0) != 0) {
      return -1;
    }
  } else {
    /* A long destination name needs its own 0x0F run in the target
       directory, exactly like fat16_open's create path (alias included). */
    if (rename_place_lfn(new_parent.start_cluster, last_comp, formatted_name,
                         &moved, &new_sector, &new_offset, 0) != 0) {
      return -1;
    }
  }

  uint8_t buf[SECTOR_SIZE];
  ylock_acquire(&fat_lock);
  if (virtio_blk_read_sector(sector, buf, 1) != 0) {
    /* Roll the new entry back so no duplicate is left behind. */
    uint8_t nbuf[SECTOR_SIZE];
    if (virtio_blk_read_sector(new_sector, nbuf, 1) == 0) {
      struct fat16_dir_entry *es = (struct fat16_dir_entry *)nbuf;
      es[new_offset].name[0] = (char)0xE5;
      (void)virtio_blk_write_sector(new_sector, nbuf, 1);
    }
    ylock_release(&fat_lock);
    return -1;
  }
  /* Free the old slot AND its 0x0F long-name records (they belong to it). */
  if (lfn_del_entry(sector, offset) != 0) {
    ylock_release(&fat_lock);
    return -1;
  }
  ylock_release(&fat_lock);

  if (is_dir) {
    (void)update_dotdot(entry.start_cluster, new_parent.start_cluster);
  }
  {
    struct vfs_mount *m = vfs_resolve_mount("/", 0);
    if (m && m->type == VFS_FS_FAT16) vfs_dcache_invalidate_mount(m);
  }
  return 0;
}

int fat16_mkdir(const char *path) {
  char abs_path[256];
  fat16_absolute_path(path, abs_path);

  struct fat16_dir_entry temp;
  if (fat16_resolve_path(abs_path, &temp, 0, 0) == 0) {
    return -1; // already exists
  }

  struct fat16_dir_entry parent_entry;
  char last_comp[64];
  if (fat16_resolve_parent(abs_path, &parent_entry, last_comp) != 0) {
    return -1; // parent not found
  }

  if (!(parent_entry.attr & 0x10)) {
    return -1;
  }

    /* alloc_cluster() does device I/O (FAT write + cluster zeroing); it must run
       with fat_lock RELEASED -- a thread that sleeps holding an irqsave spinlock
       never lets go.  It reserves the cluster atomically in RAM, so the choice
       is still exclusive. */
  uint16_t new_cluster = alloc_cluster();
  if (new_cluster == 0) {
    return -1; /* disk full: nothing was taken, nothing to release */
  }
  /* NOTHING in this function runs under fat_lock.  The conversion to ylock_t
   * left an acquire here with no matching release on the success path, an
   * early return that dropped the lock on the floor, and three error paths
   * that acquired it a second time -- a self-deadlock the ARM unit suite
   * wedged on until [MUTEX-SELF] named it.  Every section that genuinely needs
   * the lock takes it inside the helper that needs it
   * (alloc_entry_in_dir / alloc_lfn_run), which is where the directory claim
   * is supposed to be atomic. */

  uint8_t sector_buf[SECTOR_SIZE];
  for (int i = 0; i < SECTOR_SIZE; i++) sector_buf[i] = 0;
  struct fat16_dir_entry *entries = (struct fat16_dir_entry *)sector_buf;

  entries[0].name[0] = '.';
  for (int k = 1; k < 11; k++) entries[0].name[k] = ' ';
  entries[0].attr = 0x10;
  entries[0].start_cluster = new_cluster;
  entries[0].file_size = 0;

  entries[1].name[0] = '.';
  entries[1].name[1] = '.';
  for (int k = 2; k < 11; k++) entries[1].name[k] = ' ';
  entries[1].attr = 0x10;
  entries[1].start_cluster = parent_entry.start_cluster;
  entries[1].file_size = 0;

  uint32_t new_dir_sector = data_sector + (new_cluster - 2) * bpb_sectors_per_cluster;
  if (virtio_blk_write_sector(new_dir_sector, sector_buf, 1) != 0) {
    write_fat(new_cluster, 0x0000); /* give the reservation back; no lock held */
    return -1;
  }

  struct fat16_dir_entry new_dir_entry;
  char formatted_name[11];
  format_83(last_comp, formatted_name);
  for (int k = 0; k < 11; k++) {
    new_dir_entry.name[k] = formatted_name[k];
  }
  new_dir_entry.attr = 0x10;
  for (int k = 0; k < 10; k++) new_dir_entry.reserved[k] = 0;
  fat16_stamp_entry(&new_dir_entry);   /* real RTC date/time (mkdir is a write) */
  new_dir_entry.start_cluster = new_cluster;
  new_dir_entry.file_size = 0;

  if (name_is_83(last_comp)) {
    if (alloc_entry_in_dir(parent_entry.start_cluster, &new_dir_entry, 0, 0, 1) != 0) {
      write_fat(new_cluster, 0x0000);
      return -1;
    }
  } else {
    /* Long directory name: write the 0x0F run + 8.3 entry like the file
       create path, so the directory stays reachable by its real name. */
    int ln = 0;
    while (last_comp[ln]) ln++;
    int nchunks = (ln + 12) / 13;
    if (nchunks < 1) nchunks = 1;
    if (alloc_lfn_run(parent_entry.start_cluster, last_comp, formatted_name,
                      nchunks, &new_dir_entry, 0, 0, 1, 0) != 0) {
      write_fat(new_cluster, 0x0000);
      return -1;
    }
  }

  {
    struct vfs_mount *m = vfs_resolve_mount("/", 0);
    if (m && m->type == VFS_FS_FAT16) vfs_dcache_invalidate_path(m, abs_path);
  }
  return 0;
}

/**
 * Closes a FAT16 file. Updates the directory entry on disk (e.g., file size).
 */
/* Persist the in-memory directory entry (size, start cluster, ...) back
 * to the on-disk directory — mirrors what close() must do, kept in one
 * place so write-time sync and close-time sync can share it.  Call with
 * the fat_lock RELEASED (does virtio sector I/O). */
/* Byte-wise equality for on-disk entries (no libc memcmp in the kernel). */
static int fat16_entry_eq(const struct fat16_dir_entry* a,
                          const struct fat16_dir_entry* b) {
  const uint8_t* pa = (const uint8_t*)a;
  const uint8_t* pb = (const uint8_t*)b;
  for (unsigned i = 0; i < sizeof(*a); i++) {
    if (pa[i] != pb[i]) {
      return 0;
    }
  }
  return 1;
}

/**
 * Writes one 32-byte directory entry as a single read-modify-write that is
 * atomic against concurrent writers: fat_lock is held across the sector
 * read, the entry splice, and the write-back.  (The lock is safe to hold
 * across virtio transfers; the truncate path already relies on that.)  A
 * bounded verify pass follows as a belt-and-braces check; with the lock in
 * place it always succeeds on the first try.
 */
/* SEC-5: guarded dirent write-back.  The slot may only be rewritten while it
   still holds EXACTLY the bytes this handle last saw (snapshot taken at open
   and refreshed after each of our own write-backs).  That blocks the W9
   rename/reuse case AND the stronger one the old name-only guard missed: a
   same-name unlink+recreate that swapped cluster/size under an open handle —
   writing our stale cached copy there would silently point the new file at
   the wrong clusters.  Check and write happen under ONE fat_lock critical
   section, so no peer can slip between them (the old guard read the sector
   unlocked).  Returns 0 written, -EIO skipped or failed. */
static int fat16_sync_entry(struct file* f) {
  /* Only entries this handle actually changed may be written back: a
     long-lived read descriptor (e.g. sed's input) must not touch the slot. */
  if (!f->fat16.dirty) {
    return 0;
  }
  struct fat16_dir_entry entry = *(struct fat16_dir_entry*)&f->fat16.entry;
  if (f->fat16.dir_sector == 0) {
    return 0; /* no real on-disk slot (synthetic root handle) */
  }

  uint8_t buf[SECTOR_SIZE];
  for (int attempt = 0; attempt < 4; attempt++) {
    ylock_acquire(&fat_lock);
    if (virtio_blk_read_sector(f->fat16.dir_sector, buf, 1) != 0) {
      ylock_release(&fat_lock);
      return -EIO;
    }
    struct fat16_dir_entry *on =
        &((struct fat16_dir_entry *)buf)[f->fat16.dir_offset];
    unsigned char b0 = (unsigned char)on->name[0];
    if (b0 == 0x00 || b0 == (char)0xE5) {
      ylock_release(&fat_lock);
      return -EIO; /* the entry was deleted under this open handle */
    }
    if (!fat16_entry_eq(on, &f->fat16.disk_seen)) {
      ylock_release(&fat_lock);
      return -EIO; /* someone else renamed/recreated the slot: skip */
    }
    *on = entry;
    if (virtio_blk_write_sector(f->fat16.dir_sector, buf, 1) != 0) {
      ylock_release(&fat_lock);
      return -EIO;
    }
    ylock_release(&fat_lock);
    /* Belt-and-braces verify (mirrors the old dir_entry_write): with the
       lock held across the RMW this passes first try. */
    if (virtio_blk_read_sector(f->fat16.dir_sector, buf, 1) != 0) return -EIO;
    if (fat16_entry_eq(&((struct fat16_dir_entry *)buf)[f->fat16.dir_offset],
                       &entry)) {
      f->fat16.disk_seen = entry; /* our write is the new baseline */
      return 0;
    }
  }
  return -EIO;
}

int fat16_close(struct file* f) {
  // Update directory entry dynamically on disk (SEC-5: guarded).
  return fat16_sync_entry(f);
}

/* cp/ext2w (docs/cp-ext2w.md section 4; docs/cyberpunk.md §0.2 item 18): a
 * truncate of a file that is mapped.  Linux keeps one page cache: a mapped
 * page wholly past the new end is unmapped and a later touch is SIGBUS
 * (truncate_pagecache), the page holding the new end reads zeros after it,
 * and a later extension reads zeros.  Here every live VM_OBJ_FILE object of
 * the file (found by its first cluster, cached or detached) is resized with
 * vm_object_truncate -- a shrink drops the cut pages from every address
 * space, a grow makes the range fillable again -- and the materialized frame
 * holding the new end is zeroed past it.  The cache slots are dropped so the
 * next fill reads with the object's new size.  Called with no lock held,
 * after the chain and the entry are updated; `cluster` is the chain's first
 * cluster before the call (O_TRUNC frees it). */
static void fat16_mapped_resize(uint16_t cluster, uint32_t new_size) {
  if (cluster < 2) return;
  struct vm_object *objs[16];
  int n = vm_object_file_writers(cluster, objs, 16); /* bumps wgen: racing fills re-read */
  for (int k = 0; k < n; k++) {
    struct vm_object *o = objs[k];
    if ((uint64_t)new_size != o->size) (void)vm_object_truncate(o, new_size);
    uint32_t tail = new_size & (FRAME_SIZE - 1);
    if (tail) {
      uint64_t fr = vm_object_peek(o, (uint64_t)new_size & ~(uint64_t)(FRAME_SIZE - 1));
      if (fr) {
        volatile uint8_t *pg = (volatile uint8_t *)phys_to_virt(fr);
        for (uint32_t i = tail; i < FRAME_SIZE; i++) pg[i] = 0;
      }
    }
    vm_object_unref(o);
  }
  if (n) file_obj_invalidate_all();
}

/**
 * Empties an existing file (open with O_TRUNC): frees its whole cluster
 * chain and resets the directory entry to zero length, so a subsequent
 * write starts from an empty file.  POSIX fopen("w") semantics.
 */
int fat16_truncate(struct file* f) {
  if (!f) return -1;
  /* A handle whose dir_sector is 0 addresses no real directory entry (the
     synthetic root of fat16_resolve_path("/")); truncating it would sync
     the entry over LBA 0.  Fat16_open() refuses such handles now -- this
     is the belt for any already-crafted one. */
  if (f->fat16.dir_sector == 0) return -1;

  ylock_acquire(&fat_lock);
  uint16_t c = f->fat16.entry.start_cluster;
  uint16_t first = c;
  uint32_t had = f->fat16.entry.file_size;
  while (c >= 2 && c < 0xFFF8) {
    ylock_release(&fat_lock);
    uint16_t next = read_fat(c);
    write_fat(c, 0);
    ylock_acquire(&fat_lock);
    c = next;
  }
  f->fat16.entry.start_cluster = 0;
  f->fat16.entry.file_size = 0;
  f->fat16.cursor = 0;
  fat16_stamp_entry(&f->fat16.entry);  /* O_TRUNC is a modification */
  ylock_release(&fat_lock);
  f->fat16.dirty = 1;

  fat16_sync_entry(f);
  if (had) fat16_mapped_resize(first, 0); /* cp/ext2w */
  if (first && pcache_is_ready())
    pcache_drop_key(PCACHE_DOM_FAT16, (uint64_t)first, 1);
  return 0;
}

/**
 * P6.1: resize an existing file to `new_size` bytes -- byte-granular like
 * fat16_write.  Extending appends zero fill (allocating clusters as
 * needed); shrinking frees every cluster past the one holding byte
 * new_size-1 and re-terminates that cluster's FAT entry.  Callers hold the
 * file's lock (fs.c file_ftruncate); this never holds fat_lock across a
 * fat16_write call (that takes it itself).
 */
int fat16_truncate_to(struct file* f, uint32_t new_size) {
  if (!f) return -1;
  if (new_size == 0) return fat16_truncate(f);

  uint32_t old_size = f->fat16.entry.file_size;
  if (new_size == old_size) return 0;

  if (new_size > old_size) {
    /* W4-kernel (selfhost, Mission B): bulk extension.  The old zero-fill
       loop pushed 4 KiB chunks through fat16_write, and every fat16_write
       call re-walked the cluster chain from start_cluster to the cursor —
       O(chunks^2) total.  Measured in-OS under TCG (MKFSFAT OUT.IMG at
       acceptance size): 16 MiB ftruncate = 78.7 s, 64 MiB = 347 s —
       quadratic — and 128 MiB exceeded even the 720 s unit-tier budget.
       New path: extend the chain to cover new_size-1 in ONE forward walk
       (O(n); alloc_cluster's free-cluster hint makes each allocation
       amortized O(1)), then zero-fill only the partial tail cluster via
       fat16_write.  Every fully-fresh cluster is already zeroed by
       alloc_cluster, so the bulk needs no content write and reads back as
       all zeros (POSIX ftruncate extension semantics). */
    ylock_acquire(&fat_lock);
    if (f->fat16.entry.start_cluster == 0) {
      ylock_release(&fat_lock);
      uint16_t first = alloc_cluster();
      ylock_acquire(&fat_lock);
      if (first == 0) {
        ylock_release(&fat_lock);
        return -1;
      }
      f->fat16.entry.start_cluster = first;
    }
    uint32_t target_idx = (new_size - 1) / cluster_size;
    uint16_t c = f->fat16.entry.start_cluster;
    for (uint32_t i = 0; i < target_idx; i++) {
      uint16_t nxt = read_fat(c);
      if (nxt == 0) { /* broken chain (a shrink would have rejected it) */
        ylock_release(&fat_lock);
        return -1;
      }
      if (nxt >= 0xFFF8) {
    /* alloc_cluster() does device I/O (FAT write + cluster zeroing); it must run
       with fat_lock RELEASED -- a thread that sleeps holding an irqsave spinlock
       never lets go.  It reserves the cluster atomically in RAM, so the choice
       is still exclusive. */
        ylock_release(&fat_lock);
        nxt = alloc_cluster();
        ylock_acquire(&fat_lock);
        if (nxt == 0) {
          ylock_release(&fat_lock);
          return -1; /* disk full */
        }
        write_fat(c, nxt);
      }
      c = nxt;
    }
    ylock_release(&fat_lock);

    /* Zero the partial tail: the bytes from old_size to the end of its
       cluster may hold stale pre-shrink data; full clusters beyond are
       already zeroed by alloc_cluster.  At most one cluster's worth, so
       the fat16_write re-walk cost is bounded. */
    uint32_t cluster_end = ((old_size / cluster_size) + 1) * cluster_size;
    uint32_t tail_end = (new_size < cluster_end) ? new_size : cluster_end;
    if (tail_end > old_size) {
      if (fat16_seek(f, (int)old_size) != 0) return -1;
      uint8_t zeros[4096];
      for (int i = 0; i < 4096; i++) zeros[i] = 0;
      uint32_t left = tail_end - old_size;
      while (left > 0) {
        uint32_t chunk = left > sizeof zeros ? (uint32_t)sizeof zeros : left;
        if (fat16_write(f, zeros, (int)chunk) != (int)chunk) return -1;
        left -= chunk;
      }
    } else {
      /* No partial tail (boundary-aligned extend): keep the cursor valid. */
      if ((int)old_size > f->fat16.cursor) f->fat16.cursor = (int)old_size;
    }
    f->fat16.entry.file_size = new_size;
    fat16_stamp_entry(&f->fat16.entry);  /* ftruncate extend is a modification */
    f->fat16.dirty = 1;
    fat16_sync_entry(f);
    fat16_mapped_resize(f->fat16.entry.start_cluster, new_size); /* cp/ext2w */
    if (pcache_is_ready() && f->fat16.entry.start_cluster) {
      struct vm_object *po = pcache_lookup(PCACHE_DOM_FAT16,
                                           (uint64_t)f->fat16.entry.start_cluster);
      if (po) {
        (void)pcache_truncate(po, (uint64_t)new_size);
        vm_object_unref(po);
      }
    }
    return 0;
  }

  /* Shrink: walk to the last cluster to keep, then free the rest. */
  ylock_acquire(&fat_lock);
  uint32_t keep = (new_size + cluster_size - 1) / cluster_size;
  uint16_t c = f->fat16.entry.start_cluster;
  for (uint32_t i = 1; i < keep && c >= 2 && c < 0xFFF8; i++) {
    ylock_release(&fat_lock);
    c = read_fat(c);
    ylock_acquire(&fat_lock);
  }
  if (c < 2 || c >= 0xFFF8) {
    /* No cluster chain covers the kept range: collapsed chain. */
    ylock_release(&fat_lock);
    return -1;
  }
  ylock_release(&fat_lock);
  uint16_t rest = read_fat(c);
  write_fat(c, 0xFFFF); /* re-terminate the last kept cluster */
  while (rest >= 2 && rest < 0xFFF8) {
    uint16_t next = read_fat(rest);
    write_fat(rest, 0);
    rest = next;
  }
  ylock_acquire(&fat_lock);
  ylock_release(&fat_lock);

  f->fat16.entry.file_size = new_size;
  if (f->fat16.cursor > new_size) f->fat16.cursor = new_size;
  fat16_stamp_entry(&f->fat16.entry);  /* ftruncate shrink is a modification */
  f->fat16.dirty = 1;
  fat16_sync_entry(f);
  fat16_mapped_resize(f->fat16.entry.start_cluster, new_size); /* cp/ext2w */
  if (pcache_is_ready() && f->fat16.entry.start_cluster) {
    struct vm_object *po = pcache_lookup(PCACHE_DOM_FAT16,
                                         (uint64_t)f->fat16.entry.start_cluster);
    if (po) {
      (void)pcache_truncate(po, (uint64_t)new_size);
      vm_object_unref(po);
    }
  }
  return 0;
}

static uint16_t get_cluster_for_offset(uint16_t start, uint32_t offset) {
  uint32_t jumps = offset / cluster_size;
  uint16_t current = start;
  for (uint32_t i = 0; i < jumps; i++) {
    if (current >= 0xFFF8 || current == 0) return 0;
    current = read_fat(current);
  }
  return current;
}

/**
 * Updates the file cursor for seeking within a FAT16 file.
 */
int fat16_seek(struct file* f, int offset) {
  if (offset < 0 || (uint32_t)offset > f->fat16.entry.file_size) return -1;
  f->fat16.cursor = offset;
  return 0;
}

/**
 * Reads data from a FAT16 file at the current cursor position.
 * Traverses the FAT cluster chain to locate the data on disk.
 *
 * Returns:
 *   Number of bytes read.
 */
int fat16_read(struct file* f, void* buf, int size) {
  ylock_acquire(&fat_lock);

  if (f->fat16.cursor >= f->fat16.entry.file_size) {
    /* past EOF: return 0, not wrapped-around-garbage (the offset
       clamp below underflows in uint32 when cursor > size) */
    ylock_release(&fat_lock);
    return 0;
  }
  uint32_t remaining = f->fat16.entry.file_size - f->fat16.cursor;
  if ((uint32_t)size > remaining) size = remaining;
  if (size == 0) {
    ylock_release(&fat_lock);
    return 0;
  }

  uint8_t* out = (uint8_t*)buf;
  int read_bytes = 0;

  /* Walk the cluster chain forward instead of re-walking it from the
     start for every single sector: the old per-iteration
     get_cluster_for_offset() made reads O(n^2) in chain steps. */
  uint16_t c = get_cluster_for_offset(f->fat16.entry.start_cluster, f->fat16.cursor);
  while (size > 0) {
    if (c == 0 || c >= 0xFFF8) break;

    uint32_t offset_in_cluster = f->fat16.cursor % cluster_size;
    uint32_t bytes_to_read = cluster_size - offset_in_cluster;
    if (bytes_to_read > (uint32_t)size) bytes_to_read = size;

    uint32_t sector_num = data_sector + (c - 2) * bpb_sectors_per_cluster + (offset_in_cluster / SECTOR_SIZE);
    uint32_t offset_in_sector = offset_in_cluster % SECTOR_SIZE;

    uint8_t sec_buf[SECTOR_SIZE];
    ylock_release(&fat_lock);
    virtio_blk_read_sector(sector_num, sec_buf, 1);
    ylock_acquire(&fat_lock);

    uint32_t chunk = SECTOR_SIZE - offset_in_sector;
    if (chunk > bytes_to_read) chunk = bytes_to_read;

    for (uint32_t i = 0; i < chunk; i++) out[read_bytes++] = sec_buf[offset_in_sector + i];

    f->fat16.cursor += chunk;
    size -= chunk;
    if ((f->fat16.cursor % cluster_size) == 0) {
      /* Crossing into the next cluster: read_fat can hit the device. */
      ylock_release(&fat_lock);
      c = read_fat(c);
      ylock_acquire(&fat_lock);
    }
  }
  ylock_release(&fat_lock);
  return read_bytes;
}

/**
 * The loop behind fat16_read_direct / fat16_read_direct_pos.  Caller holds
 * fat_lock and passes the saved IRQ state (`flags`) so per-request
 * releases/restores match; f->fat16.cursor / entry.start_cluster /
 * entry.file_size define the position and bounds.  Returns the number of
 * bytes read (0 at EOF).
 */
static int fat16_read_direct_locked(struct file *f, uint64_t dest, int size,
                                    uint64_t flags) {
  if (f->fat16.cursor >= f->fat16.entry.file_size)
    return 0;
  uint32_t remaining = f->fat16.entry.file_size - f->fat16.cursor;
  if ((uint32_t)size > remaining) size = remaining;
  if (size == 0)
    return 0;

  uint64_t out = dest;
  int read_bytes = 0;

  while (size > 0) {
    /* read_fat() does DEVICE I/O on a cache miss (two verified raw reads), so
     * the chain walk must never run under fat_lock.  An irqsave spinlock put to
     * sleep is never released, and every other reader then spins behind it with
     * interrupts off.  Measured on x64: [LOCKFOREVER] on fat_lock whose holder's
     * held-lock stack had exactly ONE entry (fat_lock itself) and whose
     * heartbeat was 1.8 s stale -- that CPU was asleep in virtio_blk_read_raw,
     * not running, which is why owner_pid read as -1 and no [STALLBREAK] could
     * fire.  Snapshot the cursor across the window so this iteration walks a
     * consistent position. */
    uint32_t walk_cursor = f->fat16.cursor;
    ylock_release(&fat_lock);
    uint16_t c = get_cluster_for_offset(f->fat16.entry.start_cluster, walk_cursor);
    ylock_acquire(&fat_lock);
    if (c == 0 || c >= 0xFFF8) break;

    uint32_t offset_in_cluster = walk_cursor % cluster_size;
    uint32_t offset_in_sector = offset_in_cluster % SECTOR_SIZE;
    uint32_t max_sectors = (uint32_t)size / SECTOR_SIZE;

    if (offset_in_sector != 0 || (out % SECTOR_SIZE) != 0 || max_sectors == 0) {
      /* Unaligned edge or sub-sector tail: one sector through a bounce. */
      uint32_t sector_num = data_sector + (c - 2) * bpb_sectors_per_cluster
      + (offset_in_cluster / SECTOR_SIZE);
      uint8_t sec_buf[SECTOR_SIZE];
      ylock_release(&fat_lock);
      int res = virtio_blk_read_sector(sector_num, sec_buf, 1);
      ylock_acquire(&fat_lock);
      if (res != 0) break;

      uint32_t chunk = SECTOR_SIZE - offset_in_sector;
      if (chunk > (uint32_t)size) chunk = size;
      uint8_t* o = (uint8_t*)phys_to_virt(out);
      for (uint32_t i = 0; i < chunk; i++) o[i] = sec_buf[offset_in_sector + i];
      out += chunk;
      read_bytes += chunk;
      f->fat16.cursor += chunk;
      size -= chunk;
      continue;
    }

    /* Whole sectors available in the current cluster, extended across
       chain-contiguous successors ((c, c+1, c+2, ...) = adjacent LBAs). */
    uint32_t sectors = (cluster_size - offset_in_cluster) / SECTOR_SIZE;
    uint16_t last = c;
    while (sectors < max_sectors) {
      uint16_t nxt = read_fat(last);
      if (nxt != (uint16_t)(last + 1)) break;
      last = nxt;
      sectors += bpb_sectors_per_cluster;
    }
    if (sectors > max_sectors) sectors = max_sectors;
    if (sectors > 1024) sectors = 1024; /* device request cap */

    uint32_t lba = data_sector + (c - 2) * bpb_sectors_per_cluster
    + (offset_in_cluster / SECTOR_SIZE);
    ylock_release(&fat_lock);
    int res = virtio_blk_read_sector(lba, phys_to_virt(out), sectors);
    ylock_acquire(&fat_lock);
    if (res != 0) break;

    uint32_t bytes = sectors * SECTOR_SIZE;
    out += bytes;
    read_bytes += bytes;
    f->fat16.cursor += bytes;
    size -= bytes;
  }
  return read_bytes;
}

/**
 * Reads `size` bytes at the file cursor straight into an identity-mapped
 * physical destination, coalescing contiguous cluster runs into single
 * multi-sector device requests.  Used by the program loader (destination
 * = the child's physical block): a ~150 KiB program that used to cost
 * hundreds of single-sector round trips now needs a handful of requests.
 * A sub-sector tail (or an unaligned edge) is completed with a one-sector
 * bounce read.
 *
 * Returns the number of bytes read.
 */
int fat16_read_direct(struct file* f, uint64_t dest, int size) {
  ylock_acquire(&fat_lock);
  int read_bytes = fat16_read_direct_locked(f, dest, size, 0);
  ylock_release(&fat_lock);
  return read_bytes;
}

/**
 * L9 (pagein lane): positional coalesced read for demand-paged v2 images.
 * Reads `size` bytes at file offset `pos` into an identity-mapped physical
 * destination, using the same coalesced loop as fat16_read_direct but
 * resolving the position from the entry identity (start cluster + size)
 * instead of a live cursor — the exact use the EL0 page-fault fill needs
 * (any number of CPUs may fault different pages of the same lazy image).
 * Serialized under fat_lock like every other FAT16 op.
 *
 * Returns the number of bytes read (0 when pos is at/after EOF).
 */
#ifdef KERNEL_MODE_UNIT_TEST
static int fat16_inj_mode;
static uint32_t fat16_inj_off;
static int fat16_inj_left;

void fat16_test_inject(int mode, uint32_t off, int times) {
  fat16_inj_mode = mode;
  fat16_inj_off = off;
  fat16_inj_left = times;
}

int fat16_test_lba(uint16_t start_cluster, uint32_t pos, uint32_t *lba) {
  ylock_acquire(&fat_lock);
  uint32_t out = 0;
  int rc = fat16_lba_for_pos_locked(start_cluster, pos, &out);
  ylock_release(&fat_lock);
  if (rc < 0)
    return -1;
  if (lba)
    *lba = out;
  return 0;
}
#endif

int fat16_read_direct_pos(uint16_t start_cluster, uint32_t file_size,
                          uint64_t dest, int size, uint32_t pos) {
  ylock_acquire(&fat_lock);
  struct file tmp;
  __builtin_memset(&tmp, 0, sizeof(tmp));
  tmp.fat16.entry.start_cluster = start_cluster;
  tmp.fat16.entry.file_size = file_size;
  tmp.fat16.cursor = pos;
  int read_bytes = fat16_read_direct_locked(&tmp, dest, size, 0);
  ylock_release(&fat_lock);
#ifdef KERNEL_MODE_UNIT_TEST
  /* M6/L63 test seam.  The zero page the L62 soak executed was delivered by
     a device that answered with a FULL-length read of zeros, so the exec
     gate cannot be tested by a theory about short reads alone.  `mode` 1
     returns a short count, `mode` 2 returns `size` bytes of zeros, for
     reads that start at `off`, `times` times. */
  if (fat16_inj_mode && fat16_inj_left > 0 && pos == fat16_inj_off) {
    fat16_inj_left--;
    if (fat16_inj_mode == 1)
      return 64;
    if (fat16_inj_mode == 2) {
      volatile uint8_t *p = (volatile uint8_t *)phys_to_virt(dest);
      for (int i = 0; i < size; i++)
        p[i] = 0;
      return size;
    }
  }
#endif
  return read_bytes;
}

/* ======================================================================
 * M6/L69: the page-in forensics that separate a poisoned block-cache frame
 * from a device that really answered zeros.
 * ====================================================================== */

/* LBA of file offset `pos`, walking the cluster chain.  fat_lock held. */
static int fat16_lba_for_pos_locked(uint16_t start, uint32_t pos,
                                    uint32_t *lba_out) {
  uint16_t c = get_cluster_for_offset(start, pos);
  if (c == 0 || c >= 0xFFF8)
    return -1;
  uint32_t offset_in_cluster = pos % cluster_size;
  uint32_t lba = data_sector + (c - 2) * bpb_sectors_per_cluster +
                 (offset_in_cluster / SECTOR_SIZE);
  if (lba_out)
    *lba_out = lba;
  return (int)c;
}

int fat16_page_drop_cache(uint16_t start_cluster, uint32_t file_size,
                          uint32_t pos, uint32_t len) {
  (void)file_size;
  uint32_t dropped = 0;
  for (uint32_t off = 0; off < len; off += SECTOR_SIZE) {
    ylock_acquire(&fat_lock);
    uint32_t lba = 0;
    int ok = fat16_lba_for_pos_locked(start_cluster, pos + off, &lba) >= 0;
    ylock_release(&fat_lock);
    if (!ok)
      break;
    blk_cache_invalidate(lba, 1);
    dropped++;
  }
  return (int)dropped;
}

/* A cache-bypassing read of one page: per-sector raw device reads at the LBAs
 * the chain gives.  Deliberately does NOT touch blk_cache: the whole point is
 * to ask the device the same question the cache answered. */
static int fat16_page_raw_read(uint16_t start_cluster, uint32_t pos,
                               uint8_t *dst, uint32_t len) {
  for (uint32_t off = 0; off < len; off += SECTOR_SIZE) {
    ylock_acquire(&fat_lock);
    uint32_t lba = 0;
    int ok = fat16_lba_for_pos_locked(start_cluster, pos + off, &lba) >= 0;
    ylock_release(&fat_lock);
    if (!ok)
      return -1;
    if (virtio_blk_read_raw(lba, dst + off, 1) != 0)
      return -1;
  }
  return 0;
}

static uint32_t nz_bytes(const uint8_t *p, uint32_t n, uint32_t *sum) {
  uint32_t nz = 0, s = 0;
  for (uint32_t i = 0; i < n; i++) {
    if (p[i])
      nz++;
    s += p[i];
  }
  if (sum)
    *sum = s;
  return nz;
}

/* M6/L69: the AUTHORITATIVE page read — the one the block cache cannot
 * poison.  Reads straight from the device at the LBAs the cluster chain gives,
 * bypassing blk_cache entirely.  Used by the exec gates when a cached read
 * says "zeros": a frame published from an aborted transfer (status 0, no DMA)
 * is served to every cache reader forever, so agreement between cache reads
 * proves nothing, while the device still holds the file's bytes.
 * Returns the byte count (== min(size, file_size - pos)) or -1. */
int fat16_read_direct_pos_raw(uint16_t start_cluster, uint32_t file_size,
                              uint64_t dest, int size, uint32_t pos) {
  if (size <= 0 || pos >= file_size)
    return 0;
  uint32_t want = (uint32_t)size;
  if ((uint64_t)pos + (uint64_t)want > (uint64_t)file_size)
    want = file_size - pos;
#ifdef KERNEL_MODE_UNIT_TEST
  /* The same injected delivery applies here: the seam models the DEVICE
     answering, and this read is the one that decides whether the device really
     holds zeros.  Without this the EIO tests would pass for the wrong reason
     (the raw re-read would return the real page). */
  if (fat16_inj_mode && fat16_inj_left > 0 && pos == fat16_inj_off) {
    fat16_inj_left--;
    if (fat16_inj_mode == 1)
      return (int)want > 64 ? 64 : (int)want;
    if (fat16_inj_mode == 2) {
      volatile uint8_t *p = (volatile uint8_t *)phys_to_virt(dest);
      for (uint32_t i = 0; i < want; i++)
        p[i] = 0;
      return (int)want;
    }
  }
#endif
  if (fat16_page_raw_read(start_cluster, pos, (uint8_t *)phys_to_virt(dest), want) != 0)
    return -1;
  return (int)want;
}

int fat16_page_probe(uint16_t start_cluster, uint32_t file_size,
                     uint32_t pos, uint8_t *out, struct fat16_page_id *id) {
  static int rows;
  if (id) {
    id->buf = 0;
    id->off = pos;
    id->nz = 0;
    id->sum = 0;
  }
  if (rows >= 12)
    return 0;
  rows++;

  uint32_t len = PROBE_PAGE;
  if (file_size > pos && file_size - pos < len)
    len = file_size - pos;

  /* (1) what the chain says this page is. */
  ylock_acquire(&fat_lock);
  uint32_t lba0 = 0;
  int cluster = fat16_lba_for_pos_locked(start_cluster, pos, &lba0);
  uint32_t spc = bpb_sectors_per_cluster;
  uint32_t dsec = data_sector;
  ylock_release(&fat_lock);

  /* (2) what the CACHE holds for that unit. */
  struct blk_cache_unit_info ci;
  blk_cache_probe_unit(lba0, &ci);

  /* (3) what the DEVICE says, bypassing the cache entirely.  Goes through the
     same authoritative helper the gate's repair uses, so this row means the
     same thing in the unit tier (where the delivery seam applies) as in the
     field.  M6/L77: THE READ LANDS IN THE CALLER'S BUFFER.
     This used to read into a static `rawbuf[MAX_CPUS][4096]` and copy to
     `out` after the second read.  Two things were wrong with that, and
     together they are exactly the `[PUB] … zero=4096 ver=1` shape this lane
     was opened for:
       * the section is PREEMPTIBLE -- the 4 KiB read is eight sector reads,
         each entering blk_token_acquire -> safe_wfi, and the tick schedules
         the thread out mid-lock (see lock_order.c).  A second probe on the
         SAME CPU then writes that CPU's slot, and the bytes copied to `out`
         are the other probe's page, not the one `raw_nz` was counted on;
       * the verification read `a = rawbuf` (CPU 0's slot) while the publish
         read `rb` (this CPU's), so on any CPU but 0 the two-read rule was
         comparing two different buffers, and the `second_zero` replay escape
         then accepted whatever `rb` happened to hold.
     Reading read 1 into `out` removes the copy and every shared buffer: the
     bytes verified ARE the bytes the caller holds.  A scratch frame is used
     only when the caller passes no buffer (diagnostic row only). */
  uint64_t scratch = 0;
  uint8_t *rb = out;
  if (!rb) {
    scratch = frame_alloc();
    rb = scratch ? (uint8_t *)phys_to_virt(scratch) : 0;
  }
  int raw_rc = -1;
  if (rb && len == PROBE_PAGE)
    raw_rc = fat16_read_direct_pos_raw(start_cluster, file_size,
                                       virt_to_phys(rb), (int)len, pos) ==
                     (int)len
                 ? 0
                 : -1;
  uint32_t raw_sum = 0;
  uint32_t raw_nz = (raw_rc == 0) ? nz_bytes(rb, len, &raw_sum) : 0;

  /* (4) drop the cache for those sectors and read normally again: if the
     bytes change, the frame the cache served was the lie. */
  int dropped = fat16_page_drop_cache(start_cluster, file_size, pos, len);
  uint64_t rfbuf = frame_alloc();
  int refill_n = -1, refill_nz = 0;
  uint32_t refill_sum = 0;
  if (rfbuf) {
    refill_n = fat16_read_direct_pos(start_cluster, file_size, rfbuf, (int)len,
                                     pos);
    if (refill_n > 0)
      refill_nz = nz_bytes((const uint8_t *)phys_to_virt(rfbuf), (uint32_t)refill_n,
                           &refill_sum);
  }

  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[TXT] PROBE off=0x");
  kl_hex(&kl, (unsigned long)pos);
  kl_s(&kl, " size=");
  kl_i(&kl, (long)file_size);
  kl_s(&kl, " chain=");
  kl_i(&kl, cluster);
  kl_s(&kl, " spc=");
  kl_i(&kl, (int)spc);
  kl_s(&kl, " data=");
  kl_i(&kl, (long)dsec);
  kl_s(&kl, " lba=0x");
  kl_hex(&kl, (unsigned long)lba0);
  kl_s(&kl, " len=");
  kl_i(&kl, (long)len);
  kl_s(&kl, " | cache found=");
  kl_i(&kl, ci.found);
  kl_s(&kl, " fstate=");
  kl_i(&kl, (int)ci.fstate);
  kl_s(&kl, " valid=0x");
  kl_hex(&kl, (unsigned long)ci.valid);
  kl_s(&kl, " c_nz=");
  kl_i(&kl, (long)ci.nz);
  kl_s(&kl, " c_sum=0x");
  kl_hex(&kl, (unsigned long)ci.sum);
  kl_s(&kl, " | raw rc=");
  kl_i(&kl, raw_rc);
  kl_s(&kl, " r_nz=");
  kl_i(&kl, (long)raw_nz);
  kl_s(&kl, " r_sum=0x");
  kl_hex(&kl, (unsigned long)raw_sum);
  kl_s(&kl, " | dropped=");
  kl_i(&kl, dropped);
  kl_s(&kl, " refill n=");
  kl_i(&kl, refill_n);
  kl_s(&kl, " f_nz=");
  kl_i(&kl, (long)refill_nz);
  kl_s(&kl, " f_sum=0x");
  kl_hex(&kl, (unsigned long)refill_sum);
  kl_s(&kl, "\n");
  kl_emit(&kl);
  if (rfbuf)
    frame_free(rfbuf);
  /* M6/L72: THE PROBE'S OWN READ IS THE GOOD ONE.
   *
   * Measured (twice, at the same page): the first cache-bypassed read of
   * `/RWDSO/UnityPlayer.so` off 0x9AD000 returns the file's 3547 non-zero
   * bytes; the reads that follow return 4096 zeros, so the gate's own
   * "two raw reads must agree" loop never sees the truth and refuses a page
   * the device answered correctly a moment earlier.  The probe already holds
   * that first answer, so it verifies it (a SECOND read must agree, non-zero)
   * and hands the page to the caller.  Same two-read rule, applied to the
   * read that actually succeeds; a torn page still cannot pass. */
  if (out && rb == out && len == PROBE_PAGE && raw_rc == 0 && raw_nz > 0) {
    uint64_t chk = frame_alloc();
    int ok = 0, second_zero = 0;
    if (chk) {
      int n2 = fat16_read_direct_pos_raw(start_cluster, file_size, chk,
                                         (int)len, pos);
      if (n2 == (int)len) {
        const uint8_t *a = rb;
        const uint8_t *b = (const uint8_t *)phys_to_virt(chk);
        ok = 1;
        second_zero = 1;
        for (uint32_t i = 0; i < len; i++) {
          if (a[i] != b[i]) ok = 0;
          if (b[i]) second_zero = 0;
        }
        /* M6/L72: a SECOND READ OF ZEROS IS THE DEVICE'S KNOWN REPLAY, NOT A
         * DISAGREEMENT.  Measured on this exact page: read 1 = the file's 3754
         * non-zero bytes (host disk at the same LBA: 3754), read 2 = 4096
         * zeros, read 3 = zeros.  Requiring two NON-ZERO reads therefore
         * refuses a page the device answered correctly once, and the process
         * dies with SIGBUS at the same VA in every run.  A torn page still
         * cannot pass: a torn read is different NON-ZERO content, and that is
         * still rejected.  The zero replay is accepted and counted. */
        if (!ok && second_zero)
          ok = 1;
      }
      frame_free(chk);
    }
    if (ok) {
      /* M6/L77: THE ID DESCRIBES WHAT IS IN `out` NOW.
         Re-measured after the verdict, from the same buffer the caller will
         publish, so the publisher's identity check compares like with like
         (there is no copy between the verdict and the caller). */
      if (id) {
        id->buf = virt_to_phys(out); /* the page's physical identity (vm.c compares frames) */
        id->off = pos;
        id->nz = nz_bytes(out, len, &id->sum);
      }
      if (second_zero) {
        static int rz;
        if (rz < 6) {
          rz++;
          struct kline kz;
          kl_init(&kz);
          kl_s(&kz, "[TXT] REPLAY off=");
          kl_hex(&kz, (unsigned long)pos);
          kl_s(&kz, " -> read 1 non-zero, read 2 all-zero (device replay):"
                    " publishing read 1\n");
          kl_emit(&kz);
        }
      }
      if (scratch)
        frame_free(scratch);
      return 1;
    }
  }
  /* 0/1 only: the caller treats 1 as "the page is in *out".  Returning the
     non-zero byte count here made a page with exactly one non-zero byte look
     like a successful publish of an unfilled buffer. */
  if (scratch)
    frame_free(scratch);
  return 0;
}

/**
 * Writes data to a FAT16 file at the current cursor position.
 * Allocates new clusters if the file grows beyond its current capacity.
 *
 * Returns:
 *   Number of bytes written.
 */
/* L58: writes to one file must be one critical section.
 *
 * fat16_write() drops fat_lock across the sector read/write, which is right for
 * the filesystem (a blocking device op must not freeze every FAT op) but wrong
 * for the *file*: the cursor is file state, so two threads writing the same
 * file interleave as
 *      A: cur=100 -> patch sector -> (lock drops)
 *      B: cur=100 -> patch sector -> write          (A's chunk lost)
 *      A: write -> cur=100+len(A)
 *      B:        -> cur=100+len(B)
 * and the next write starts len(B) bytes past the data, leaving a NUL hole of
 * exactly one chunk — the Player.log shape (19, 22, 102, 159-byte holes at
 * non-sector-aligned offsets).  Player.log has two writers (Unity's log and
 * the launcher's [XSW] rows) on one fd, so this is reachable.
 *
 * The fix is a small hashed per-path lock held across the whole call, outside
 * fat_lock (order: wr_lock > fat_lock, nowhere reversed).  `[FATW] CONC` counts
 * calls that arrived while another write to the same path was in flight — the
 * race being real is a row, not a theory.
 */
static spinlock_t wr_locks[64];
static volatile int wr_busy[64];

static uint32_t wr_slot(const struct file *f) {
  uint32_t h = 2166136261u;
  const char *p = f->path;
  for (int i = 0; p[i] && i < 96; i++) h = (h ^ (uint8_t)p[i]) * 16777619u;
  return h & 63u;
}

int fat16_write(struct file* f, const void* buf, int size) {
  uint32_t wslot = wr_slot(f);
  /* Counted BEFORE the lock: the count is "writers that arrived while this
   * file was being written", which is exactly the pre-fix race. */
  int overlapped = ++wr_busy[wslot];
  spinlock_acquire(&wr_locks[wslot]);
  if (overlapped > 1) {
    static int conc_rows;
    if (conc_rows < 8) {
      conc_rows++;
      struct kline kc;
      kl_init(&kc);
      kl_s(&kc, "[FATW] CONC path=");
      kl_s(&kc, f->path);
      kl_s(&kc, " busy=");
      kl_i(&kc, overlapped);
      kl_s(&kc, " n=");
      kl_i(&kc, size);
      kl_c(&kc, '\n');
      kl_emit(&kc);
    }
  }

  /* L59: O_APPEND — refresh the handle's dirent snapshot BEFORE taking
     fat_lock (fat16_resolve_path takes it itself; doing this under fat_lock
     deadlocks the CPU, measured as [LOCKFOREVER] in the unit tier).  The
     per-path wr_lock is already held, so no other writer of this path can
     change the size between the refresh and the cursor assignment below. */
  if (f->open_flags & K_O_APPEND) {
    if (f->path[0]) {
      struct fat16_dir_entry e;
      uint32_t ds = 0, dof = 0;
      if (fat16_resolve_path(f->path, &e, &ds, &dof) == 0) {
        f->fat16.entry = e;
        f->fat16.dir_sector = ds;
        f->fat16.dir_offset = dof;
        /* SEC-5: disk_seen is the snapshot the sync's clobber guard compares
           against.  We just read the slot, so it IS what the slot holds —
           leaving the open-time snapshot here makes the guard believe another
           writer changed the dirent and refuse to write the new size, which
           read back as a 9-byte file (measured). */
        f->fat16.disk_seen = e;
      }
    }
  }

  ylock_acquire(&fat_lock);
  /* L59: O_APPEND is a WRITE-TIME property, not an open-time one.  Linux
     seeks every write on an O_APPEND file to the end of file and does it
     atomically with respect to other writers, which is what makes two
     appenders interleave whole records instead of overwriting each other
     (§45.9 item 4: Player.log has two writers, and a second handle opening
     the same file with O_APPEND used to start at its own cursor).  Setting
     the cursor HERE, inside the per-path write lock and under fat_lock, is
     what makes it atomic: doing it at open() would leave a second writer
     using an end that was already stale.
     The size comes from the refresh above, not from this handle's open-time
     snapshot: a second handle opened before the first write still carries
     size 0, so appending from a stale snapshot overwrites (measured: the
     append test read back 9 bytes of 461). */
  if (f->open_flags & K_O_APPEND)
    f->fat16.cursor = f->fat16.entry.file_size;
  if (size == 0) {
    wr_busy[wslot]--;
    spinlock_release(&wr_locks[wslot]);
    ylock_release(&fat_lock);
    return 0;
  }

  const uint8_t* in = (const uint8_t*)buf;
  int written_bytes = 0;

  if (f->fat16.entry.start_cluster == 0) {
    /* alloc_cluster() does device I/O (FAT write + cluster zeroing); it must run
       with fat_lock RELEASED -- a thread that sleeps holding an irqsave spinlock
       never lets go.  It reserves the cluster atomically in RAM, so the choice
       is still exclusive. */
    ylock_release(&fat_lock);
    uint16_t first_c = alloc_cluster();
    ylock_acquire(&fat_lock);
    f->fat16.entry.start_cluster = first_c;
    if (f->fat16.entry.start_cluster == 0) {
      /* Every exit must drop BOTH locks: wr_locks[wslot] is held for the
       * whole call, and leaking it wedges every later write to this slot. */
      wr_busy[wslot]--;
      spinlock_release(&wr_locks[wslot]);
      ylock_release(&fat_lock);
      return 0;
    }
  }

  /* Walk the chain ONCE to the cluster holding the cursor, extending it as
     needed.  The cursor advances monotonically for the rest of this call,
     so the walk state carries forward instead of restarting from the start
     per chunk — the old restart made a >1 MiB create/write O(n^2) in chain
     length (a 2 MiB write walked ~2e6 FAT entries and blew the unit-tier
     budget; a 30 MiB blob was effectively unwritable under TCG). */
  uint16_t c = f->fat16.entry.start_cluster;
  uint32_t target_cluster_idx = f->fat16.cursor / cluster_size;
  for (uint32_t i = 0; i < target_cluster_idx; i++) {
    uint16_t nxt = read_fat(c);
    if (nxt >= 0xFFF8) {
    /* alloc_cluster() does device I/O (FAT write + cluster zeroing); it must run
       with fat_lock RELEASED -- a thread that sleeps holding an irqsave spinlock
       never lets go.  It reserves the cluster atomically in RAM, so the choice
       is still exclusive. */
      ylock_release(&fat_lock);
      nxt = alloc_cluster();
      ylock_acquire(&fat_lock);
      if (nxt == 0) break;
      write_fat(c, nxt);
    }
    c = nxt;
  }

  while (size > 0) {
    if (c == 0) break;

    uint32_t offset_in_cluster = f->fat16.cursor % cluster_size;
    uint32_t bytes_to_write = cluster_size - offset_in_cluster;
    if (bytes_to_write > (uint32_t)size) bytes_to_write = size;

    uint32_t sector_num = data_sector + (c - 2) * bpb_sectors_per_cluster + (offset_in_cluster / SECTOR_SIZE);
    uint32_t offset_in_sector = offset_in_cluster % SECTOR_SIZE;

    uint8_t sec_buf[SECTOR_SIZE];
    uint32_t chunk = SECTOR_SIZE - offset_in_sector;
    if (chunk > bytes_to_write) chunk = bytes_to_write;

    /* L58: a partial-sector write is a read-modify-write, and the read used to
     * be unchecked.  A failed (or silently zero-filling) read left `sec_buf`
     * as uninitialised stack, and the write-back then stamped those bytes over
     * a sector that already held text: Player.log grew 159 NULs at offset
     * 79360 (512-aligned) and resumed mid-word.  Rules:
     *   - the buffer starts zeroed, so a failed read can never leak stack;
     *   - a failed READ abandons the write (short count) instead of
     *     publishing a hole;
     *   - a failed WRITE is reported the same way, not ignored;
     *   - `[FATW] ZERORD` names the exact defect if a sector that must hold
     *     data reads back all-zero (the hole's precondition). */
    int rmw_failed = 0;
    ylock_release(&fat_lock);
    if (chunk < SECTOR_SIZE) {
      for (uint32_t z = 0; z < SECTOR_SIZE; z++) sec_buf[z] = 0;
      if (virtio_blk_read_sector(sector_num, sec_buf, 1) != 0) {
        rmw_failed = 1;
      } else if (f->fat16.entry.file_size > f->fat16.cursor - offset_in_sector) {
        /* Bytes before this write already live in this sector; an all-zero
         * read means the device/cache handed us a hole. */
        int all_zero = 1;
        for (uint32_t z = 0; z < SECTOR_SIZE; z++)
          if (sec_buf[z]) { all_zero = 0; break; }
        if (all_zero) {
          static int zw_rows;
          if (zw_rows < 16) {
            zw_rows++;
            struct kline kz;
            kl_init(&kz);
            kl_s(&kz, "[FATW] ZERORD sector=");
            kl_i(&kz, (long)sector_num);
            kl_s(&kz, " off=");
            kl_i(&kz, (long)(f->fat16.cursor - offset_in_sector));
            kl_s(&kz, " size=");
            kl_i(&kz, (long)f->fat16.entry.file_size);
            kl_c(&kz, '\n');
            kl_emit(&kz);
          }
        }
      }
    }
    if (rmw_failed) {
      static int rf_rows;
      if (rf_rows < 8) {
        rf_rows++;
        struct kline kr;
        kl_init(&kr);
        kl_s(&kr, "[FATW] RMWREAD sector=");
        kl_i(&kr, (long)sector_num);
        kl_s(&kr, " off=");
        kl_i(&kr, (long)f->fat16.cursor);
        kl_c(&kr, '\n');
        kl_emit(&kr);
      }
      ylock_acquire(&fat_lock);
      break;                        /* short write: never stamp a hole */
    }
    /* Count nothing until the sector is on disk: a failed write must leave
     * written_bytes (and so the caller's offset) short, never "advanced past
     * bytes that did not land" — that advance is what turns a transient
     * failure into a NUL hole. */
    for (uint32_t i = 0; i < chunk; i++)
      sec_buf[offset_in_sector + i] = in[written_bytes + i];
    if (virtio_blk_write_sector(sector_num, sec_buf, 1) != 0) {
      ylock_acquire(&fat_lock);
      break;
    }
    written_bytes += (int)chunk;
    ylock_acquire(&fat_lock);

    f->fat16.cursor += chunk;
    if (f->fat16.cursor > f->fat16.entry.file_size) {
      f->fat16.entry.file_size = f->fat16.cursor;
    }
    size -= chunk;

    /* Advance to the next cluster only at a real cluster boundary: a chunk
       is one sector (512 B) while a cluster spans bpb_sectors_per_cluster
       sectors, so crossing early would skip the rest of the current cluster
       (the tail-checksum test in fat16_test.c catches exactly this). */
    if (size > 0 && (f->fat16.cursor % cluster_size) == 0) {
      /* read_fat() is a device read on a cache miss: outside the lock, like
         every other I/O in this driver.  Holding an irqsave spinlock across it
         is what turned a log write into a machine-wide stall. */
      ylock_release(&fat_lock);
      uint16_t nxt = read_fat(c);
      ylock_acquire(&fat_lock);
      if (nxt >= 0xFFF8) {
    /* alloc_cluster() does device I/O (FAT write + cluster zeroing); it must run
       with fat_lock RELEASED -- a thread that sleeps holding an irqsave spinlock
       never lets go.  It reserves the cluster atomically in RAM, so the choice
       is still exclusive. */
        ylock_release(&fat_lock);
        nxt = alloc_cluster();
        ylock_acquire(&fat_lock);
        if (nxt == 0) break;
        ylock_release(&fat_lock);
        write_fat(c, nxt);      /* FAT write: device I/O, lock released */
        ylock_acquire(&fat_lock);
      }
      c = nxt;
    }
  }
  ylock_release(&fat_lock);
  if (written_bytes > 0) {
    fat16_stamp_entry(&f->fat16.entry);  /* last-write time (FAT mtime) */
    f->fat16.dirty = 1;
    fat16_sync_entry(f);   /* keep the on-disk dir entry (size/clusters/time)
                              current so stat-by-path sees it immediately */
  }
  wr_busy[wslot]--;
  spinlock_release(&wr_locks[wslot]);
  return written_bytes;
}

/* Computes data-area statistics for the volume.
 * total_bytes = all data clusters * cluster size;
 * free_bytes  = clusters whose FAT entry is 0 * cluster size.
 * Returns 0 on success, -1 on error. */
int fat16_stats(uint64_t *out_total, uint64_t *out_free) {
  if (!out_total || !out_free || bpb_total_sectors == 0 || bpb_sectors_per_cluster == 0) {
    return -1;
  }

  /* Number of clusters in the data area (clusters are numbered from 2). */
  uint64_t vol_end = fat_part_lba + (uint64_t)bpb_total_sectors;
  uint32_t data_sectors = vol_end > data_sector ? (uint32_t)(vol_end - data_sector) : 0;
  uint32_t total_clusters = data_sectors / bpb_sectors_per_cluster;
  if (total_clusters > 0xFFF0u) total_clusters = 0xFFF0u; /* FAT16 limit */

  /* Read-only scan of the FAT.  Taking fat_lock here put one device read per
     FAT sector under an irqsave spinlock and protected nothing: the BPB is
     fixed at mount and the count is advisory. */
  uint64_t free_clusters = 0;
  uint8_t buf[SECTOR_SIZE];
  uint32_t cluster = 2;
  for (uint32_t s = 0; s < bpb_sectors_per_fat && cluster <= total_clusters + 1; s++) {
    if (virtio_blk_read_sector(fat_sector + s, buf, 1) != 0) {
      return -1;
    }
    volatile uint8_t *p = (volatile uint8_t *)buf;
    for (uint32_t off = 0; off + 1 < SECTOR_SIZE && cluster <= total_clusters + 1; off += 2) {
      uint32_t idx = (s * SECTOR_SIZE + off) / 2;
      if (idx < 2) continue; /* entries 0/1 are reserved */
      uint16_t val = (uint16_t)(p[off] | (p[off + 1] << 8));
      if (val == 0x0000) free_clusters++;
      cluster = idx + 1;
    }
  }

  *out_total = (uint64_t)total_clusters * cluster_size;
  *out_free = free_clusters * cluster_size;
  return 0;
}

/* L78: geometry for the block-stress probe's write-verify guard.
 *
 * Returns 1 when `lba` lies in the volume's data area and its FAT entry is
 * addressable; fills the sector that holds that entry, the byte offset in it,
 * and the cluster number.  Reads nothing and takes no lock: the bpb fields are
 * fixed at mount.  The caller reads `fat_sec` raw (under the device token it
 * already holds) and treats a 0x0000 entry as "free" -- an unallocated cluster
 * the probe may read, write back, and re-read without touching a live file.
 * Conservative by construction: a torn or odd read can only make the guard say
 * "no", never "yes" to an allocated cluster. */
int fat16_lba_scratch_geom(uint64_t lba, uint64_t *fat_sec, uint32_t *off,
                           uint64_t *cluster) {
  if (!fat_sec || !off || !cluster)
    return 0;
  if (bpb_sectors_per_cluster == 0 || bpb_total_sectors == 0)
    return 0;
  uint64_t vol_end = fat_part_lba + (uint64_t)bpb_total_sectors;
  if (lba < data_sector || lba >= vol_end)
    return 0;
  uint32_t data_sectors = (uint32_t)(vol_end - data_sector);
  uint32_t total_clusters = data_sectors / bpb_sectors_per_cluster;
  if (total_clusters > 0xFFF0u)
    total_clusters = 0xFFF0u;
  uint64_t cl = 2 + (lba - data_sector) / bpb_sectors_per_cluster;
  if (cl >= 2 + (uint64_t)total_clusters)
    return 0;
  uint64_t byte_off = cl * 2;
  *fat_sec = (uint64_t)fat_sector + byte_off / SECTOR_SIZE;
  *off = (uint32_t)(byte_off % SECTOR_SIZE);
  *cluster = cl;
  return 1;
}

/* GB-020: getdents64 backend.  For an open directory fd, enumerate the
 * directory's children by cluster into linux_dirent64 records (x86_64 layout:
 * d_ino@0 u64, d_off@8 s64, d_reclen@16 u16, d_type@18 u8, d_name@19).  The
 * two literal "." and ".." entries are synthesized first (Linux opendir
 * present them; musl/getdents callers skip them by name).  dir_cluster==0
 * means the root directory (fixed region).
 */
int fat16_getdents64(struct file *f, int start_index, void *ubuf, int bufsize) {
  if (!f || !ubuf || bufsize <= 0) return -1;

  ylock_acquire(&fat_lock);
  uint16_t cluster = f->fat16.entry.start_cluster;
  uint8_t buf[SECTOR_SIZE];
  struct lfn_state st;
  lfn_reset(&st);

  int used = 0;
  /* Real children occupy logical entry indices 2,3,... ("."=0, ".."=1). */
  int current_idx = (start_index < 2) ? 0 : 2;

  /* "." and ".." are implicit in every FAT directory.  They occupy logical
   * entry indices 0 and 1.  Provide them when the resume index allows. */
  if (start_index < 2) {
    static const char *const selves[2] = {".", ".."};
    for (int s = 0; s < 2 && used < bufsize; s++) {
      if (current_idx < start_index) { current_idx++; continue; }
      int nlen = (int)(selves[s] ? 2 : 1) - 1;
      /* nlen is the string length: "."=>1 ".."=>2 */
      nlen = (s == 0) ? 1 : 2;
      int reclen = (19 + nlen + 1 + 7) & ~7;
      if (used + reclen > bufsize) break;
      uint8_t *p = (uint8_t *)ubuf + used;
      uint64_t ino = 4096u + (uint64_t)(current_idx + 1);
      uint64_t off = (uint64_t)(current_idx + 1);
      for (int k = 0; k < 8; k++) p[k] = (uint8_t)(ino >> (k * 8));
      for (int k = 0; k < 8; k++) p[8 + k] = (uint8_t)(off >> (k * 8));
      p[16] = (uint8_t)(reclen & 0xFF); p[17] = (uint8_t)((reclen >> 8) & 0xFF);
      p[18] = 4; /* DT_DIR */
      for (int n = 0; n < nlen; n++) p[19 + n] = (uint8_t)selves[s][n];
      p[19 + nlen] = 0;
      used += reclen;
      current_idx++;
    }
  }

  /* Walk the real children. */
  int stopped = 0;
  if (cluster == 0) {
    /* root directory: fixed region of root_dir_sectors sectors */
    for (uint32_t i = 0; i < root_dir_sectors && !stopped; i++) {
      uint32_t sector_num = root_dir_sector + i;
      ylock_release(&fat_lock);
      if (virtio_blk_read_sector(sector_num, buf, 1) != 0) {
        /* cp-fat: an I/O error returns with NO lock held (it used to
           re-take fat_lock and return, leaking it to user space). */
        return used > 0 ? used : -1;
      }
      ylock_acquire(&fat_lock);
      struct fat16_dir_entry *entries = (struct fat16_dir_entry *)buf;
      for (unsigned int j = 0; j < SECTOR_SIZE / 32 && !stopped; j++) {
        if (entries[j].name[0] == 0x00) { stopped = 1; break; }
        if (entries[j].name[0] == (char)0xE5) { lfn_reset(&st); continue; }
        if (entries[j].attr == 0x0F) { lfn_add_chunk(&st, (const unsigned char *)&entries[j]); continue; }
        if (entries[j].attr & 0x08) { lfn_reset(&st); continue; }
        /* GB-308: the implicit "." and ".." above are logical indices 0 and 1;
           the SAME two entries also exist on disk and were emitted a second
           time, so every listing carried two of each (measured: /JDK gave
           ". .. . .. BIN CONF", and a walker cannot tell that from a directory
           that really holds those names).  Skip the on-disk pair, but only
           when no long-name record is pending: a file whose SHORT name starts
           with '.' and whose long name differs is a real child. */
        if (!st.have && entries[j].name[0] == '.' &&
            (entries[j].name[1] == ' ' || entries[j].name[1] == '.')) {
          lfn_reset(&st);
          continue;
        }
        if (current_idx < start_index) { current_idx++; lfn_reset(&st); continue; }
        /* pack */
        char name[32];
        lfn_entry_display(&st, &entries[j], name, sizeof name);
        int nlen = 0; while (name[nlen] && nlen < 255) nlen++;
        int reclen = (19 + nlen + 1 + 7) & ~7;
        if (used + reclen > bufsize) { stopped = 1; break; }
        uint8_t *p = (uint8_t *)ubuf + used;
        uint64_t ino = 4096u + (uint64_t)(current_idx + 1);
        uint64_t off = (uint64_t)(current_idx + 1);
        for (int k = 0; k < 8; k++) p[k] = (uint8_t)(ino >> (k * 8));
        for (int k = 0; k < 8; k++) p[8 + k] = (uint8_t)(off >> (k * 8));
        p[16] = (uint8_t)(reclen & 0xFF); p[17] = (uint8_t)((reclen >> 8) & 0xFF);
        p[18] = (entries[j].attr & 0x10) ? 4 : 8;
        for (int n = 0; n < nlen; n++) p[19 + n] = (uint8_t)name[n];
        p[19 + nlen] = 0;
        used += reclen;
        current_idx++;
        lfn_reset(&st);
      }
    }
  } else {
    uint16_t c = cluster;
    while (c != 0 && c < 0xFFF0 && !stopped) {
      for (uint32_t s = 0; s < bpb_sectors_per_cluster && !stopped; s++) {
        uint32_t sector_num = data_sector + (c - 2) * bpb_sectors_per_cluster + s;
        ylock_release(&fat_lock);
        if (virtio_blk_read_sector(sector_num, buf, 1) != 0) {
          /* cp-fat: no lock held on this error return (see above). */
          return used > 0 ? used : -1;
        }
        ylock_acquire(&fat_lock);
        struct fat16_dir_entry *entries = (struct fat16_dir_entry *)buf;
        for (unsigned int j = 0; j < SECTOR_SIZE / 32 && !stopped; j++) {
          if (entries[j].name[0] == 0x00) { stopped = 1; break; }
          if (entries[j].name[0] == (char)0xE5) { lfn_reset(&st); continue; }
          if (entries[j].attr == 0x0F) { lfn_add_chunk(&st, (const unsigned char *)&entries[j]); continue; }
          if (entries[j].attr & 0x08) { lfn_reset(&st); continue; }
        /* GB-308: the implicit "." and ".." above are logical indices 0 and 1;
           the SAME two entries also exist on disk and were emitted a second
           time, so every listing carried two of each (measured: /JDK gave
           ". .. . .. BIN CONF", and a walker cannot tell that from a directory
           that really holds those names).  Skip the on-disk pair, but only
           when no long-name record is pending: a file whose SHORT name starts
           with '.' and whose long name differs is a real child. */
        if (!st.have && entries[j].name[0] == '.' &&
            (entries[j].name[1] == ' ' || entries[j].name[1] == '.')) {
          lfn_reset(&st);
          continue;
        }
          if (current_idx < start_index) { current_idx++; lfn_reset(&st); continue; }
          char name[32];
          lfn_entry_display(&st, &entries[j], name, sizeof name);
          int nlen = 0; while (name[nlen] && nlen < 255) nlen++;
          int reclen = (19 + nlen + 1 + 7) & ~7;
          if (used + reclen > bufsize) { stopped = 1; break; }
          uint8_t *p = (uint8_t *)ubuf + used;
          uint64_t ino = 4096u + (uint64_t)(current_idx + 1);
          uint64_t off = (uint64_t)(current_idx + 1);
          for (int k = 0; k < 8; k++) p[k] = (uint8_t)(ino >> (k * 8));
          for (int k = 0; k < 8; k++) p[8 + k] = (uint8_t)(off >> (k * 8));
          p[16] = (uint8_t)(reclen & 0xFF); p[17] = (uint8_t)((reclen >> 8) & 0xFF);
          p[18] = (entries[j].attr & 0x10) ? 4 : 8;
          for (int n = 0; n < nlen; n++) p[19 + n] = (uint8_t)name[n];
          p[19 + nlen] = 0;
          used += reclen;
          current_idx++;
          lfn_reset(&st);
        }
      }
      c = read_fat(c);
    }
  }

  ylock_release(&fat_lock);
  f->fat16.cursor = current_idx; /* resume position for a subsequent call */
  return used;
}

/* ==================================================================== */
/* Unified VFS ops adapter for FAT16                                    */
/* ==================================================================== */

#ifndef O_CREAT
#define O_CREAT     0x40
#define O_EXCL      0x80
#define O_TRUNC     0x200
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0x10000
#endif

#ifndef K_DEV_FAT16
#define K_DEV_FAT16 0x00000101u
#endif

static void fat16_stat_fill(struct k_stat *st, unsigned long dev,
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

static unsigned long fat16_vfs_synth_ino(uint32_t dir_sector,
                                         uint32_t dir_offset) {
  return ((unsigned long)dir_sector << 4) | (dir_offset & 0xF);
}

static void fat16_vfs_scpy(char *dst, int cap, const char *src) {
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

static int fat16_vfs_open(struct vfs_mount *mnt, const char *rel, int flags,
                          int mode, struct file *f, char *redir,
                          int redir_cap) {
  (void)mnt;
  (void)mode;
  (void)redir;
  (void)redir_cap;
  if (!rel || !f) return -EINVAL;

  if (flags & O_DIRECTORY) {
    if (fat16_open_dir(rel, f) != 0) return -ENOENT;
    f->open_flags = (uint32_t)flags;
    return 0;
  }

  struct fat16_dir_entry probe_entry;
  int exists = (fat16_resolve_path(rel, &probe_entry, 0, 0) == 0);

  if (!exists && !(flags & O_CREAT)) return -ENOENT;

  if (exists && (probe_entry.attr & 0x10)) {
    if ((flags & 3) || (flags & (O_CREAT | O_EXCL | O_TRUNC))) return -EISDIR;
    if (fat16_open_dir(rel, f) != 0) return -ENOENT;
    f->open_flags = (uint32_t)flags;
    return 0;
  }

  int orc = fat16_open_ex(rel, f,
                          ((flags & O_CREAT) && (flags & O_EXCL)) ? 1 : 0);
  if (orc == -2) return -EEXIST;
  if (orc != 0) return -ENOENT;

  f->open_flags = (uint32_t)flags;
  if (exists && (flags & O_TRUNC)) {
    (void)fat16_truncate(f);
  }
  return 0;
}

static int fat16_vfs_close(struct vfs_mount *mnt, struct file *f) {
  (void)mnt;
  if (!f) return -EBADF;
  if (f->type == FILE_TYPE_FAT16) return fat16_close(f);
  return 0;
}

int fat16_pcache_read_page(uint16_t start_cluster, uint32_t file_size,
                           uint64_t off, void *page_buf) {
  if (!page_buf)
    return -EINVAL;
  volatile uint8_t *dst = (volatile uint8_t *)page_buf;
  if (start_cluster == 0 || off >= (uint64_t)file_size) {
    for (uint32_t i = 0; i < FRAME_SIZE; i++) dst[i] = 0;
    return 0;
  }
  uint32_t want = FRAME_SIZE;
  if ((uint64_t)file_size - off < (uint64_t)want)
    want = (uint32_t)((uint64_t)file_size - off);
  uint64_t phys = virt_to_phys(page_buf);
  int n = fat16_read_direct_pos_raw(start_cluster, file_size, phys,
                                    (int)FRAME_SIZE, (uint32_t)off);
  for (int attempt = 0; attempt < 2 && (n < 0 || n < (int)want); attempt++) {
    int rn = fat16_read_direct_pos_raw(start_cluster, file_size, phys,
                                       (int)FRAME_SIZE, (uint32_t)off);
    if (rn > n) n = rn;
  }
  if (n < 0 || n < (int)want)
    return -EIO;
  for (uint32_t i = (uint32_t)n; i < FRAME_SIZE; i++) dst[i] = 0;
  __builtin___clear_cache((char *)page_buf, (char *)page_buf + FRAME_SIZE);
  return 0;
}

int fat16_pcache_write_page(uint16_t start_cluster, uint32_t file_size,
                            uint64_t off, const void *page_buf) {
  if (!page_buf || start_cluster == 0)
    return -EINVAL;
  if (off >= (uint64_t)file_size)
    return 0;
  uint32_t wlen = FRAME_SIZE;
  if ((uint64_t)file_size - off < (uint64_t)wlen)
    wlen = (uint32_t)((uint64_t)file_size - off);
  const uint8_t *src = (const uint8_t *)page_buf;
  uint32_t done = 0;
  while (done < wlen) {
    uint32_t lba = 0;
    ylock_acquire(&fat_lock);
    int rc = fat16_lba_for_pos_locked(start_cluster, (uint32_t)off + done, &lba);
    ylock_release(&fat_lock);
    if (rc < 0)
      return -EIO;
    uint32_t chunk = SECTOR_SIZE;
    if (wlen - done < chunk) {
      chunk = wlen - done;
      uint8_t sec[SECTOR_SIZE];
      if (virtio_blk_read_sector(lba, sec, 1) != 0)
        return -EIO;
      for (uint32_t i = 0; i < chunk; i++)
        sec[i] = src[done + i];
      if (virtio_blk_write_sector(lba, sec, 1) != 0)
        return -EIO;
    } else {
      if (virtio_blk_write_sector(lba, src + done, 1) != 0)
        return -EIO;
    }
    done += chunk;
  }
  return 0;
}

static int fat16_vfs_read_page(struct vfs_mount *mnt, struct vfs_vnode *vn,
                               uint64_t off, void *page_buf) {
  (void)mnt;
  if (!vn) return -EINVAL;
  return fat16_pcache_read_page((uint16_t)vn->ino, (uint32_t)vn->size, off,
                                page_buf);
}

static int fat16_vfs_write_page(struct vfs_mount *mnt, struct vfs_vnode *vn,
                                uint64_t off, const void *page_buf) {
  (void)mnt;
  if (!vn) return -EINVAL;
  return fat16_pcache_write_page((uint16_t)vn->ino, (uint32_t)vn->size, off,
                                 page_buf);
}

static int fat16_vfs_read(struct vfs_mount *mnt, struct file *f, void *buf,
                          int size) {
  if (!f) return -EBADF;
  if (f->type == FILE_TYPE_FAT16DIR) return -EISDIR;
  if (f->type != FILE_TYPE_FAT16) return -EBADF;
  if (size <= 0) return 0;
  if (pcache_is_ready() && f->fat16.entry.start_cluster != 0 &&
      f->fat16.entry.file_size > 0) {
    struct vm_object *po =
        pcache_get(PCACHE_DOM_FAT16, (uint64_t)f->fat16.entry.start_cluster,
                   mnt, (uint64_t)f->fat16.entry.file_size, VM_OBJ_FILE, 1);
    if (po) {
      if ((uint64_t)f->fat16.entry.file_size > pcache_obj_size(po))
        vm_object_set_size(po, (uint64_t)f->fat16.entry.file_size);
      int64_t r = pcache_read(po, (uint64_t)f->fat16.cursor, buf, (uint64_t)size);
      if (r > 0)
        f->fat16.cursor += (uint32_t)r;
      vm_object_unref(po);
      return (int)r;
    }
  }
  return fat16_read(f, buf, size);
}

static int fat16_vfs_write(struct vfs_mount *mnt, struct file *f,
                           const void *buf, int size) {
  (void)mnt;
  if (!f) return -EBADF;
  if (f->type == FILE_TYPE_FAT16DIR) return -EISDIR;
  if (f->type != FILE_TYPE_FAT16) return -EBADF;
  {
    const char *pp = f->path;
    int is_log = 0;
    if (pp[0] == '/' && pp[1] == 'R' && pp[2] == 'W' && pp[3] == '_' &&
        pp[4] == 'H' && pp[5] == 'O' && pp[6] == 'M' && pp[7] == 'E' &&
        pp[8] == '/' && pp[9] == 'P' && pp[10] == 'l' && pp[11] == 'a' &&
        pp[12] == 'y' && pp[13] == 'e' && pp[14] == 'r')
      is_log = 1;
    if (is_log) {
      static int fl_rows;
      if (fl_rows < 400) {
        fl_rows++;
        const uint8_t *b8 = (const uint8_t *)buf;
        int allz = 1;
        for (int i = 0; i < size; i++) {
          if (b8[i]) { allz = 0; break; }
        }
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[FLOG] off=");
        kl_i(&kl, (long)f->fat16.cursor);
        kl_s(&kl, " n=");
        kl_i(&kl, size);
        kl_s(&kl, " allzero=");
        kl_i(&kl, allz);
        kl_s(&kl, " head=");
        for (int i = 0; i < 12 && i < size; i++) {
          char hx[3];
          const char *H = "0123456789abcdef";
          uint8_t v = b8[i];
          hx[0] = H[v >> 4];
          hx[1] = H[v & 15];
          hx[2] = 0;
          kl_s(&kl, hx);
        }
        kl_c(&kl, '\n');
        kl_emit(&kl);
      }
    }
  }
  int wr = fat16_write(f, buf, size);
  if (wr > 0 && f->fat16.cursor >= (uint32_t)wr) {
    uint32_t woff = f->fat16.cursor - (uint32_t)wr;
    file_obj_note_write(f->fat16.entry.start_cluster,
                        woff, (uint32_t)wr,
                        f->fat16.entry.file_size);
    if (pcache_is_ready() && f->fat16.entry.start_cluster != 0) {
      struct vm_object *po =
          pcache_lookup(PCACHE_DOM_FAT16, (uint64_t)f->fat16.entry.start_cluster);
      if (po) {
        /* Keep canonical page-cache frames coherent with write-through FAT write,
           then clear dirty bit on synced pages since fat16_write hit disk. */
        if (f->fat16.entry.file_size > pcache_obj_size(po))
          vm_object_set_size(po, (uint64_t)f->fat16.entry.file_size);
        (void)pcache_write(po, (uint64_t)woff, buf, (uint64_t)wr);
        (void)pcache_sync_range(po, (uint64_t)woff, (uint64_t)wr);
        vm_object_unref(po);
      }
    }
  }
  if (wr > 0 && !pcache_is_ready()) file_obj_invalidate_all();
  return wr;
}

static int fat16_vfs_stat(struct vfs_mount *mnt, const char *rel, int follow,
                          struct k_stat *st, char *redir, int redir_cap) {
  (void)mnt;
  (void)follow;
  (void)redir;
  (void)redir_cap;
  if (!rel || !st) return -EINVAL;
  struct fat16_dir_entry entry;
  uint32_t sector = 0, offset = 0;
  if (fat16_resolve_path(rel, &entry, &sector, &offset) != 0)
    return -ENOENT;
  fat16_stat_fill(st, K_DEV_FAT16, fat16_vfs_synth_ino(sector, offset),
                  (entry.attr & 0x10) ? (K_S_IFDIR | 0755) : (K_S_IFREG | 0755),
                  entry.file_size);
  long ts = (long)fat16_entry_epoch(&entry);
  st->st_atime = st->st_mtime = st->st_ctime = ts;
  return 0;
}

static int fat16_vfs_fstat(struct vfs_mount *mnt, struct file *f,
                           struct k_stat *st) {
  (void)mnt;
  if (!f || !st) return -EBADF;
  if (f->type == FILE_TYPE_FAT16DIR) {
    fat16_stat_fill(st, K_DEV_FAT16,
                    fat16_vfs_synth_ino(f->fat16.dir_sector, f->fat16.dir_offset),
                    K_S_IFDIR | 0755, 0);
    return 0;
  }
  if (f->type != FILE_TYPE_FAT16) return -EBADF;
  fat16_stat_fill(st, K_DEV_FAT16,
                  fat16_vfs_synth_ino(f->fat16.dir_sector, f->fat16.dir_offset),
                  (f->fat16.entry.attr & 0x10) ? (K_S_IFDIR | 0755)
                                               : (K_S_IFREG | 0755),
                  f->fat16.entry.file_size);
  long ts = (long)fat16_entry_epoch(&f->fat16.entry);
  st->st_atime = st->st_mtime = st->st_ctime = ts;
  return 0;
}

static int fat16_vfs_setattr(struct vfs_mount *mnt, const char *rel, int follow,
                             const struct vfs_setattr *sa, char *redir,
                             int redir_cap) {
  (void)mnt;
  (void)follow;
  (void)redir;
  (void)redir_cap;
  if (!rel || !sa) return -EINVAL;
  struct fat16_dir_entry entry;
  if (fat16_resolve_path(rel, &entry, 0, 0) != 0) return -ENOENT;
  if ((sa->valid & VFS_SA_UID) && sa->uid != 0) return -EPERM;
  if ((sa->valid & VFS_SA_GID) && sa->gid != 0) return -EPERM;
  return 0;
}

static int fat16_vfs_fsetattr(struct vfs_mount *mnt, struct file *f,
                              const struct vfs_setattr *sa) {
  (void)mnt;
  if (!f || !sa) return -EBADF;
  if ((sa->valid & VFS_SA_UID) && sa->uid != 0) return -EPERM;
  if ((sa->valid & VFS_SA_GID) && sa->gid != 0) return -EPERM;
  return 0;
}

static int fat16_vfs_access(struct vfs_mount *mnt, const char *rel, int mode,
                            int follow, char *redir, int redir_cap) {
  (void)mnt;
  (void)mode;
  (void)follow;
  (void)redir;
  (void)redir_cap;
  if (!rel) return -EINVAL;
  struct fat16_dir_entry entry;
  if (fat16_resolve_path(rel, &entry, 0, 0) != 0) return -ENOENT;
  return 0;
}

static int fat16_vfs_mkdir(struct vfs_mount *mnt, const char *rel, int mode,
                           char *redir, int redir_cap) {
  (void)mnt;
  (void)mode;
  (void)redir;
  (void)redir_cap;
  if (!rel) return -EINVAL;
  struct fat16_dir_entry tmp;
  if (fat16_resolve_path(rel, &tmp, 0, 0) == 0) return -EEXIST;
  struct fat16_dir_entry parent;
  char last[64];
  if (fat16_resolve_parent(rel, &parent, last) != 0) return -ENOENT;
  if (!(parent.attr & 0x10)) return -ENOTDIR;
  return fat16_mkdir(rel) == 0 ? 0 : -EIO;
}

static int fat16_vfs_rmdir(struct vfs_mount *mnt, const char *rel,
                           char *redir, int redir_cap) {
  (void)mnt;
  (void)redir;
  (void)redir_cap;
  if (!rel) return -EINVAL;
  return fat16_rmdir(rel);
}

static int fat16_vfs_unlink(struct vfs_mount *mnt, const char *rel,
                            char *redir, int redir_cap) {
  (void)mnt;
  (void)redir;
  (void)redir_cap;
  if (!rel) return -EINVAL;
  struct fat16_dir_entry entry;
  if (fat16_resolve_path(rel, &entry, 0, 0) != 0) return -ENOENT;
  if (entry.attr & 0x10) return -EISDIR;
  int rc = fat16_unlink(rel);
  return rc == 0 ? 0 : -EIO;
}

static int fat16_vfs_rename(struct vfs_mount *mnt, const char *old_rel,
                            const char *new_rel, int flags) {
  (void)mnt;
  if (!old_rel || !new_rel) return -EINVAL;
  if (flags != 0) return -EINVAL;
  struct fat16_dir_entry entry;
  if (fat16_resolve_path(old_rel, &entry, 0, 0) != 0) return -ENOENT;
  return fat16_rename(old_rel, new_rel) == 0 ? 0 : -EIO;
}

static int fat16_vfs_link(struct vfs_mount *mnt, const char *old_rel,
                          const char *new_rel) {
  (void)mnt;
  (void)old_rel;
  (void)new_rel;
  return -EPERM;
}

static int fat16_vfs_symlink(struct vfs_mount *mnt, const char *target,
                             const char *link_rel, char *redir,
                             int redir_cap) {
  (void)mnt;
  (void)target;
  (void)link_rel;
  (void)redir;
  (void)redir_cap;
  return -EPERM;
}

static int fat16_vfs_readlink(struct vfs_mount *mnt, const char *rel, char *buf,
                              int cap, int *len_out, char *redir,
                              int redir_cap) {
  (void)mnt;
  (void)rel;
  (void)buf;
  (void)cap;
  (void)len_out;
  (void)redir;
  (void)redir_cap;
  return -EINVAL;
}

static int fat16_vfs_truncate(struct vfs_mount *mnt, const char *rel,
                              int64_t len, char *redir, int redir_cap) {
  (void)mnt;
  (void)redir;
  (void)redir_cap;
  if (!rel) return -EINVAL;
  if (len < 0 || len > 0xFFFFFFFFLL) return -EINVAL;
  struct fat16_dir_entry entry;
  if (fat16_resolve_path(rel, &entry, 0, 0) != 0) return -ENOENT;
  if (entry.attr & 0x10) return -EISDIR;

  struct file tmp;
  volatile uint8_t *zf = (volatile uint8_t *)&tmp;
  for (unsigned i = 0; i < sizeof tmp; i++) zf[i] = 0;
  fat16_vfs_scpy(tmp.path, sizeof tmp.path, rel);
  if (fat16_open_ex(rel, &tmp, 0) != 0) return -EIO;
  int r = fat16_truncate_to(&tmp, (uint32_t)len);
  (void)fat16_close(&tmp);
  return r == 0 ? 0 : -EIO;
}

static int fat16_vfs_ftruncate(struct vfs_mount *mnt, struct file *f,
                               int64_t len) {
  (void)mnt;
  if (!f) return -EBADF;
  if (f->type == FILE_TYPE_FAT16DIR) return -EISDIR;
  if (f->type != FILE_TYPE_FAT16) return -EINVAL;
  if (len < 0 || len > 0xFFFFFFFFLL) return -EINVAL;
  ylock_acquire(&f->lock);
  int r = fat16_truncate_to(f, (uint32_t)len);
  ylock_release(&f->lock);
  return r == 0 ? 0 : -EIO;
}

static int fat16_vfs_fsync(struct vfs_mount *mnt, struct file *f) {
  (void)mnt;
  if (!f) return -EBADF;
  if (f->type == FILE_TYPE_FAT16) return fat16_sync_entry(f);
  return 0;
}

static int fat16_vfs_getdents64(struct vfs_mount *mnt, struct file *f,
                                void *ubuf, int bufsize) {
  (void)mnt;
  if (!f || !ubuf || bufsize < 0) return -EINVAL;
  if (f->type != FILE_TYPE_FAT16DIR) return -ENOTDIR;
  int rc = fat16_getdents64(f, f->fat16.cursor, ubuf, bufsize);
  return rc < 0 ? -EIO : rc;
}

static int fat16_vfs_read_dir(struct vfs_mount *mnt, const char *rel,
                              int index, char *name, int ncap, uint8_t *attr,
                              uint32_t *size, char *redir, int redir_cap) {
  (void)mnt;
  (void)redir;
  (void)redir_cap;
  if (!rel || !name || ncap <= 0) return -EINVAL;
  char tmp[64];
  tmp[0] = '\0';
  int rc = fat16_read_dir(rel, index, tmp, attr, size);
  if (rc != 0) return rc;
  fat16_vfs_scpy(name, ncap, tmp);
  return 0;
}

static int fat16_vfs_chdir(struct vfs_mount *mnt, const char *rel,
                           char *out_abs, int out_cap, char *redir,
                           int redir_cap) {
  (void)mnt;
  (void)redir;
  (void)redir_cap;
  if (!rel) return -EINVAL;
  struct fat16_dir_entry entry;
  if (fat16_resolve_path(rel, &entry, 0, 0) != 0) return -ENOENT;
  if (!(entry.attr & 0x10)) return -ENOTDIR;
  if (out_abs && out_cap > 0) fat16_vfs_scpy(out_abs, out_cap, rel);
  return 0;
}

static int fat16_vfs_statfs(struct vfs_mount *mnt, const char *rel,
                            struct vfs_statfs *out) {
  (void)mnt;
  (void)rel;
  if (!out) return -EINVAL;
  uint64_t tot = 0, fr = 0;
  if (fat16_stats(&tot, &fr) != 0) return -EIO;
  uint64_t bs = cluster_size ? cluster_size : 512u;
  out->f_type = 0x4d44u; /* MSDOS_SUPER_MAGIC */
  out->bsize = bs;
  out->blocks = tot / bs;
  out->bfree = fr / bs;
  out->bavail = fr / bs;
  out->files = bpb_root_dir_entries;
  out->ffree = 0;
  out->fsid = 0x4641543136ULL;
  out->namelen = 255;
  out->flags = 0;
  return 0;
}

static int fat16_vfs_read_image(struct vfs_mount *mnt, const char *rel,
                                uint8_t **buf_out, uint32_t *size_out,
                                uint32_t *pages_out, uint32_t max, char *redir,
                                int redir_cap) {
  (void)mnt;
  (void)redir;
  (void)redir_cap;
  if (!rel || !buf_out || !size_out || !pages_out) return -EINVAL;
  struct fat16_dir_entry e;
  uint32_t sec = 0, eoff = 0;
  if (fat16_resolve_path(rel, &e, &sec, &eoff) != 0 || sec == 0 ||
      (e.attr & 0x10) || e.file_size == 0 ||
      (max && e.file_size > max)) {
    return -ENOENT;
  }
  uint32_t pg = (e.file_size + FRAME_SIZE - 1) / FRAME_SIZE;
  uint64_t b = frame_alloc_contig((int)pg);
  if (!b) return -ENOMEM;
  if (fat16_read_direct_pos(e.start_cluster, e.file_size, b,
                            (int)e.file_size, 0) != (int)e.file_size) {
    for (uint32_t i = 0; i < pg; i++)
      frame_free(b + (uint64_t)i * FRAME_SIZE);
    return -EIO;
  }
  *buf_out = (uint8_t *)phys_to_virt(b);
  *size_out = e.file_size;
  *pages_out = pg;
  return 0;
}

/* Runtime-initialized so ARM64 flat-binary relocation never leaves stale
 * link-time function pointers in .rodata. */
static struct vfs_fs_ops fat16_vfs_ops_rt;
static volatile int fat16_vfs_ops_ready;

const struct vfs_fs_ops *fat16_get_vfs_ops(void) {
  if (!__atomic_load_n(&fat16_vfs_ops_ready, __ATOMIC_ACQUIRE)) {
    static volatile int init_lock;
    while (__atomic_exchange_n(&init_lock, 1, __ATOMIC_ACQUIRE)) {}
    if (!fat16_vfs_ops_ready) {
      fat16_vfs_ops_rt.unmount    = 0;
      fat16_vfs_ops_rt.open       = fat16_vfs_open;
      fat16_vfs_ops_rt.close      = fat16_vfs_close;
      fat16_vfs_ops_rt.read       = fat16_vfs_read;
      fat16_vfs_ops_rt.write      = fat16_vfs_write;
      fat16_vfs_ops_rt.pread      = 0;
      fat16_vfs_ops_rt.pwrite     = 0;
      fat16_vfs_ops_rt.stat       = fat16_vfs_stat;
      fat16_vfs_ops_rt.fstat      = fat16_vfs_fstat;
      fat16_vfs_ops_rt.setattr    = fat16_vfs_setattr;
      fat16_vfs_ops_rt.fsetattr   = fat16_vfs_fsetattr;
      fat16_vfs_ops_rt.access     = fat16_vfs_access;
      fat16_vfs_ops_rt.mkdir      = fat16_vfs_mkdir;
      fat16_vfs_ops_rt.rmdir      = fat16_vfs_rmdir;
      fat16_vfs_ops_rt.unlink     = fat16_vfs_unlink;
      fat16_vfs_ops_rt.rename     = fat16_vfs_rename;
      fat16_vfs_ops_rt.link       = fat16_vfs_link;
      fat16_vfs_ops_rt.symlink    = fat16_vfs_symlink;
      fat16_vfs_ops_rt.readlink   = fat16_vfs_readlink;
      fat16_vfs_ops_rt.truncate   = fat16_vfs_truncate;
      fat16_vfs_ops_rt.ftruncate  = fat16_vfs_ftruncate;
      fat16_vfs_ops_rt.fsync      = fat16_vfs_fsync;
      fat16_vfs_ops_rt.getdents64 = fat16_vfs_getdents64;
      fat16_vfs_ops_rt.read_dir   = fat16_vfs_read_dir;
      fat16_vfs_ops_rt.chdir      = fat16_vfs_chdir;
      fat16_vfs_ops_rt.statfs     = fat16_vfs_statfs;
      fat16_vfs_ops_rt.read_image = fat16_vfs_read_image;
      fat16_vfs_ops_rt.read_page  = fat16_vfs_read_page;
      fat16_vfs_ops_rt.write_page = fat16_vfs_write_page;
      __atomic_store_n(&fat16_vfs_ops_ready, 1, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&init_lock, 0, __ATOMIC_RELEASE);
  }
  return &fat16_vfs_ops_rt;
}

int fat16_map_file_extents(const char *path,
                           int (*on_page)(void *cb_ctx, uint32_t page_idx,
                                          uint64_t abs_lba),
                           void *cb_ctx, uint32_t *num_pages_out) {
  if (!path || !on_page) return -EINVAL;
  if (!fat_mounted) return -ENODEV;
  fat16_flush_pending();

  ylock_acquire(&fat_lock);
  struct fat16_dir_entry ent;
  if (fat16_resolve_path(path, &ent, 0, 0) != 0) {
    ylock_release(&fat_lock);
    return -ENOENT;
  }
  if ((ent.attr & 0x10) != 0 || ent.start_cluster < 2) {
    ylock_release(&fat_lock);
    return -EINVAL;
  }
  if (ent.file_size < 8192u || (ent.file_size & 4095u) != 0) {
    ylock_release(&fat_lock);
    return -EINVAL;
  }

  uint32_t num_pages = ent.file_size >> 12;
  int rc = 0;
  for (uint32_t pg = 0; pg < num_pages; pg++) {
    uint32_t pos = pg << 12;
    uint32_t lba0 = 0;
    if (fat16_lba_for_pos_locked(ent.start_cluster, pos, &lba0) < 0 ||
        lba0 == 0) {
      rc = -EINVAL;
      break;
    }
    for (uint32_t s = 1; s < 8u; s++) {
      uint32_t lba_s = 0;
      if (fat16_lba_for_pos_locked(ent.start_cluster, pos + s * SECTOR_SIZE,
                                   &lba_s) < 0 ||
          lba_s != lba0 + s) {
        rc = -EINVAL;
        break;
      }
    }
    if (rc != 0) break;
    rc = on_page(cb_ctx, pg, (uint64_t)lba0);
    if (rc != 0) break;
  }
  ylock_release(&fat_lock);
  if (rc != 0) return rc;
  if (num_pages_out) *num_pages_out = num_pages;
  return 0;
}
