#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "install_engine.h"
#include "tui.h"
#include "wizard.h"

#ifndef HOST_TEST
#include "libc.h"
#include "syscall.h"

static void installer_poweroff(void) {
#ifdef __x86_64__
  register long rdi __asm__("rdi") = 0;
  __asm__ volatile("syscall\n"
                   :
                   : "a"((long)SYS_POWEROFF), "r"(rdi)
                   : "rcx", "r11", "memory");
#else
  register long x8 __asm__("x8") = SYS_POWEROFF;
  register long x0 __asm__("x0") = 0;
  __asm__ volatile("svc #0\n" : "+r"(x0) : "r"(x8) : "memory");
#endif
}

static void console_log(const char *msg) {
  if (msg) print_console(msg);
}
#else
static void installer_poweroff(void) {}
static void console_log(const char *msg) { (void)msg; }
#endif

static void print_usage(const char *prog) {
  printf(
      "Usage: %s [options]\n"
      "  --unattended          Run non-interactive installation\n"
      "  --target <dev>        Target block device (e.g. /dev/disk1)\n"
      "  --hostname <name>     System hostname\n"
      "  --user <name>         Primary user account\n"
      "  --password <pw>       User password\n"
      "  --root-password <pw>  Root password\n"
      "  --desktop <name>      Desktop environment (icewm | hobby)\n"
      "  --esp-mb <n>          EFI System Partition size in MiB\n"
      "  --root-mb <n>         Root partition size in MiB (0 = remaining)\n"
      "  --swap-mb <n>         Swap partition size in MiB\n"
      "  --source <dir>        Source rootfs directory\n"
      "  --boot-assets <dir>   Boot assets directory\n"
      "  --arch <arch>         Target arch (aarch64 | x86_64)\n"
      "  --dry-run             Validate & simulate without disk writes\n"
      "  --mock-disks          Use synthetic disks for host UI testing\n"
      "  --no-poweroff         Do not power off after unattended install\n"
      "  --help                Show this help\n",
      prog ? prog : "hobbyos-install");
}

static void unattended_progress_cb(int pct, const char *phase, const char *detail,
                                   void *ctx) {
  (void)ctx;
  char buf[192];
  snprintf(buf, sizeof(buf), "[INSTALL] %3d%% %-16s %s\n", pct,
           phase ? phase : "", detail ? detail : "");
  printf("%s", buf);
  fflush(stdout);
  console_log(buf);
}

static void maybe_load_install_mode(int *unattended, install_config_t *cfg) {
#ifndef HOST_TEST
  FILE *f = fopen("/boot/INSTALL.MODE", "r");
  if (!f) return;
  char line[512];
  size_t n = fread(line, 1, sizeof(line) - 1, f);
  fclose(f);
  line[n] = '\0';
  if (strstr(line, "auto_install=1") || strstr(line, "--unattended")) {
    *unattended = 1;
  }
  const char *t = strstr(line, "--target ");
  if (!t) t = strstr(line, "target=");
  if (t) {
    t += (t[0] == '-') ? 9 : 7;
    size_t i = 0;
    while (t[i] && t[i] != ' ' && t[i] != '\n' && t[i] != '\r' &&
           i + 1 < sizeof(cfg->target_dev)) {
      cfg->target_dev[i] = t[i];
      i++;
    }
    cfg->target_dev[i] = '\0';
  }
#else
  (void)unattended;
  (void)cfg;
#endif
}

int main(int argc, char **argv) {
  install_config_t cfg;
  install_config_defaults(&cfg);

  wizard_options_t wopts;
  memset(&wopts, 0, sizeof(wopts));

  int unattended = 0;
  int no_poweroff = 0;

  if (argc <= 1) {
    maybe_load_install_mode(&unattended, &cfg);
  }

  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
      print_usage(argv[0]);
      return 0;
    } else if (strcmp(a, "--unattended") == 0) {
      unattended = 1;
    } else if (strcmp(a, "--dry-run") == 0) {
      cfg.dry_run = 1;
      wopts.dry_run = 1;
    } else if (strcmp(a, "--mock-disks") == 0) {
      wopts.mock_disks = 1;
    } else if (strcmp(a, "--no-poweroff") == 0) {
      no_poweroff = 1;
    } else if (strcmp(a, "--target") == 0 && i + 1 < argc) {
      snprintf(cfg.target_dev, sizeof(cfg.target_dev), "%s", argv[++i]);
    } else if (strcmp(a, "--hostname") == 0 && i + 1 < argc) {
      snprintf(cfg.hostname, sizeof(cfg.hostname), "%s", argv[++i]);
    } else if (strcmp(a, "--user") == 0 && i + 1 < argc) {
      snprintf(cfg.username, sizeof(cfg.username), "%s", argv[++i]);
    } else if (strcmp(a, "--password") == 0 && i + 1 < argc) {
      snprintf(cfg.user_password, sizeof(cfg.user_password), "%s", argv[++i]);
    } else if (strcmp(a, "--root-password") == 0 && i + 1 < argc) {
      snprintf(cfg.root_password, sizeof(cfg.root_password), "%s", argv[++i]);
    } else if (strcmp(a, "--desktop") == 0 && i + 1 < argc) {
      snprintf(cfg.desktop, sizeof(cfg.desktop), "%s", argv[++i]);
    } else if (strcmp(a, "--esp-mb") == 0 && i + 1 < argc) {
      cfg.esp_mb = (uint32_t)strtoul(argv[++i], NULL, 10);
    } else if (strcmp(a, "--root-mb") == 0 && i + 1 < argc) {
      cfg.root_mb = (uint32_t)strtoul(argv[++i], NULL, 10);
    } else if (strcmp(a, "--swap-mb") == 0 && i + 1 < argc) {
      cfg.swap_mb = (uint32_t)strtoul(argv[++i], NULL, 10);
      cfg.use_swap_partition = (cfg.swap_mb > 0) ? 1 : 0;
    } else if (strcmp(a, "--source") == 0 && i + 1 < argc) {
      snprintf(cfg.source_root, sizeof(cfg.source_root), "%s", argv[++i]);
    } else if (strcmp(a, "--boot-assets") == 0 && i + 1 < argc) {
      snprintf(cfg.boot_assets_dir, sizeof(cfg.boot_assets_dir), "%s", argv[++i]);
    } else if (strcmp(a, "--arch") == 0 && i + 1 < argc) {
      snprintf(cfg.arch, sizeof(cfg.arch), "%s", argv[++i]);
    } else {
      fprintf(stderr, "Unknown option: %s\n", a);
      print_usage(argv[0]);
      return 2;
    }
  }

  if (unattended) {
    install_disk_info_t disks[INSTALL_MAX_DISKS];
    int ndisks = wopts.mock_disks
                     ? wizard_populate_mock_disks(disks, INSTALL_MAX_DISKS)
                     : install_probe_disks(disks, INSTALL_MAX_DISKS);
    const install_disk_info_t *target_disk = NULL;

    if (!cfg.target_dev[0]) {
      for (int i = 0; i < ndisks; i++) {
        if (!disks[i].is_boot && !disks[i].is_readonly) {
          snprintf(cfg.target_dev, sizeof(cfg.target_dev), "%s", disks[i].dev_path);
          target_disk = &disks[i];
          break;
        }
      }
      if (!cfg.target_dev[0]) {
        fprintf(stderr, "[INSTALL] ERROR: no writable non-boot disk found\n");
        console_log("[INSTALL] ERROR: no writable non-boot disk found\n");
        return 1;
      }
    } else {
      for (int i = 0; i < ndisks; i++) {
        if (strcmp(disks[i].dev_path, cfg.target_dev) == 0) {
          target_disk = &disks[i];
          break;
        }
      }
    }

    char err[256] = "";
    if (install_validate_config(&cfg, target_disk, err, sizeof(err)) != 0) {
      fprintf(stderr, "[INSTALL] VALIDATION FAILED: %s\n", err);
      console_log("[INSTALL] VALIDATION FAILED\n");
      return 1;
    }

    int rc = install_execute(&cfg, unattended_progress_cb, NULL, err, sizeof(err));
    if (rc != 0) {
      fprintf(stderr, "[INSTALL] FAILED: %s\n", err);
      console_log("[INSTALL] FAILED\n");
      return 1;
    }

    printf("[INSTALL] COMPLETE target=%s\n", cfg.target_dev);
    console_log("[INSTALL] COMPLETE\n");
    if (!cfg.dry_run && !no_poweroff) {
      installer_poweroff();
    }
    return 0;
  }

  tui_init();
  wizard_exit_action_t act = wizard_run(&cfg, &wopts);
  tui_shutdown();

  if (act == WIZARD_EXIT_SHELL) {
#ifndef HOST_TEST
    printf("Dropping to HobbyOS shell...\n");
    char *sh_argv[2] = {"/SH.BIN", NULL};
    execv("/SH.BIN", sh_argv);
    fprintf(stderr, "Failed to launch /SH.BIN\n");
    return 1;
#else
    printf("Dropped to shell (host mode).\n");
    return 0;
#endif
  }

  if (act == WIZARD_EXIT_REBOOT || act == WIZARD_EXIT_POWEROFF) {
    printf("[INSTALL] System %s...\n",
           act == WIZARD_EXIT_REBOOT ? "rebooting" : "powering off");
    console_log("[INSTALL] COMPLETE -> poweroff\n");
#ifndef HOST_TEST
    installer_poweroff();
#endif
    return 0;
  }

  return (act == WIZARD_EXIT_ERROR) ? 1 : 0;
}
