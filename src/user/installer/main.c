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
#else
static void installer_poweroff(void) {}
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
      "  --desktop <name>      Desktop environment (icewm only)\n"
      "  --esp-mb <n>          EFI System Partition size in MiB\n"
      "  --root-mb <n>         Root partition size in MiB (0 = remaining)\n"
      "  --swap-mb <n>         Swap partition size in MiB\n"
      "  --source <dir>        Source rootfs directory\n"
      "  --boot-assets <dir>   Boot assets directory\n"
      "  --arch <arch>         Target arch (aarch64 | x86_64)\n"
      "  --apt-url <url>       HobbyOS apt repository URL\n"
      "  --dry-run             Validate & simulate without disk writes\n"
      "  --mock-disks          Use synthetic disks for host UI testing\n"
      "  --no-poweroff         Do not power off after unattended install\n"
      "  --help                Show this help\n",
      prog ? prog : "hobbyos-install");
}

static void unattended_progress_cb(int pct, const char *phase, const char *detail,
                                   void *ctx) {
  (void)ctx;
  printf("[INSTALL] %3d%% %-16s %s\n", pct, phase ? phase : "",
         detail ? detail : "");
  fflush(stdout);
}

static int parse_arg_list(int argc, char **argv, int start_idx,
                          install_config_t *cfg, wizard_options_t *wopts,
                          int *unattended, int *no_poweroff, int *show_help,
                          int strict) {
  for (int i = start_idx; i < argc; i++) {
    const char *a = argv[i];
    if (!a || !a[0]) continue;
    if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
      if (show_help) *show_help = 1;
      return 0;
    } else if (strcmp(a, "--unattended") == 0 ||
               strcmp(a, "auto_install=1") == 0 ||
               strcmp(a, "hobbyos.auto_install=1") == 0) {
      *unattended = 1;
    } else if (strcmp(a, "--dry-run") == 0) {
      cfg->dry_run = 1;
      wopts->dry_run = 1;
    } else if (strcmp(a, "--mock-disks") == 0) {
      wopts->mock_disks = 1;
    } else if (strcmp(a, "--no-poweroff") == 0) {
      *no_poweroff = 1;
    } else if (strcmp(a, "--target") == 0 && i + 1 < argc) {
      snprintf(cfg->target_dev, sizeof(cfg->target_dev), "%s", argv[++i]);
    } else if (strncmp(a, "target=", 7) == 0) {
      snprintf(cfg->target_dev, sizeof(cfg->target_dev), "%s", a + 7);
    } else if (strcmp(a, "--hostname") == 0 && i + 1 < argc) {
      snprintf(cfg->hostname, sizeof(cfg->hostname), "%s", argv[++i]);
    } else if (strncmp(a, "hostname=", 9) == 0) {
      snprintf(cfg->hostname, sizeof(cfg->hostname), "%s", a + 9);
    } else if (strcmp(a, "--user") == 0 && i + 1 < argc) {
      snprintf(cfg->username, sizeof(cfg->username), "%s", argv[++i]);
    } else if (strncmp(a, "user=", 5) == 0) {
      snprintf(cfg->username, sizeof(cfg->username), "%s", a + 5);
    } else if (strcmp(a, "--password") == 0 && i + 1 < argc) {
      snprintf(cfg->user_password, sizeof(cfg->user_password), "%s", argv[++i]);
    } else if (strcmp(a, "--root-password") == 0 && i + 1 < argc) {
      snprintf(cfg->root_password, sizeof(cfg->root_password), "%s", argv[++i]);
    } else if (strcmp(a, "--desktop") == 0 && i + 1 < argc) {
      snprintf(cfg->desktop, sizeof(cfg->desktop), "%s", argv[++i]);
    } else if (strncmp(a, "desktop=", 8) == 0) {
      snprintf(cfg->desktop, sizeof(cfg->desktop), "%s", a + 8);
    } else if (strcmp(a, "--esp-mb") == 0 && i + 1 < argc) {
      cfg->esp_mb = (uint32_t)strtoul(argv[++i], NULL, 10);
    } else if (strncmp(a, "esp_mb=", 7) == 0) {
      cfg->esp_mb = (uint32_t)strtoul(a + 7, NULL, 10);
    } else if (strcmp(a, "--root-mb") == 0 && i + 1 < argc) {
      cfg->root_mb = (uint32_t)strtoul(argv[++i], NULL, 10);
    } else if (strcmp(a, "--swap-mb") == 0 && i + 1 < argc) {
      cfg->swap_mb = (uint32_t)strtoul(argv[++i], NULL, 10);
      cfg->use_swap_partition = (cfg->swap_mb > 0) ? 1 : 0;
    } else if (strncmp(a, "swap_mb=", 8) == 0) {
      cfg->swap_mb = (uint32_t)strtoul(a + 8, NULL, 10);
      cfg->use_swap_partition = (cfg->swap_mb > 0) ? 1 : 0;
    } else if (strcmp(a, "--source") == 0 && i + 1 < argc) {
      snprintf(cfg->source_root, sizeof(cfg->source_root), "%s", argv[++i]);
    } else if (strcmp(a, "--boot-assets") == 0 && i + 1 < argc) {
      snprintf(cfg->boot_assets_dir, sizeof(cfg->boot_assets_dir), "%s", argv[++i]);
    } else if (strcmp(a, "--arch") == 0 && i + 1 < argc) {
      snprintf(cfg->arch, sizeof(cfg->arch), "%s", argv[++i]);
    } else if (strcmp(a, "--apt-url") == 0 && i + 1 < argc) {
      snprintf(cfg->apt_url, sizeof(cfg->apt_url), "%s", argv[++i]);
    } else if (strncmp(a, "apt_url=", 8) == 0) {
      snprintf(cfg->apt_url, sizeof(cfg->apt_url), "%s", a + 8);
    } else if (strncmp(a, "apt-url=", 8) == 0) {
      snprintf(cfg->apt_url, sizeof(cfg->apt_url), "%s", a + 8);
    } else if (strict) {
      fprintf(stderr, "Unknown option: %s\n", a);
      return -1;
    }
  }
  return 0;
}

static void maybe_load_install_mode(install_config_t *cfg,
                                    wizard_options_t *wopts, int *unattended,
                                    int *no_poweroff) {
#ifndef HOST_TEST
  static const char *const mode_paths[] = {
      "/boot/boot/INSTALL.MODE",
      "/boot/INSTALL.MODE",
      "/INSTALL.MODE",
  };
  FILE *f = NULL;
  for (size_t i = 0; i < sizeof(mode_paths) / sizeof(mode_paths[0]); i++) {
    f = fopen(mode_paths[i], "r");
    if (f) break;
  }
  if (!f) return;
  char line[512];
  size_t n = fread(line, 1, sizeof(line) - 1, f);
  fclose(f);
  line[n] = '\0';

  char *tokens[64];
  int ntok = 0;
  char *p = line;
  while (*p && ntok < 64) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
      *p = '\0';
      p++;
    }
    if (!*p) break;
    tokens[ntok++] = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
  }
  if (ntok > 0) {
    parse_arg_list(ntok, tokens, 0, cfg, wopts, unattended, no_poweroff, NULL, 0);
  }
#else
  (void)cfg;
  (void)wopts;
  (void)unattended;
  (void)no_poweroff;
#endif
}

int main(int argc, char **argv) {
  install_config_t cfg;
  install_config_defaults(&cfg);

  wizard_options_t wopts;
  memset(&wopts, 0, sizeof(wopts));

  int unattended = 0;
  int no_poweroff = 0;
  int show_help = 0;

  maybe_load_install_mode(&cfg, &wopts, &unattended, &no_poweroff);

  if (parse_arg_list(argc, argv, 1, &cfg, &wopts, &unattended, &no_poweroff,
                     &show_help, 1) != 0) {
    print_usage(argv[0]);
    return 2;
  }
  if (show_help) {
    print_usage(argv[0]);
    return 0;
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
        fflush(stderr);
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
      fflush(stderr);
      return 1;
    }

    int rc = install_execute(&cfg, unattended_progress_cb, NULL, err, sizeof(err));
    if (rc != 0) {
      fprintf(stderr, "[INSTALL] FAILED: %s\n", err);
      fflush(stderr);
      return 1;
    }

    printf("[INSTALL] COMPLETE target=%s\n", cfg.target_dev);
    fflush(stdout);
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
    fflush(stdout);
#ifndef HOST_TEST
    installer_poweroff();
#endif
    return 0;
  }

  return (act == WIZARD_EXIT_ERROR) ? 1 : 0;
}
