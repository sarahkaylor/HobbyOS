#include "blkdev.h"

static struct blkdev_info g_blkdevs[BLKDEV_MAX];
static int g_blkdev_count = 0;

static void bd_zero(void *dst, size_t n) {
  volatile uint8_t *p = (volatile uint8_t *)dst;
  for (size_t i = 0; i < n; i++) p[i] = 0;
}

static void bd_copy_str(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0) return;
  size_t i = 0;
  if (src) {
    while (src[i] && i + 1 < cap) {
      dst[i] = src[i];
      i++;
    }
  }
  dst[i] = '\0';
}

static void bd_sanitize_model(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0) return;
  if (!src || !src[0]) {
    bd_copy_str(dst, cap, "Unknown");
    return;
  }

  /* Trim leading spaces/tabs */
  size_t start = 0;
  while (src[start] == ' ' || src[start] == '\t') start++;

  /* Find length without trailing spaces/tabs/newlines */
  size_t end = start;
  while (src[end]) end++;
  while (end > start &&
         (src[end - 1] == ' ' || src[end - 1] == '\t' ||
          src[end - 1] == '\r' || src[end - 1] == '\n')) {
    end--;
  }

  if (end <= start) {
    bd_copy_str(dst, cap, "Unknown");
    return;
  }

  size_t out = 0;
  for (size_t i = start; i < end && out + 1 < cap; i++) {
    char c = src[i];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
      dst[out++] = '_';
    else if ((unsigned char)c >= 0x20 && (unsigned char)c < 0x7F)
      dst[out++] = c;
    else
      dst[out++] = '_';
  }
  dst[out] = '\0';
}

static void bd_append_str(char *buf, size_t cap, size_t *pos, const char *s) {
  if (!s) return;
  while (*s) {
    if (*pos + 1 < cap) buf[*pos] = *s;
    (*pos)++;
    s++;
  }
}

static void bd_append_char(char *buf, size_t cap, size_t *pos, char c) {
  if (*pos + 1 < cap) buf[*pos] = c;
  (*pos)++;
}

static void bd_append_u64(char *buf, size_t cap, size_t *pos, uint64_t val) {
  char tmp[24];
  int n = 0;
  if (val == 0) {
    tmp[n++] = '0';
  } else {
    while (val > 0 && n < 24) {
      tmp[n++] = (char)('0' + (val % 10u));
      val /= 10u;
    }
  }
  while (n > 0) {
    bd_append_char(buf, cap, pos, tmp[--n]);
  }
}

const char *blkdev_bus_name(blkdev_bus_t bus) {
  /* Use a flat 2D char array indexed by blkdev_bus_t (no pointer table in
   * .rodata) so ARM64 dynamically relocated kernels resolve addresses purely
   * via adrp/add. */
  static const char names[5][8] = {
    "unknown", /* 0: BLKDEV_BUS_UNKNOWN */
    "nvme",    /* 1: BLKDEV_BUS_NVME */
    "sata",    /* 2: BLKDEV_BUS_SATA */
    "usb",     /* 3: BLKDEV_BUS_USB */
    "virtio"   /* 4: BLKDEV_BUS_VIRTIO */
  };
  unsigned idx = (unsigned)bus;
  if (idx > 4u) idx = 0u;
  return names[idx];
}

void blkdev_init(void) {
  bd_zero(g_blkdevs, sizeof(g_blkdevs));
  g_blkdev_count = 0;
}

int blkdev_register(blkdev_bus_t bus, const char *model, uint64_t sectors,
                    uint32_t sector_size, int removable, int ro,
                    const struct blkdev_ops *ops, void *ctx) {
  if (!ops || !ops->read || sectors == 0)
    return BLKDEV_ERR_INVAL;
  if (sector_size == 0)
    sector_size = BLKDEV_SECTOR_SIZE;
  if (sector_size != BLKDEV_SECTOR_SIZE)
    return BLKDEV_ERR_INVAL;
  if (g_blkdev_count >= BLKDEV_MAX)
    return BLKDEV_ERR_NOSPC;

  int id = g_blkdev_count;
  struct blkdev_info *d = &g_blkdevs[id];
  bd_zero(d, sizeof(*d));

  d->id = id;
  d->active = 1;
  d->bus = bus;
  bd_copy_str(d->bus_str, sizeof(d->bus_str), blkdev_bus_name(bus));
  bd_sanitize_model(d->model, sizeof(d->model), model);
  d->sectors = sectors;
  d->sector_size = sector_size;
  d->boot = 0;
  d->removable = (removable || bus == BLKDEV_BUS_USB) ? 1 : 0;
  d->ro = (ro || !ops->write) ? 1 : 0;
  d->ctx = ctx;
  d->ops = *ops;

  size_t np = 0;
  bd_append_str(d->name, sizeof(d->name), &np, "disk");
  bd_append_u64(d->name, sizeof(d->name), &np, (uint64_t)id);
  d->name[np < sizeof(d->name) ? np : sizeof(d->name) - 1] = '\0';

  size_t dp = 0;
  bd_append_str(d->dev_path, sizeof(d->dev_path), &dp, "/dev/disk");
  bd_append_u64(d->dev_path, sizeof(d->dev_path), &dp, (uint64_t)id);
  d->dev_path[dp < sizeof(d->dev_path) ? dp : sizeof(d->dev_path) - 1] = '\0';

  g_blkdev_count++;
  return id;
}

int blkdev_count(void) {
  return g_blkdev_count;
}

const struct blkdev_info *blkdev_get(int id) {
  if (id < 0 || id >= g_blkdev_count) return NULL;
  if (!g_blkdevs[id].active) return NULL;
  return &g_blkdevs[id];
}

int blkdev_find_by_path(const char *path) {
  if (!path) return -1;
  static const char pfx[] = "/dev/disk";
  for (size_t i = 0; i < sizeof(pfx) - 1; i++) {
    if (path[i] != pfx[i]) return -1;
  }
  const char *p = path + (sizeof(pfx) - 1);
  if (*p < '0' || *p > '9') return -1;
  /* Reject leading zeros like "/dev/disk01" */
  if (p[0] == '0' && p[1] != '\0') return -1;
  int id = 0;
  while (*p) {
    if (*p < '0' || *p > '9') return -1;
    id = id * 10 + (*p - '0');
    if (id >= BLKDEV_MAX) return -1;
    p++;
  }
  if (!blkdev_get(id)) return -1;
  return id;
}

static int blkdev_check_range(const struct blkdev_info *d, uint64_t sector,
                              uint32_t count) {
  if (!d || !d->active || count == 0) return BLKDEV_ERR_INVAL;
  if (sector >= d->sectors || (uint64_t)count > d->sectors - sector)
    return BLKDEV_ERR_INVAL;
  return BLKDEV_OK;
}

int blkdev_read(int id, uint64_t sector, void *buf, uint32_t count) {
  const struct blkdev_info *d = blkdev_get(id);
  if (!d || !buf) return BLKDEV_ERR_INVAL;
  int rc = blkdev_check_range(d, sector, count);
  if (rc != BLKDEV_OK) return rc;
  return d->ops.read(d->ctx, sector, buf, count) == 0 ? BLKDEV_OK : BLKDEV_ERR_IO;
}

int blkdev_write(int id, uint64_t sector, const void *buf, uint32_t count) {
  const struct blkdev_info *d = blkdev_get(id);
  if (!d || !buf) return BLKDEV_ERR_INVAL;
  if (d->ro || !d->ops.write) return BLKDEV_ERR_ROFS;
  if (d->boot) return BLKDEV_ERR_PERM;
  int rc = blkdev_check_range(d, sector, count);
  if (rc != BLKDEV_OK) return rc;
  return d->ops.write(d->ctx, sector, buf, count) == 0 ? BLKDEV_OK : BLKDEV_ERR_IO;
}

int blkdev_write_kernel(int id, uint64_t sector, const void *buf, uint32_t count) {
  const struct blkdev_info *d = blkdev_get(id);
  if (!d || !buf) return BLKDEV_ERR_INVAL;
  if (d->ro || !d->ops.write) return BLKDEV_ERR_ROFS;
  int rc = blkdev_check_range(d, sector, count);
  if (rc != BLKDEV_OK) return rc;
  return d->ops.write(d->ctx, sector, buf, count) == 0 ? BLKDEV_OK : BLKDEV_ERR_IO;
}

int blkdev_mark_boot(int id) {
  if (!blkdev_get(id)) return BLKDEV_ERR_INVAL;
  for (int i = 0; i < g_blkdev_count; i++) {
    g_blkdevs[i].boot = (i == id) ? 1 : 0;
  }
  return BLKDEV_OK;
}

int blkdev_get_boot_id(void) {
  for (int i = 0; i < g_blkdev_count; i++) {
    if (g_blkdevs[i].active && g_blkdevs[i].boot) return i;
  }
  return -1;
}

int blkdev_set_removable(int id, int removable) {
  if (id < 0 || id >= g_blkdev_count || !g_blkdevs[id].active)
    return BLKDEV_ERR_INVAL;
  g_blkdevs[id].removable = removable ? 1 : 0;
  return BLKDEV_OK;
}

int blkdev_format_proc_disks(char *buf, size_t cap) {
  if (!buf || cap == 0) return -1;
  size_t pos = 0;
  for (int i = 0; i < g_blkdev_count; i++) {
    const struct blkdev_info *d = &g_blkdevs[i];
    if (!d->active) continue;
    size_t line_start = pos;
    bd_append_str(buf, cap, &pos, "dev=");
    bd_append_str(buf, cap, &pos, d->dev_path);
    bd_append_str(buf, cap, &pos, " bus=");
    bd_append_str(buf, cap, &pos, d->bus_str);
    bd_append_str(buf, cap, &pos, " sectors=");
    bd_append_u64(buf, cap, &pos, d->sectors);
    bd_append_str(buf, cap, &pos, " sector_size=");
    bd_append_u64(buf, cap, &pos, (uint64_t)d->sector_size);
    bd_append_str(buf, cap, &pos, " boot=");
    bd_append_u64(buf, cap, &pos, (uint64_t)(d->boot ? 1 : 0));
    bd_append_str(buf, cap, &pos, " removable=");
    bd_append_u64(buf, cap, &pos, (uint64_t)(d->removable ? 1 : 0));
    bd_append_str(buf, cap, &pos, " ro=");
    bd_append_u64(buf, cap, &pos, (uint64_t)(d->ro ? 1 : 0));
    bd_append_str(buf, cap, &pos, " model=");
    bd_append_str(buf, cap, &pos, d->model);
    bd_append_char(buf, cap, &pos, '\n');

    /* If the line did not fit completely, roll back to line_start cleanly. */
    if (pos >= cap) {
      pos = line_start;
      break;
    }
  }
  buf[pos] = '\0';
  return (int)pos;
}
