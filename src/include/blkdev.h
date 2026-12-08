#ifndef BLKDEV_H
#define BLKDEV_H

#include <stddef.h>
#include <stdint.h>

/*
 * blkdev.h - Generic multi-disk block device registry (/dev/disk0..15, /proc/disks).
 *
 * Shared between the HobbyOS kernel (ARM64/x86_64) and host unit tests.
 * Uses freestanding types only so it compiles cleanly under -mgeneral-regs-only
 * (ARM64), -mno-sse (x86_64), and host toolchains.
 */

#define BLKDEV_MAX         16
#define BLKDEV_SECTOR_SIZE 512u

/* Standard Linux-compatible block device ioctl numbers */
#ifndef BLKSSZGET
#define BLKSSZGET    0x1268u
#endif
#ifndef BLKGETSIZE64
#define BLKGETSIZE64 0x80081272u
#endif
#ifndef BLKRRPART
#define BLKRRPART    0x125Fu
#endif

/* Negative errno-compatible return codes */
#define BLKDEV_OK        0
#define BLKDEV_ERR_PERM  (-1)   /* -EPERM: protected boot disk write */
#define BLKDEV_ERR_IO    (-5)   /* -EIO */
#define BLKDEV_ERR_INVAL (-22)  /* -EINVAL */
#define BLKDEV_ERR_NOSPC (-28)  /* -ENOSPC: registry full */
#define BLKDEV_ERR_ROFS  (-30)  /* -EROFS: read-only disk write */

typedef enum {
  BLKDEV_BUS_UNKNOWN = 0,
  BLKDEV_BUS_NVME    = 1,
  BLKDEV_BUS_SATA    = 2,
  BLKDEV_BUS_USB     = 3,
  BLKDEV_BUS_VIRTIO  = 4
} blkdev_bus_t;

typedef int (*blkdev_read_fn)(void *ctx, uint64_t sector, void *buf, uint32_t count);
typedef int (*blkdev_write_fn)(void *ctx, uint64_t sector, const void *buf, uint32_t count);

struct blkdev_ops {
  blkdev_read_fn read;
  blkdev_write_fn write;
};

struct blkdev_info {
  int id;
  int active;
  char name[16];     /* "disk0" .. "disk15" */
  char dev_path[32]; /* "/dev/disk0" .. "/dev/disk15" */
  blkdev_bus_t bus;
  char bus_str[16];  /* "nvme", "sata", "usb", "virtio", "unknown" */
  char model[64];    /* spaces replaced with '_' */
  uint64_t sectors;
  uint32_t sector_size;
  int boot;          /* 1 = live/boot disk (protected from raw user writes) */
  int removable;     /* 1 = removable media (USB, etc.) */
  int ro;            /* 1 = read-only */
  void *ctx;
  struct blkdev_ops ops;
};

/* Reset the registry (safe for boot init and host unit tests). */
void blkdev_init(void);

/* Register a block device. Returns assigned disk id (0..BLKDEV_MAX-1) or < 0. */
int blkdev_register(blkdev_bus_t bus, const char *model, uint64_t sectors,
                    uint32_t sector_size, int removable, int ro,
                    const struct blkdev_ops *ops, void *ctx);

/* Return number of registered disks (0..BLKDEV_MAX). */
int blkdev_count(void);

/* Return descriptor for disk `id`, or NULL if invalid/unregistered. */
const struct blkdev_info *blkdev_get(int id);

/* Resolve "/dev/diskN" (N in 0..15) to disk id, or -1 if invalid/unregistered. */
int blkdev_find_by_path(const char *path);

/* Read `count` 512-byte sectors starting at `sector`. Returns 0 or < 0. */
int blkdev_read(int id, uint64_t sector, void *buf, uint32_t count);

/* Write `count` 512-byte sectors starting at `sector`.
 * Rejects writes to ro=1 disks (-EROFS) and boot=1 disks (-EPERM). */
int blkdev_write(int id, uint64_t sector, const void *buf, uint32_t count);

/* Internal kernel-FS write bypass (still enforces ro=0 and bounds checks). */
int blkdev_write_kernel(int id, uint64_t sector, const void *buf, uint32_t count);

/* Mark disk `id` as the active boot disk (boot=1, clearing boot on others). */
int blkdev_mark_boot(int id);

/* Return id of the disk marked boot=1, or -1 if none. */
int blkdev_get_boot_id(void);

/* Update removable flag on a registered disk (e.g. HOBBYUSB label detection). */
int blkdev_set_removable(int id, int removable);

/* Format /proc/disks lines into `buf` (up to `cap` bytes, NUL-terminated).
 * Returns bytes written (excluding NUL), or -1 if buf is NULL or cap == 0. */
int blkdev_format_proc_disks(char *buf, size_t cap);

/* Bus enum to Contract A bus string ("nvme", "sata", "usb", "virtio", "unknown"). */
const char *blkdev_bus_name(blkdev_bus_t bus);

/* Route virtio_blk_read_raw/write_raw/sectors to a specific blkdev_id (boot disk). */
void virtio_blk_set_boot_disk(int blkdev_id);

#endif /* BLKDEV_H */
