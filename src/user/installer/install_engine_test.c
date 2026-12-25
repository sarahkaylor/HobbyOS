#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "install_engine.h"
#include "gpt_writer.h"
#include "fs_format.h"
#include "part.h"
#include "ext2.h"
#include "ext4_fsck.h"
#include "hobbyos_archive_key.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, ...)                                                      \
  do {                                                                        \
    g_checks++;                                                               \
    if (!(cond)) {                                                            \
      g_failures++;                                                           \
      printf("FAIL %s:%d: ", __FILE__, __LINE__);                             \
      printf(__VA_ARGS__);                                                    \
      printf("\n");                                                           \
    }                                                                         \
  } while (0)

typedef struct img_ctx {
  int fd;
  uint64_t base_lba;
  uint64_t nsectors;
} img_ctx_t;

static int img_read(void *p, uint64_t sec, void *buf, uint32_t nsec) {
  const img_ctx_t *c = (const img_ctx_t *)p;
  if (sec > c->nsectors || (uint64_t)nsec > c->nsectors - sec) return -1;
  ssize_t want = (ssize_t)nsec * 512;
  ssize_t got = pread(c->fd, buf, (size_t)want,
                      (off_t)((c->base_lba + sec) * 512ULL));
  return (got == want) ? 0 : -1;
}

static int img_write(void *p, uint64_t sec, const void *buf, uint32_t nsec) {
  const img_ctx_t *c = (const img_ctx_t *)p;
  if (sec > c->nsectors || (uint64_t)nsec > c->nsectors - sec) return -1;
  ssize_t want = (ssize_t)nsec * 512;
  ssize_t put = pwrite(c->fd, buf, (size_t)want,
                       (off_t)((c->base_lba + sec) * 512ULL));
  return (put == want) ? 0 : -1;
}

static void *test_alloc_buf(uint32_t n) { return calloc(1u, n); }
static uint32_t test_now(void) { return 1763000000u; }

static void free_ext2(struct ext2_fs *fs) {
  if (!fs) return;
  for (uint32_t i = 0; i < fs->ncache; i++) {
    free(fs->cache[i].data);
    free(fs->cache[i].pre);
  }
  for (uint32_t i = 0; i < fs->npre_free; i++) free(fs->prepool[i]);
  for (uint32_t i = 0; i < fs->nscratch; i++) free(fs->scratch[i]);
  free(fs);
}

static int find_tool(const char *const *cands, char *out, size_t out_sz) {
  for (int i = 0; cands[i]; i++) {
    if (access(cands[i], X_OK) == 0) {
      snprintf(out, out_sz, "%s", cands[i]);
      return 0;
    }
  }
  return -1;
}

static int run_cmd(const char *fmt, ...) {
  char cmd[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(cmd, sizeof(cmd), fmt, ap);
  va_end(ap);
  int st = system(cmd);
  if (st == -1 || !WIFEXITED(st)) return 255;
  return WEXITSTATUS(st);
}

static int extract_range(int src_fd, uint64_t start_lba, uint64_t lba_count,
                         const char *dst_path) {
  int dfd = open(dst_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (dfd < 0) return -1;
  uint8_t *buf = (uint8_t *)malloc(1024u * 1024u);
  if (!buf) {
    close(dfd);
    return -1;
  }
  uint64_t rem = lba_count * 512ULL;
  uint64_t off = start_lba * 512ULL;
  while (rem > 0) {
    size_t chunk = (rem > 1024ULL * 1024ULL) ? (1024u * 1024u) : (size_t)rem;
    ssize_t r = pread(src_fd, buf, chunk, (off_t)off);
    if (r <= 0 || write(dfd, buf, (size_t)r) != r) {
      free(buf);
      close(dfd);
      return -1;
    }
    off += (uint64_t)r;
    rem -= (uint64_t)r;
  }
  free(buf);
  close(dfd);
  return 0;
}

static void write_host_file(const char *path, const void *data, size_t len, mode_t mode) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
  CHECK(fd >= 0, "create host file %s: %s", path, strerror(errno));
  if (fd >= 0) {
    CHECK(write(fd, data, len) == (ssize_t)len, "write host file %s", path);
    close(fd);
    chmod(path, mode);
  }
}

struct prog_track {
  int last_pct;
  int calls;
};

static void on_progress(int pct, const char *phase, const char *detail, void *ctx) {
  struct prog_track *pt = (struct prog_track *)ctx;
  CHECK(pct >= pt->last_pct && pct <= 100,
        "monotonic progress pct=%d (prev=%d) phase=%s", pct, pt->last_pct, phase);
  pt->last_pct = pct;
  pt->calls++;
  (void)detail;
}

static int read_ext2_text(struct ext2_fs *fs, const char *path,
                          char *out, size_t out_sz) {
  struct ext2_res res;
  int rc = ext2_resolve(fs, "", path, EXT2_RES_FOLLOW, &res);
  if (rc != 0) return rc;
  uint64_t sz = 0;
  if (ext2_file_size(fs, res.ino, &sz) != 0) return -1;
  if (sz >= out_sz) sz = out_sz - 1;
  int64_t r = ext2_read(fs, res.ino, 0, out, sz);
  if (r < 0) return (int)r;
  out[r] = '\0';
  return 0;
}

static void test_validation(const char *img_path) {
  install_disk_info_t disk;
  int prc = install_probe_file_disk(img_path, "TestNVMe", 0, &disk);
  CHECK(prc == 0, "install_probe_file_disk rc=%d", prc);
  CHECK(disk.sectors == 256ULL * 2048ULL, "disk sectors=%llu",
        (unsigned long long)disk.sectors);
  CHECK(disk.existing_scheme == 0, "blank disk scheme=%d", disk.existing_scheme);

  install_config_t cfg;
  install_config_defaults(&cfg);
  snprintf(cfg.target_dev, sizeof(cfg.target_dev), "%s", img_path);
  cfg.swap_mb = 32u;
  CHECK(strcmp(cfg.apt_url, "http://192.168.0.30/hobbyos") == 0,
        "default apt_url='%s'", cfg.apt_url);

  char err[256];
  CHECK(install_validate_config(&cfg, &disk, err, sizeof(err)) == 0,
        "valid config rejected: %s", err);

  /* Protected boot disk */
  install_disk_info_t boot_disk = disk;
  boot_disk.is_boot = 1;
  CHECK(install_validate_config(&cfg, &boot_disk, err, sizeof(err)) != 0,
        "boot disk must be rejected");

  /* Read-only disk */
  install_disk_info_t ro_disk = disk;
  ro_disk.is_readonly = 1;
  CHECK(install_validate_config(&cfg, &ro_disk, err, sizeof(err)) != 0,
        "readonly disk must be rejected");

  /* Undersized disk */
  install_disk_info_t small_disk = disk;
  small_disk.sectors = 50ULL * 2048ULL;
  CHECK(install_validate_config(&cfg, &small_disk, err, sizeof(err)) != 0,
        "undersized disk must be rejected");

  /* Pre-flight space check accounting for payload + swapfile */
  {
    char big_src[] = "/tmp/hobbyos_preflight_src_XXXXXX";
    char *sdir = mkdtemp(big_src);
    CHECK(sdir != NULL, "mkdtemp preflight");
    if (sdir) {
      char fpath[512];
      snprintf(fpath, sizeof(fpath), "%s/blob.bin", sdir);
      int bfd = open(fpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
      CHECK(bfd >= 0 && ftruncate(bfd, 40LL * 1024LL * 1024LL) == 0, "40M sparse payload");
      if (bfd >= 0) close(bfd);
      install_config_t pcfg = cfg;
      snprintf(pcfg.source_root, sizeof(pcfg.source_root), "%s", sdir);
      pcfg.esp_mb = 64u;
      pcfg.swap_mb = 64u;
      pcfg.use_swap_partition = 0;
      install_disk_info_t tight = disk;
      tight.sectors = 150ULL * 2048ULL; /* 64 ESP + 40*1.15 + 16 meta + 64 swap = ~190 > 150 */
      CHECK(install_validate_config(&pcfg, &tight, err, sizeof(err)) != 0,
            "upfront payload+swap space check must reject 150 MiB disk");
      run_cmd("rm -rf '%s'", sdir);
    }
  }

  /* ---- Installer host tests: swap size limit & default ------------- */
  {
    install_config_t big = cfg;
    big.swap_mb = 32769u;
    CHECK(install_validate_config(&big, &disk, err, sizeof(err)) != 0,
          "swap > 32768 MiB must be rejected");
    install_config_t maxok = cfg;
    maxok.swap_mb = 32768u;
    maxok.use_swap_partition = 1;
    install_disk_info_t huge = disk;
    huge.sectors = 40000ULL * 2048ULL; /* enough for ESP + root + 32 GiB swap */
    CHECK(install_validate_config(&maxok, &huge, err, sizeof(err)) == 0,
          "32 GiB swap partition config rejected: %s", err);
  }

  /* Invalid hostname */
  install_config_t bad = cfg;
  snprintf(bad.hostname, sizeof(bad.hostname), "-bad_host-");
  CHECK(install_validate_config(&bad, &disk, err, sizeof(err)) != 0,
        "invalid hostname must be rejected");

  /* Invalid username */
  bad = cfg;
  snprintf(bad.username, sizeof(bad.username), "RootUser");
  CHECK(install_validate_config(&bad, &disk, err, sizeof(err)) != 0,
        "uppercase username must be rejected");

  /* Invalid desktop environment (only icewm is permitted) */
  bad = cfg;
  snprintf(bad.desktop, sizeof(bad.desktop), "hobby");
  CHECK(install_validate_config(&bad, &disk, err, sizeof(err)) != 0,
        "non-icewm desktop ('hobby') must be rejected");

  /* Invalid static IP */
  bad = cfg;
  bad.net_dhcp = 0;
  snprintf(bad.net_ip, sizeof(bad.net_ip), "192.168.1.999");
  snprintf(bad.net_mask, sizeof(bad.net_mask), "255.255.255.0");
  CHECK(install_validate_config(&bad, &disk, err, sizeof(err)) != 0,
        "invalid IPv4 must be rejected");
}

static void test_dry_run(const char *img_path, const char *src_root, const char *boot_dir) {
  int fd = open(img_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
  CHECK(fd >= 0, "open dry_run image");
  CHECK(ftruncate(fd, 256LL * 1024LL * 1024LL) == 0, "ftruncate dry_run");
  close(fd);

  install_config_t cfg;
  install_config_defaults(&cfg);
  snprintf(cfg.target_dev, sizeof(cfg.target_dev), "%s", img_path);
  snprintf(cfg.source_root, sizeof(cfg.source_root), "%s", src_root);
  snprintf(cfg.boot_assets_dir, sizeof(cfg.boot_assets_dir), "%s", boot_dir);
  cfg.swap_mb = 32u;
  cfg.dry_run = 1;

  struct prog_track pt = { 0, 0 };
  char err[256] = {0};
  int rc = install_execute(&cfg, on_progress, &pt, err, sizeof(err));
  CHECK(rc == 0, "dry_run execute rc=%d (%s)", rc, err);
  CHECK(pt.last_pct == 100 && pt.calls >= 6, "dry_run progress pct=%d calls=%d",
        pt.last_pct, pt.calls);

  /* Image must still be untouched (LBA 0 and LBA 1 all zeros). */
  fd = open(img_path, O_RDONLY);
  uint8_t sec[1024];
  CHECK(pread(fd, sec, sizeof(sec), 0) == sizeof(sec), "read dry_run LBA 0..1");
  int nonzero = 0;
  for (size_t i = 0; i < sizeof(sec); i++) {
    if (sec[i] != 0) nonzero++;
  }
  CHECK(nonzero == 0, "dry_run modified disk bytes (%d non-zero)", nonzero);
  close(fd);
}

static void run_full_install_test(const char *tmp_dir,
                                  const char *src_root,
                                  const char *boot_dir,
                                  const char *e2fsck_bin,
                                  const char *fsck_fat_bin,
                                  int use_swap_partition) {
  char img_path[512];
  snprintf(img_path, sizeof(img_path), "%s/disk_%s.img",
           tmp_dir, use_swap_partition ? "swappart" : "swapfile");
  int fd = open(img_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
  CHECK(fd >= 0, "create target image %s", img_path);
  CHECK(ftruncate(fd, 256LL * 1024LL * 1024LL) == 0, "ftruncate 256 MiB");
  close(fd);

  install_config_t cfg;
  install_config_defaults(&cfg);
  snprintf(cfg.target_dev, sizeof(cfg.target_dev), "%s", img_path);
  snprintf(cfg.source_root, sizeof(cfg.source_root), "%s", src_root);
  snprintf(cfg.boot_assets_dir, sizeof(cfg.boot_assets_dir), "%s", boot_dir);
  snprintf(cfg.arch, sizeof(cfg.arch), "x86_64");
  snprintf(cfg.hostname, sizeof(cfg.hostname), "testhost");
  snprintf(cfg.timezone, sizeof(cfg.timezone), "America/Chicago");
  snprintf(cfg.locale, sizeof(cfg.locale), "en_US.UTF-8");
  snprintf(cfg.keymap, sizeof(cfg.keymap), "us");
  cfg.net_dhcp = 0;
  snprintf(cfg.net_ip, sizeof(cfg.net_ip), "10.0.2.25");
  snprintf(cfg.net_mask, sizeof(cfg.net_mask), "255.255.255.0");
  snprintf(cfg.net_gw, sizeof(cfg.net_gw), "10.0.2.2");
  snprintf(cfg.net_dns, sizeof(cfg.net_dns), "10.0.2.3");
  snprintf(cfg.username, sizeof(cfg.username), "alice");
  snprintf(cfg.fullname, sizeof(cfg.fullname), "Alice Tester");
  snprintf(cfg.user_password, sizeof(cfg.user_password), "secret");
  snprintf(cfg.desktop, sizeof(cfg.desktop), "icewm");
  snprintf(cfg.apt_url, sizeof(cfg.apt_url), "http://10.0.2.9/hobbyos");
  cfg.esp_mb = 64u;
  cfg.root_mb = 0u;
  cfg.swap_mb = 16u;
  cfg.use_swap_partition = use_swap_partition;
  cfg.install_bios_limine = 1;
  cfg.dry_run = 0;

  struct prog_track pt = { 0, 0 };
  char err[256] = {0};
  int rc = install_execute(&cfg, on_progress, &pt, err, sizeof(err));
  CHECK(rc == 0, "install_execute (swap_part=%d) failed: %s", use_swap_partition, err);
  CHECK(pt.last_pct == 100, "progress reached 100 (got %d)", pt.last_pct);

  /* Probe back via install_probe_file_disk */
  install_disk_info_t probed;
  CHECK(install_probe_file_disk(img_path, "Installed", 0, &probed) == 0,
        "re-probe installed image");
  CHECK(probed.existing_scheme == PART_SCHEME_GPT, "probed scheme=%d",
        probed.existing_scheme);
  CHECK(strstr(probed.existing_summary, "GPT") != NULL &&
        strstr(probed.existing_summary, "ESP") != NULL &&
        strstr(probed.existing_summary, "ext4") != NULL,
        "summary='%s'", probed.existing_summary);

  /* Verify GPT via part_probe() */
  fd = open(img_path, O_RDONLY);
  CHECK(fd >= 0, "reopen %s", img_path);
  uint64_t disk_secs = 256ULL * 2048ULL;
  img_ctx_t dctx = { fd, 0ULL, disk_secs };
  struct part_table ptbl;
  CHECK(part_probe(img_read, &dctx, disk_secs, &ptbl) == 0, "part_probe");
  CHECK(ptbl.scheme == PART_SCHEME_GPT, "GPT scheme");
  CHECK(ptbl.count == (use_swap_partition ? 3 : 2), "partition count=%d", ptbl.count);
  CHECK(ptbl.esp_idx == 0 && ptbl.entries[0].lba_start == 2048ULL, "P1 ESP at 2048");
  CHECK(ptbl.root_ext2_idx == 1 && ptbl.entries[1].has_ext4_sb, "P2 ext4");
  if (use_swap_partition) {
    CHECK(ptbl.swap_idx == 2, "P3 swap_idx=%d", ptbl.swap_idx);
    uint8_t sw_hdr[4096];
    CHECK(pread(fd, sw_hdr, 4096, (off_t)(ptbl.entries[2].lba_start * 512ULL)) == 4096,
          "read swap header");
    CHECK(memcmp(sw_hdr + 4086, "SWAPSPACE2", 10) == 0, "SWAPSPACE2 magic");
  }

  /* Verify Partition 1 (ESP) */
  img_ctx_t p1ctx = { fd, ptbl.entries[0].lba_start, ptbl.entries[0].lba_count };
  fs_part_io_t p1io = { &p1ctx, img_read, img_write, p1ctx.nsectors };
  fat16_esp_vol_t esp;
  CHECK(fat16_esp_open(&p1io, &esp, err, sizeof(err)) == 0, "fat16_esp_open: %s", err);
  int is_dir = 0;
  uint32_t fsz = 0;
  CHECK(fat16_esp_exists(&esp, "/EFI/BOOT/BOOTX64.EFI", &is_dir, &fsz) == 0 && !is_dir && fsz > 0,
        "ESP BOOTX64.EFI");
  CHECK(fat16_esp_exists(&esp, "/EFI/BOOT/BOOTAA64.EFI", &is_dir, &fsz) == 0 && !is_dir && fsz > 0,
        "ESP BOOTAA64.EFI");
  CHECK(fat16_esp_exists(&esp, "/boot/limine.conf", &is_dir, &fsz) == 0 && !is_dir && fsz > 0,
        "ESP /boot/limine.conf");
  CHECK(fat16_esp_exists(&esp, "/boot/hobbyos.elf", &is_dir, &fsz) == 0 && !is_dir && fsz > 0,
        "ESP /boot/hobbyos.elf");
  CHECK(fat16_esp_exists(&esp, "/boot/limine-bios.sys", &is_dir, &fsz) == 0 && !is_dir && fsz > 0,
        "ESP /boot/limine-bios.sys");

  if (fsck_fat_bin) {
    char p1_img[512];
    snprintf(p1_img, sizeof(p1_img), "%s/p1_%d.img", tmp_dir, use_swap_partition);
    CHECK(extract_range(fd, ptbl.entries[0].lba_start, ptbl.entries[0].lba_count, p1_img) == 0,
          "extract P1");
    int frc = run_cmd("%s -n '%s'", fsck_fat_bin, p1_img);
    CHECK(frc == 0, "fsck.fat -n exit=%d", frc);
  }

  /* Verify Partition 2 (ext4) via HobbyOS ext4_fsck_run + host e2fsck -fn */
  img_ctx_t p2ctx = { fd, ptbl.entries[1].lba_start, ptbl.entries[1].lba_count };
  struct ext2_dev e2dev = { &p2ctx, img_read, img_write, p2ctx.nsectors, NULL };
  struct ext4_fsck_opts fopts = { .check_only = 1, .force = 1 };
  struct ext4_fsck_stats fstats;
  memset(&fstats, 0, sizeof(fstats));
  int hk = ext4_fsck_run(&e2dev, &fopts, malloc, free, NULL, &fstats);
  CHECK(hk == EXT4_FSCK_OK, "ext4_fsck_run rc=%d issues=%u", hk, fstats.issues_found);
  CHECK(fstats.is_ext4 == 1, "fstats.is_ext4=%d", fstats.is_ext4);

  if (e2fsck_bin) {
    char p2_img[512];
    snprintf(p2_img, sizeof(p2_img), "%s/p2_%d.img", tmp_dir, use_swap_partition);
    CHECK(extract_range(fd, ptbl.entries[1].lba_start, ptbl.entries[1].lba_count, p2_img) == 0,
          "extract P2");
    int erc = run_cmd("%s -fn '%s'", e2fsck_bin, p2_img);
    CHECK(erc == 0, "e2fsck -fn exit=%d", erc);
  } else {
    printf("NOTE: host e2fsck not found, skipped external e2fsck check\n");
  }

  /* Mount Partition 2 via ext2_mount() and inspect deployed tree + /etc configs */
  struct ext2_fs *fs = (struct ext2_fs *)calloc(1, sizeof(*fs));
  fs->now = test_now;
  fs->alloc_buf = test_alloc_buf;
  fs->cache_cap = 256u;
  CHECK(ext2_mount(fs, &e2dev, 1) == 0, "ext2_mount RO verify");

  struct ext2_res res;
  CHECK(ext2_resolve(fs, "", "/lost+found", 0, &res) == 0, "/lost+found exists");
  CHECK(ext2_resolve(fs, "", "/INSTALL.MODE", 0, &res) == -ENOENT, "INSTALL.MODE skipped");
  CHECK(ext2_resolve(fs, "", "/proc/self", 0, &res) == -ENOENT, "/proc contents skipped");
  CHECK(ext2_resolve(fs, "", "/bin/HELLO.BIN", 0, &res) == 0, "/bin/HELLO.BIN deployed");
  struct ext2_stat est;
  CHECK(ext2_stat(fs, res.ino, &est) == 0 && (est.mode & 0111u) != 0,
        "ELF binary has +x mode=0%o", est.mode);

  CHECK(ext2_resolve(fs, "", "/bin/sh", 0, &res) == 0, "/bin/sh symlink exists");
  char slink[64] = {0};
  int slen = ext2_readlink(fs, res.ino, slink, sizeof(slink) - 1);
  CHECK(slen > 0 && strcmp(slink, "/bin/HELLO.BIN") == 0,
        "symlink target='%s'", slink);

  CHECK(ext2_resolve(fs, "", "/home/alice", 0, &res) == 0, "/home/alice created");

  if (!use_swap_partition) {
    CHECK(ext2_resolve(fs, "", "/swapfile", 0, &res) == 0, "/swapfile exists");
    uint8_t sbuf[4096];
    CHECK(ext2_read(fs, res.ino, 0, sbuf, 4096) == 4096 &&
          memcmp(sbuf + 4086, "SWAPSPACE2", 10) == 0,
          "/swapfile has SWAPSPACE2 header");
  }

  char txt[512];
  CHECK(read_ext2_text(fs, "/etc/hostname", txt, sizeof(txt)) == 0 &&
        strcmp(txt, "testhost\n") == 0, "/etc/hostname='%s'", txt);
  CHECK(read_ext2_text(fs, "/etc/timezone", txt, sizeof(txt)) == 0 &&
        strcmp(txt, "America/Chicago\n") == 0, "/etc/timezone='%s'", txt);
  CHECK(read_ext2_text(fs, "/etc/locale.conf", txt, sizeof(txt)) == 0 &&
        strstr(txt, "LANG=en_US.UTF-8") != NULL, "/etc/locale.conf");
  CHECK(read_ext2_text(fs, "/etc/vconsole.conf", txt, sizeof(txt)) == 0 &&
        strstr(txt, "KEYMAP=us") != NULL, "/etc/vconsole.conf");
  CHECK(read_ext2_text(fs, "/etc/fstab", txt, sizeof(txt)) == 0 &&
        strstr(txt, "ext4") != NULL && strstr(txt, "vfat") != NULL &&
        strstr(txt, "swap") != NULL, "/etc/fstab");
  CHECK(read_ext2_text(fs, "/etc/network/interfaces", txt, sizeof(txt)) == 0 &&
        strstr(txt, "10.0.2.25") != NULL, "/etc/network/interfaces");
  CHECK(read_ext2_text(fs, "/etc/hobbyos-install.conf", txt, sizeof(txt)) == 0 &&
        strstr(txt, "DESKTOP=icewm") != NULL &&
        strstr(txt, "USERNAME=alice") != NULL, "/etc/hobbyos-install.conf");
  CHECK(read_ext2_text(fs, "/etc/users.conf", txt, sizeof(txt)) == 0 &&
        strstr(txt, "alice:1000:1000:Alice Tester:/home/alice") != NULL,
        "/etc/users.conf");

  /* HobbyOS apt repository configuration */
  char apt[1024];
  CHECK(read_ext2_text(fs, "/etc/apt/sources.list.d/hobbyos.sources", apt, sizeof(apt)) == 0 &&
        strstr(apt, "Types: deb") != NULL &&
        strstr(apt, "URIs: http://10.0.2.9/hobbyos") != NULL &&
        strstr(apt, "Suites: stable") != NULL &&
        strstr(apt, "Components: main hobbyos") != NULL &&
        strstr(apt, "Architectures: amd64") != NULL &&
        strstr(apt, "Signed-By: /usr/share/keyrings/hobbyos-archive.gpg") != NULL,
        "/etc/apt/sources.list.d/hobbyos.sources='%s'", apt);
  CHECK(read_ext2_text(fs, "/etc/apt/apt.conf.d/99hobbyos", apt, sizeof(apt)) == 0 &&
        strstr(apt, "Acquire::AllowInsecureRepositories \"false\";") != NULL &&
        strstr(apt, "APT::Get::AllowUnauthenticated \"false\";") != NULL &&
        strstr(apt, "APT::Install-Recommends \"false\";") != NULL &&
        strstr(apt, "APT::Sandbox::User \"root\";") != NULL,
        "/etc/apt/apt.conf.d/99hobbyos='%s'", apt);
  CHECK(read_ext2_text(fs, "/etc/apt/preferences.d/10hobbyos", apt, sizeof(apt)) == 0 &&
        strstr(apt, "Package: *") != NULL &&
        strstr(apt, "Pin: release o=HobbyOS") != NULL &&
        strstr(apt, "Pin-Priority: 900") != NULL,
        "/etc/apt/preferences.d/10hobbyos='%s'", apt);

  CHECK(ext2_resolve(fs, "", "/usr/share/keyrings/hobbyos-archive.gpg", 0, &res) == 0,
        "/usr/share/keyrings/hobbyos-archive.gpg exists");
  {
    uint64_t ksz = 0;
    CHECK(ext2_file_size(fs, res.ino, &ksz) == 0 && ksz == HOBBYOS_ARCHIVE_KEY_LEN,
          "archive key length=%llu expected=%u",
          (unsigned long long)ksz, (unsigned)HOBBYOS_ARCHIVE_KEY_LEN);
    CHECK(ext2_stat(fs, res.ino, &est) == 0 && (est.mode & 0777u) == 0644u,
          "archive key mode=0%o", est.mode);
    uint8_t kbuf[2048];
    int64_t kr = ext2_read(fs, res.ino, 0, kbuf, sizeof(kbuf));
    CHECK(kr == (int64_t)HOBBYOS_ARCHIVE_KEY_LEN &&
          memcmp(kbuf, hobbyos_archive_key, HOBBYOS_ARCHIVE_KEY_LEN) == 0,
          "archive key bytes match generated keyring (read=%lld)", (long long)kr);
    CHECK(kr > 0 && (kbuf[0] == 0x99 || kbuf[0] == 0x98),
          "archive key OpenPGP first byte=0x%02x", kr > 0 ? kbuf[0] : 0);
  }

  ext2_umount(fs);
  free_ext2(fs);
  close(fd);
}

int main(void) {
  char tmpl[] = "/tmp/hobbyos_inst_test_XXXXXX";
  char *tmp_dir = mkdtemp(tmpl);
  if (!tmp_dir) {
    perror("mkdtemp");
    return 1;
  }

  /* Create mock source_root and boot_assets_dir */
  char src_root[512], boot_dir[512], p[512];
  snprintf(src_root, sizeof(src_root), "%s/src_root", tmp_dir);
  snprintf(boot_dir, sizeof(boot_dir), "%s/boot_assets", tmp_dir);
  mkdir(src_root, 0755);
  snprintf(p, sizeof(p), "%s/bin", src_root); mkdir(p, 0755);
  snprintf(p, sizeof(p), "%s/etc", src_root); mkdir(p, 0755);
  snprintf(p, sizeof(p), "%s/proc", src_root); mkdir(p, 0755);
  snprintf(p, sizeof(p), "%s/proc/self", src_root); write_host_file(p, "1", 1, 0644);
  snprintf(p, sizeof(p), "%s/INSTALL.MODE", src_root); write_host_file(p, "1", 1, 0644);

  const uint8_t fake_elf[16] = { 0x7F, 'E', 'L', 'F', 2, 1, 1, 0, 0 };
  snprintf(p, sizeof(p), "%s/bin/HELLO.BIN", src_root);
  write_host_file(p, fake_elf, sizeof(fake_elf), 0644); /* test ELF +x promotion */

  char link_path[512];
  snprintf(link_path, sizeof(link_path), "%s/bin/sh", src_root);
  CHECK(symlink("/bin/HELLO.BIN", link_path) == 0, "create host symlink");

  mkdir(boot_dir, 0755);
  snprintf(p, sizeof(p), "%s/EFI", boot_dir); mkdir(p, 0755);
  snprintf(p, sizeof(p), "%s/EFI/BOOT", boot_dir); mkdir(p, 0755);
  snprintf(p, sizeof(p), "%s/boot", boot_dir); mkdir(p, 0755);
  snprintf(p, sizeof(p), "%s/EFI/BOOT/BOOTX64.EFI", boot_dir);
  write_host_file(p, "BOOTX64_EFI_MOCK", 16, 0644);
  snprintf(p, sizeof(p), "%s/EFI/BOOT/BOOTAA64.EFI", boot_dir);
  write_host_file(p, "BOOTAA64_EFI_MOCK", 17, 0644);
  snprintf(p, sizeof(p), "%s/boot/hobbyos.elf", boot_dir);
  write_host_file(p, fake_elf, sizeof(fake_elf), 0644);
  snprintf(p, sizeof(p), "%s/boot/limine-bios.sys", boot_dir);
  write_host_file(p, "LIMINE_BIOS_MOCK", 16, 0644);

  const char *e2fsck_cands[] = {
    "/opt/homebrew/opt/e2fsprogs/sbin/e2fsck",
    "/usr/local/opt/e2fsprogs/sbin/e2fsck",
    "/sbin/e2fsck",
    "/usr/sbin/e2fsck",
    NULL
  };
  const char *fsck_fat_cands[] = {
    "/opt/homebrew/sbin/fsck.fat",
    "/usr/local/sbin/fsck.fat",
    "/sbin/fsck.fat",
    "/usr/sbin/fsck.fat",
    NULL
  };
  char e2fsck_bin[256] = {0}, fsck_fat_bin[256] = {0};
  const char *e2_ptr = (find_tool(e2fsck_cands, e2fsck_bin, sizeof(e2fsck_bin)) == 0)
                           ? e2fsck_bin : NULL;
  const char *ff_ptr = (find_tool(fsck_fat_cands, fsck_fat_bin, sizeof(fsck_fat_bin)) == 0)
                           ? fsck_fat_bin : NULL;

  char dry_img[512];
  snprintf(dry_img, sizeof(dry_img), "%s/dry.img", tmp_dir);
  test_dry_run(dry_img, src_root, boot_dir);
  test_validation(dry_img);

  run_full_install_test(tmp_dir, src_root, boot_dir, e2_ptr, ff_ptr, 1);
  run_full_install_test(tmp_dir, src_root, boot_dir, e2_ptr, ff_ptr, 0);

  /* Test multi-flex_bg 2.5 GiB sparse ext4 formatting + e2fsck -fn */
  {
    char big_img[512];
    snprintf(big_img, sizeof(big_img), "%s/big_ext4.img", tmp_dir);
    int bfd = open(big_img, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(bfd >= 0, "create 2.5 GiB sparse ext4 image");
    uint64_t big_bytes = 2560ULL * 1024ULL * 1024ULL;
    CHECK(ftruncate(bfd, (off_t)big_bytes) == 0, "ftruncate 2.5 GiB");
    img_ctx_t bctx = { bfd, 0ULL, big_bytes / 512ULL };
    fs_part_io_t bio = { &bctx, img_read, img_write, bctx.nsectors };
    char berr[256] = {0};
    CHECK(ext4_format_root(&bio, "BIGROOT", NULL, berr, sizeof(berr)) == 0,
          "ext4_format_root 2.5 GiB: %s", berr);
    struct ext2_dev be2 = { &bctx, img_read, img_write, bctx.nsectors, NULL };
    struct ext4_fsck_opts bopts = { .check_only = 1, .force = 1 };
    struct ext4_fsck_stats bstats;
    memset(&bstats, 0, sizeof(bstats));
    int brc = ext4_fsck_run(&be2, &bopts, malloc, free, NULL, &bstats);
    CHECK(brc == EXT4_FSCK_OK, "2.5 GiB ext4_fsck_run rc=%d issues=%u",
          brc, bstats.issues_found);
    close(bfd);
    if (e2_ptr) {
      int erc = run_cmd("%s -fn '%s'", e2_ptr, big_img);
      CHECK(erc == 0, "2.5 GiB e2fsck -fn exit=%d", erc);
    }
  }

  run_cmd("rm -rf '%s'", tmp_dir);

  printf("install_engine_test: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
