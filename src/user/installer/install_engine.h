#ifndef HOBBYOS_INSTALL_ENGINE_H
#define HOBBYOS_INSTALL_ENGINE_H
#include <stddef.h>
#include <stdint.h>

#define INSTALL_MAX_DISKS 16

typedef struct install_disk_info {
  char dev_path[64];
  char name[32];
  char bus[16];
  char model[64];
  uint64_t sectors;
  uint32_t sector_size;
  int is_boot;
  int is_removable;
  int is_readonly;
  int existing_scheme;
  char existing_summary[96];
} install_disk_info_t;

typedef struct install_config {
  char target_dev[64];
  char source_root[128];
  char boot_assets_dir[128];
  char arch[16];
  char hostname[64];
  char timezone[64];
  char locale[32];
  char keymap[16];
  int  net_dhcp;
  char net_ip[32];
  char net_mask[32];
  char net_gw[32];
  char net_dns[32];
  char username[32];
  char fullname[64];
  char user_password[64];
  char root_password[64];
  char desktop[16];
  uint32_t esp_mb;
  uint32_t root_mb;
  uint32_t swap_mb;
  int  use_swap_partition;
  int  install_bios_limine;
  int  dry_run;
} install_config_t;

typedef void (*install_progress_cb)(int pct, const char *phase, const char *detail, void *ctx);

void install_config_defaults(install_config_t *cfg);
int  install_probe_disks(install_disk_info_t *out, int max_disks);
int  install_probe_file_disk(const char *path, const char *model, int is_boot, install_disk_info_t *out);
int  install_validate_config(const install_config_t *cfg, const install_disk_info_t *disk, char *err_buf, size_t err_sz);
int  install_execute(const install_config_t *cfg, install_progress_cb cb, void *ctx, char *err_buf, size_t err_sz);
#endif
