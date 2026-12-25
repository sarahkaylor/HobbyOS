#include "install_engine.h"
#include "gpt_writer.h"
#include "fs_format.h"
#include "part.h"
#include "ext2.h"
#include "ext4_fsck.h"
#include "hobbyos_archive_key.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef BLKSSZGET
#define BLKSSZGET    0x1268UL
#endif
#ifndef BLKRRPART
#define BLKRRPART    0x125FUL
#endif
#ifndef BLKGETSIZE64
#define BLKGETSIZE64 0x80081272UL
#endif

/* ---- Small helpers ----------------------------------------------------- */

static void set_err(char *err_buf, size_t err_sz, const char *msg) {
  if (err_buf && err_sz > 0 && msg) {
    snprintf(err_buf, err_sz, "%s", msg);
  }
}

static void emit_progress(install_progress_cb cb, void *ctx,
                          int pct, const char *phase, const char *detail) {
  if (cb) cb(pct, phase ? phase : "", detail ? detail : "", ctx);
}

static void copy_str(char *dst, size_t dst_sz, const char *src) {
  if (!dst || dst_sz == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  snprintf(dst, dst_sz, "%s", src);
}

static const char *path_basename(const char *p) {
  if (!p) return "";
  const char *s = strrchr(p, '/');
  return (s && s[1]) ? (s + 1) : p;
}

static uint32_t engine_now(void) {
  time_t t = time(NULL);
  return (t > 0) ? (uint32_t)t : 1763000000u;
}

static void *engine_alloc_buf(uint32_t n) {
  return calloc(1u, n);
}

static void engine_free_ext2_fs(struct ext2_fs *fs) {
  if (!fs) return;
  for (uint32_t i = 0; i < fs->ncache; i++) {
    free(fs->cache[i].data);
    free(fs->cache[i].pre);
  }
  for (uint32_t i = 0; i < fs->npre_free; i++) {
    free(fs->prepool[i]);
  }
  for (uint32_t i = 0; i < fs->nscratch; i++) {
    free(fs->scratch[i]);
  }
  free(fs);
}

/* ---- Raw block / partition I/O wrappers -------------------------------- */

typedef struct raw_dev_ctx {
  int fd;
  uint64_t base_lba;
  uint64_t nsectors;
  uint8_t *rwv_bounce;
  size_t rwv_bounce_sz;
} raw_dev_ctx_t;

static int raw_read_sectors(void *ctx_p, uint64_t lba, void *buf, uint32_t nsec) {
  const raw_dev_ctx_t *c = (const raw_dev_ctx_t *)ctx_p;
  if (!c || c->fd < 0) return -1;
  if (lba > c->nsectors || (uint64_t)nsec > c->nsectors - lba) return -1;
  uint64_t off = (c->base_lba + lba) * 512ULL;
  uint8_t *dst = (uint8_t *)buf;
  size_t rem = (size_t)nsec * 512u;
  while (rem > 0) {
    ssize_t r = pread(c->fd, dst, rem, (off_t)off);
    if (r <= 0) return -1;
    dst += (size_t)r;
    off += (uint64_t)r;
    rem -= (size_t)r;
  }
  return 0;
}

static int raw_write_sectors(void *ctx_p, uint64_t lba, const void *buf, uint32_t nsec) {
  const raw_dev_ctx_t *c = (const raw_dev_ctx_t *)ctx_p;
  if (!c || c->fd < 0) return -1;
  if (lba > c->nsectors || (uint64_t)nsec > c->nsectors - lba) return -1;
  uint64_t off = (c->base_lba + lba) * 512ULL;
  const uint8_t *src = (const uint8_t *)buf;
  size_t rem = (size_t)nsec * 512u;
  while (rem > 0) {
    ssize_t w = pwrite(c->fd, src, rem, (off_t)off);
    if (w <= 0) return -1;
    src += (size_t)w;
    off += (uint64_t)w;
    rem -= (size_t)w;
  }
  return 0;
}

static int raw_rwv_sectors(void *ctx_p, uint64_t lba, void *const *bufs,
                           uint32_t nbuf, uint32_t nsec_each, int wr) {
  const raw_dev_ctx_t *c = (const raw_dev_ctx_t *)ctx_p;
  if (!c || c->fd < 0 || nbuf == 0) return -1;
  size_t each_bytes = (size_t)nsec_each * 512u;
  uint64_t total_secs = (uint64_t)nbuf * nsec_each;
  if (lba > c->nsectors || total_secs > c->nsectors - lba) return -1;

  if (c->rwv_bounce && nbuf > 1 && (size_t)nbuf * each_bytes <= c->rwv_bounce_sz) {
    if (wr) {
      for (uint32_t i = 0; i < nbuf; i++) {
        memcpy(c->rwv_bounce + (size_t)i * each_bytes, bufs[i], each_bytes);
      }
      return raw_write_sectors(ctx_p, lba, c->rwv_bounce, (uint32_t)total_secs);
    } else {
      if (raw_read_sectors(ctx_p, lba, c->rwv_bounce, (uint32_t)total_secs) != 0) {
        return -1;
      }
      for (uint32_t i = 0; i < nbuf; i++) {
        memcpy(bufs[i], c->rwv_bounce + (size_t)i * each_bytes, each_bytes);
      }
      return 0;
    }
  }

  for (uint32_t i = 0; i < nbuf; i++) {
    uint64_t sec = lba + (uint64_t)i * nsec_each;
    int rc = wr ? raw_write_sectors(ctx_p, sec, bufs[i], nsec_each)
                : raw_read_sectors(ctx_p, sec, bufs[i], nsec_each);
    if (rc != 0) return -1;
  }
  return 0;
}

/* ---- Partition table summary formatting -------------------------------- */

static void summarize_part_table(const struct part_table *pt,
                                 int *scheme_out,
                                 char *summary,
                                 size_t summary_sz) {
  if (!pt) {
    if (scheme_out) *scheme_out = 0;
    copy_str(summary, summary_sz, "Empty / Unpartitioned");
    return;
  }
  if (scheme_out) *scheme_out = pt->scheme;

  if (pt->scheme == PART_SCHEME_NONE) {
    if (pt->raw_fat16) {
      copy_str(summary, summary_sz, "FAT16 (unpartitioned)");
    } else {
      copy_str(summary, summary_sz, "Empty / Unpartitioned");
    }
    return;
  }

  const char *sname = (pt->scheme == PART_SCHEME_GPT) ? "GPT" : "MBR";
  char parts[64];
  parts[0] = '\0';
  size_t pos = 0;
  for (int i = 0; i < pt->count; i++) {
    const struct part_entry *pe = &pt->entries[i];
    if (!pe->valid) continue;
    const char *tag = "data";
    if (pe->kind == PART_KIND_ESP) tag = "ESP";
    else if (pe->kind == PART_KIND_SWAP) tag = "swap";
    else if (pe->has_ext4_sb) tag = "ext4";
    else if (pe->has_ext2_sb || pe->kind == PART_KIND_LINUX_EXT2) tag = "ext2";
    else if (pe->has_fat16_bpb || pe->kind == PART_KIND_FAT16) tag = "FAT16";
    if (pos > 0 && pos + 2 < sizeof(parts)) {
      parts[pos++] = ',';
      parts[pos++] = ' ';
      parts[pos] = '\0';
    }
    int n = snprintf(parts + pos, sizeof(parts) - pos, "%s", tag);
    if (n > 0) pos += (size_t)n;
    if (pos + 4 >= sizeof(parts)) break;
  }

  if (pt->count > 0 && parts[0] != '\0') {
    snprintf(summary, summary_sz, "%s (%d partition%s: %s)",
             sname, pt->count, pt->count == 1 ? "" : "s", parts);
  } else {
    snprintf(summary, summary_sz, "%s (0 partitions)", sname);
  }
}

static int query_fd_geometry(int fd, uint64_t *bytes_out, uint32_t *ssz_out) {
  uint64_t bytes = 0;
  uint32_t ssz = 512u;

  int issz = 0;
  if (ioctl(fd, BLKSSZGET, &issz) == 0 && issz >= 512 && (issz & (issz - 1)) == 0) {
    ssz = (uint32_t)issz;
  }
  uint64_t b64 = 0;
  if (ioctl(fd, BLKGETSIZE64, &b64) == 0 && b64 > 0) {
    bytes = b64;
  }
  if (bytes == 0) {
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size > 0) {
      bytes = (uint64_t)st.st_size;
    } else {
      off_t end = lseek(fd, 0, SEEK_END);
      if (end > 0) bytes = (uint64_t)end;
    }
  }
  if (bytes_out) *bytes_out = bytes;
  if (ssz_out) *ssz_out = ssz;
  return (bytes > 0) ? 0 : -1;
}

/* ---- Public API: defaults & disk probing ------------------------------- */

void install_config_defaults(install_config_t *cfg) {
  if (!cfg) return;
  memset(cfg, 0, sizeof(*cfg));
  copy_str(cfg->source_root, sizeof(cfg->source_root), "/");
  copy_str(cfg->boot_assets_dir, sizeof(cfg->boot_assets_dir), "/boot");
#ifdef __x86_64__
  copy_str(cfg->arch, sizeof(cfg->arch), "x86_64");
#else
  copy_str(cfg->arch, sizeof(cfg->arch), "aarch64");
#endif
  copy_str(cfg->hostname, sizeof(cfg->hostname), "hobbyos");
  copy_str(cfg->timezone, sizeof(cfg->timezone), "UTC");
  copy_str(cfg->locale, sizeof(cfg->locale), "en_US.UTF-8");
  copy_str(cfg->keymap, sizeof(cfg->keymap), "us");
  cfg->net_dhcp = 1;
  copy_str(cfg->username, sizeof(cfg->username), "hobby");
  copy_str(cfg->fullname, sizeof(cfg->fullname), "HobbyOS User");
  copy_str(cfg->desktop, sizeof(cfg->desktop), "icewm");
  copy_str(cfg->apt_url, sizeof(cfg->apt_url), "http://192.168.0.30/hobbyos");
  cfg->esp_mb = 64u;
  cfg->root_mb = 0u;
  cfg->swap_mb = 256u;
  cfg->use_swap_partition = 0;
  cfg->install_bios_limine = 1;
  cfg->dry_run = 0;
}

static void probe_existing_layout(int fd, uint64_t sectors,
                                  int *scheme_out, char *summary, size_t sum_sz) {
  if (fd < 0 || sectors < 4ULL) {
    if (scheme_out) *scheme_out = 0;
    copy_str(summary, sum_sz, "Empty / Unpartitioned");
    return;
  }
  raw_dev_ctx_t rctx = { fd, 0ULL, sectors, NULL, 0 };
  struct part_table pt;
  if (part_probe(raw_read_sectors, &rctx, sectors, &pt) == 0) {
    summarize_part_table(&pt, scheme_out, summary, sum_sz);
  } else {
    if (scheme_out) *scheme_out = 0;
    copy_str(summary, sum_sz, "Unreadable");
  }
}

int install_probe_file_disk(const char *path, const char *model, int is_boot,
                            install_disk_info_t *out) {
  if (!path || !path[0] || !out) return -1;
  memset(out, 0, sizeof(*out));
  copy_str(out->dev_path, sizeof(out->dev_path), path);
  copy_str(out->name, sizeof(out->name), path_basename(path));
  copy_str(out->bus, sizeof(out->bus), "file");
  copy_str(out->model, sizeof(out->model), model ? model : "Disk Image");
  out->is_boot = is_boot ? 1 : 0;

  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;

  uint64_t bytes = 0;
  uint32_t ssz = 512u;
  if (query_fd_geometry(fd, &bytes, &ssz) != 0) {
    close(fd);
    return -1;
  }
  out->sector_size = ssz;
  out->sectors = bytes / ssz;

  int rwfd = open(path, O_RDWR);
  if (rwfd < 0) {
    out->is_readonly = 1;
  } else {
    out->is_readonly = 0;
    close(rwfd);
  }

  probe_existing_layout(fd, out->sectors,
                        &out->existing_scheme,
                        out->existing_summary, sizeof(out->existing_summary));
  close(fd);
  return 0;
}

static int parse_proc_disks_line(const char *line, install_disk_info_t *out) {
  if (!line || !out) return -1;
  memset(out, 0, sizeof(*out));
  out->sector_size = 512u;

  char buf[512];
  copy_str(buf, sizeof(buf), line);

  int got_dev = 0;
  char *save = NULL;
  for (char *tok = strtok_r(buf, " \t\r\n", &save);
       tok != NULL;
       tok = strtok_r(NULL, " \t\r\n", &save)) {
    char *eq = strchr(tok, '=');
    if (!eq) continue;
    *eq = '\0';
    const char *k = tok;
    const char *v = eq + 1;
    if (strcmp(k, "dev") == 0) {
      copy_str(out->dev_path, sizeof(out->dev_path), v);
      copy_str(out->name, sizeof(out->name), path_basename(v));
      got_dev = 1;
    } else if (strcmp(k, "bus") == 0) {
      copy_str(out->bus, sizeof(out->bus), v);
    } else if (strcmp(k, "sectors") == 0) {
      out->sectors = (uint64_t)strtoull(v, NULL, 10);
    } else if (strcmp(k, "sector_size") == 0) {
      out->sector_size = (uint32_t)strtoul(v, NULL, 10);
      if (out->sector_size == 0) out->sector_size = 512u;
    } else if (strcmp(k, "boot") == 0) {
      out->is_boot = atoi(v) ? 1 : 0;
    } else if (strcmp(k, "removable") == 0) {
      out->is_removable = atoi(v) ? 1 : 0;
    } else if (strcmp(k, "ro") == 0) {
      out->is_readonly = atoi(v) ? 1 : 0;
    } else if (strcmp(k, "model") == 0) {
      copy_str(out->model, sizeof(out->model), v);
      for (size_t i = 0; out->model[i]; i++) {
        if (out->model[i] == '_') out->model[i] = ' ';
      }
    }
  }
  return got_dev ? 0 : -1;
}

int install_probe_disks(install_disk_info_t *out, int max_disks) {
  if (!out || max_disks <= 0) return -1;
  FILE *fp = fopen("/proc/disks", "r");
  if (!fp) return 0;

  int cap = (max_disks < INSTALL_MAX_DISKS) ? max_disks : INSTALL_MAX_DISKS;
  int count = 0;
  char line[512];
  while (count < cap && fgets(line, sizeof(line), fp) != NULL) {
    install_disk_info_t info;
    if (parse_proc_disks_line(line, &info) != 0) continue;

    int fd = open(info.dev_path, O_RDONLY);
    if (fd >= 0) {
      if (info.sectors == 0) {
        uint64_t bytes = 0;
        uint32_t ssz = info.sector_size ? info.sector_size : 512u;
        if (query_fd_geometry(fd, &bytes, &ssz) == 0) {
          info.sector_size = ssz;
          info.sectors = bytes / ssz;
        }
      }
      probe_existing_layout(fd, info.sectors,
                            &info.existing_scheme,
                            info.existing_summary, sizeof(info.existing_summary));
      close(fd);
    } else {
      copy_str(info.existing_summary, sizeof(info.existing_summary), "Unknown");
    }
    out[count++] = info;
  }
  fclose(fp);
  return count;
}

/* ---- Validation helpers ------------------------------------------------ */

static int is_valid_hostname(const char *s) {
  if (!s || !s[0]) return 0;
  size_t len = strlen(s);
  if (len > 63) return 0;
  if (s[0] == '-' || s[len - 1] == '-') return 0;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)s[i];
    if (!(isalnum(c) || c == '-')) return 0;
  }
  return 1;
}

static int is_valid_username(const char *s) {
  if (!s || !s[0]) return 0;
  size_t len = strlen(s);
  if (len > 31) return 0;
  if (!(islower((unsigned char)s[0]) || s[0] == '_')) return 0;
  for (size_t i = 1; i < len; i++) {
    unsigned char c = (unsigned char)s[i];
    if (!(islower(c) || isdigit(c) || c == '_' || c == '-')) return 0;
  }
  return 1;
}

static int is_valid_ipv4(const char *s) {
  if (!s || !s[0]) return 0;
  int dots = 0;
  const char *p = s;
  for (int oct = 0; oct < 4; oct++) {
    if (!isdigit((unsigned char)*p)) return 0;
    unsigned long val = 0;
    int digits = 0;
    while (isdigit((unsigned char)*p)) {
      val = val * 10u + (unsigned long)(*p - '0');
      digits++;
      if (digits > 3 || val > 255u) return 0;
      p++;
    }
    if (oct < 3) {
      if (*p != '.') return 0;
      dots++;
      p++;
    }
  }
  return (dots == 3 && *p == '\0') ? 1 : 0;
}

static int should_skip_top_entry(const char *name);

/* ---- directory enumeration ---------------------------------------------
 * libc readdir() goes through SYS_READ_DIR, whose on-wire entry caps names
 * at 31 characters (the FAT16-era AD-13 limit).  A Debian rootfs is full of
 * longer names ("libatk-bridge2.0-0t64:amd64.list", long /usr/share paths),
 * so readdir() hands back a truncated name, lstat() fails on it, and the
 * installer silently skipped those files (127 files lost from
 * /var/lib/dpkg/info alone).  On x86_64 enumerate with getdents64
 * (SYS_GETDENTS64, native 95) over an O_DIRECTORY fd, which returns full
 * names; other targets (and the host test build) keep the libc iterator. */
#if defined(__x86_64__) && !defined(HOST_TEST)
#define INSTALL_USE_GETDENTS64 1
#endif

#ifdef INSTALL_USE_GETDENTS64
#define SYS_GETDENTS64_NATIVE 95
struct hb_dirent64 {
  uint64_t d_ino;
  int64_t d_off;
  uint16_t d_reclen;
  uint8_t d_type;
  char d_name[];
};
static long install_getdents64(int fd, void *buf, long n) {
  long ret;
  register long rdi __asm__("rdi") = fd;
  register long rsi __asm__("rsi") = (long)buf;
  register long rdx __asm__("rdx") = n;
  register long rax __asm__("rax") = SYS_GETDENTS64_NATIVE;
  __asm__ volatile("syscall"
                   : "=a"(ret)
                   : "r"(rdi), "r"(rsi), "r"(rdx), "r"(rax)
                   : "rcx", "r11", "memory");
  return ret;
}
struct dir_listing {
  int fd;
  unsigned char *buf;
  long len;
  long pos;
  char name[300];
};
static int dir_listing_open(struct dir_listing *dl, const char *path) {
  memset(dl, 0, sizeof *dl);
  dl->fd = -1;
  dl->buf = (unsigned char *)malloc(65536);
  if (!dl->buf) return -1;
  dl->fd = open(path, O_RDONLY | O_DIRECTORY);
  if (dl->fd < 0) {
    free(dl->buf);
    dl->buf = NULL;
    return -1;
  }
  return 0;
}
static const char *dir_listing_next(struct dir_listing *dl) {
  for (;;) {
    if (dl->pos < dl->len) {
      struct hb_dirent64 *e = (struct hb_dirent64 *)(dl->buf + dl->pos);
      if (e->d_reclen < 20) {
        dl->pos = dl->len;
        return NULL;
      }
      dl->pos += e->d_reclen;
      if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
      snprintf(dl->name, sizeof dl->name, "%s", e->d_name);
      return dl->name;
    }
    long n = install_getdents64(dl->fd, dl->buf, 65536);
    if (n <= 0) return NULL;
    dl->len = n;
    dl->pos = 0;
  }
}
static void dir_listing_close(struct dir_listing *dl) {
  if (dl->fd >= 0) close(dl->fd);
  free(dl->buf);
  dl->buf = NULL;
}
#else
struct dir_listing {
  DIR *d;
};
static int dir_listing_open(struct dir_listing *dl, const char *path) {
  dl->d = opendir(path);
  return dl->d ? 0 : -1;
}
static const char *dir_listing_next(struct dir_listing *dl) {
  for (;;) {
    struct dirent *de = readdir(dl->d);
    if (!de) return NULL;
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    return de->d_name;
  }
}
static void dir_listing_close(struct dir_listing *dl) { closedir(dl->d); }
#endif

static void measure_tree_bytes(const char *dir, int is_top_level, int depth,
                               uint64_t *bytes_out) {
  if (depth > 16) return;
  struct dir_listing dl;
  if (dir_listing_open(&dl, dir) != 0) return;
  const char *dname;
  while ((dname = dir_listing_next(&dl)) != NULL) {
    if (is_top_level && should_skip_top_entry(dname)) {
      continue;
    }
    char path[1024];
    size_t slen = strlen(dir);
    if (slen > 0 && dir[slen - 1] == '/') {
      snprintf(path, sizeof(path), "%s%s", dir, dname);
    } else {
      snprintf(path, sizeof(path), "%s/%s", dir, dname);
    }
    struct stat st;
    if (lstat(path, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      *bytes_out += 4096ULL;
      measure_tree_bytes(path, 0, depth + 1, bytes_out);
    } else if (S_ISREG(st.st_mode)) {
      uint64_t sz = (st.st_size > 0) ? (uint64_t)st.st_size : 0ULL;
      *bytes_out += ((sz + 4095ULL) & ~4095ULL);
    }
  }
  dir_listing_close(&dl);
}

int install_validate_config(const install_config_t *cfg,
                            const install_disk_info_t *disk,
                            char *err_buf, size_t err_sz) {
  if (!cfg || !disk) {
    set_err(err_buf, err_sz, "Missing configuration or disk information");
    return -1;
  }
  if (!cfg->target_dev[0]) {
    set_err(err_buf, err_sz, "No target device selected");
    return -1;
  }
  if (disk->dev_path[0] && strcmp(cfg->target_dev, disk->dev_path) != 0) {
    set_err(err_buf, err_sz, "Selected disk does not match target_dev");
    return -1;
  }
  if (disk->is_boot) {
    set_err(err_buf, err_sz, "Protected: cannot install onto the live boot disk");
    return -1;
  }
  if (disk->is_readonly) {
    set_err(err_buf, err_sz, "Target disk is read-only");
    return -1;
  }
  if (disk->sector_size != 512u) {
    set_err(err_buf, err_sz, "Unsupported sector size (only 512-byte sectors supported)");
    return -1;
  }
  if (cfg->esp_mb < 32u || cfg->esp_mb > 1024u) {
    set_err(err_buf, err_sz, "ESP size must be between 32 and 1024 MiB");
    return -1;
  }
  if (cfg->swap_mb > INSTALL_SWAP_MAX_MB) {
    set_err(err_buf, err_sz, "Swap size cannot exceed 32768 MiB (32 GiB)");
    return -1;
  }
  if (strcmp(cfg->arch, "x86_64") != 0 && strcmp(cfg->arch, "aarch64") != 0) {
    set_err(err_buf, err_sz, "Architecture must be 'x86_64' or 'aarch64'");
    return -1;
  }
  if (strcmp(cfg->desktop, "icewm") != 0) {
    set_err(err_buf, err_sz, "Desktop must be 'icewm' (only permitted desktop environment)");
    return -1;
  }
  if (!is_valid_hostname(cfg->hostname)) {
    set_err(err_buf, err_sz, "Invalid hostname (use 1-63 alphanumeric/hyphen chars)");
    return -1;
  }
  if (!is_valid_username(cfg->username)) {
    set_err(err_buf, err_sz, "Invalid username (lowercase letters, digits, '_' or '-')");
    return -1;
  }
  if (!cfg->source_root[0] || !cfg->boot_assets_dir[0]) {
    set_err(err_buf, err_sz, "Source root and boot assets directories are required");
    return -1;
  }
  if (!cfg->net_dhcp) {
    if (!is_valid_ipv4(cfg->net_ip)) {
      set_err(err_buf, err_sz, "Invalid static IPv4 address");
      return -1;
    }
    if (!is_valid_ipv4(cfg->net_mask)) {
      set_err(err_buf, err_sz, "Invalid static netmask");
      return -1;
    }
    if (cfg->net_gw[0] && !is_valid_ipv4(cfg->net_gw)) {
      set_err(err_buf, err_sz, "Invalid gateway IPv4 address");
      return -1;
    }
    if (cfg->net_dns[0] && !is_valid_ipv4(cfg->net_dns)) {
      set_err(err_buf, err_sz, "Invalid DNS IPv4 address");
      return -1;
    }
  }

  /* Verify disk size fits GPT + ESP + root (payload + metadata + swapfile) + swap partition. */
  uint64_t payload_bytes = 0;
  if (!cfg->dry_run &&
      (strcmp(cfg->source_root, "/") != 0 || access("/proc/disks", F_OK) == 0)) {
    measure_tree_bytes(cfg->source_root, 1, 0, &payload_bytes);
  }
  uint64_t est_root_bytes = (payload_bytes * 115ULL) / 100ULL +
                            (16ULL * 1024ULL * 1024ULL);
  if (!cfg->use_swap_partition && cfg->swap_mb > 0) {
    est_root_bytes += (uint64_t)cfg->swap_mb * 1024ULL * 1024ULL;
  }
  uint32_t est_root_mb = (uint32_t)((est_root_bytes + (1024ULL * 1024ULL - 1ULL)) /
                                    (1024ULL * 1024ULL));
  if (est_root_mb < 32u) est_root_mb = 32u;

  uint32_t min_root_mb = est_root_mb;
  if (cfg->root_mb > 0) {
    if (cfg->root_mb < 32u) {
      set_err(err_buf, err_sz, "Root partition must be at least 32 MiB");
      return -1;
    }
    if (cfg->root_mb < est_root_mb) {
      if (err_buf && err_sz > 0) {
        snprintf(err_buf, err_sz,
                 "Root partition (%u MiB) too small for OS payload + swapfile (need %u MiB)",
                 (unsigned)cfg->root_mb, (unsigned)est_root_mb);
      }
      return -1;
    }
    min_root_mb = cfg->root_mb;
  }

  uint64_t swap_secs = (cfg->use_swap_partition && cfg->swap_mb > 0)
                           ? (uint64_t)cfg->swap_mb * 2048ULL
                           : 0ULL;
  uint64_t req_secs = GPT_P1_START_LBA + (uint64_t)cfg->esp_mb * 2048ULL +
                      (uint64_t)min_root_mb * 2048ULL + swap_secs + 34ULL;
  if (disk->sectors < req_secs) {
    if (err_buf && err_sz > 0) {
      snprintf(err_buf, err_sz,
               "Disk too small (%llu MiB available, need at least %llu MiB)",
               (unsigned long long)(disk->sectors / 2048ULL),
               (unsigned long long)((req_secs + 2047ULL) / 2048ULL));
    }
    return -1;
  }
  return 0;
}

/* ---- Asset & rootfs file helpers --------------------------------------- */

static int read_entire_file(const char *path, uint8_t **data_out, size_t *len_out) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size < 0) {
    close(fd);
    return -1;
  }
  size_t sz = (size_t)st.st_size;
  uint8_t *buf = (uint8_t *)malloc(sz > 0 ? sz : 1u);
  if (!buf) {
    close(fd);
    return -1;
  }
  size_t got = 0;
  while (got < sz) {
    ssize_t r = read(fd, buf + got, sz - got);
    if (r <= 0) {
      free(buf);
      close(fd);
      return -1;
    }
    got += (size_t)r;
  }
  close(fd);
  *data_out = buf;
  *len_out = sz;
  return 0;
}

static int find_boot_asset(const char *boot_dir, const char *sub_rel,
                           const char *flat_name, char *out, size_t out_sz) {
  struct stat st;
  snprintf(out, out_sz, "%s/%s", boot_dir, sub_rel);
  if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) return 0;
  snprintf(out, out_sz, "%s/%s", boot_dir, flat_name);
  if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) return 0;
  return -1;
}

static int ext2_mkdir_p(struct ext2_fs *fs, const char *abs_path, uint16_t perm,
                        uint32_t *ino_out) {
  char cur_path[EXT2_PATH_MAX];
  copy_str(cur_path, sizeof(cur_path), abs_path);
  uint32_t parent = EXT2_ROOT_INO;
  char *p = cur_path;
  while (*p == '/') p++;
  if (!*p) {
    if (ino_out) *ino_out = EXT2_ROOT_INO;
    return 0;
  }
  while (*p) {
    char *slash = strchr(p, '/');
    int len = slash ? (int)(slash - p) : (int)strlen(p);
    if (len > 0) {
      uint32_t child = 0;
      int rc = ext2_lookup(fs, parent, p, len, &child);
      if (rc == -ENOENT) {
        rc = ext2_mkdir(fs, parent, p, len, perm, &child);
        if (rc != 0) return rc;
      } else if (rc != 0) {
        return rc;
      }
      parent = child;
    }
    if (!slash) break;
    p = slash + 1;
    while (*p == '/') p++;
  }
  if (ino_out) *ino_out = parent;
  return 0;
}

static int ext2_write_whole_file(struct ext2_fs *fs, const char *abs_path,
                                 const void *data, size_t len, uint16_t perm) {
  char dir_part[EXT2_PATH_MAX];
  copy_str(dir_part, sizeof(dir_part), abs_path);
  char *last_slash = strrchr(dir_part, '/');
  if (!last_slash) return -EINVAL;
  const char *name = last_slash + 1;
  int nlen = (int)strlen(name);
  if (nlen <= 0) return -EINVAL;

  uint32_t dir_ino = EXT2_ROOT_INO;
  if (last_slash != dir_part) {
    *last_slash = '\0';
    int mrc = ext2_mkdir_p(fs, dir_part, 0755u, &dir_ino);
    if (mrc != 0) return mrc;
  }

  uint32_t ino = 0;
  int rc = ext2_lookup(fs, dir_ino, name, nlen, &ino);
  if (rc == 0) {
    /* A pre-existing non-regular entry (a Debian rootfs ships
       /etc/vconsole.conf as a symlink) cannot be truncated into a file: drop
       the link first and create a regular file in its place. */
    struct ext2_stat est;
    if (ext2_stat(fs, ino, &est) == 0 && (est.mode & 0170000u) != 0100000u) {
      int urc = ext2_unlink(fs, dir_ino, name, nlen);
      if (urc != 0) return urc;
      rc = -ENOENT;
    }
  }
  if (rc == 0) {
    rc = ext2_truncate(fs, ino, 0ULL);
    if (rc != 0) return rc;
  } else if (rc == -ENOENT) {
    rc = ext2_create(fs, dir_ino, name, nlen, perm, &ino);
    if (rc != 0) return rc;
  } else {
    return rc;
  }

  const uint8_t *src = (const uint8_t *)data;
  uint64_t off = 0;
  while (off < len) {
    size_t chunk = len - (size_t)off;
    if (chunk > 65536u) chunk = 65536u;
    int64_t w = ext2_write(fs, ino, off, src + off, chunk);
    if (w <= 0) return (w < 0) ? (int)w : -EIO;
    off += (uint64_t)w;
  }

  struct ext2_attr attr;
  memset(&attr, 0, sizeof(attr));
  attr.valid = EXT2_ATTR_MODE | EXT2_ATTR_UID | EXT2_ATTR_GID |
               EXT2_ATTR_ATIME | EXT2_ATTR_MTIME;
  attr.mode = perm;
  uint32_t now_ts = engine_now();
  attr.atime = now_ts;
  attr.mtime = now_ts;
  (void)ext2_setattr(fs, ino, &attr);
  return 0;
}

static int ext2_write_text_file(struct ext2_fs *fs, const char *abs_path,
                                const char *text, uint16_t perm) {
  return ext2_write_whole_file(fs, abs_path, text, strlen(text), perm);
}

static int should_skip_top_entry(const char *name) {
  static const char *const skip_list[] = {
    "proc", "dev", "tmp", "boot", "sys", "lost+found",
    "boot-assets", "INSTALL.MODE", "install.mode", NULL
  };
  for (int i = 0; skip_list[i]; i++) {
    if (strcmp(name, skip_list[i]) == 0) return 1;
  }
  return 0;
}

static int has_exec_suffix_or_dir(const char *rel_path, const char *name) {
  size_t len = strlen(name);
  if (len >= 4) {
    const char *ext = name + len - 4;
    if (strcasecmp(ext, ".bin") == 0 || strcasecmp(ext, ".elf") == 0) return 1;
  }
  if (len >= 3) {
    const char *ext = name + len - 3;
    if (strcasecmp(ext, ".sh") == 0 || strcasecmp(ext, ".so") == 0) return 1;
  }
  if (strstr(name, ".so.") != NULL || strncmp(name, "ld-", 3) == 0) return 1;
  if (strncmp(rel_path, "/bin/", 5) == 0 ||
      strncmp(rel_path, "/sbin/", 6) == 0 ||
      strncmp(rel_path, "/usr/bin/", 9) == 0 ||
      strncmp(rel_path, "/usr/sbin/", 10) == 0) {
    return 1;
  }
  return 0;
}

/* Apply ownership first and mode second: ext2_setattr() clears setuid/setgid
 * bits when uid/gid change, so a combined owner+mode call would strip the
 * setuid bits a Debian rootfs relies on (sudo, chrome-sandbox, pkexec). */
static void apply_owner_then_mode(struct ext2_fs *fs, uint32_t ino,
                                  const struct stat *st, uint16_t perm) {
  struct ext2_attr oa;
  memset(&oa, 0, sizeof(oa));
  oa.valid = EXT2_ATTR_UID | EXT2_ATTR_GID;
  oa.uid = (uint32_t)st->st_uid;
  oa.gid = (uint32_t)st->st_gid;
  (void)ext2_setattr(fs, ino, &oa);
  struct ext2_attr ma;
  memset(&ma, 0, sizeof(ma));
  ma.valid = EXT2_ATTR_MODE;
  ma.mode = perm;
  (void)ext2_setattr(fs, ino, &ma);
}

static int copy_tree_recursive(struct ext2_fs *fs,
                               const char *src_dir,
                               const char *dst_rel,
                               uint32_t dst_dir_ino,
                               int is_top_level,
                               uint8_t *copy_buf,
                               size_t copy_buf_sz,
                               uint64_t *files_copied,
                               char *err_buf,
                               size_t err_sz) {
  struct dir_listing dl;
  if (dir_listing_open(&dl, src_dir) != 0) {
    if (err_buf && err_sz > 0) {
      snprintf(err_buf, err_sz, "Failed opening source directory '%s'", src_dir);
    }
    return -1;
  }

  const char *dname;
  while ((dname = dir_listing_next(&dl)) != NULL) {
    if (is_top_level && should_skip_top_entry(dname)) {
      continue;
    }

    char src_path[1024];
    size_t slen = strlen(src_dir);
    if (slen > 0 && src_dir[slen - 1] == '/') {
      snprintf(src_path, sizeof(src_path), "%s%s", src_dir, dname);
    } else {
      snprintf(src_path, sizeof(src_path), "%s/%s", src_dir, dname);
    }

    char child_rel[EXT2_PATH_MAX];
    if (strcmp(dst_rel, "/") == 0) {
      snprintf(child_rel, sizeof(child_rel), "/%s", dname);
    } else {
      snprintf(child_rel, sizeof(child_rel), "%s/%s", dst_rel, dname);
    }

    struct stat st;
    if (lstat(src_path, &st) != 0) {
      continue;
    }

    int nlen = (int)strlen(dname);
    if (nlen <= 0 || nlen > EXT2_NAME_MAX) continue;

    if (S_ISDIR(st.st_mode)) {
      uint16_t perm = (uint16_t)(st.st_mode & 07777u);
      if (perm == 0) perm = 0755u;
      uint32_t sub_ino = 0;
      int rc = ext2_lookup(fs, dst_dir_ino, dname, nlen, &sub_ino);
      if (rc == -ENOENT) {
        rc = ext2_mkdir(fs, dst_dir_ino, dname, nlen, perm, &sub_ino);
      }
      if (rc != 0) {
        dir_listing_close(&dl);
        if (err_buf && err_sz > 0) {
          snprintf(err_buf, err_sz, "Failed creating dir '%s' (err=%d)", child_rel, rc);
        }
        return -1;
      }
      apply_owner_then_mode(fs, sub_ino, &st, perm);
      if (copy_tree_recursive(fs, src_path, child_rel, sub_ino, 0,
                              copy_buf, copy_buf_sz,
                              files_copied, err_buf, err_sz) != 0) {
        dir_listing_close(&dl);
        return -1;
      }
    } else if (S_ISLNK(st.st_mode)) {
      char target[1024];
      long rlen = readlink(src_path, target, sizeof(target) - 1);
      if (rlen > 0 && rlen < (long)sizeof(target)) {
        target[rlen] = '\0';
        uint32_t lino = 0;
        int rc = ext2_lookup(fs, dst_dir_ino, dname, nlen, &lino);
        if (rc == 0) {
          (void)ext2_unlink(fs, dst_dir_ino, dname, nlen);
        }
        rc = ext2_symlink(fs, dst_dir_ino, dname, nlen, target, (int)rlen, &lino);
        if (rc != 0) {
          dir_listing_close(&dl);
          if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "Failed creating symlink '%s' (err=%d)", child_rel, rc);
          }
          return -1;
        }
        (*files_copied)++;
      }
    } else if (S_ISREG(st.st_mode)) {
      int sfd = open(src_path, O_RDONLY);
      if (sfd < 0) continue;

      uint16_t perm = (uint16_t)(st.st_mode & 07777u);
      if (perm == 0) perm = 0644u;

      uint32_t fino = 0;
      int rc = ext2_lookup(fs, dst_dir_ino, dname, nlen, &fino);
      if (rc == 0) {
        rc = ext2_truncate(fs, fino, 0ULL);
      } else if (rc == -ENOENT) {
        rc = ext2_create(fs, dst_dir_ino, dname, nlen, perm, &fino);
      }
      if (rc != 0) {
        close(sfd);
        dir_listing_close(&dl);
        if (err_buf && err_sz > 0) {
          snprintf(err_buf, err_sz, "Failed creating file '%s' (err=%d)", child_rel, rc);
        }
        return -1;
      }

      uint64_t off = 0;
      int first_chunk = 1;
      int is_magic_exec = 0;
      ssize_t rn;
      while ((rn = read(sfd, copy_buf, copy_buf_sz)) > 0) {
        if (first_chunk) {
          first_chunk = 0;
          if ((rn >= 4 && copy_buf[0] == 0x7Fu && copy_buf[1] == 'E' &&
               copy_buf[2] == 'L' && copy_buf[3] == 'F') ||
              (rn >= 2 && copy_buf[0] == '#' && copy_buf[1] == '!')) {
            is_magic_exec = 1;
          }
        }
        int64_t wr = ext2_write(fs, fino, off, copy_buf, (uint64_t)rn);
        if (wr != rn) {
          close(sfd);
          dir_listing_close(&dl);
          if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "Write failed on '%s' (err=%lld)",
                     child_rel, (long long)wr);
          }
          return -1;
        }
        off += (uint64_t)rn;
      }
      close(sfd);

      if ((perm & 0111u) == 0 &&
          (is_magic_exec || has_exec_suffix_or_dir(child_rel, dname))) {
        perm = 0755u;
      }

      apply_owner_then_mode(fs, fino, &st, perm);
      struct ext2_attr attr;
      memset(&attr, 0, sizeof(attr));
      attr.valid = EXT2_ATTR_ATIME | EXT2_ATTR_MTIME;
      attr.atime = (st.st_mtime > 0) ? (int64_t)st.st_mtime : (int64_t)engine_now();
      attr.mtime = attr.atime;
      (void)ext2_setattr(fs, fino, &attr);
      (*files_copied)++;
    }
  }

  dir_listing_close(&dl);
  return 0;
}

static int create_ext2_swapfile(struct ext2_fs *fs, uint32_t swap_mb,
                                char *err_buf, size_t err_sz) {
  if (swap_mb == 0) return 0;
  uint64_t total_pages = (uint64_t)swap_mb * 256ULL; /* 256 * 4KiB = 1 MiB */
  if (total_pages < 2ULL) return 0;
  uint64_t max_pages = (uint64_t)INSTALL_SWAP_MAX_MB * 256ULL;
  if (total_pages > max_pages) total_pages = max_pages;

  struct ext2_statfs sfs;
  if (ext2_statfs(fs, &sfs) == 0) {
    uint64_t free_bytes = sfs.bavail * (uint64_t)sfs.bsize;
    uint64_t need_bytes = total_pages * 4096ULL + 256ULL * 1024ULL;
    if (free_bytes < need_bytes) {
      if (err_buf && err_sz > 0) {
        snprintf(err_buf, err_sz,
                 "Insufficient free space for %u MiB /swapfile (%llu MiB free)",
                 (unsigned)swap_mb,
                 (unsigned long long)(free_bytes / (1024ULL * 1024ULL)));
      }
      return -1;
    }
  }

  uint32_t ino = 0;
  int rc = ext2_lookup(fs, EXT2_ROOT_INO, "swapfile", 8, &ino);
  if (rc == 0) {
    rc = ext2_truncate(fs, ino, 0ULL);
  } else if (rc == -ENOENT) {
    rc = ext2_create(fs, EXT2_ROOT_INO, "swapfile", 8, 0600u, &ino);
  }
  if (rc != 0) {
    set_err(err_buf, err_sz, "Failed creating /swapfile");
    return -1;
  }

  size_t buf_blocks = 64u; /* 256 KiB chunk buffer */
  uint8_t *buf = (uint8_t *)calloc(buf_blocks, 4096u);
  if (!buf) {
    buf_blocks = 16u; /* 64 KiB fallback */
    buf = (uint8_t *)calloc(buf_blocks, 4096u);
  }
  if (!buf) {
    set_err(err_buf, err_sz, "Out of memory creating /swapfile");
    return -1;
  }
  swap_build_header_page(buf, (uint32_t)total_pages);
  if (ext2_write(fs, ino, 0ULL, buf, 4096ULL) != 4096LL) {
    free(buf);
    set_err(err_buf, err_sz, "Failed writing /swapfile header");
    return -1;
  }

  size_t buf_bytes = buf_blocks * 4096u;
  memset(buf, 0, buf_bytes);
  uint64_t off = 4096ULL;
  uint64_t total_bytes = total_pages * 4096ULL;
  while (off < total_bytes) {
    uint64_t chunk = total_bytes - off;
    if (chunk > (uint64_t)buf_bytes) chunk = (uint64_t)buf_bytes;
    if (ext2_write(fs, ino, off, buf, chunk) != (int64_t)chunk) {
      free(buf);
      set_err(err_buf, err_sz, "Out of space writing /swapfile");
      return -1;
    }
    off += chunk;
  }
  free(buf);
  return 0;
}

static int write_target_configs(struct ext2_fs *fs,
                                const install_config_t *cfg,
                                const gpt_layout_t *layout,
                                char *err_buf,
                                size_t err_sz) {
  static const char *const base_dirs[] = {
    "/boot", "/dev", "/proc", "/sys", "/tmp",
    "/etc", "/etc/network", "/etc/apt", "/etc/apt/sources.list.d",
    "/etc/apt/apt.conf.d", "/etc/apt/preferences.d",
    "/usr/share/keyrings",
    "/home", "/root", "/var", "/var/log", NULL
  };
  for (int i = 0; base_dirs[i]; i++) {
    if (ext2_mkdir_p(fs, base_dirs[i],
                     strcmp(base_dirs[i], "/tmp") == 0 ? 01777u : 0755u,
                     NULL) != 0) {
      set_err(err_buf, err_sz, "Failed creating base directory on target");
      return -1;
    }
  }

  char home_dir[96];
  snprintf(home_dir, sizeof(home_dir), "/home/%s", cfg->username);
  (void)ext2_mkdir_p(fs, home_dir, 0755u, NULL);

  char buf[2048];
  const char *fail_path = "target configuration";

  /* /etc/hostname */
  snprintf(buf, sizeof(buf), "%s\n", cfg->hostname);
  fail_path = "/etc/hostname";
  if (ext2_write_text_file(fs, "/etc/hostname", buf, 0644u) != 0) goto wr_err;

  /* /etc/timezone */
  snprintf(buf, sizeof(buf), "%s\n", cfg->timezone);
  fail_path = "/etc/timezone";
  if (ext2_write_text_file(fs, "/etc/timezone", buf, 0644u) != 0) goto wr_err;

  /* /etc/locale.conf */
  snprintf(buf, sizeof(buf), "LANG=%s\n", cfg->locale);
  fail_path = "/etc/locale.conf";
  if (ext2_write_text_file(fs, "/etc/locale.conf", buf, 0644u) != 0) goto wr_err;

  /* /etc/vconsole.conf */
  snprintf(buf, sizeof(buf), "KEYMAP=%s\n", cfg->keymap);
  fail_path = "/etc/vconsole.conf";
  if (ext2_write_text_file(fs, "/etc/vconsole.conf", buf, 0644u) != 0) goto wr_err;

  /* /etc/fstab */
  char p1_uuid[40], p2_uuid[40], p3_uuid[40];
  gpt_format_guid(layout->p1_guid, p1_uuid, sizeof(p1_uuid));
  gpt_format_guid(layout->p2_guid, p2_uuid, sizeof(p2_uuid));
  if (layout->p3_count > 0) {
    gpt_format_guid(layout->p3_guid, p3_uuid, sizeof(p3_uuid));
    snprintf(buf, sizeof(buf),
             "# /etc/fstab: static file system information.\n"
             "PARTUUID=%s  /      ext4  defaults  0  1\n"
             "PARTUUID=%s  /boot  vfat  defaults  0  2\n"
             "PARTUUID=%s  none   swap  sw        0  0\n",
             p2_uuid, p1_uuid, p3_uuid);
  } else if (!cfg->use_swap_partition && cfg->swap_mb > 0) {
    snprintf(buf, sizeof(buf),
             "# /etc/fstab: static file system information.\n"
             "PARTUUID=%s  /          ext4  defaults  0  1\n"
             "PARTUUID=%s  /boot      vfat  defaults  0  2\n"
             "/swapfile                                 none       swap  sw        0  0\n",
             p2_uuid, p1_uuid);
  } else {
    snprintf(buf, sizeof(buf),
             "# /etc/fstab: static file system information.\n"
             "PARTUUID=%s  /      ext4  defaults  0  1\n"
             "PARTUUID=%s  /boot  vfat  defaults  0  2\n",
             p2_uuid, p1_uuid);
  }
  fail_path = "/etc/fstab";
  if (ext2_write_text_file(fs, "/etc/fstab", buf, 0644u) != 0) goto wr_err;

  /* /etc/network/interfaces */
  if (cfg->net_dhcp) {
    snprintf(buf, sizeof(buf),
             "auto lo\niface lo inet loopback\n\n"
             "auto eth0\niface eth0 inet dhcp\n");
  } else {
    snprintf(buf, sizeof(buf),
             "auto lo\niface lo inet loopback\n\n"
             "auto eth0\niface eth0 inet static\n"
             "    address %s\n"
             "    netmask %s\n"
             "%s%s%s"
             "%s%s%s",
             cfg->net_ip,
             cfg->net_mask,
             cfg->net_gw[0] ? "    gateway " : "",
             cfg->net_gw[0] ? cfg->net_gw : "",
             cfg->net_gw[0] ? "\n" : "",
             cfg->net_dns[0] ? "    dns-nameservers " : "",
             cfg->net_dns[0] ? cfg->net_dns : "",
             cfg->net_dns[0] ? "\n" : "");
  }
  fail_path = "/etc/network/interfaces";
  if (ext2_write_text_file(fs, "/etc/network/interfaces", buf, 0644u) != 0) goto wr_err;

  if (!cfg->net_dhcp && cfg->net_dns[0]) {
    snprintf(buf, sizeof(buf), "nameserver %s\n", cfg->net_dns);
    fail_path = "/etc/resolv.conf";
  if (ext2_write_text_file(fs, "/etc/resolv.conf", buf, 0644u) != 0) goto wr_err;
  }

  /* /etc/hobbyos-install.conf */
  snprintf(buf, sizeof(buf),
           "ARCH=%s\n"
           "HOSTNAME=%s\n"
           "TIMEZONE=%s\n"
           "LOCALE=%s\n"
           "KEYMAP=%s\n"
           "DESKTOP=%s\n"
           "USERNAME=%s\n"
           "NET_MODE=%s\n"
           "ESP_MB=%u\n"
           "SWAP_MB=%u\n"
           "SWAP_TYPE=%s\n",
           cfg->arch, cfg->hostname, cfg->timezone, cfg->locale, cfg->keymap,
           cfg->desktop, cfg->username,
           cfg->net_dhcp ? "dhcp" : "static",
           (unsigned)cfg->esp_mb, (unsigned)cfg->swap_mb,
           (cfg->swap_mb == 0) ? "none"
                               : (cfg->use_swap_partition ? "partition" : "file"));
  fail_path = "/etc/hobbyos-install.conf";
  if (ext2_write_text_file(fs, "/etc/hobbyos-install.conf", buf, 0644u) != 0) goto wr_err;

  /* /etc/users.conf */
  snprintf(buf, sizeof(buf),
           "root:0:0:root:/root:/bin/sh:%s\n"
           "%s:1000:1000:%s:/home/%s:/bin/sh:%s\n",
           cfg->root_password[0] ? "*" : "!",
           cfg->username,
           cfg->fullname[0] ? cfg->fullname : cfg->username,
           cfg->username,
           cfg->user_password[0] ? "*" : "!");
  fail_path = "/etc/users.conf";
  if (ext2_write_text_file(fs, "/etc/users.conf", buf, 0600u) != 0) goto wr_err;

  /* HobbyOS apt repository: archive keyring (binary), DEB822 source, policy, pin */
  fail_path = "/usr/share/keyrings/hobbyos-archive.gpg";
  if (ext2_write_whole_file(fs, "/usr/share/keyrings/hobbyos-archive.gpg",
                            hobbyos_archive_key, HOBBYOS_ARCHIVE_KEY_LEN,
                            0644u) != 0) goto wr_err;

  int is_arm = (strncmp(cfg->arch, "aarch64", 7) == 0 ||
                strncmp(cfg->arch, "arm", 3) == 0);
  const char *apt_arch = is_arm ? "arm64" : "amd64";

  snprintf(buf, sizeof(buf),
           "Types: deb\n"
           "URIs: %s\n"
           "Suites: stable\n"
           "Components: main hobbyos\n"
           "Architectures: %s\n"
           "Signed-By: /usr/share/keyrings/hobbyos-archive.gpg\n",
           cfg->apt_url[0] ? cfg->apt_url : "http://192.168.0.30/hobbyos",
           apt_arch);
  fail_path = "/etc/apt/sources.list.d/hobbyos.sources";
  if (ext2_write_text_file(fs, "/etc/apt/sources.list.d/hobbyos.sources",
                           buf, 0644u) != 0) goto wr_err;

  snprintf(buf, sizeof(buf),
           "Acquire::Languages \"none\";\n"
           "APT::Install-Recommends \"false\";\n"
           "APT::Install-Suggests \"false\";\n"
           "Acquire::AllowInsecureRepositories \"false\";\n"
           "Acquire::AllowDowngradeToInsecureRepositories \"false\";\n"
           "APT::Get::AllowUnauthenticated \"false\";\n"
           "APT::Sandbox::User \"root\";\n");
  fail_path = "/etc/apt/apt.conf.d/99hobbyos";
  if (ext2_write_text_file(fs, "/etc/apt/apt.conf.d/99hobbyos",
                           buf, 0644u) != 0) goto wr_err;

  snprintf(buf, sizeof(buf),
           "Package: *\n"
           "Pin: release o=HobbyOS\n"
           "Pin-Priority: 900\n");
  fail_path = "/etc/apt/preferences.d/10hobbyos";
  if (ext2_write_text_file(fs, "/etc/apt/preferences.d/10hobbyos",
                           buf, 0644u) != 0) goto wr_err;

  return 0;

wr_err:
  snprintf(err_buf, err_sz, "Failed writing %s", fail_path);
  return -1;
}

/* ---- ESP population ---------------------------------------------------- */

static int populate_esp_partition(const fs_part_io_t *p1_io,
                                  const install_config_t *cfg,
                                  char *err_buf,
                                  size_t err_sz) {
  fat16_esp_vol_t vol;
  if (fat16_esp_format(p1_io, "HOBBYBOOT", &vol, err_buf, err_sz) != 0) {
    return -1;
  }

  if (fat16_esp_mkdir(&vol, "/EFI") != 0 ||
      fat16_esp_mkdir(&vol, "/EFI/BOOT") != 0 ||
      fat16_esp_mkdir(&vol, "/boot") != 0) {
    set_err(err_buf, err_sz, "Failed creating /EFI/BOOT and /boot on ESP");
    return -1;
  }

  char asset_path[512];
  uint8_t *fdata = NULL;
  size_t flen = 0;

  /* EFI bootloaders (write both if available; require target arch's EFI). */
  int is_x64 = (strcmp(cfg->arch, "x86_64") == 0);
  if (find_boot_asset(cfg->boot_assets_dir, "EFI/BOOT/BOOTX64.EFI",
                      "BOOTX64.EFI", asset_path, sizeof(asset_path)) == 0) {
    if (read_entire_file(asset_path, &fdata, &flen) != 0 ||
        fat16_esp_write_file(&vol, "/EFI/BOOT/BOOTX64.EFI", fdata, flen) != 0) {
      free(fdata);
      set_err(err_buf, err_sz, "Failed writing BOOTX64.EFI to ESP");
      return -1;
    }
    free(fdata);
    fdata = NULL;
  } else if (is_x64) {
    set_err(err_buf, err_sz, "Missing BOOTX64.EFI in boot_assets_dir");
    return -1;
  }

  if (find_boot_asset(cfg->boot_assets_dir, "EFI/BOOT/BOOTAA64.EFI",
                      "BOOTAA64.EFI", asset_path, sizeof(asset_path)) == 0) {
    if (read_entire_file(asset_path, &fdata, &flen) != 0 ||
        fat16_esp_write_file(&vol, "/EFI/BOOT/BOOTAA64.EFI", fdata, flen) != 0) {
      free(fdata);
      set_err(err_buf, err_sz, "Failed writing BOOTAA64.EFI to ESP");
      return -1;
    }
    free(fdata);
    fdata = NULL;
  } else if (!is_x64) {
    set_err(err_buf, err_sz, "Missing BOOTAA64.EFI in boot_assets_dir");
    return -1;
  }

  /* Kernel image */
  const char *k_sub = is_x64 ? "boot/hobbyos.elf" : "boot/hobbyos.bin";
  const char *k_flat = is_x64 ? "hobbyos.elf" : "hobbyos.bin";
  const char *k_dst = is_x64 ? "/boot/hobbyos.elf" : "/boot/hobbyos.bin";
  if (find_boot_asset(cfg->boot_assets_dir, k_sub, k_flat,
                      asset_path, sizeof(asset_path)) != 0 ||
      read_entire_file(asset_path, &fdata, &flen) != 0 ||
      fat16_esp_write_file(&vol, k_dst, fdata, flen) != 0) {
    free(fdata);
    set_err(err_buf, err_sz, "Failed writing kernel image to ESP");
    return -1;
  }
  free(fdata);
  fdata = NULL;

  /* Optional Limine BIOS stage2 */
  if (cfg->install_bios_limine &&
      find_boot_asset(cfg->boot_assets_dir, "boot/limine-bios.sys",
                      "limine-bios.sys", asset_path, sizeof(asset_path)) == 0) {
    if (read_entire_file(asset_path, &fdata, &flen) == 0) {
      (void)fat16_esp_write_file(&vol, "/boot/limine-bios.sys", fdata, flen);
      free(fdata);
      fdata = NULL;
    }
  }

  /* Clean installed /boot/limine.conf (no installer cmdline) */
  char limine_conf[512];
  if (is_x64) {
    snprintf(limine_conf, sizeof(limine_conf),
             "timeout: 0\n"
             "default_entry: 1\n\n"
             "/HobbyOS (Intel x86_64)\n"
             "protocol: multiboot1\n"
             "path: boot():/boot/hobbyos.elf\n");
  } else {
    snprintf(limine_conf, sizeof(limine_conf),
             "timeout: 0\n"
             "default_entry: 1\n\n"
             "/HobbyOS (ARM AArch64)\n"
             "protocol: linux\n"
             "path: boot():/boot/hobbyos.bin\n");
  }
  if (fat16_esp_write_file(&vol, "/boot/limine.conf",
                           limine_conf, strlen(limine_conf)) != 0) {
    set_err(err_buf, err_sz, "Failed writing /boot/limine.conf to ESP");
    return -1;
  }
  return 0;
}

/* ---- Main execution pipeline (6 phases) -------------------------------- */

static int lookup_disk_for_target(const char *target_dev,
                                  install_disk_info_t *out) {
  install_disk_info_t disks[INSTALL_MAX_DISKS];
  int n = install_probe_disks(disks, INSTALL_MAX_DISKS);
  for (int i = 0; i < n; i++) {
    if (strcmp(disks[i].dev_path, target_dev) == 0) {
      *out = disks[i];
      return 0;
    }
  }
  return install_probe_file_disk(target_dev, "Target Disk", 0, out);
}

int install_execute(const install_config_t *cfg,
                    install_progress_cb cb,
                    void *ctx,
                    char *err_buf,
                    size_t err_sz) {
  if (!cfg) {
    set_err(err_buf, err_sz, "NULL install_config");
    return -1;
  }

  install_disk_info_t disk;
  if (lookup_disk_for_target(cfg->target_dev, &disk) != 0) {
    set_err(err_buf, err_sz, "Cannot probe target device");
    return -1;
  }
  if (install_validate_config(cfg, &disk, err_buf, err_sz) != 0) {
    return -1;
  }

  if (cfg->dry_run) {
    emit_progress(cb, ctx, 10, "Partitioning", "[dry-run] Would write GPT table");
    emit_progress(cb, ctx, 25, "Formatting", "[dry-run] Would format FAT16 ESP and ext4 root");
    emit_progress(cb, ctx, 40, "Bootloader", "[dry-run] Would install EFI/Limine boot files");
    emit_progress(cb, ctx, 70, "Deploying OS", "[dry-run] Would copy root filesystem");
    emit_progress(cb, ctx, 85, "Configuring", "[dry-run] Would write /etc configuration");
    emit_progress(cb, ctx, 100, "Verifying", "[dry-run] Simulation complete");
    return 0;
  }

  int fd = open(cfg->target_dev, O_RDWR);
  if (fd < 0) {
    if (err_buf && err_sz > 0) {
      snprintf(err_buf, err_sz, "Cannot open '%s' for read/write: %s",
               cfg->target_dev, strerror(errno));
    }
    return -1;
  }

  uint64_t bytes = 0;
  uint32_t ssz = 512u;
  if (query_fd_geometry(fd, &bytes, &ssz) != 0) {
    bytes = disk.sectors * (uint64_t)disk.sector_size;
    ssz = disk.sector_size;
  }
  if (bytes == 0 || ssz != 512u) {
    close(fd);
    set_err(err_buf, err_sz, "Failed querying target device geometry");
    return -1;
  }
  uint64_t disk_sectors = bytes / 512ULL;

  /* Phase 1: GPT Partitioning */
  emit_progress(cb, ctx, 5, "Partitioning", "Computing GPT layout");
  gpt_layout_t layout;
  if (gpt_compute_layout(disk_sectors, cfg->esp_mb, cfg->root_mb,
                         cfg->swap_mb, cfg->use_swap_partition,
                         &layout, err_buf, err_sz) != 0) {
    close(fd);
    return -1;
  }

  raw_dev_ctx_t disk_ctx = { fd, 0ULL, disk_sectors, NULL, 0 };
  gpt_blk_io_t gpt_io = { &disk_ctx, raw_read_sectors, raw_write_sectors, disk_sectors };
  emit_progress(cb, ctx, 10, "Partitioning", "Writing Protective MBR and GPT");
  if (gpt_write_table(&gpt_io, &layout, err_buf, err_sz) != 0) {
    close(fd);
    return -1;
  }
  (void)ioctl(fd, BLKRRPART, 0);

  struct part_table pt;
  if (part_probe(raw_read_sectors, &disk_ctx, disk_sectors, &pt) != 0 ||
      pt.scheme != PART_SCHEME_GPT || pt.count < 2) {
    close(fd);
    set_err(err_buf, err_sz, "GPT round-trip verification failed");
    return -1;
  }

  /* Phase 2: Formatting filesystems */
  emit_progress(cb, ctx, 20, "Formatting", "Formatting FAT16 EFI System Partition");
  raw_dev_ctx_t p1_ctx = { fd, layout.p1_start, layout.p1_count, NULL, 0 };
  fs_part_io_t p1_io = { &p1_ctx, raw_read_sectors, raw_write_sectors, layout.p1_count };

  emit_progress(cb, ctx, 30, "Bootloader", "Writing EFI bootloader, kernel, and limine.conf");
  if (populate_esp_partition(&p1_io, cfg, err_buf, err_sz) != 0) {
    close(fd);
    return -1;
  }

  emit_progress(cb, ctx, 38, "Formatting", "Formatting ext4 root filesystem (CRC32C)");
  size_t rwv_sz = (size_t)EXT2_RUN_MAX * 4096u;
  uint8_t *rwv_bounce = (uint8_t *)malloc(rwv_sz);
  raw_dev_ctx_t p2_ctx = { fd, layout.p2_start, layout.p2_count,
                           rwv_bounce, rwv_bounce ? rwv_sz : 0u };
  fs_part_io_t p2_io = { &p2_ctx, raw_read_sectors, raw_write_sectors, layout.p2_count };
  if (ext4_format_root(&p2_io, "HOBBYROOT", layout.p2_guid, err_buf, err_sz) != 0) {
    free(rwv_bounce);
    close(fd);
    return -1;
  }

  if (layout.p3_count > 0) {
    emit_progress(cb, ctx, 43, "Formatting", "Formatting Linux swap partition");
    raw_dev_ctx_t p3_ctx = { fd, layout.p3_start, layout.p3_count, NULL, 0 };
    fs_part_io_t p3_io = { &p3_ctx, raw_read_sectors, raw_write_sectors, layout.p3_count };
    if (swap_format_partition(&p3_io, err_buf, err_sz) != 0) {
      free(rwv_bounce);
      close(fd);
      return -1;
    }
  }

  /* Phase 4: Mount ext4 via ext2.c and deploy OS rootfs */
  emit_progress(cb, ctx, 48, "Deploying OS", "Mounting ext4 root filesystem");
  struct ext2_fs *fs = (struct ext2_fs *)calloc(1u, sizeof(*fs));
  if (!fs) {
    free(rwv_bounce);
    close(fd);
    set_err(err_buf, err_sz, "Out of memory allocating ext2_fs");
    return -1;
  }
  fs->now = engine_now;
  fs->alloc_buf = engine_alloc_buf;
  fs->cache_cap = 2048u;

  struct ext2_dev e2dev;
  memset(&e2dev, 0, sizeof(e2dev));
  e2dev.ctx = &p2_ctx;
  e2dev.read = raw_read_sectors;
  e2dev.write = raw_write_sectors;
  e2dev.nsectors = layout.p2_count;
  e2dev.rwv = raw_rwv_sectors;

  int mrc = ext2_mount(fs, &e2dev, 0);
  if (mrc != 0 || fs->ro) {
    engine_free_ext2_fs(fs);
    free(rwv_bounce);
    close(fd);
    set_err(err_buf, err_sz, "Failed mounting freshly formatted ext4 partition");
    return -1;
  }

  emit_progress(cb, ctx, 55, "Deploying OS", "Copying OS root filesystem");
  size_t copy_buf_sz = 65536u;
  uint8_t *copy_buf = (uint8_t *)malloc(copy_buf_sz);
  if (!copy_buf) {
    (void)ext2_umount(fs);
    engine_free_ext2_fs(fs);
    free(rwv_bounce);
    close(fd);
    set_err(err_buf, err_sz, "Out of memory allocating copy buffer");
    return -1;
  }
  uint64_t files_copied = 0;
  if (copy_tree_recursive(fs, cfg->source_root, "/", EXT2_ROOT_INO, 1,
                          copy_buf, copy_buf_sz,
                          &files_copied, err_buf, err_sz) != 0) {
    free(copy_buf);
    (void)ext2_umount(fs);
    engine_free_ext2_fs(fs);
    free(rwv_bounce);
    close(fd);
    return -1;
  }
  free(copy_buf);

  if (!cfg->use_swap_partition && cfg->swap_mb > 0) {
    emit_progress(cb, ctx, 76, "Deploying OS", "Creating /swapfile (SWAPSPACE2)");
    if (create_ext2_swapfile(fs, cfg->swap_mb, err_buf, err_sz) != 0) {
      (void)ext2_umount(fs);
      engine_free_ext2_fs(fs);
      free(rwv_bounce);
      close(fd);
      return -1;
    }
  }

  /* Phase 5: System configuration */
  emit_progress(cb, ctx, 84, "Configuring", "Writing /etc system configuration");
  if (write_target_configs(fs, cfg, &layout, err_buf, err_sz) != 0) {
    (void)ext2_umount(fs);
    engine_free_ext2_fs(fs);
    free(rwv_bounce);
    close(fd);
    return -1;
  }

  if (ext2_umount(fs) != 0) {
    engine_free_ext2_fs(fs);
    free(rwv_bounce);
    close(fd);
    set_err(err_buf, err_sz, "Failed flushing and unmounting ext4 root");
    return -1;
  }
  engine_free_ext2_fs(fs);
  (void)fsync(fd);

  /* Phase 6: Post-install verification */
  emit_progress(cb, ctx, 92, "Verifying", "Verifying GPT, FAT16 ESP, and ext4 integrity");

  if (part_probe(raw_read_sectors, &disk_ctx, disk_sectors, &pt) != 0 ||
      pt.scheme != PART_SCHEME_GPT || pt.esp_idx < 0 || pt.root_ext2_idx < 0 ||
      (layout.p3_count > 0 && pt.swap_idx < 0)) {
    free(rwv_bounce);
    close(fd);
    set_err(err_buf, err_sz, "Post-install partition probe failed");
    return -1;
  }

  if (fat16_boot_fsck_bpb((const struct ext2_dev *)&(struct ext2_dev){
        .ctx = &p1_ctx,
        .read = raw_read_sectors,
        .write = NULL,
        .nsectors = layout.p1_count,
        .rwv = NULL
      }, NULL) != 0) {
    free(rwv_bounce);
    close(fd);
    set_err(err_buf, err_sz, "Post-install FAT16 ESP BPB/FAT check failed");
    return -1;
  }

  fat16_esp_vol_t verify_esp;
  if (fat16_esp_open(&p1_io, &verify_esp, err_buf, err_sz) != 0 ||
      fat16_esp_exists(&verify_esp, "/boot/limine.conf", NULL, NULL) != 0) {
    free(rwv_bounce);
    close(fd);
    set_err(err_buf, err_sz, "Post-install ESP missing /boot/limine.conf");
    return -1;
  }

  struct ext2_dev verify_e2dev;
  memset(&verify_e2dev, 0, sizeof(verify_e2dev));
  verify_e2dev.ctx = &p2_ctx;
  verify_e2dev.read = raw_read_sectors;
  verify_e2dev.nsectors = layout.p2_count;

  struct ext4_fsck_opts fopts;
  memset(&fopts, 0, sizeof(fopts));
  fopts.check_only = 1;
  fopts.force = 1;
  struct ext4_fsck_stats fstats;
  memset(&fstats, 0, sizeof(fstats));
  int frc = ext4_fsck_run(&verify_e2dev, &fopts, malloc, free, NULL, &fstats);
  free(rwv_bounce);
  if (frc != EXT4_FSCK_OK) {
    close(fd);
    if (err_buf && err_sz > 0) {
      snprintf(err_buf, err_sz,
               "Post-install ext4_fsck_run failed (rc=%d, issues=%u)",
               frc, fstats.issues_found);
    }
    return -1;
  }

  (void)ioctl(fd, BLKRRPART, 0);
  (void)fsync(fd);
  close(fd);

  emit_progress(cb, ctx, 100, "Complete", "HobbyOS installation verified");
  return 0;
}
