/*
 * fsck_ext4.c - Userland FSCKEXT4.BIN (fsck.ext4) utility for HobbyOS.
 *
 * Supports raw ext2/ext3/ext4 images as well as GPT/MBR disk images
 * (auto-detecting the Linux root partition via part_probe()).
 *
 * Exit codes follow standard e2fsck conventions:
 *   0  No errors
 *   1  Filesystem errors corrected
 *   4  Filesystem errors left uncorrected
 *   8  Operational error (usage, open/I/O error, invalid filesystem)
 */

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ext4_fsck.h"
#include "part.h"

struct file_dev_ctx {
  int fd;
  int read_only;
  uint64_t base_lba;
  uint64_t part_sectors;
  uint64_t disk_sectors;
};

static int raw_read_sectors(void *ctx_p, uint64_t sector, void *buf,
                            uint32_t nsec) {
  struct file_dev_ctx *ctx = (struct file_dev_ctx *)ctx_p;
  if (!ctx || ctx->fd < 0) return -1;
  if (sector > ctx->disk_sectors ||
      (uint64_t)nsec > ctx->disk_sectors - sector) {
    return -1;
  }
  uint64_t byte_off = sector * 512ull;
  if (lseek(ctx->fd, (off_t)byte_off, SEEK_SET) != (off_t)byte_off) {
    return -1;
  }
  uint8_t *p = (uint8_t *)buf;
  size_t rem = (size_t)nsec * 512u;
  while (rem > 0) {
    ssize_t r = read(ctx->fd, p, rem);
    if (r <= 0) return -1;
    p += (size_t)r;
    rem -= (size_t)r;
  }
  return 0;
}

static int part_read_sectors(void *ctx_p, uint64_t sector, void *buf,
                             uint32_t nsec) {
  struct file_dev_ctx *ctx = (struct file_dev_ctx *)ctx_p;
  if (!ctx || ctx->fd < 0) return -1;
  if (sector > ctx->part_sectors ||
      (uint64_t)nsec > ctx->part_sectors - sector) {
    return -1;
  }
  return raw_read_sectors(ctx, ctx->base_lba + sector, buf, nsec);
}

static int part_write_sectors(void *ctx_p, uint64_t sector, const void *buf,
                              uint32_t nsec) {
  struct file_dev_ctx *ctx = (struct file_dev_ctx *)ctx_p;
  if (!ctx || ctx->fd < 0 || ctx->read_only) return -1;
  if (sector > ctx->part_sectors ||
      (uint64_t)nsec > ctx->part_sectors - sector) {
    return -1;
  }
  uint64_t byte_off = (ctx->base_lba + sector) * 512ull;
  if (lseek(ctx->fd, (off_t)byte_off, SEEK_SET) != (off_t)byte_off) {
    return -1;
  }
  const uint8_t *p = (const uint8_t *)buf;
  size_t rem = (size_t)nsec * 512u;
  while (rem > 0) {
    ssize_t w = write(ctx->fd, p, rem);
    if (w <= 0) return -1;
    p += (size_t)w;
    rem -= (size_t)w;
  }
  return 0;
}

static void fsck_log_cb(const char *msg) {
  if (!msg) return;
  size_t len = strlen(msg);
  if (len > 0 && msg[len - 1] == '\n') {
    printf("%s", msg);
  } else {
    printf("%s\n", msg);
  }
}

static void print_usage(FILE *out, const char *prog) {
  fprintf(out,
          "Usage: %s [-n | -p | -a | -y] [-f] [-v] [-h] <image-or-device>\n"
          "  -n         No-modify (check read-only, do not replay journal)\n"
          "  -p, -a, -y Automatic repair (preen; default)\n"
          "  -f         Force full 4-pass check even if filesystem is clean\n"
          "  -v         Verbose output\n"
          "  -h,--help  Show this usage message and exit\n",
          prog ? prog : "fsck.ext4");
}

static int select_partition(const struct part_table *pt) {
  if (!pt || (pt->scheme != PART_SCHEME_GPT && pt->scheme != PART_SCHEME_MBR)) {
    return -1;
  }
  if (pt->root_ext2_idx >= 0 && pt->root_ext2_idx < pt->count) {
    return pt->root_ext2_idx;
  }
  /* Even if primary SB is corrupt (so has_ext2_sb == 0), locate Linux FS
   * partition (or partition 2) so ext4_fsck_run() can try backup SB recovery. */
  for (int i = 0; i < pt->count; i++) {
    if (pt->entries[i].valid && pt->entries[i].kind == PART_KIND_LINUX_EXT2) {
      return i;
    }
  }
  for (int i = 0; i < pt->count; i++) {
    if (pt->entries[i].valid && pt->entries[i].index == 2) {
      return i;
    }
  }
  if (pt->count >= 2 && pt->entries[1].valid) {
    return 1;
  }
  return -1;
}

int main(int argc, char **argv) {
  static const struct option long_opts[] = {
      {"help", no_argument, NULL, 'h'},
      {NULL, 0, NULL, 0},
  };

  int opt_n = 0;
  int opt_p = 0;
  int opt_f = 0;
  int opt_v = 0;

  int c;
  while ((c = getopt_long(argc, argv, "npayfvh", long_opts, NULL)) != -1) {
    switch (c) {
    case 'n':
      opt_n = 1;
      break;
    case 'p':
    case 'a':
    case 'y':
      opt_p = 1;
      break;
    case 'f':
      opt_f = 1;
      break;
    case 'v':
      opt_v = 1;
      break;
    case 'h':
      print_usage(stdout, argv[0]);
      return 0;
    default:
      print_usage(stderr, argv[0]);
      return 8;
    }
  }

  if (opt_n && opt_p) {
    fprintf(stderr, "fsck.ext4: options -n and -p/-a/-y are mutually exclusive\n");
    return 8;
  }

  if (optind >= argc) {
    fprintf(stderr, "fsck.ext4: missing <image-or-device> argument\n");
    print_usage(stderr, argv[0]);
    return 8;
  }
  if (optind + 1 < argc) {
    fprintf(stderr, "fsck.ext4: unexpected extra argument '%s'\n",
            argv[optind + 1]);
    return 8;
  }

  const char *path = argv[optind];
  int open_flags = opt_n ? O_RDONLY : O_RDWR;
  int fd = open(path, open_flags);
  if (fd < 0) {
    fprintf(stderr, "fsck.ext4: cannot open '%s': %s\n", path,
            strerror(errno));
    return 8;
  }

  uint64_t total_bytes = 0;
  struct stat st;
  if (fstat(fd, &st) == 0 && st.st_size > 0) {
    total_bytes = (uint64_t)st.st_size;
  } else {
    off_t end_off = lseek(fd, 0, SEEK_END);
    if (end_off > 0) {
      total_bytes = (uint64_t)end_off;
    }
  }
  uint64_t total_sectors = total_bytes / 512ull;
  if (total_sectors < 4) {
    fprintf(stderr, "fsck.ext4: '%s' is too small (%llu bytes)\n", path,
            (unsigned long long)total_bytes);
    close(fd);
    return 8;
  }

  struct file_dev_ctx ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.fd = fd;
  ctx.read_only = opt_n ? 1 : 0;
  ctx.base_lba = 0;
  ctx.part_sectors = total_sectors;
  ctx.disk_sectors = total_sectors;

  struct part_table pt;
  if (part_probe(raw_read_sectors, &ctx, total_sectors, &pt) == 0) {
    int pidx = select_partition(&pt);
    if (pidx >= 0) {
      const struct part_entry *pe = &pt.entries[pidx];
      ctx.base_lba = pe->lba_start;
      ctx.part_sectors = pe->lba_count;
      if (opt_v) {
        printf("fsck.ext4: %s partition %u at LBA %llu (%llu sectors)\n",
               pt.scheme == PART_SCHEME_GPT ? "GPT" : "MBR",
               (unsigned)pe->index, (unsigned long long)pe->lba_start,
               (unsigned long long)pe->lba_count);
      }
    }
  }

  struct ext2_dev dev;
  memset(&dev, 0, sizeof(dev));
  dev.ctx = &ctx;
  dev.read = part_read_sectors;
  dev.write = part_write_sectors;
  dev.nsectors = ctx.part_sectors;
  dev.rwv = NULL;

  struct ext4_fsck_opts opts;
  opts.check_only = opt_n ? 1 : 0;
  opts.preen = opt_n ? 0 : 1; /* default to preen when -n is not passed */
  opts.force = opt_f ? 1 : 0;
  opts.verbose = opt_v ? 1 : 0;
  opts.replay_journal = opt_n ? 0 : 1;

  struct ext4_fsck_stats stats;
  memset(&stats, 0, sizeof(stats));

  int rc = ext4_fsck_run(&dev, &opts, malloc, free, fsck_log_cb, &stats);
  close(fd);

  if (rc < 0) {
    fprintf(stderr, "fsck.ext4: operational/filesystem error on '%s' (rc=%d)\n",
            path, rc);
    return 8;
  }

  printf("%s: %s, %u/%u files, %llu/%llu blocks",
         path,
         stats.is_ext4 ? "ext4" : "ext2",
         (unsigned)stats.inodes_used,
         (unsigned)stats.inodes_total,
         (unsigned long long)stats.blocks_used,
         (unsigned long long)stats.blocks_total);
  if (stats.txns_replayed > 0) {
    printf(", replayed %u txns", (unsigned)stats.txns_replayed);
  }
  if (stats.used_backup_sb) {
    printf(", restored primary sb");
  }
  if (stats.orphans_reclaimed > 0) {
    printf(", orphans_reclaimed=%u", (unsigned)stats.orphans_reclaimed);
  }
  if (stats.issues_found > 0) {
    printf(", issues=%u fixed=%u unfixed=%u",
           (unsigned)stats.issues_found,
           (unsigned)stats.issues_fixed,
           (unsigned)stats.issues_unfixed);
  }
  printf("\n");

  if (rc == EXT4_FSCK_OK) return 0;
  if (rc == EXT4_FSCK_FIXED) return 1;
  if (rc == EXT4_FSCK_UNFIXED) return 4;
  return 8;
}
