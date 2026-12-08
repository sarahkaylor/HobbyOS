#include "wizard.h"
#include "tui.h"

#include <curses.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef HOST_TEST
#include "libc.h"
#endif

#define WIZ_TOTAL_STEPS 8

int wizard_validate_hostname(const char *host) {
  if (!host || !host[0]) return 0;
  size_t len = strlen(host);
  if (len > 63) return 0;
  if (host[0] == '-' || host[len - 1] == '-') return 0;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)host[i];
    if (!isalnum(c) && c != '-') return 0;
  }
  return 1;
}

int wizard_validate_ipv4(const char *ip) {
  if (!ip || !ip[0]) return 0;
  int octets = 0;
  const char *p = ip;
  while (*p) {
    if (!isdigit((unsigned char)*p)) return 0;
    int val = 0;
    int digits = 0;
    while (isdigit((unsigned char)*p)) {
      val = val * 10 + (*p - '0');
      digits++;
      if (digits > 3 || val > 255) return 0;
      p++;
    }
    octets++;
    if (*p == '.') {
      p++;
      if (*p == '\0') return 0;
    } else if (*p != '\0') {
      return 0;
    }
  }
  return octets == 4;
}

int wizard_validate_username(const char *user) {
  if (!user || !user[0]) return 0;
  size_t len = strlen(user);
  if (len > 31) return 0;
  unsigned char first = (unsigned char)user[0];
  if (!islower(first) && first != '_') return 0;
  for (size_t i = 1; i < len; i++) {
    unsigned char c = (unsigned char)user[i];
    if (!islower(c) && !isdigit(c) && c != '_' && c != '-') return 0;
  }
  if (strcmp(user, "root") == 0) return 0;
  return 1;
}

int wizard_populate_mock_disks(install_disk_info_t *out, int max_disks) {
  if (!out || max_disks <= 0) return 0;
  int n = 0;
  if (n < max_disks) {
    memset(&out[n], 0, sizeof(out[n]));
    snprintf(out[n].dev_path, sizeof(out[n].dev_path), "/dev/disk0");
    snprintf(out[n].name, sizeof(out[n].name), "disk0");
    snprintf(out[n].bus, sizeof(out[n].bus), "xhci");
    snprintf(out[n].model, sizeof(out[n].model), "HobbyOS Live USB");
    out[n].sectors = 524288ULL; /* 256 MiB */
    out[n].sector_size = 512u;
    out[n].is_boot = 1;
    out[n].is_removable = 1;
    out[n].existing_scheme = 2;
    snprintf(out[n].existing_summary, sizeof(out[n].existing_summary),
             "GPT (FAT16 ESP + ext4 Live)");
    n++;
  }
  if (n < max_disks) {
    memset(&out[n], 0, sizeof(out[n]));
    snprintf(out[n].dev_path, sizeof(out[n].dev_path), "/dev/disk1");
    snprintf(out[n].name, sizeof(out[n].name), "disk1");
    snprintf(out[n].bus, sizeof(out[n].bus), "nvme");
    snprintf(out[n].model, sizeof(out[n].model), "QEMU NVMe SSD");
    out[n].sectors = 1048576ULL; /* 512 MiB */
    out[n].sector_size = 512u;
    out[n].is_boot = 0;
    out[n].is_removable = 0;
    out[n].existing_scheme = 0;
    snprintf(out[n].existing_summary, sizeof(out[n].existing_summary),
             "Uninitialized / Blank");
    n++;
  }
  if (n < max_disks) {
    memset(&out[n], 0, sizeof(out[n]));
    snprintf(out[n].dev_path, sizeof(out[n].dev_path), "/dev/disk2");
    snprintf(out[n].name, sizeof(out[n].name), "disk2");
    snprintf(out[n].bus, sizeof(out[n].bus), "ahci");
    snprintf(out[n].model, sizeof(out[n].model), "SATA Storage 32G");
    out[n].sectors = 67108864ULL; /* 32 GiB */
    out[n].sector_size = 512u;
    out[n].is_boot = 0;
    out[n].is_removable = 0;
    out[n].existing_scheme = 2;
    snprintf(out[n].existing_summary, sizeof(out[n].existing_summary),
             "GPT (2 partitions)");
    n++;
  }
  return n;
}

static int probe_disks_ctx(const wizard_options_t *opts, install_disk_info_t *out,
                           int max_disks) {
  if (opts && opts->mock_disks) {
    return wizard_populate_mock_disks(out, max_disks);
  }
  return install_probe_disks(out, max_disks);
}

static void probe_hw_summary(const install_config_t *cfg, int disk_count,
                             char *out, size_t sz) {
  int cpus = 4;
  uint64_t ram_mib = 4096;
#ifndef HOST_TEST
  struct sys_cpuinfo ci;
  memset(&ci, 0, sizeof(ci));
  if (sysinfo(5, &ci, (int)sizeof(ci)) == 0 && ci.num_cpus > 0) {
    cpus = ci.num_cpus;
  }
  struct sys_stat st;
  memset(&st, 0, sizeof(st));
  if (sysstat(&st, sizeof(st)) == 0 && st.mem_total_bytes > 0) {
    ram_mib = st.mem_total_bytes / (1024ULL * 1024ULL);
  } else {
    struct sys_meminfo mi;
    memset(&mi, 0, sizeof(mi));
    if (sysinfo(2, &mi, (int)sizeof(mi)) == 0 && mi.total_bytes > 0) {
      ram_mib = mi.total_bytes / (1024ULL * 1024ULL);
    }
  }
#endif
  snprintf(out, sz, "Arch: %s  |  CPUs: %d cores  |  RAM: %llu MiB  |  Disks: %d detected",
           cfg->arch[0] ? cfg->arch : "unknown", cpus,
           (unsigned long long)ram_mib, disk_count);
}

static int find_choice_idx(const char *val, const char **choices, int count) {
  if (!val || !val[0]) return 0;
  for (int i = 0; i < count; i++) {
    if (strcmp(val, choices[i]) == 0) return i;
  }
  return 0;
}

typedef struct wiz_prog_ctx {
  tui_progress_state_t *prog;
  const char *target_dev;
} wiz_prog_ctx_t;

static void wiz_progress_cb(int pct, const char *phase, const char *detail, void *ctx) {
  wiz_prog_ctx_t *pc = (wiz_prog_ctx_t *)ctx;
  if (!pc || !pc->prog) return;
  tui_progress_update(pc->prog, pct, phase, detail);
  tui_progress_draw(pc->prog, 8, WIZ_TOTAL_STEPS, "Installing HobbyOS",
                    pc->target_dev);
  napms(15);
}

wizard_exit_action_t wizard_run(install_config_t *cfg, const wizard_options_t *opts) {
  if (!cfg) return WIZARD_EXIT_ERROR;
  if (!cfg->arch[0]) {
#ifdef __x86_64__
    snprintf(cfg->arch, sizeof(cfg->arch), "x86_64");
#else
    snprintf(cfg->arch, sizeof(cfg->arch), "aarch64");
#endif
  }
  if (opts && opts->dry_run) cfg->dry_run = 1;
  tui_set_arch(cfg->arch);

  install_disk_info_t disks[INSTALL_MAX_DISKS];
  int disk_count = probe_disks_ctx(opts, disks, INSTALL_MAX_DISKS);
  int disk_sel = 0;
  for (int i = 0; i < disk_count; i++) {
    if (cfg->target_dev[0] && strcmp(disks[i].dev_path, cfg->target_dev) == 0 &&
        !disks[i].is_boot && !disks[i].is_readonly) {
      disk_sel = i;
      break;
    }
    if (!disks[i].is_boot && !disks[i].is_readonly) {
      disk_sel = i;
      break;
    }
  }

  int step = 1;
  int guided_mode = 1;
  char user_pw_confirm[64];
  snprintf(user_pw_confirm, sizeof(user_pw_confirm), "%s", cfg->user_password);

  static const char *keymaps[] = {"us", "uk", "de", "fr", "es", "jp"};
  static const char *locales[] = {"en_US.UTF-8", "en_GB.UTF-8", "C.UTF-8", "de_DE.UTF-8", "fr_FR.UTF-8"};
  static const char *timezones[] = {
      "UTC", "America/New_York", "America/Chicago", "America/Los_Angeles",
      "Europe/London", "Europe/Berlin", "Asia/Tokyo"};
  static const char *net_modes[] = {"DHCP (Automatic)", "Static IPv4"};
  static const char *desktops[] = {"icewm", "hobby"};

  int keymap_idx = find_choice_idx(cfg->keymap, keymaps, 6);
  int locale_idx = find_choice_idx(cfg->locale, locales, 5);
  int tz_idx = find_choice_idx(cfg->timezone, timezones, 7);
  int net_idx = cfg->net_dhcp ? 0 : 1;
  int desk_idx = find_choice_idx(cfg->desktop, desktops, 2);

  for (;;) {
    if (step == 1) {
      char hw[160];
      disk_count = probe_disks_ctx(opts, disks, INSTALL_MAX_DISKS);
      probe_hw_summary(cfg, disk_count, hw, sizeof(hw));

      const tui_menu_item_t items[3] = {
          {"Start Guided Install", "Install HobbyOS to an internal disk", 0},
          {"Drop to Shell", "Exit installer and open a command shell", 0},
          {"Reboot / Power Off", "Shut down or restart the computer", 0},
      };
      int sel = 0;
      int rc = tui_menu(
          1, WIZ_TOTAL_STEPS, "Welcome", "Welcome to HobbyOS Installer", hw,
          items, 3, &sel, 0,
          "Select 'Start Guided Install' to walk through disk partitioning, "
          "network, and user setup, or drop to a shell for diagnostics.");
      if (rc == 0) {
        step = 2;
      } else if (rc == 1) {
        return WIZARD_EXIT_SHELL;
      } else if (rc == 2) {
        return WIZARD_EXIT_REBOOT;
      }
    } else if (step == 2) {
      tui_form_field_t fields[3];
      memset(fields, 0, sizeof(fields));
      fields[0].label = "Keyboard Layout:";
      fields[0].kind = TUI_FIELD_CHOICE;
      fields[0].choices = keymaps;
      fields[0].choice_count = 6;
      fields[0].choice_idx = &keymap_idx;

      fields[1].label = "System Locale:";
      fields[1].kind = TUI_FIELD_CHOICE;
      fields[1].choices = locales;
      fields[1].choice_count = 5;
      fields[1].choice_idx = &locale_idx;

      fields[2].label = "Timezone:";
      fields[2].kind = TUI_FIELD_CHOICE;
      fields[2].choices = timezones;
      fields[2].choice_count = 7;
      fields[2].choice_idx = &tz_idx;

      int rc = tui_form(
          2, WIZ_TOTAL_STEPS, "Region & Keyboard", "Keyboard, Locale & Timezone",
          "Use Left/Right or Space to cycle options for your region.",
          fields, 3, "Next", "Back",
          "Choose your keyboard map, UTF-8 system locale, and local timezone.");
      if (rc == TUI_ACT_BACK) {
        step = 1;
      } else {
        snprintf(cfg->keymap, sizeof(cfg->keymap), "%s", keymaps[keymap_idx]);
        snprintf(cfg->locale, sizeof(cfg->locale), "%s", locales[locale_idx]);
        snprintf(cfg->timezone, sizeof(cfg->timezone), "%s", timezones[tz_idx]);
        step = 3;
      }
    } else if (step == 3) {
      tui_form_field_t fields[6];
      memset(fields, 0, sizeof(fields));
      fields[0].label = "Hostname:";
      fields[0].kind = TUI_FIELD_TEXT;
      fields[0].buf = cfg->hostname;
      fields[0].buf_sz = sizeof(cfg->hostname);

      fields[1].label = "Network Mode:";
      fields[1].kind = TUI_FIELD_CHOICE;
      fields[1].choices = net_modes;
      fields[1].choice_count = 2;
      fields[1].choice_idx = &net_idx;

      fields[2].label = "IPv4 Address:";
      fields[2].kind = TUI_FIELD_TEXT;
      fields[2].buf = cfg->net_ip;
      fields[2].buf_sz = sizeof(cfg->net_ip);

      fields[3].label = "Subnet Mask:";
      fields[3].kind = TUI_FIELD_TEXT;
      fields[3].buf = cfg->net_mask;
      fields[3].buf_sz = sizeof(cfg->net_mask);

      fields[4].label = "Gateway:";
      fields[4].kind = TUI_FIELD_TEXT;
      fields[4].buf = cfg->net_gw;
      fields[4].buf_sz = sizeof(cfg->net_gw);

      fields[5].label = "DNS Server:";
      fields[5].kind = TUI_FIELD_TEXT;
      fields[5].buf = cfg->net_dns;
      fields[5].buf_sz = sizeof(cfg->net_dns);

      int rc = tui_form(
          3, WIZ_TOTAL_STEPS, "Hostname & Network", "Hostname & Network Configuration",
          "Configure system hostname and DHCP or static IPv4 networking.",
          fields, 6, "Next", "Back",
          "Hostnames allow letters, digits, and hyphens. When Static IPv4 is "
          "chosen, IP, Subnet Mask, Gateway, and DNS must be valid IPv4 addresses.");
      if (rc == TUI_ACT_BACK) {
        step = 2;
      } else {
        cfg->net_dhcp = (net_idx == 0) ? 1 : 0;
        if (!wizard_validate_hostname(cfg->hostname)) {
          tui_message_modal("Invalid Hostname",
                            "Hostname must be 1-63 characters using only letters, "
                            "digits, and hyphens (cannot start or end with '-').",
                            1);
          continue;
        }
        if (!cfg->net_dhcp) {
          if (!wizard_validate_ipv4(cfg->net_ip) ||
              !wizard_validate_ipv4(cfg->net_mask) ||
              !wizard_validate_ipv4(cfg->net_gw) ||
              !wizard_validate_ipv4(cfg->net_dns)) {
            tui_message_modal("Invalid Static IPv4",
                              "Static IPv4 mode requires valid dotted-quad addresses "
                              "(e.g. 10.0.2.15) for IP, Mask, Gateway, and DNS.",
                              1);
            continue;
          }
        }
        step = 4;
      }
    } else if (step == 4) {
      int rc = tui_disk_picker(
          4, WIZ_TOTAL_STEPS, "Target Disk", disks, disk_count, &disk_sel,
          "Select the disk to wipe and install HobbyOS onto. Live boot media "
          "is marked [BOOT MEDIA] and cannot be overwritten. Press R to rescan.");
      if (rc == TUI_ACT_RESCAN) {
        disk_count = probe_disks_ctx(opts, disks, INSTALL_MAX_DISKS);
        if (disk_sel >= disk_count) disk_sel = 0;
        continue;
      }
      if (rc == TUI_ACT_BACK) {
        step = 3;
      } else if (rc == TUI_ACT_NEXT && disk_sel >= 0 && disk_sel < disk_count) {
        snprintf(cfg->target_dev, sizeof(cfg->target_dev), "%s",
                 disks[disk_sel].dev_path);
        step = 5;
      }
    } else if (step == 5) {
      uint64_t ss = disks[disk_sel].sector_size ? disks[disk_sel].sector_size : 512u;
      uint64_t disk_mb = (disks[disk_sel].sectors * ss) / (1024ULL * 1024ULL);
      int rc = tui_partition_editor(
          5, WIZ_TOTAL_STEPS, "Partitioning", disk_mb, cfg, &guided_mode,
          "Guided mode automatically allocates an EFI System Partition (ESP), "
          "ext4 root filesystem, and optional swap. Switch to Custom Sizes to "
          "adjust MiB allocations.");
      if (rc == TUI_ACT_BACK) {
        step = 4;
      } else {
        step = 6;
      }
    } else if (step == 6) {
      tui_form_field_t fields[6];
      memset(fields, 0, sizeof(fields));
      fields[0].label = "Username:";
      fields[0].kind = TUI_FIELD_TEXT;
      fields[0].buf = cfg->username;
      fields[0].buf_sz = sizeof(cfg->username);

      fields[1].label = "Full Name:";
      fields[1].kind = TUI_FIELD_TEXT;
      fields[1].buf = cfg->fullname;
      fields[1].buf_sz = sizeof(cfg->fullname);

      fields[2].label = "User Password:";
      fields[2].kind = TUI_FIELD_PASSWORD;
      fields[2].buf = cfg->user_password;
      fields[2].buf_sz = sizeof(cfg->user_password);

      fields[3].label = "Confirm Password:";
      fields[3].kind = TUI_FIELD_PASSWORD;
      fields[3].buf = user_pw_confirm;
      fields[3].buf_sz = sizeof(user_pw_confirm);

      fields[4].label = "Root Password:";
      fields[4].kind = TUI_FIELD_PASSWORD;
      fields[4].buf = cfg->root_password;
      fields[4].buf_sz = sizeof(cfg->root_password);

      fields[5].label = "Desktop Environment:";
      fields[5].kind = TUI_FIELD_CHOICE;
      fields[5].choices = desktops;
      fields[5].choice_count = 2;
      fields[5].choice_idx = &desk_idx;

      int rc = tui_form(
          6, WIZ_TOTAL_STEPS, "User & Desktop", "User Account & Desktop",
          "Create your primary user account and pick the default desktop.",
          fields, 6, "Next", "Back",
          "Usernames must start with a lowercase letter and contain only a-z, "
          "0-9, '_' or '-'. Choose between IceWM (X11) or HobbyOS Native desktop.");
      if (rc == TUI_ACT_BACK) {
        step = 5;
      } else {
        snprintf(cfg->desktop, sizeof(cfg->desktop), "%s", desktops[desk_idx]);
        if (!wizard_validate_username(cfg->username)) {
          tui_message_modal("Invalid Username",
                            "Username must be non-empty, not 'root', start with "
                            "a-z or '_', and use only lowercase letters/digits/_/-.",
                            1);
          continue;
        }
        if (!cfg->user_password[0]) {
          tui_message_modal("Password Required",
                            "Please enter a non-empty password for the user account.",
                            1);
          continue;
        }
        if (strcmp(cfg->user_password, user_pw_confirm) != 0) {
          tui_message_modal("Password Mismatch",
                            "User Password and Confirm Password do not match.", 1);
          continue;
        }
        char verr[128] = "";
        if (install_validate_config(cfg, &disks[disk_sel], verr, sizeof(verr)) != 0) {
          tui_message_modal("Configuration Validation Error",
                            verr[0] ? verr : "Invalid installation configuration.",
                            1);
          continue;
        }
        step = 7;
      }
    } else if (step == 7) {
      uint64_t ss = disks[disk_sel].sector_size ? disks[disk_sel].sector_size : 512u;
      uint64_t disk_mb = (disks[disk_sel].sectors * ss) / (1024ULL * 1024ULL);
      char l_disk[96], l_part[96], l_sys[96], l_net[96], l_user[96], l_mode[96];
      snprintf(l_disk, sizeof(l_disk), "Target Disk  : %s (%s, %llu MiB)",
               cfg->target_dev, disks[disk_sel].model, (unsigned long long)disk_mb);
      if (cfg->use_swap_partition) {
        snprintf(l_part, sizeof(l_part),
                 "Partitions   : GPT [ESP %u MiB | Root %s | Swap %u MiB]",
                 cfg->esp_mb,
                 cfg->root_mb ? "custom" : "remaining",
                 cfg->swap_mb);
      } else {
        snprintf(l_part, sizeof(l_part),
                 "Partitions   : GPT [ESP %u MiB | Root ext4 | Swapfile]",
                 cfg->esp_mb);
      }
      snprintf(l_sys, sizeof(l_sys), "System       : %s  Host=%s  TZ=%s  Keymap=%s",
               cfg->arch, cfg->hostname, cfg->timezone, cfg->keymap);
      if (cfg->net_dhcp) {
        snprintf(l_net, sizeof(l_net), "Network      : DHCP (Automatic)");
      } else {
        snprintf(l_net, sizeof(l_net), "Network      : Static %s / %s gw %s",
                 cfg->net_ip, cfg->net_mask, cfg->net_gw);
      }
      snprintf(l_user, sizeof(l_user), "Account      : %s (%s)  Desktop=%s",
               cfg->username, cfg->fullname, cfg->desktop);
      snprintf(l_mode, sizeof(l_mode), "Execution    : %s%s",
               cfg->dry_run ? "DRY-RUN (no disk writes)" : "LIVE DISK WRITE",
               cfg->install_bios_limine ? " + BIOS Limine" : "");

      const char *lines[6] = {l_disk, l_part, l_sys, l_net, l_user, l_mode};
      const char *btns[2] = {"Install HobbyOS", "Back"};
      int bsel = 0;
      int rc = tui_summary_view(
          7, WIZ_TOTAL_STEPS, "Review Summary", "Review Installation Summary",
          lines, 6, btns, 2, &bsel, 0,
          "Verify all settings carefully. Selecting 'Install HobbyOS' will "
          "prompt for destructive confirmation before touching the disk.");
      if (rc == TUI_ACT_BACK || rc == 1) {
        step = 6;
        continue;
      }

      const char *warn_lines[3] = {l_disk, l_part, l_mode};
      if (tui_confirm_destructive(
              7, WIZ_TOTAL_STEPS, "Confirm Disk Wipe",
              "WARNING: Confirm Destructive Disk Write",
              warn_lines, 3, cfg->target_dev,
              "Type exact uppercase YES to partition and format the target disk.")) {
        step = 8;
      }
    } else if (step == 8) {
      static const char *phases[8] = {
          "Validate", "Partition GPT", "Format ESP", "Format ext4",
          "Copy Rootfs", "Bootloader", "Config Files", "Verify"};
      tui_progress_state_t prog;
      tui_progress_init(&prog, phases, 8);
      tui_progress_draw(&prog, 8, WIZ_TOTAL_STEPS, "Installing HobbyOS",
                        cfg->target_dev);

      wiz_prog_ctx_t pctx;
      pctx.prog = &prog;
      pctx.target_dev = cfg->target_dev;

      char err_buf[256] = "";
      int rc = install_execute(cfg, wiz_progress_cb, &pctx, err_buf, sizeof(err_buf));
      if (rc != 0) {
        tui_message_modal("Installation Failed",
                          err_buf[0] ? err_buf : "install_execute returned an error.",
                          1);
        step = 7;
        continue;
      }

      tui_progress_update(&prog, 100, "Verify", "Installation verified and synced.");
      tui_progress_draw(&prog, 8, WIZ_TOTAL_STEPS, "Installing HobbyOS",
                        cfg->target_dev);
      napms(120);

      char c1[96], c2[96], c3[96], c4[96];
      snprintf(c1, sizeof(c1), "Target Device : %s (%s)",
               cfg->target_dev, cfg->dry_run ? "dry-run simulated" : "GPT + ext4fs verified");
      snprintf(c2, sizeof(c2), "Boot Setup    : UEFI ESP (%u MiB)%s",
               cfg->esp_mb, cfg->install_bios_limine ? " + BIOS Limine" : "");
      snprintf(c3, sizeof(c3), "System Config : /etc/hostname=%s, /etc/hobbyos-install.conf",
               cfg->hostname);
      snprintf(c4, sizeof(c4), "Primary User  : %s  (Desktop: %s)",
               cfg->username, cfg->desktop);
      const char *done_lines[4] = {c1, c2, c3, c4};
      const char *done_btns[3] = {"Reboot", "Power Off", "Drop to Shell"};
      int dsel = 0;
      int act = tui_summary_view(
          8, WIZ_TOTAL_STEPS, "Complete", "HobbyOS Installation Complete",
          done_lines, 4, done_btns, 3, &dsel, 1,
          "HobbyOS is ready! Remove installation media before rebooting.");
      if (act == 0) return WIZARD_EXIT_REBOOT;
      if (act == 1) return WIZARD_EXIT_POWEROFF;
      if (act == 2) return WIZARD_EXIT_SHELL;
      step = 7;
    }
  }
}
