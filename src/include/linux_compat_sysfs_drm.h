#ifndef HOBBYOS_LINUX_COMPAT_SYSFS_DRM_H
#define HOBBYOS_LINUX_COMPAT_SYSFS_DRM_H

/*
 * linux_compat_sysfs_drm.h - Linux sysfs DRM/PCI discovery tree
 *
 * Exposes live GPU PCI identification under:
 *   /sys/dev/char/226:0     -> ../../devices/pci0000:00/<bdf>/drm/card0
 *   /sys/dev/char/226:128   -> ../../devices/pci0000:00/<bdf>/drm/renderD128
 *   /sys/class/drm/{card0,renderD128}
 *   /sys/bus/pci/devices/<bdf>
 *   /sys/devices/pci0000:00/<bdf>/{vendor,device,subsystem_vendor,
 *                                  subsystem_device,class,revision,
 *                                  boot_vga,uevent,config,subsystem,driver}
 *
 * Used by Chromium/Chrome's gpu_info_collector_linux, libudev, libdrm
 * (drmGetDevices2/drmParsePciBusInfo/drmParsePciDeviceInfo), and Mesa NVK.
 */

#include <stdint.h>

struct linux_sysfs_gpu_info {
  int      present;
  int      has_render;
  uint16_t vendor_id;
  uint16_t device_id;
  uint16_t subsys_vendor_id;
  uint16_t subsys_device_id;
  uint32_t pci_class; /* 24-bit: (base << 16) | (sub << 8) | prog_if */
  uint8_t  revision;
  uint8_t  bus;
  uint8_t  slot;
  uint8_t  func;
  char     driver[32];
};

/* Query the currently exposed primary GPU descriptor (1 = present, 0 = none). */
int linux_sysfs_drm_get_gpu(struct linux_sysfs_gpu_info *out);

/* Return 1 if `path` resolves to a virtual sysfs DRM/PCI file. */
int linux_sysfs_drm_is_file(const char *path);

/* Return 1 if `path` resolves to a virtual sysfs DRM/PCI directory. */
int linux_sysfs_drm_is_dir(const char *path);

/*
 * Resolve a sysfs DRM/PCI virtual symlink for readlink(2)/readlinkat(2).
 * Returns >0 length written (not NUL-terminated), 0 if not a sysfs-drm symlink.
 */
int linux_sysfs_drm_readlink(const char *path, char *out, int cap);

/*
 * Stat a sysfs DRM/PCI path.
 * follow_links == 0 (lstat / AT_SYMLINK_NOFOLLOW): returns S_IFLNK|0777 for links.
 * follow_links != 0 (stat): follows virtual symlinks to target file/dir.
 * Returns 1 if handled, 0 if `path` is not part of sysfs-drm.
 */
int linux_sysfs_drm_stat(const char *path, int follow_links,
                         uint32_t *mode_out, uint64_t *ino_out,
                         int64_t *size_out);

/*
 * Read bytes from a sysfs DRM/PCI virtual file starting at `offset`.
 * Returns bytes copied (>= 0), or -1 if `path` is not a sysfs-drm file.
 */
int linux_sysfs_drm_read(const char *path, uint64_t offset, void *out, int len);

/*
 * Emit Linux dirent64 entries for an open sysfs DRM/PCI virtual directory.
 * Returns bytes written (>= 0), or -1 if `path` is not a sysfs-drm directory.
 */
int linux_sysfs_drm_getdents64(const char *path, uint32_t *cursor,
                               void *ubuf, int bufsize);

#if defined(KERNEL_MODE_UNIT_TEST) || defined(SYSFS_DRM_HOST_TEST)
#define LINUX_SYSFS_PCI_MAX_DEVS 48
struct linux_sysfs_pci_dev {
  uint8_t  bus;
  uint8_t  slot;
  uint8_t  func;
  uint16_t vendor_id;
  uint16_t device_id;
  uint16_t subsys_vendor_id;
  uint16_t subsys_device_id;
  uint32_t pci_class; /* 24-bit: (base << 16) | (sub << 8) | prog_if */
  uint8_t  revision;
  uint8_t  has_config;
  uint8_t  config[256];
  char     driver[32];
  int      is_gpu;
  int      has_render;
};

void linux_sysfs_drm_set_override(const struct linux_sysfs_gpu_info *ov);
void linux_sysfs_pci_set_override(const struct linux_sysfs_pci_dev *devs, int count);
void linux_sysfs_drm_test_suite(void);
#endif

#endif /* HOBBYOS_LINUX_COMPAT_SYSFS_DRM_H */
