#ifndef HOBBYOS_INSTALL_ENGINE_H
#define HOBBYOS_INSTALL_ENGINE_H
#include <stddef.h>
#include <stdint.h>

#define INSTALL_MAX_DISKS 16
/* Largest swap area HobbyOS can activate: 32 GiB (see SWAP_MAX_SLOTS). */
#define INSTALL_SWAP_MAX_MB 32768u

typedef struct install_disk_info {
  char dev_path[64];        /* e.g. "/dev/disk1" or host file path */
  char name[32];            /* e.g. "disk1" */
  char bus[16];             /* "nvme", "sata", "usb", "virtio", "file" */
  char model[64];
  uint64_t sectors;
  uint32_t sector_size;
  int is_boot;              /* 1 = installer/live boot media (PROTECTED) */
  int is_removable;
  int is_readonly;
  int existing_scheme;      /* 0=none, 1=MBR, 2=GPT */
  char existing_summary[96];/* e.g. "GPT (2 partitions: ESP, ext4)" or "Empty / Unpartitioned" */
} install_disk_info_t;

typedef struct install_config {
  char target_dev[64];      /* Target block device or image path */
  char source_root[128];    /* Source rootfs directory, default "/" */
  char boot_assets_dir[128];/* Source ESP/boot files dir, default "/boot" */
  char arch[16];            /* "x86_64" or "aarch64" */
  char hostname[64];        /* default "hobbyos" */
  char timezone[64];        /* default "UTC" */
  char locale[32];          /* default "en_US.UTF-8" */
  char keymap[16];          /* default "us" */
  int  net_dhcp;            /* 1=DHCP, 0=static */
  char net_ip[32];
  char net_mask[32];
  char net_gw[32];
  char net_dns[32];
  char username[32];        /* default "hobby" */
  char fullname[64];        /* default "HobbyOS User" */
  char user_password[64];
  char root_password[64];
  char desktop[16];         /* "icewm" (only permitted desktop environment) */
  char apt_url[128];        /* HobbyOS apt repository URL */
  uint32_t esp_mb;          /* default 64 (min 32, max 1024) */
  uint32_t root_mb;         /* 0 = use all remaining space after ESP + swap */
  uint32_t swap_mb;         /* 0 = none, default 256; max 32768 (32 GiB) */
  int  use_swap_partition;  /* 1 = dedicated GPT swap partition, 0 = swapfile */
  int  install_bios_limine; /* 1 = write Limine BIOS stages if present */
  int  dry_run;             /* 1 = simulate without modifying target_dev */
} install_config_t;

typedef void (*install_progress_cb)(int pct, const char *phase, const char *detail, void *ctx);

void install_config_defaults(install_config_t *cfg);
int  install_probe_disks(install_disk_info_t *out, int max_disks);
int  install_probe_file_disk(const char *path, const char *model, int is_boot, install_disk_info_t *out);
int  install_validate_config(const install_config_t *cfg, const install_disk_info_t *disk, char *err_buf, size_t err_sz);
int  install_execute(const install_config_t *cfg, install_progress_cb cb, void *ctx, char *err_buf, size_t err_sz);
#endif
