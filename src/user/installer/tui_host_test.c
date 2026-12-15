#define _XOPEN_SOURCE 600
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#ifdef __APPLE__
#include <util.h>
#else
#include <pty.h>
#endif

#include "fbcon_host.h"
#include "install_engine.h"
#include "tui.h"
#include "wizard.h"

/* ---- Mock install_engine stub for host PTY tests ------------------------ */
void install_config_defaults(install_config_t *cfg) {
  if (!cfg) return;
  memset(cfg, 0, sizeof(*cfg));
  snprintf(cfg->source_root, sizeof(cfg->source_root), "/");
  snprintf(cfg->boot_assets_dir, sizeof(cfg->boot_assets_dir), "/boot-assets");
  snprintf(cfg->arch, sizeof(cfg->arch), "aarch64");
  snprintf(cfg->hostname, sizeof(cfg->hostname), "hobbyos");
  snprintf(cfg->timezone, sizeof(cfg->timezone), "UTC");
  snprintf(cfg->locale, sizeof(cfg->locale), "en_US.UTF-8");
  snprintf(cfg->keymap, sizeof(cfg->keymap), "us");
  cfg->net_dhcp = 1;
  snprintf(cfg->net_ip, sizeof(cfg->net_ip), "10.0.2.15");
  snprintf(cfg->net_mask, sizeof(cfg->net_mask), "255.255.255.0");
  snprintf(cfg->net_gw, sizeof(cfg->net_gw), "10.0.2.2");
  snprintf(cfg->net_dns, sizeof(cfg->net_dns), "10.0.2.3");
  snprintf(cfg->username, sizeof(cfg->username), "hobby");
  snprintf(cfg->fullname, sizeof(cfg->fullname), "HobbyOS User");
  snprintf(cfg->user_password, sizeof(cfg->user_password), "hobby");
  snprintf(cfg->root_password, sizeof(cfg->root_password), "root");
  snprintf(cfg->desktop, sizeof(cfg->desktop), "icewm");
  snprintf(cfg->apt_url, sizeof(cfg->apt_url), "http://192.168.0.30/hobbyos");
  cfg->esp_mb = 64;
  cfg->root_mb = 0;
  cfg->swap_mb = 64;
  cfg->use_swap_partition = 1;
  cfg->install_bios_limine = 0;
  cfg->dry_run = 1;
}

int install_probe_disks(install_disk_info_t *out, int max_disks) {
  return wizard_populate_mock_disks(out, max_disks);
}

int install_probe_file_disk(const char *path, const char *model, int is_boot,
                            install_disk_info_t *out) {
  if (!path || !out) return -1;
  memset(out, 0, sizeof(*out));
  snprintf(out->dev_path, sizeof(out->dev_path), "%s", path);
  snprintf(out->name, sizeof(out->name), "file0");
  snprintf(out->bus, sizeof(out->bus), "file");
  snprintf(out->model, sizeof(out->model), "%s", model ? model : "Disk Image");
  out->sectors = 1048576ULL;
  out->sector_size = 512u;
  out->is_boot = is_boot;
  return 0;
}

int install_validate_config(const install_config_t *cfg,
                            const install_disk_info_t *disk, char *err_buf,
                            size_t err_sz) {
  if (!cfg || !cfg->target_dev[0]) {
    if (err_buf && err_sz) snprintf(err_buf, err_sz, "Missing target_dev");
    return -1;
  }
  if (disk && disk->is_boot) {
    if (err_buf && err_sz) snprintf(err_buf, err_sz, "Cannot overwrite boot media");
    return -1;
  }
  if (disk && disk->is_readonly) {
    if (err_buf && err_sz) snprintf(err_buf, err_sz, "Target disk is read-only");
    return -1;
  }
  if (cfg->esp_mb < 16) {
    if (err_buf && err_sz) snprintf(err_buf, err_sz, "ESP must be >= 16 MiB");
    return -1;
  }
  return 0;
}

int install_execute(const install_config_t *cfg, install_progress_cb cb,
                    void *ctx, char *err_buf, size_t err_sz) {
  (void)err_buf;
  (void)err_sz;
  static const struct {
    int pct;
    const char *phase;
    const char *detail;
  } steps[] = {
      {8, "Validate", "Validating target disk and partition geometry..."},
      {20, "Partition GPT", "Writing protective MBR and GPT header on target..."},
      {35, "Format ESP", "Creating FAT16 EFI System Partition (64/96 MiB)..."},
      {50, "Format ext4", "Initializing ext4 filesystem with journal & extents..."},
      {66, "Copy Rootfs", "Copying HobbyOS binaries, libc, and /TERMINFO..."},
      {80, "Bootloader", "Staging BOOTAA64.EFI, kernel, and limine.conf..."},
      {92, "Config Files", "Writing /etc/hostname and /etc/hobbyos-install.conf..."},
      {100, "Verify", "Running post-install ext4 and GPT verification..."},
  };
  for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
    if (cb) {
      char det[128];
      snprintf(det, sizeof(det), "%s (%s)", steps[i].detail,
               cfg ? cfg->target_dev : "");
      cb(steps[i].pct, steps[i].phase, det, ctx);
    }
    usleep(90000);
  }
  return 0;
}

/* ---- fbcon_host unit tests ---------------------------------------------- */
static char g_reply_buf[128];
static size_t g_reply_len = 0;
static void test_reply_cb(const char *data, size_t len, void *ctx) {
  (void)ctx;
  if (g_reply_len + len < sizeof(g_reply_buf)) {
    memcpy(g_reply_buf + g_reply_len, data, len);
    g_reply_len += len;
    g_reply_buf[g_reply_len] = '\0';
  }
}

static void test_fbcon_unit(void) {
  fbcon_term_t t;
  fbcon_term_init(&t, 67, 240, test_reply_cb, NULL);
  g_reply_len = 0;
  fbcon_term_feed(&t, "\033]V1~", 5);
  assert(strcmp(g_reply_buf, "\033]S 67;240~") == 0);

  fbcon_term_feed(&t, "\033[1;33;44mHello\033(0lqqk\033(B", 23);
  assert(t.cells[0].ch == 'H');
  assert(t.cells[0].fg == 3 && t.cells[0].bg == 4);
  assert((t.cells[0].attr & FBCON_ATTR_BOLD) != 0);
  assert(t.cells[5].ch == 0x250C); /* ACS ULCORNER */
  assert(t.cells[6].ch == 0x2500); /* ACS HLINE */

  uint32_t *fb = calloc(240 * 8 * 67 * 16, sizeof(uint32_t));
  assert(fb != NULL);
  int y0 = 0, y1 = 0;
  fbcon_term_render(&t, fb, 240 * 8 * 4, 240 * 8, 67 * 16, &y0, &y1);
  assert(y1 > y0);
  free(fb);

  fbcon_kbd_state_t kbd;
  memset(&kbd, 0, sizeof(kbd));
  char seq[8];
  assert(fbcon_translate_key(&kbd, &t, 103, 1, seq, sizeof(seq)) == 3);
  assert(memcmp(seq, "\033[A", 3) == 0);
  assert(fbcon_translate_key(&kbd, &t, 59, 1, seq, sizeof(seq)) == 5);
  assert(memcmp(seq, "\033[11~", 5) == 0);

  assert(wizard_validate_hostname("hobbyos-1") == 1);
  assert(wizard_validate_hostname("-bad") == 0);
  assert(wizard_validate_ipv4("10.0.2.15") == 1);
  assert(wizard_validate_ipv4("256.0.0.1") == 0);
  assert(wizard_validate_username("alice") == 1);
  assert(wizard_validate_username("root") == 0);
  printf("[PASS] fbcon_host & wizard validation unit tests\n");
}

/* ---- PTY screen reader & screenshot exporter ---------------------------- */
static void term_extract_text(const fbcon_term_t *t, char *out, size_t cap) {
  size_t pos = 0;
  for (int r = 0; r < t->rows && pos + 2 < cap; r++) {
    for (int c = 0; c < t->cols && pos + 2 < cap; c++) {
      uint32_t cp = t->cells[r * t->cols + c].ch;
      out[pos++] = (cp >= 32 && cp < 127) ? (char)cp : ' ';
    }
    out[pos++] = '\n';
  }
  out[pos] = '\0';
}

static void pty_drain(int master_fd, fbcon_term_t *term, int wait_ms) {
  struct pollfd pfd;
  pfd.fd = master_fd;
  pfd.events = POLLIN;
  int elapsed = 0;
  while (elapsed < wait_ms) {
    int pr = poll(&pfd, 1, 15);
    if (pr > 0 && (pfd.revents & POLLIN)) {
      char buf[4096];
      ssize_t r = read(master_fd, buf, sizeof(buf));
      if (r > 0) {
        fbcon_term_feed(term, buf, (size_t)r);
        elapsed = 0;
        continue;
      }
      break;
    }
    elapsed += 15;
  }
}

static int pty_wait_for(int master_fd, fbcon_term_t *term, const char *needle,
                        int timeout_ms) {
  char *screen = malloc(65536);
  assert(screen != NULL);
  struct pollfd pfd;
  pfd.fd = master_fd;
  pfd.events = POLLIN;

  int elapsed = 0;
  while (elapsed < timeout_ms) {
    term_extract_text(term, screen, 65536);
    if (strstr(screen, needle) != NULL) {
      free(screen);
      return 1;
    }
    int pr = poll(&pfd, 1, 20);
    if (pr > 0 && (pfd.revents & POLLIN)) {
      char buf[4096];
      ssize_t r = read(master_fd, buf, sizeof(buf));
      if (r > 0) {
        fbcon_term_feed(term, buf, (size_t)r);
      } else {
        break;
      }
    } else {
      elapsed += 20;
    }
  }
  term_extract_text(term, screen, 65536);
  fprintf(stderr, "[FAIL] Timed out waiting for '%s'\n--- SCREEN ---\n%s\n",
          needle, screen);
  free(screen);
  return 0;
}

static void pty_send(int master_fd, const char *seq) {
  size_t len = strlen(seq);
  size_t off = 0;
  while (off < len) {
    ssize_t w = write(master_fd, seq + off, len - off);
    if (w <= 0) break;
    off += (size_t)w;
  }
  usleep(40000);
}

static void pty_send_key(int master_fd, const fbcon_term_t *term, uint16_t code) {
  fbcon_kbd_state_t kbd;
  memset(&kbd, 0, sizeof(kbd));
  char seq[16];
  int n = fbcon_translate_key(&kbd, term, code, 1, seq, sizeof(seq));
  assert(n > 0);
  seq[n] = '\0';
  pty_send(master_fd, seq);
}

static void save_screenshot(fbcon_term_t *term, const char *dir,
                            const char *name) {
  int w = term->cols * FBCON_CELL_W;
  int h = term->rows * FBCON_CELL_H;
  uint32_t *fb = calloc((size_t)w * (size_t)h, sizeof(uint32_t));
  assert(fb != NULL);
  for (int r = 0; r < term->rows; r++) term->dirty[r] = 1;
  fbcon_term_render(term, fb, (uint32_t)(w * 4), w, h, NULL, NULL);

  char ppm_path[512], png_path[512];
  snprintf(ppm_path, sizeof(ppm_path), "%s/%s.ppm", dir, name);
  snprintf(png_path, sizeof(png_path), "%s/%s.png", dir, name);

  FILE *f = fopen(ppm_path, "wb");
  assert(f != NULL);
  fprintf(f, "P6\n%d %d\n255\n", w, h);
  uint8_t *rgb = malloc((size_t)w * 3);
  assert(rgb != NULL);
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      uint32_t px = fb[(size_t)y * (size_t)w + (size_t)x];
      rgb[x * 3 + 0] = (uint8_t)((px >> 16) & 0xFF);
      rgb[x * 3 + 1] = (uint8_t)((px >> 8) & 0xFF);
      rgb[x * 3 + 2] = (uint8_t)(px & 0xFF);
    }
    fwrite(rgb, 1, (size_t)w * 3, f);
  }
  fclose(f);
  free(rgb);
  free(fb);

  char cmd[1024];
  snprintf(cmd, sizeof(cmd),
           "python3 -c 'import struct,zlib,sys; raw=open(sys.argv[1],\"rb\").read(); "
           "p=raw.find(b\"255\\n\")+4; w=%d; h=%d; data=raw[p:p+w*h*3]; "
           "out=b\"\".join(b\"\\x00\"+data[y*w*3:(y+1)*w*3] for y in range(h)); "
           "ck=lambda t,d: struct.pack(\">I\",len(d))+t+d+struct.pack(\">I\",zlib.crc32(t+d)&0xffffffff); "
           "open(sys.argv[2],\"wb\").write(b\"\\x89PNG\\r\\n\\x1a\\n\"+ck(b\"IHDR\",struct.pack(\">IIBBBBB\",w,h,8,2,0,0,0))+ck(b\"IDAT\",zlib.compress(out,1))+ck(b\"IEND\",b\"\"))' "
           "\"%s\" \"%s\"",
           w, h, ppm_path, png_path);
  int rc = system(cmd);
  assert(rc == 0);
  unlink(ppm_path);
  printf("  [SHOT] %s (%dx%d)\n", png_path, w, h);
}

static void run_pty_wizard_test(const char *shot_dir) {
  struct winsize ws;
  memset(&ws, 0, sizeof(ws));
  ws.ws_row = 32;
  ws.ws_col = 100;

  int master_fd = -1;
  pid_t pid = forkpty(&master_fd, NULL, NULL, &ws);
  assert(pid >= 0);

  if (pid == 0) {
    setenv("TERM", "xterm-256color", 1);
    install_config_t cfg;
    install_config_defaults(&cfg);
    wizard_options_t wopts = {.mock_disks = 1, .dry_run = 1};
    tui_init();
    wizard_exit_action_t act = wizard_run(&cfg, &wopts);
    tui_shutdown();
    _exit((act == WIZARD_EXIT_REBOOT || act == WIZARD_EXIT_POWEROFF) ? 0 : 2);
  }

  fbcon_term_t term;
  fbcon_term_init(&term, ws.ws_row, ws.ws_col, NULL, NULL);

  /* Step 1: Welcome & F1 Help */
  assert(pty_wait_for(master_fd, &term, "Welcome to HobbyOS Installer", 3000));
  assert(pty_wait_for(master_fd, &term, "[ Continue ]", 1500));
  pty_drain(master_fd, &term, 100);
  save_screenshot(&term, shot_dir, "wizard_01_welcome");

  pty_send(master_fd, "\033OP"); /* F1 in xterm-256color */
  assert(pty_wait_for(master_fd, &term, "partitioning", 2000));
  assert(pty_wait_for(master_fd, &term, "OK", 1000));
  pty_send(master_fd, "\r"); /* dismiss help */
  assert(pty_wait_for(master_fd, &term, "Welcome to HobbyOS Installer", 2000));

  pty_send(master_fd, "\r"); /* Start Guided Install -> Step 2 */

  /* Step 2: Keyboard, Locale & Timezone */
  assert(pty_wait_for(master_fd, &term, "Keyboard, Locale & Timezone", 2000));
  pty_send_key(master_fd, &term, 106); /* Right: cycle keymap -> uk */
  pty_send_key(master_fd, &term, 105); /* Left: back -> us */
  pty_send(master_fd, "\t\t\t\r"); /* Next -> Step 3 */

  /* Step 3: Hostname & Network + Back nav + Validation Error */
  assert(pty_wait_for(master_fd, &term, "Hostname & Network Configuration", 2000));
  pty_send(master_fd, "\033"); /* Esc -> Back to Step 2 */
  assert(pty_wait_for(master_fd, &term, "Keyboard, Locale & Timezone", 2000));
  pty_send(master_fd, "\t\t\t\r"); /* Forward to Step 3 */
  assert(pty_wait_for(master_fd, &term, "Hostname & Network Configuration", 2000));

  pty_send(master_fd, "\x15" "bad host!"); /* invalid hostname */
  pty_send(master_fd, "\t\t\t\t\t\t\r"); /* focus Next + Enter */
  assert(pty_wait_for(master_fd, &term, "Invalid Hostname", 2000));
  pty_send(master_fd, "\r"); /* dismiss error */
  assert(pty_wait_for(master_fd, &term, "Hostname & Network Configuration", 2000));

  pty_send(master_fd, "\x15workstation"); /* valid hostname */
  pty_send(master_fd, "\t\t\t\t\t\t\r"); /* Next -> Step 4 */

  /* Step 4: Target Disk Selection */
  assert(pty_wait_for(master_fd, &term, "Select Target Disk", 2000));
  assert(pty_wait_for(master_fd, &term, "[ Rescan Disks ]", 1500));
  assert(pty_wait_for(master_fd, &term, "[BOOT MEDIA]", 1000));
  assert(pty_wait_for(master_fd, &term, "/dev/disk1", 1000));
  pty_drain(master_fd, &term, 100);
  save_screenshot(&term, shot_dir, "wizard_02_disk_select");

  /* Try selecting boot media disk0 -> must refuse */
  pty_send_key(master_fd, &term, 103); /* Up -> disk0 */
  pty_send(master_fd, "\r");
  assert(pty_wait_for(master_fd, &term, "Protected Boot Media", 2000));
  pty_send(master_fd, "\r"); /* dismiss */
  assert(pty_wait_for(master_fd, &term, "Select Target Disk", 2000));

  /* Rescan disks with 'r', then pick disk1 */
  pty_send(master_fd, "r");
  assert(pty_wait_for(master_fd, &term, "/dev/disk1", 2000));
  pty_send(master_fd, "\r"); /* disk1 is auto-selected */

  /* Step 5: Custom Partition Editor */
  assert(pty_wait_for(master_fd, &term, "Disk Partitioning & Layout", 2000));
  pty_send_key(master_fd, &term, 106); /* Right: switch Guided -> Custom Sizes */
  pty_send(master_fd, "\t\t"); /* focus ESP MiB */
  pty_send(master_fd, "\x7f\x7f\x7f" "96"); /* set ESP = 96 MiB */
  pty_drain(master_fd, &term, 80);
  assert(pty_wait_for(master_fd, &term, "ESP 96 MiB", 2000));
  save_screenshot(&term, shot_dir, "wizard_03_partitioning");
  pty_send(master_fd, "\t\t\t\r"); /* Continue -> Step 6 */

  /* Step 6: User Account & Desktop (test password mismatch modal) */
  assert(pty_wait_for(master_fd, &term, "User Account & Desktop", 2000));
  pty_send(master_fd, "\t\t\t\x15mismatch"); /* Confirm pw = mismatch */
  pty_send(master_fd, "\t\t\t\r"); /* Next */
  assert(pty_wait_for(master_fd, &term, "Password Mismatch", 2000));
  pty_send(master_fd, "\r"); /* dismiss */
  assert(pty_wait_for(master_fd, &term, "User Account & Desktop", 2000));

  pty_send(master_fd, "\t\t\t\x15hobby"); /* Fix Confirm pw = hobby */
  pty_send(master_fd, "\t\t\t\r"); /* Next -> Step 7 */

  /* Step 7: Review Summary & Destructive YES Confirmation */
  assert(pty_wait_for(master_fd, &term, "Review Installation Summary", 2000));
  assert(pty_wait_for(master_fd, &term, "workstation", 1000));
  assert(pty_wait_for(master_fd, &term, "Desktop=icewm", 1000));
  pty_send(master_fd, "\r"); /* Install HobbyOS */

  assert(pty_wait_for(master_fd, &term, "WARNING: Confirm Destructive Disk Write", 2000));
  pty_send(master_fd, "YES\r"); /* Type YES + confirm */

  /* Step 8: Live Install Progress -> Completion */
  assert(pty_wait_for(master_fd, &term, "Installing HobbyOS", 2000));
  assert(pty_wait_for(master_fd, &term, "50%", 2500));
  pty_drain(master_fd, &term, 40);
  save_screenshot(&term, shot_dir, "wizard_04_progress");

  assert(pty_wait_for(master_fd, &term, "HobbyOS Installation Complete", 4000));
  assert(pty_wait_for(master_fd, &term, "[ Drop to Shell ]", 1500));
  assert(pty_wait_for(master_fd, &term, "[VERIFIED]", 1000));
  pty_drain(master_fd, &term, 100);
  save_screenshot(&term, shot_dir, "wizard_05_complete");

  pty_send(master_fd, "\r"); /* Reboot -> clean exit */

  int status = 0;
  int exited = 0;
  for (int ms = 0; ms < 5000; ms += 20) {
    char drain_buf[4096];
    struct pollfd pfd = {.fd = master_fd, .events = POLLIN};
    while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
      if (read(master_fd, drain_buf, sizeof(drain_buf)) <= 0) break;
    }
    pid_t wp = waitpid(pid, &status, WNOHANG);
    if (wp == pid) {
      exited = 1;
      break;
    }
    usleep(20000);
  }
  if (!exited) {
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
  }
  close(master_fd);
  assert(exited && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  printf("[PASS] PTY-driven 8-step curses wizard end-to-end test\n");
}

int main(int argc, char **argv) {
  const char *shot_dir = getenv("TUI_SCREENSHOT_DIR");
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--screenshot-dir") == 0 && i + 1 < argc) {
      shot_dir = argv[++i];
    }
  }
  if (!shot_dir || !shot_dir[0]) {
    shot_dir = "/tmp";
  }

  test_fbcon_unit();
  run_pty_wizard_test(shot_dir);
  return 0;
}
