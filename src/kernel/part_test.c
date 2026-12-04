#ifdef KERNEL_MODE_UNIT_TEST

/*
 * part_test.c - Kernel unit tests for:
 *   1. Byte-wise MBR + GPT partition parser (part_probe)
 *   2. Multi-mount ext2 (two simultaneous ext2 mounts via ext2v_mount_dev)
 *   3. Read-only ext4 extents support (EXT4_FEATURE_INCOMPAT_EXTENTS)
 *   4. Live boot disk consistency check
 */

#include "unit_test.h"
#include "part.h"
#include "ext2.h"
#include "ext2_vfs.h"
#include "fat16.h"
#include "vfs.h"
#include "virtio_blk.h"
#include "frame.h"
#include "fs.h"
#include "errno.h"

static void pt_zero(void *p, uint32_t n) {
  volatile uint8_t *b = (volatile uint8_t *)p;
  for (uint32_t i = 0; i < n; i++) b[i] = 0;
}

static void pt_wr16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void pt_wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void pt_wr64(uint8_t *p, uint64_t v) {
  pt_wr32(p, (uint32_t)v);
  pt_wr32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t pt_crc32(const uint8_t *buf, uint32_t len) {
  uint32_t crc = 0xFFFFFFFFu;
  for (uint32_t i = 0; i < len; i++) {
    crc ^= (uint32_t)buf[i];
    for (int b = 0; b < 8; b++) {
      uint32_t mask = -(crc & 1u);
      crc = (crc >> 1) ^ (0xEDB88320u & mask);
    }
  }
  return ~crc;
}

struct pt_ramdisk {
  uint8_t *base;
  uint32_t nsecs;
};

static int pt_ram_read(void *ctx, uint64_t sec, void *buf, uint32_t count) {
  struct pt_ramdisk *r = (struct pt_ramdisk *)ctx;
  if (!r || !r->base || sec >= r->nsecs || (uint64_t)count > r->nsecs - sec)
    return -1;
  uint8_t *dst = (uint8_t *)buf;
  const uint8_t *src = r->base + sec * 512u;
  for (uint32_t i = 0; i < count * 512u; i++) dst[i] = src[i];
  return 0;
}

static int pt_ram_e2_read(void *ctx, uint64_t sec, void *buf, uint32_t count) {
  return pt_ram_read(ctx, sec, buf, count);
}

static int pt_ram_e2_write(void *ctx, uint64_t sec, const void *buf, uint32_t count) {
  struct pt_ramdisk *r = (struct pt_ramdisk *)ctx;
  if (!r || !r->base || sec >= r->nsecs || (uint64_t)count > r->nsecs - sec)
    return -1;
  uint8_t *dst = r->base + sec * 512u;
  const uint8_t *src = (const uint8_t *)buf;
  for (uint32_t i = 0; i < count * 512u; i++) dst[i] = src[i];
  return 0;
}

static void pt_fill_fat16_bpb(uint8_t *sec, uint32_t total_secs) {
  pt_zero(sec, 512);
  sec[0] = 0xEB; sec[1] = 0x3C; sec[2] = 0x90;
  pt_wr16(sec + 11, 512);
  sec[13] = 4;            /* spc */
  pt_wr16(sec + 14, 1);   /* reserved */
  sec[16] = 2;            /* nfats */
  pt_wr16(sec + 17, 512); /* root entries */
  pt_wr16(sec + 22, total_secs < 512u ? 4u : 64u);  /* sectors per fat */
  if (total_secs <= 65535u) pt_wr16(sec + 19, (uint16_t)total_secs);
  else pt_wr32(sec + 32, total_secs);
  sec[510] = 0x55; sec[511] = 0xAA;
}

/* Format a minimal valid 4 KiB-block ext2 (or ext4 extents) image in `img`.
 * Blocks 0..nblks-1:
 *   blk 0: superblock at byte offset 1024 (sector 2)
 *   blk 1: GDT (1 group)
 *   blk 2: block bitmap
 *   blk 3: inode bitmap
 *   blk 4..5: inode table (inodes 1..32, 256 bytes each -> 16 per 4K block)
 *   blk 6: root dir data block (inode 2)
 *   blk 7..: free / test file blocks
 */
static void pt_format_ext(uint8_t *img, uint32_t nblks, int with_extents) {
  pt_zero(img, nblks * 4096u);
  uint8_t *sb = img + 1024u;
  pt_wr32(sb + 0, 32);              /* s_inodes_count */
  pt_wr32(sb + 4, nblks);           /* s_blocks_count */
  pt_wr32(sb + 8, 0);               /* s_r_blocks_count */
  pt_wr32(sb + 12, nblks - 7u);     /* s_free_blocks_count */
  pt_wr32(sb + 16, 21);             /* s_free_inodes_count */
  pt_wr32(sb + 20, 0);              /* s_first_data_block (4 KiB) */
  pt_wr32(sb + 24, 2);              /* s_log_block_size (4096) */
  pt_wr32(sb + 32, nblks);          /* s_blocks_per_group */
  pt_wr32(sb + 40, 32);             /* s_inodes_per_group */
  pt_wr16(sb + 56, 0xEF53u);        /* s_magic */
  pt_wr16(sb + 58, 1);              /* s_state */
  pt_wr32(sb + 76, 1);              /* s_rev_level */
  pt_wr32(sb + 84, 11);             /* s_first_ino */
  pt_wr16(sb + 88, 256);            /* s_inode_size */
  uint32_t incompat = EXT2_FEATURE_INCOMPAT_FILETYPE;
  if (with_extents) incompat |= EXT4_FEATURE_INCOMPAT_EXTENTS;
  pt_wr32(sb + 96, incompat);
  pt_wr32(sb + 100, EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER);

  /* GDT at block 1 */
  uint8_t *gd = img + 4096u;
  pt_wr32(gd + 0, 2);               /* bg_block_bitmap */
  pt_wr32(gd + 4, 3);               /* bg_inode_bitmap */
  pt_wr32(gd + 8, 4);               /* bg_inode_table */
  pt_wr16(gd + 12, (uint16_t)(nblks - 7u));
  pt_wr16(gd + 14, 21);
  pt_wr16(gd + 16, 1);              /* bg_used_dirs_count */

  /* Block bitmap at block 2: blocks 0..6 used */
  img[2u * 4096u] = 0x7Fu;
  /* Inode bitmap at block 3: inodes 1..11 used */
  img[3u * 4096u] = 0xFFu;
  img[3u * 4096u + 1] = 0x07u;

  /* Root inode (ino 2 -> index 1 at offset 256 in block 4) */
  uint8_t *r = img + 4u * 4096u + 256u;
  pt_wr16(r + 0, EXT2_S_IFDIR | 0755u);
  pt_wr32(r + 4, 4096u);
  pt_wr16(r + 26, 2);
  pt_wr32(r + 28, 8);               /* 512B blocks */
  pt_wr32(r + 40, 6);               /* block[0] = 6 */

  /* Root directory block at block 6: "." and ".." */
  uint8_t *d = img + 6u * 4096u;
  pt_wr32(d + 0, 2); pt_wr16(d + 4, 12); d[6] = 1; d[7] = EXT2_FT_DIR; d[8] = '.';
  pt_wr32(d + 12, 2); pt_wr16(d + 16, (uint16_t)(4096u - 12u));
  d[18] = 2; d[19] = EXT2_FT_DIR; d[20] = '.'; d[21] = '.';
}

static void test_part_mbr_gpt_raw(void) {
  uart_puts("  Running test_part_mbr_gpt_raw...\n");
  tests_run++;

  /* Allocate 256 KiB (64 frames = 512 sectors) for synthetic disk tests */
  uint32_t pages = 64;
  uint64_t pa = frame_alloc_contig((int)pages);
  ASSERT(pa != 0);
  uint8_t *disk = (uint8_t *)phys_to_virt(pa);
  struct pt_ramdisk rd = { disk, pages * 8u };
  struct part_table pt;

  /* 1. Raw FAT16 at LBA 0 */
  pt_zero(disk, pages * 4096u);
  pt_fill_fat16_bpb(disk, 512);
  EXPECT_EQ(part_probe(pt_ram_read, &rd, rd.nsecs, &pt), 0);
  EXPECT_EQ(pt.raw_fat16, 1);
  EXPECT_EQ(pt.scheme, PART_SCHEME_NONE);
  EXPECT_EQ(pt.esp_idx, -1);
  EXPECT_EQ(pt.root_ext2_idx, -1);

  /* 2. MBR with Partition 1 (ESP FAT16 at LBA 16) + Partition 2 (Linux ext2 at LBA 128) */
  pt_zero(disk, pages * 4096u);
  disk[510] = 0x55; disk[511] = 0xAA;
  uint8_t *e1 = disk + 446;
  e1[0] = 0x00; e1[4] = PART_MBR_ESP;
  pt_wr32(e1 + 8, 16); pt_wr32(e1 + 12, 96);
  uint8_t *e2 = disk + 446 + 16;
  e2[0] = 0x00; e2[4] = PART_MBR_LINUX;
  pt_wr32(e2 + 8, 128); pt_wr32(e2 + 12, 256);

  pt_fill_fat16_bpb(disk + 16u * 512u, 96);
  pt_format_ext(disk + 128u * 512u, 32, 0);

  EXPECT_EQ(part_probe(pt_ram_read, &rd, rd.nsecs, &pt), 0);
  EXPECT_EQ(pt.scheme, PART_SCHEME_MBR);
  EXPECT_EQ(pt.raw_fat16, 0);
  EXPECT_EQ(pt.count, 2);
  EXPECT_EQ(pt.esp_idx, 0);
  EXPECT_EQ(pt.root_ext2_idx, 1);
  EXPECT_EQ((int)pt.entries[0].lba_start, 16);
  EXPECT_EQ((int)pt.entries[1].lba_start, 128);
  EXPECT_EQ(pt.entries[0].has_fat16_bpb, 1);
  EXPECT_EQ(pt.entries[1].has_ext2_sb, 1);

  /* 3. GPT with Protective MBR + ESP GUID + Linux GUID */
  pt_zero(disk, 34u * 512u);
  disk[510] = 0x55; disk[511] = 0xAA;
  disk[446 + 4] = PART_MBR_GPT_PMBR;
  pt_wr32(disk + 446 + 8, 1);
  pt_wr32(disk + 446 + 12, rd.nsecs - 1u);

  static const uint8_t G_ESP[16] = {
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B
  };
  static const uint8_t G_LNX[16] = {
    0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47,
    0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4
  };
  uint8_t *ents = disk + 2u * 512u;
  for (int i = 0; i < 16; i++) ents[i] = G_ESP[i];
  ents[16] = 1;
  pt_wr64(ents + 32, 64);
  pt_wr64(ents + 40, 127);

  for (int i = 0; i < 16; i++) ents[128 + i] = G_LNX[i];
  ents[128 + 16] = 2;
  pt_wr64(ents + 128 + 32, 128);
  pt_wr64(ents + 128 + 40, 383);

  pt_fill_fat16_bpb(disk + 64u * 512u, 64);

  uint8_t *hdr = disk + 512u;
  const char *sig = "EFI PART";
  for (int i = 0; i < 8; i++) hdr[i] = (uint8_t)sig[i];
  pt_wr32(hdr + 8, 0x00010000u);
  pt_wr32(hdr + 12, 92);
  pt_wr64(hdr + 24, 1);
  pt_wr64(hdr + 32, rd.nsecs - 1u);
  pt_wr64(hdr + 40, 34);
  pt_wr64(hdr + 48, rd.nsecs - 34u);
  pt_wr64(hdr + 72, 2);
  pt_wr32(hdr + 80, 128);
  pt_wr32(hdr + 84, 128);
  pt_wr32(hdr + 88, pt_crc32(ents, 128u * 128u));
  pt_wr32(hdr + 16, pt_crc32(hdr, 92));

  EXPECT_EQ(part_probe(pt_ram_read, &rd, rd.nsecs, &pt), 0);
  EXPECT_EQ(pt.scheme, PART_SCHEME_GPT);
  EXPECT_EQ(pt.count, 2);
  EXPECT_EQ(pt.esp_idx, 0);
  EXPECT_EQ(pt.root_ext2_idx, 1);
  EXPECT_EQ((int)pt.entries[0].lba_start, 64);
  EXPECT_EQ((int)pt.entries[0].lba_count, 64);
  EXPECT_EQ((int)pt.entries[1].lba_start, 128);
  EXPECT_EQ((int)pt.entries[1].lba_count, 256);

  /* 4. Corrupt GPT header CRC must reject cleanly */
  hdr[16] ^= 0xFFu;
  EXPECT_EQ(part_probe(pt_ram_read, &rd, rd.nsecs, &pt), 0);
  EXPECT_EQ(pt.scheme, PART_SCHEME_NONE);
  EXPECT_EQ(pt.count, 0);

  for (uint32_t i = 0; i < pages; i++)
    frame_free(pa + (uint64_t)i * FRAME_SIZE);
}

static void test_ext4_extents_and_multimount(void) {
  uart_puts("  Running test_ext4_extents_and_multimount...\n");
  tests_run++;

  /* Allocate two 256 KiB ext ramdisks: A (ext2 rw) and B (ext4 extents rw) */
  uint32_t pages = 64;
  uint64_t pa_a = frame_alloc_contig((int)pages);
  uint64_t pa_b = frame_alloc_contig((int)pages);
  ASSERT(pa_a != 0 && pa_b != 0);
  uint8_t *img_a = (uint8_t *)phys_to_virt(pa_a);
  uint8_t *img_b = (uint8_t *)phys_to_virt(pa_b);

  pt_format_ext(img_a, 64, 0);
  pt_format_ext(img_b, 64, 1);

  /* Populate inode 11 in img_b with EXT4_EXTENTS_FL (depth 1 -> index block 10
   * -> leaf data blocks 11..12, sparse hole at lblk 1, unwritten at lblk 2) */
  uint8_t *sb_b = img_b + 1024u;
  uint8_t *gd_b = img_b + 4096u;
  pt_wr32(sb_b + 12, 64u - 13u);
  pt_wr32(sb_b + 16, 20u);
  pt_wr16(gd_b + 12, (uint16_t)(64u - 13u));
  pt_wr16(gd_b + 14, 20u);
  img_b[2u * 4096u] = 0xFFu;
  img_b[2u * 4096u + 1] = 0x1Fu; /* blocks 0..12 used */
  img_b[3u * 4096u + 1] = 0x0Fu; /* inode 11..12 marked */

  uint8_t *in11 = img_b + 4u * 4096u + 10u * 256u;
  pt_wr16(in11 + 0, EXT2_S_IFREG | 0644u);
  pt_wr32(in11 + 4, 4u * 4096u);
  pt_wr16(in11 + 26, 1);
  pt_wr32(in11 + 28, 24);
  pt_wr32(in11 + 32, EXT4_EXTENTS_FL);
  /* Root extent header in block[0..14] (byte offset 40): depth=1, entries=1 */
  uint8_t *eh = in11 + 40;
  pt_wr16(eh + 0, EXT4_EXT_MAGIC);
  pt_wr16(eh + 2, 1);
  pt_wr16(eh + 4, 4);
  pt_wr16(eh + 6, 1); /* depth 1 */
  /* Index entry: ei_block=0 -> leaf block 10 */
  pt_wr32(eh + 12 + 0, 0);
  pt_wr32(eh + 12 + 4, 10);

  /* Leaf node at block 10: depth=0, 3 extents:
   *   [0]: lblk 0, len 1 -> phys 11
   *   [1]: lblk 2, len 32768+1 (unwritten!) -> phys 12
   *   [2]: lblk 3, len 1 -> phys 12
   */
  uint8_t *lh = img_b + 10u * 4096u;
  pt_wr16(lh + 0, EXT4_EXT_MAGIC);
  pt_wr16(lh + 2, 3);
  pt_wr16(lh + 4, 340);
  pt_wr16(lh + 6, 0);
  /* Extent 0 */
  pt_wr32(lh + 12, 0); pt_wr16(lh + 16, 1); pt_wr16(lh + 18, 0); pt_wr32(lh + 20, 11);
  /* Extent 1 (unwritten) */
  pt_wr32(lh + 24, 2); pt_wr16(lh + 28, 32768u + 1u); pt_wr16(lh + 30, 0); pt_wr32(lh + 32, 12);
  /* Extent 2 */
  pt_wr32(lh + 36, 3); pt_wr16(lh + 40, 1); pt_wr16(lh + 42, 0); pt_wr32(lh + 44, 12);

  for (int i = 0; i < 4096; i++) {
    img_b[11u * 4096u + (uint32_t)i] = (uint8_t)('A' + (i % 26));
    img_b[12u * 4096u + (uint32_t)i] = (uint8_t)('0' + (i % 10));
  }

  /* Add "ext4.bin" -> inode 11 into root dir block 6 of img_b */
  uint8_t *d = img_b + 6u * 4096u;
  pt_wr16(d + 16, 12); /* ".." rec_len = 12 */
  uint8_t *e3 = d + 24;
  pt_wr32(e3 + 0, 11);
  pt_wr16(e3 + 4, (uint16_t)(4096u - 24u));
  e3[6] = 8; e3[7] = EXT2_FT_REG;
  const char *fn = "ext4.bin";
  for (int i = 0; i < 8; i++) e3[8 + i] = (uint8_t)fn[i];

  struct pt_ramdisk rda = { img_a, pages * 8u };
  struct pt_ramdisk rdb = { img_b, pages * 8u };
  struct ext2_dev deva = { &rda, pt_ram_e2_read, pt_ram_e2_write, rda.nsecs, 0 };
  struct ext2_dev devb = { &rdb, pt_ram_e2_read, pt_ram_e2_write, rdb.nsecs, 0 };

  struct vfs_mount *ma = ext2v_mount_dev("/PT_EXTA", "ram_a", &deva, 0, 32, 0);
  struct vfs_mount *mb = ext2v_mount_dev("/PT_EXTB", "ram_b", &devb, 0, 32, 0);
  ASSERT(ma != 0);
  ASSERT(mb != 0);

  /* img_b has INCOMPAT_EXTENTS -> must now mount read-write */
  EXPECT_EQ((mb->flags & VFS_MNT_RO) != 0, 0);

  /* Write a file to /PT_EXTA/hello.txt via VFS */
  struct file fa;
  pt_zero(&fa, sizeof fa);
  EXPECT_EQ(vfs_open("/PT_EXTA/hello.txt", 0x40 | 2 /* O_CREAT|O_RDWR */, 0644, &fa), 0);
  const char *msg = "multi-mount-ext2";
  EXPECT_EQ(ma->ops->write(ma, &fa, msg, 16), 16);
  (void)ma->ops->close(ma, &fa);

  /* Read back from /PT_EXTA/hello.txt */
  pt_zero(&fa, sizeof fa);
  EXPECT_EQ(vfs_open("/PT_EXTA/hello.txt", 0, 0, &fa), 0);
  char rbuf[32];
  pt_zero(rbuf, sizeof rbuf);
  EXPECT_EQ(ma->ops->read(ma, &fa, rbuf, 32), 16);
  EXPECT_EQ(rbuf[0], 'm');
  EXPECT_EQ(rbuf[15], '2');
  (void)ma->ops->close(ma, &fa);

  /* Read /PT_EXTB/ext4.bin across extent 0, hole 1, unwritten 2, extent 2 */
  struct file fb;
  pt_zero(&fb, sizeof fb);
  EXPECT_EQ(vfs_open("/PT_EXTB/ext4.bin", 0, 0, &fb), 0);
  uint8_t page0[16], page1[16], page2[16], page3[16];
  EXPECT_EQ(mb->ops->pread(mb, &fb, page0, 16, 0), 16);
  EXPECT_EQ(mb->ops->pread(mb, &fb, page1, 16, 4096), 16);
  EXPECT_EQ(mb->ops->pread(mb, &fb, page2, 16, 8192), 16);
  EXPECT_EQ(mb->ops->pread(mb, &fb, page3, 16, 12288), 16);
  EXPECT_EQ(page0[0], 'A');
  EXPECT_EQ(page0[15], 'P');
  EXPECT_EQ(page1[0], 0);
  EXPECT_EQ(page1[15], 0);
  EXPECT_EQ(page2[0], 0);
  EXPECT_EQ(page2[15], 0);
  EXPECT_EQ(page3[0], '0');
  EXPECT_EQ(page3[9], '9');
  (void)mb->ops->close(mb, &fb);

  /* Write & read back a new file on ext4 extents volume /PT_EXTB */
  struct file fbw;
  pt_zero(&fbw, sizeof fbw);
  EXPECT_EQ(vfs_open("/PT_EXTB/rw.txt", 0x40 | 2 /* O_CREAT|O_RDWR */, 0644, &fbw), 0);
  const char *emsg = "ext4-rw-ok";
  EXPECT_EQ(mb->ops->write(mb, &fbw, emsg, 10), 10);
  (void)mb->ops->close(mb, &fbw);

  pt_zero(&fbw, sizeof fbw);
  EXPECT_EQ(vfs_open("/PT_EXTB/rw.txt", 0, 0, &fbw), 0);
  char erbuf[16];
  pt_zero(erbuf, sizeof erbuf);
  EXPECT_EQ(mb->ops->read(mb, &fbw, erbuf, 16), 10);
  EXPECT_EQ(erbuf[0], 'e');
  EXPECT_EQ(erbuf[9], 'k');
  (void)mb->ops->close(mb, &fbw);

  EXPECT_EQ(vfs_umount("/PT_EXTA"), 0);
  EXPECT_EQ(vfs_umount("/PT_EXTB"), 0);

  /* Unsupported RO_COMPAT flag (0x2000 = PROJECT) -> must mount read-only */
  pt_wr32(sb_b + 100, EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER | 0x2000u);
  mb = ext2v_mount_dev("/PT_EXTB", "ram_b_ro", &devb, 0, 32, 0);
  ASSERT(mb != 0);
  EXPECT_EQ((mb->flags & VFS_MNT_RO) != 0, 1);

  struct file fw;
  pt_zero(&fw, sizeof fw);
  EXPECT_EQ(vfs_open("/PT_EXTB/nope", 0x40 | 1, 0644, &fw), -EROFS);

  EXPECT_EQ(vfs_umount("/PT_EXTB"), 0);

  for (uint32_t i = 0; i < pages; i++) {
    frame_free(pa_a + (uint64_t)i * FRAME_SIZE);
    frame_free(pa_b + (uint64_t)i * FRAME_SIZE);
  }
}

static int live_disk_read(void *ctx, uint64_t sec, void *buf, uint32_t count) {
  (void)ctx;
  return virtio_blk_read_sector(sec, buf, count);
}

static void test_live_boot_layout(void) {
  uart_puts("  Running test_live_boot_layout...\n");
  tests_run++;

  struct part_table pt;
  EXPECT_EQ(part_probe(live_disk_read, 0, virtio_blk_sectors(), &pt), 0);
  if (pt.root_ext2_idx >= 0) {
    EXPECT_EQ(ext2v_root_mount() != 0, 1);
    struct vfs_mount *rm = vfs_resolve_mount("/", 0);
    EXPECT_EQ(rm != 0 && rm->type == VFS_FS_EXT2, 1);
    if (pt.esp_idx >= 0) {
      EXPECT_EQ(fat16_is_mounted(), 1);
      struct vfs_mount *bm = vfs_resolve_mount("/boot", 0);
      EXPECT_EQ(bm != 0 && bm->type == VFS_FS_FAT16, 1);
    }
  } else {
    EXPECT_EQ(pt.raw_fat16, 1);
    struct vfs_mount *rm = vfs_resolve_mount("/", 0);
    EXPECT_EQ(rm != 0 && rm->type == VFS_FS_FAT16, 1);
  }
}

void part_test_suite(void) {
  uart_puts("part_test_suite:\n");
  test_part_mbr_gpt_raw();
  test_ext4_extents_and_multimount();
  test_live_boot_layout();
}

#endif /* KERNEL_MODE_UNIT_TEST */
