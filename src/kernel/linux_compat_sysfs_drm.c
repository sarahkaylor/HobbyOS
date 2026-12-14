/*
 * linux_compat_sysfs_drm.c - Linux sysfs DRM/PCI discovery tree
 *
 * Kept strictly isolated under src/kernel/linux_compat* per HobbyOS layering
 * rules, with minimal OS-neutral hooks in fs.c and linux_compat_proc.c.
 *
 * Compiles cleanly for x86_64, ARM64, and standalone portable host tests
 * (-DSYSFS_DRM_HOST_TEST).
 */

#include "linux_compat_sysfs_drm.h"

#ifndef SYSFS_DRM_HOST_TEST
#include "nv_drm.h"
#include "fs.h"
#include "lock.h"
#include "process.h"
extern void *virtio_gpu_get_framebuffer(void);
#ifdef __x86_64__
#include "nv_priv.h"
extern int virtio_gpu_x64_active_mode(void);
#endif
#else
#include <string.h>
#define K_S_IFREG 0100000u
#define K_S_IFDIR 0040000u
#define K_S_IFLNK 0120000u
#endif

/* Linux d_type constants for getdents64 */
static constexpr uint8_t SYSFS_DT_DIR = 4u;
static constexpr uint8_t SYSFS_DT_REG = 8u;
static constexpr uint8_t SYSFS_DT_LNK = 10u;

static constexpr uint32_t SYSFS_PCI_CONFIG_SIZE = 256u;
static constexpr int      SYSFS_PATH_CAP        = 256;
static constexpr int      SYSFS_TEXT_CAP        = 384;

/* ---- Minimal freestanding string/format helpers -------------------------- */

static int sf_streq(const char *a, const char *b) {
  if (!a || !b) return 0;
  while (*a && *a == *b) { a++; b++; }
  return *a == '\0' && *b == '\0';
}

static int sf_strlen(const char *s) {
  int n = 0;
  if (!s) return 0;
  while (s[n]) n++;
  return n;
}

static void sf_strcpy(char *dst, int cap, const char *src) {
  if (!dst || cap <= 0) return;
  int i = 0;
  if (src) {
    while (src[i] && i < cap - 1) {
      dst[i] = src[i];
      i++;
    }
  }
  dst[i] = '\0';
}

static int sf_prefix(const char *s, const char *pfx, const char **rest) {
  if (!s || !pfx) return 0;
  while (*pfx) {
    if (*s != *pfx) return 0;
    s++; pfx++;
  }
  if (rest) *rest = s;
  return 1;
}

static void sf_cat(char *out, int *n, int cap, const char *s) {
  if (!s) return;
  while (*s && *n < cap - 1) out[(*n)++] = *s++;
  if (*n < cap) out[*n] = '\0';
}

static void sf_hex(char *out, int *n, int cap, uint64_t val, int digits, int upper) {
  static const char lo[] = "0123456789abcdef";
  static const char hi[] = "0123456789ABCDEF";
  const char *tab = upper ? hi : lo;
  for (int i = digits - 1; i >= 0; i--) {
    uint32_t d = (uint32_t)((val >> (i * 4)) & 0xFU);
    if (*n < cap - 1) out[(*n)++] = tab[d];
  }
  if (*n < cap) out[*n] = '\0';
}

static void sf_hex_min(char *out, int *n, int cap, uint64_t val, int upper) {
  static const char lo[] = "0123456789abcdef";
  static const char hi[] = "0123456789ABCDEF";
  const char *tab = upper ? hi : lo;
  char tmp[16];
  int k = 0;
  if (val == 0ULL) {
    tmp[k++] = '0';
  } else {
    while (val && k < 16) {
      tmp[k++] = tab[val & 0xFU];
      val >>= 4;
    }
  }
  while (k > 0 && *n < cap - 1) out[(*n)++] = tmp[--k];
  if (*n < cap) out[*n] = '\0';
}

static uint64_t sf_hash_ino(const char *s) {
  uint64_t h = 0x22600001ULL;
  while (s && *s) {
    h = (h * 131ULL) ^ (uint8_t)(*s++);
  }
  return 0x22600000ULL + (h & 0x00FFFFFFULL);
}

static void sf_fmt_bdf_nums(uint8_t bus, uint8_t slot, uint8_t func, char out[20]) {
  int n = 0;
  sf_cat(out, &n, 20, "0000:");
  sf_hex(out, &n, 20, bus, 2, 0);
  sf_cat(out, &n, 20, ":");
  sf_hex(out, &n, 20, slot, 2, 0);
  sf_cat(out, &n, 20, ".");
  sf_hex(out, &n, 20, func & 0x7u, 1, 0);
}

/* Format PCI BDF string "0000:BB:SS.F" */
static void sf_fmt_bdf(const struct linux_sysfs_gpu_info *g, char out[20]) {
  sf_fmt_bdf_nums(g->bus, g->slot, g->func, out);
}

static int sf_hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

static int sf_parse_u32(const char *s, uint32_t *out, const char **rest) {
  if (!s || s[0] < '0' || s[0] > '9') return 0;
  uint32_t v = 0;
  while (*s >= '0' && *s <= '9') {
    v = v * 10u + (uint32_t)(*s - '0');
    s++;
  }
  *out = v;
  if (rest) *rest = s;
  return 1;
}

/* Parse "0000:BB:SS.F" followed by '\0' or '/'. */
static int sf_parse_bdf(const char *s, uint8_t *bus, uint8_t *slot,
                        uint8_t *func, const char **rest) {
  if (!s) return 0;
  if (s[0] != '0' || s[1] != '0' || s[2] != '0' || s[3] != '0' || s[4] != ':')
    return 0;
  int b1 = sf_hex_digit(s[5]), b2 = sf_hex_digit(s[6]);
  int s1 = sf_hex_digit(s[8]), s2 = sf_hex_digit(s[9]);
  int f1 = sf_hex_digit(s[11]);
  if (b1 < 0 || b2 < 0 || s[7] != ':' || s1 < 0 || s2 < 0 ||
      s[10] != '.' || f1 < 0 || f1 > 7)
    return 0;
  if (s[12] != '\0' && s[12] != '/')
    return 0;
  *bus = (uint8_t)((b1 << 4) | b2);
  *slot = (uint8_t)((s1 << 4) | s2);
  *func = (uint8_t)f1;
  if (rest) *rest = s + 12;
  return 1;
}

static uint32_t sf_cpu_count(void) {
#ifdef SYSFS_DRM_HOST_TEST
  return 4u;
#elif defined(__x86_64__)
  extern uint32_t smp_init_count(void);
  uint32_t n = smp_init_count();
  if (n < 1u) n = 1u;
  if (n > MAX_CPUS) n = MAX_CPUS;
  return n;
#else
  return MAX_CPUS;
#endif
}

/* ---- Live GPU query & test override -------------------------------------- */

#if defined(KERNEL_MODE_UNIT_TEST) || defined(SYSFS_DRM_HOST_TEST)
static int g_override_active = 0;
static struct linux_sysfs_gpu_info g_override_info;
static int g_pci_override_active = 0;
static struct linux_sysfs_pci_dev g_pci_override_devs[LINUX_SYSFS_PCI_MAX_DEVS];
static int g_pci_override_count = 0;

void linux_sysfs_drm_set_override(const struct linux_sysfs_gpu_info *ov) {
  if (!ov) {
    g_override_active = 0;
    return;
  }
  g_override_info = *ov;
  g_override_active = 1;
}

void linux_sysfs_pci_set_override(const struct linux_sysfs_pci_dev *devs, int count) {
  if (!devs || count <= 0) {
    g_pci_override_active = 0;
    g_pci_override_count = 0;
    return;
  }
  int n = count > LINUX_SYSFS_PCI_MAX_DEVS ? LINUX_SYSFS_PCI_MAX_DEVS : count;
  for (int i = 0; i < n; i++) g_pci_override_devs[i] = devs[i];
  g_pci_override_count = n;
  g_pci_override_active = 1;
}
#else
#define LINUX_SYSFS_PCI_MAX_DEVS 48
struct linux_sysfs_pci_dev {
  uint8_t  bus;
  uint8_t  slot;
  uint8_t  func;
  uint16_t vendor_id;
  uint16_t device_id;
  uint16_t subsys_vendor_id;
  uint16_t subsys_device_id;
  uint32_t pci_class;
  uint8_t  revision;
  uint8_t  has_config;
  uint8_t  config[256];
  char     driver[32];
  int      is_gpu;
  int      has_render;
};
#endif

int linux_sysfs_drm_get_gpu(struct linux_sysfs_gpu_info *out) {
  if (!out) return 0;
  for (unsigned i = 0; i < sizeof(*out); i++)
    ((uint8_t *)out)[i] = 0;

#if defined(KERNEL_MODE_UNIT_TEST) || defined(SYSFS_DRM_HOST_TEST)
  if (g_override_active) {
    *out = g_override_info;
    return out->present ? 1 : 0;
  }
#endif

#ifndef SYSFS_DRM_HOST_TEST
#ifdef __x86_64__
  if (nv_drm_present()) {
    const struct nv_hw_info *hw = nv_get_hw_info();
    out->present = 1;
    out->has_render = 1;
    out->vendor_id = (hw && hw->vendor_id) ? hw->vendor_id : NV_VENDOR_NVIDIA;
    out->device_id = (hw && hw->device_id) ? hw->device_id : NV_DEV_AD102_RTX6000_ADA;
    out->subsys_vendor_id =
        (hw && hw->subsystem_vendor_id) ? hw->subsystem_vendor_id : out->vendor_id;
    if (hw && hw->subsystem_device_id)
      out->subsys_device_id = hw->subsystem_device_id;
    else if (out->device_id == NV_DEV_AD102_RTX6000_ADA)
      out->subsys_device_id = 0x16A1U;
    else
      out->subsys_device_id = out->device_id;
    out->pci_class = (hw && hw->pci_class) ? hw->pci_class : 0x030000U;
    out->revision = (hw && hw->revision) ? hw->revision : 0xA1U;
    out->bus = hw ? hw->bus : 1U;
    out->slot = hw ? hw->slot : 0U;
    out->func = hw ? hw->func : 0U;
    sf_strcpy(out->driver, sizeof(out->driver), "nouveau");
    return 1;
  }
  {
    int mode = virtio_gpu_x64_active_mode();
    if (mode == 1) {
      /* QEMU virtio-gpu-pci / virtio-gpu-gl-pci fallback */
      out->present = 1;
      out->has_render = 1;
      out->vendor_id = 0x1AF4U;
      out->device_id = 0x1050U;
      out->subsys_vendor_id = 0x1AF4U;
      out->subsys_device_id = 0x1100U;
      out->pci_class = 0x030000U;
      out->revision = 0x01U;
      out->bus = 0U;
      out->slot = 2U;
      out->func = 0U;
      sf_strcpy(out->driver, sizeof(out->driver), "virtio-pci");
      return 1;
    } else if (mode == 2 || virtio_gpu_get_framebuffer() != 0) {
      /* QEMU std/Bochs VGA fallback */
      out->present = 1;
      out->has_render = 0;
      out->vendor_id = 0x1234U;
      out->device_id = 0x1111U;
      out->subsys_vendor_id = 0x1AF4U;
      out->subsys_device_id = 0x1100U;
      out->pci_class = 0x030000U;
      out->revision = 0x02U;
      out->bus = 0U;
      out->slot = 1U;
      out->func = 0U;
      sf_strcpy(out->driver, sizeof(out->driver), "bochs-drm");
      return 1;
    }
  }
#else
  if (virtio_gpu_get_framebuffer() != 0) {
    out->present = 1;
    out->has_render = 0;
    out->vendor_id = 0x1AF4U;
    out->device_id = 0x1050U;
    out->subsys_vendor_id = 0x1AF4U;
    out->subsys_device_id = 0x1100U;
    out->pci_class = 0x030000U;
    out->revision = 0x01U;
    out->bus = 0U;
    out->slot = 1U;
    out->func = 0U;
    sf_strcpy(out->driver, sizeof(out->driver), "virtio-pci");
    return 1;
  }
#endif
#endif /* !SYSFS_DRM_HOST_TEST */
  return 0;
}

/* ---- General PCI bus scan & lookup --------------------------------------- */

#if !defined(SYSFS_DRM_HOST_TEST) && defined(__x86_64__)
static struct linux_sysfs_pci_dev g_pci_cache[LINUX_SYSFS_PCI_MAX_DEVS];
static int g_pci_cache_count = 0;
static int g_pci_scanned = 0;
static spinlock_t g_pci_scan_lock;

static inline void sf_outl(uint16_t port, uint32_t val) {
  __asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint32_t sf_inl(uint16_t port) {
  uint32_t ret;
  __asm__ volatile("inl %1, %0" : "=a"(ret) : "Nd"(port));
  return ret;
}

static uint32_t sf_pci_cfg32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
  uint32_t addr = (1u << 31) | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) |
                  ((uint32_t)func << 8) | (off & 0xFCu);
  sf_outl(0x0CF8u, addr);
  return sf_inl(0x0CFCu);
}

static void sf_pci_ensure_scanned(void) {
  if (__atomic_load_n(&g_pci_scanned, __ATOMIC_ACQUIRE))
    return;
  uint64_t fl = spinlock_acquire_irqsave(&g_pci_scan_lock);
  if (!g_pci_scanned) {
    int cnt = 0;
    for (uint32_t bus = 0; bus < 256u && cnt < LINUX_SYSFS_PCI_MAX_DEVS; bus++) {
      for (uint32_t slot = 0; slot < 32u && cnt < LINUX_SYSFS_PCI_MAX_DEVS; slot++) {
        uint32_t id0 = sf_pci_cfg32((uint8_t)bus, (uint8_t)slot, 0, 0);
        if ((id0 & 0xFFFFu) == 0xFFFFu) continue;
        uint32_t hdr = sf_pci_cfg32((uint8_t)bus, (uint8_t)slot, 0, 0x0Cu);
        uint8_t nfuncs = ((hdr >> 16) & 0x80u) ? 8u : 1u;
        for (uint8_t fn = 0; fn < nfuncs && cnt < LINUX_SYSFS_PCI_MAX_DEVS; fn++) {
          uint32_t id = (fn == 0) ? id0 : sf_pci_cfg32((uint8_t)bus, (uint8_t)slot, fn, 0);
          if ((id & 0xFFFFu) == 0xFFFFu) continue;
          struct linux_sysfs_pci_dev *d = &g_pci_cache[cnt++];
          for (unsigned i = 0; i < sizeof(*d); i++) ((uint8_t *)d)[i] = 0;
          d->bus = (uint8_t)bus;
          d->slot = (uint8_t)slot;
          d->func = fn;
          d->has_config = 1;
          for (uint32_t dw = 0; dw < 64u; dw++) {
            uint32_t v = sf_pci_cfg32((uint8_t)bus, (uint8_t)slot, fn, (uint8_t)(dw * 4u));
            d->config[dw * 4u + 0] = (uint8_t)(v & 0xFFu);
            d->config[dw * 4u + 1] = (uint8_t)((v >> 8) & 0xFFu);
            d->config[dw * 4u + 2] = (uint8_t)((v >> 16) & 0xFFu);
            d->config[dw * 4u + 3] = (uint8_t)((v >> 24) & 0xFFu);
          }
          d->vendor_id = (uint16_t)(d->config[0x00] | ((uint16_t)d->config[0x01] << 8));
          d->device_id = (uint16_t)(d->config[0x02] | ((uint16_t)d->config[0x03] << 8));
          d->revision = d->config[0x08];
          d->pci_class = (uint32_t)d->config[0x09] |
                         ((uint32_t)d->config[0x0A] << 8) |
                         ((uint32_t)d->config[0x0B] << 16);
          if ((d->config[0x0E] & 0x7Fu) == 0u) {
            d->subsys_vendor_id = (uint16_t)(d->config[0x2C] | ((uint16_t)d->config[0x2D] << 8));
            d->subsys_device_id = (uint16_t)(d->config[0x2E] | ((uint16_t)d->config[0x2F] << 8));
          }
        }
      }
    }
    g_pci_cache_count = cnt;
    __atomic_store_n(&g_pci_scanned, 1, __ATOMIC_RELEASE);
  }
  spinlock_release_irqrestore(&g_pci_scan_lock, fl);
}
#endif

static void sf_pci_from_gpu(const struct linux_sysfs_gpu_info *g,
                            struct linux_sysfs_pci_dev *d) {
  for (unsigned i = 0; i < sizeof(*d); i++) ((uint8_t *)d)[i] = 0;
  d->bus = g->bus;
  d->slot = g->slot;
  d->func = g->func;
  d->vendor_id = g->vendor_id;
  d->device_id = g->device_id;
  d->subsys_vendor_id = g->subsys_vendor_id;
  d->subsys_device_id = g->subsys_device_id;
  d->pci_class = g->pci_class;
  d->revision = g->revision;
  sf_strcpy(d->driver, sizeof(d->driver), g->driver);
  d->is_gpu = 1;
  d->has_render = g->has_render;
}

static int sf_pci_lookup_bdf(const struct linux_sysfs_gpu_info *g,
                             uint8_t bus, uint8_t slot, uint8_t func,
                             struct linux_sysfs_pci_dev *out) {
  int is_gpu = (g->present && g->bus == bus && g->slot == slot && g->func == func);
#if defined(KERNEL_MODE_UNIT_TEST) || defined(SYSFS_DRM_HOST_TEST)
  if (g_pci_override_active) {
    for (int i = 0; i < g_pci_override_count; i++) {
      const struct linux_sysfs_pci_dev *d = &g_pci_override_devs[i];
      if (d->bus == bus && d->slot == slot && d->func == func) {
        *out = *d;
        if (is_gpu) {
          out->is_gpu = 1;
          out->has_render = g->has_render;
          if (!out->driver[0]) sf_strcpy(out->driver, sizeof(out->driver), g->driver);
        }
        return 1;
      }
    }
    if (is_gpu) {
      sf_pci_from_gpu(g, out);
      return 1;
    }
    return 0;
  }
  if (g_override_active) {
    if (is_gpu) {
      sf_pci_from_gpu(g, out);
      return 1;
    }
    return 0;
  }
#endif
#if !defined(SYSFS_DRM_HOST_TEST) && defined(__x86_64__)
  sf_pci_ensure_scanned();
  for (int i = 0; i < g_pci_cache_count; i++) {
    const struct linux_sysfs_pci_dev *d = &g_pci_cache[i];
    if (d->bus == bus && d->slot == slot && d->func == func) {
      *out = *d;
      if (is_gpu) {
        out->is_gpu = 1;
        out->has_render = g->has_render;
        sf_strcpy(out->driver, sizeof(out->driver), g->driver);
      }
      return 1;
    }
  }
#endif
  if (is_gpu) {
    sf_pci_from_gpu(g, out);
    return 1;
  }
  return 0;
}

static int sf_pci_list_bdfs(const struct linux_sysfs_gpu_info *g,
                            char bdfs[LINUX_SYSFS_PCI_MAX_DEVS][20]) {
  int cnt = 0;
  int gpu_seen = 0;
#if defined(KERNEL_MODE_UNIT_TEST) || defined(SYSFS_DRM_HOST_TEST)
  if (g_pci_override_active) {
    for (int i = 0; i < g_pci_override_count && cnt < LINUX_SYSFS_PCI_MAX_DEVS; i++) {
      const struct linux_sysfs_pci_dev *d = &g_pci_override_devs[i];
      sf_fmt_bdf_nums(d->bus, d->slot, d->func, bdfs[cnt++]);
      if (g->present && d->bus == g->bus && d->slot == g->slot && d->func == g->func)
        gpu_seen = 1;
    }
    if (g->present && !gpu_seen && cnt < LINUX_SYSFS_PCI_MAX_DEVS)
      sf_fmt_bdf(g, bdfs[cnt++]);
    return cnt;
  }
  if (g_override_active) {
    if (g->present) sf_fmt_bdf(g, bdfs[cnt++]);
    return cnt;
  }
#endif
#if !defined(SYSFS_DRM_HOST_TEST) && defined(__x86_64__)
  sf_pci_ensure_scanned();
  for (int i = 0; i < g_pci_cache_count && cnt < LINUX_SYSFS_PCI_MAX_DEVS; i++) {
    const struct linux_sysfs_pci_dev *d = &g_pci_cache[i];
    sf_fmt_bdf_nums(d->bus, d->slot, d->func, bdfs[cnt++]);
    if (g->present && d->bus == g->bus && d->slot == g->slot && d->func == g->func)
      gpu_seen = 1;
  }
#endif
  if (g->present && !gpu_seen && cnt < LINUX_SYSFS_PCI_MAX_DEVS)
    sf_fmt_bdf(g, bdfs[cnt++]);
  return cnt;
}

/* ---- Path cleaning & virtual symlink traversal --------------------------- */

/* Normalize slashes and resolve "." / ".." segments. Returns 0 on failure. */
static int sf_clean_path(const char *in, char *out, int cap) {
  if (!in || in[0] != '/' || cap < 2) return 0;
  int seg_starts[32];
  int seg_count = 0;
  int pos = 0;
  const char *p = in;

  while (*p) {
    while (*p == '/') p++;
    if (!*p) break;
    const char *start = p;
    while (*p && *p != '/') p++;
    int len = (int)(p - start);
    if (len == 1 && start[0] == '.') {
      continue;
    }
    if (len == 2 && start[0] == '.' && start[1] == '.') {
      if (seg_count > 0) {
        seg_count--;
        pos = seg_starts[seg_count];
      }
      continue;
    }
    if (seg_count >= 32 || pos + 1 + len >= cap)
      return 0;
    seg_starts[seg_count++] = pos;
    out[pos++] = '/';
    for (int i = 0; i < len; i++) out[pos++] = start[i];
  }
  if (pos == 0) out[pos++] = '/';
  out[pos] = '\0';
  return 1;
}

/*
 * Rewrite symlink prefixes along `path` to canonical /sys/devices/pci0000:00/...
 * paths. When `follow_leaf == 0`, an exact symlink path is preserved untouched
 * so lstat() / readlink() observe the symlink itself, while intermediate
 * symlinks (e.g. "/sys/dev/char/226:0/device/vendor") are always traversed.
 */
static int sf_canonicalize(const struct linux_sysfs_gpu_info *g,
                           const char *raw_path, int follow_leaf,
                           char *out, int cap) {
  char cur[SYSFS_PATH_CAP];
  if (!sf_clean_path(raw_path, cur, sizeof(cur)))
    return 0;
  if (!sf_prefix(cur, "/sys", 0))
    return 0;

  char gpu_bdf[20];
  char gpu_pci_dir[64];
  char card_dir[80];
  char render_dir[88];
  gpu_bdf[0] = '\0';
  gpu_pci_dir[0] = '\0';
  card_dir[0] = '\0';
  render_dir[0] = '\0';
  if (g->present) {
    sf_fmt_bdf(g, gpu_bdf);
    int n = 0;
    sf_cat(gpu_pci_dir, &n, (int)sizeof(gpu_pci_dir), "/sys/devices/pci0000:00/");
    sf_cat(gpu_pci_dir, &n, (int)sizeof(gpu_pci_dir), gpu_bdf);
    n = 0;
    sf_cat(card_dir, &n, (int)sizeof(card_dir), gpu_pci_dir);
    sf_cat(card_dir, &n, (int)sizeof(card_dir), "/drm/card0");
    n = 0;
    sf_cat(render_dir, &n, (int)sizeof(render_dir), gpu_pci_dir);
    sf_cat(render_dir, &n, (int)sizeof(render_dir), "/drm/renderD128");
  }

  /* Up to 4 alias rewrites (e.g. /sys/dev/char/226:0/device/drm/card0/device/vendor) */
  for (int pass = 0; pass < 4; pass++) {
    const char *rest = 0;
    const char *target = 0;
    char target_buf[64];

    if (g->present && sf_prefix(cur, "/sys/dev/char/226:0", &rest) &&
        (rest[0] == '/' || (rest[0] == '\0' && follow_leaf))) {
      target = card_dir;
    } else if (g->present && g->has_render && sf_prefix(cur, "/sys/dev/char/226:128", &rest) &&
               (rest[0] == '/' || (rest[0] == '\0' && follow_leaf))) {
      target = render_dir;
    } else if (g->present && sf_prefix(cur, "/sys/class/drm/card0", &rest) &&
               (rest[0] == '/' || (rest[0] == '\0' && follow_leaf))) {
      target = card_dir;
    } else if (g->present && g->has_render && sf_prefix(cur, "/sys/class/drm/renderD128", &rest) &&
               (rest[0] == '/' || (rest[0] == '\0' && follow_leaf))) {
      target = render_dir;
    } else if (sf_prefix(cur, "/sys/bus/pci/devices/", &rest)) {
      uint8_t bus = 0, slot = 0, func = 0;
      const char *after_bdf = 0;
      struct linux_sysfs_pci_dev pdev;
      if (sf_parse_bdf(rest, &bus, &slot, &func, &after_bdf) &&
          (after_bdf[0] == '/' || (after_bdf[0] == '\0' && follow_leaf)) &&
          sf_pci_lookup_bdf(g, bus, slot, func, &pdev)) {
        char bdf[20];
        sf_fmt_bdf_nums(bus, slot, func, bdf);
        int tn = 0;
        sf_cat(target_buf, &tn, (int)sizeof(target_buf), "/sys/devices/pci0000:00/");
        sf_cat(target_buf, &tn, (int)sizeof(target_buf), bdf);
        target = target_buf;
        rest = after_bdf;
      } else {
        break;
      }
    } else if (g->present && sf_prefix(cur, card_dir, &rest) &&
               sf_prefix(rest, "/device", &rest) &&
               (rest[0] == '/' || (rest[0] == '\0' && follow_leaf))) {
      target = gpu_pci_dir;
    } else if (g->present && g->has_render && sf_prefix(cur, render_dir, &rest) &&
               sf_prefix(rest, "/device", &rest) &&
               (rest[0] == '/' || (rest[0] == '\0' && follow_leaf))) {
      target = gpu_pci_dir;
    } else {
      break;
    }

    char next[SYSFS_PATH_CAP];
    int m = 0;
    sf_cat(next, &m, (int)sizeof(next), target);
    sf_cat(next, &m, (int)sizeof(next), rest);
    if (!sf_clean_path(next, cur, sizeof(cur)))
      return 0;
  }

  sf_strcpy(out, cap, cur);
  return 1;
}

/* ---- Symlink lookup ------------------------------------------------------ */

int linux_sysfs_drm_readlink(const char *path, char *out, int cap) {
  if (!path || !out || cap <= 0) return 0;
  struct linux_sysfs_gpu_info g;
  (void)linux_sysfs_drm_get_gpu(&g);

  char canon[SYSFS_PATH_CAP];
  if (!sf_canonicalize(&g, path, 0, canon, sizeof(canon)))
    return 0;

  char gpu_bdf[20];
  char gpu_pci_dir[64], card_dir[80], render_dir[88];
  gpu_bdf[0] = '\0';
  gpu_pci_dir[0] = '\0';
  card_dir[0] = '\0';
  render_dir[0] = '\0';
  if (g.present) {
    sf_fmt_bdf(&g, gpu_bdf);
    int n = 0;
    sf_cat(gpu_pci_dir, &n, (int)sizeof(gpu_pci_dir), "/sys/devices/pci0000:00/");
    sf_cat(gpu_pci_dir, &n, (int)sizeof(gpu_pci_dir), gpu_bdf);
    n = 0;
    sf_cat(card_dir, &n, (int)sizeof(card_dir), gpu_pci_dir);
    sf_cat(card_dir, &n, (int)sizeof(card_dir), "/drm/card0");
    n = 0;
    sf_cat(render_dir, &n, (int)sizeof(render_dir), gpu_pci_dir);
    sf_cat(render_dir, &n, (int)sizeof(render_dir), "/drm/renderD128");
  }

  char tgt[128];
  int tn = 0;
  tgt[0] = '\0';
  const char *rest = 0;

  if (g.present && (sf_streq(canon, "/sys/dev/char/226:0") || sf_streq(canon, "/sys/class/drm/card0"))) {
    sf_cat(tgt, &tn, (int)sizeof(tgt), "../../devices/pci0000:00/");
    sf_cat(tgt, &tn, (int)sizeof(tgt), gpu_bdf);
    sf_cat(tgt, &tn, (int)sizeof(tgt), "/drm/card0");
  } else if (g.present && g.has_render &&
             (sf_streq(canon, "/sys/dev/char/226:128") ||
              sf_streq(canon, "/sys/class/drm/renderD128"))) {
    sf_cat(tgt, &tn, (int)sizeof(tgt), "../../devices/pci0000:00/");
    sf_cat(tgt, &tn, (int)sizeof(tgt), gpu_bdf);
    sf_cat(tgt, &tn, (int)sizeof(tgt), "/drm/renderD128");
  } else if (sf_prefix(canon, "/sys/bus/pci/devices/", &rest)) {
    uint8_t bus = 0, slot = 0, func = 0;
    const char *after = 0;
    struct linux_sysfs_pci_dev pdev;
    if (!sf_parse_bdf(rest, &bus, &slot, &func, &after) || after[0] != '\0' ||
        !sf_pci_lookup_bdf(&g, bus, slot, func, &pdev))
      return 0;
    char bdf[20];
    sf_fmt_bdf_nums(bus, slot, func, bdf);
    sf_cat(tgt, &tn, (int)sizeof(tgt), "../../../devices/pci0000:00/");
    sf_cat(tgt, &tn, (int)sizeof(tgt), bdf);
  } else if (g.present && sf_prefix(canon, card_dir, &rest) && sf_streq(rest, "/device")) {
    sf_cat(tgt, &tn, (int)sizeof(tgt), "../../../");
    sf_cat(tgt, &tn, (int)sizeof(tgt), gpu_bdf);
  } else if (g.present && g.has_render && sf_prefix(canon, render_dir, &rest) &&
             sf_streq(rest, "/device")) {
    sf_cat(tgt, &tn, (int)sizeof(tgt), "../../../");
    sf_cat(tgt, &tn, (int)sizeof(tgt), gpu_bdf);
  } else if (g.present && sf_prefix(canon, card_dir, &rest) && sf_streq(rest, "/subsystem")) {
    sf_cat(tgt, &tn, (int)sizeof(tgt), "../../../../../class/drm");
  } else if (g.present && g.has_render && sf_prefix(canon, render_dir, &rest) &&
             sf_streq(rest, "/subsystem")) {
    sf_cat(tgt, &tn, (int)sizeof(tgt), "../../../../../class/drm");
  } else if (sf_prefix(canon, "/sys/devices/pci0000:00/", &rest)) {
    uint8_t bus = 0, slot = 0, func = 0;
    const char *leaf = 0;
    struct linux_sysfs_pci_dev pdev;
    if (!sf_parse_bdf(rest, &bus, &slot, &func, &leaf) ||
        !sf_pci_lookup_bdf(&g, bus, slot, func, &pdev))
      return 0;
    if (sf_streq(leaf, "/subsystem")) {
      sf_cat(tgt, &tn, (int)sizeof(tgt), "../../../bus/pci");
    } else if (pdev.driver[0] && sf_streq(leaf, "/driver")) {
      sf_cat(tgt, &tn, (int)sizeof(tgt), "../../../bus/pci/drivers/");
      sf_cat(tgt, &tn, (int)sizeof(tgt), pdev.driver);
    } else {
      return 0;
    }
  } else {
    return 0;
  }

  int copy = tn < cap ? tn : cap;
  for (int i = 0; i < copy; i++) out[i] = tgt[i];
  return copy;
}

/* ---- File content rendering (text + binary 256-byte PCI config) ---------- */

static int sf_render_cpu_file(const char *canon, uint8_t *buf, int cap) {
  const char *r = 0;
  if (!sf_prefix(canon, "/sys/devices/system/cpu/cpu", &r))
    return -1;
  uint32_t cid = 0;
  const char *tail = 0;
  if (!sf_parse_u32(r, &cid, &tail) || cid >= sf_cpu_count())
    return -1;
  char *out = (char *)buf;
  int n = 0;
  if (sf_streq(tail, "/cpu_capacity")) {
    sf_cat(out, &n, cap, "1024\n");
    return n;
  }
  if (sf_streq(tail, "/cpufreq/cpuinfo_max_freq") ||
      sf_streq(tail, "/cpufreq/scaling_max_freq") ||
      sf_streq(tail, "/cpufreq/scaling_cur_freq")) {
    sf_cat(out, &n, cap, "2400000\n");
    return n;
  }
  if (sf_streq(tail, "/cpufreq/cpuinfo_min_freq")) {
    sf_cat(out, &n, cap, "600000\n");
    return n;
  }
  return -1;
}

static int sf_render_file(const struct linux_sysfs_gpu_info *g,
                          const char *canon, uint8_t *buf, int cap) {
  int cr = sf_render_cpu_file(canon, buf, cap);
  if (cr >= 0) return cr;

  const char *rest = 0;
  if (!sf_prefix(canon, "/sys/devices/pci0000:00/", &rest))
    return -1;
  uint8_t bus = 0, slot = 0, func = 0;
  const char *after_bdf = 0;
  if (!sf_parse_bdf(rest, &bus, &slot, &func, &after_bdf) || after_bdf[0] != '/')
    return -1;
  struct linux_sysfs_pci_dev pdev;
  if (!sf_pci_lookup_bdf(g, bus, slot, func, &pdev))
    return -1;

  char bdf[20];
  sf_fmt_bdf_nums(bus, slot, func, bdf);
  const char *leaf = after_bdf + 1;

  char *out = (char *)buf;
  int n = 0;

  if (sf_streq(leaf, "vendor")) {
    sf_cat(out, &n, cap, "0x");
    sf_hex(out, &n, cap, pdev.vendor_id, 4, 0);
    sf_cat(out, &n, cap, "\n");
    return n;
  }
  if (sf_streq(leaf, "device")) {
    sf_cat(out, &n, cap, "0x");
    sf_hex(out, &n, cap, pdev.device_id, 4, 0);
    sf_cat(out, &n, cap, "\n");
    return n;
  }
  if (sf_streq(leaf, "subsystem_vendor")) {
    sf_cat(out, &n, cap, "0x");
    sf_hex(out, &n, cap, pdev.subsys_vendor_id, 4, 0);
    sf_cat(out, &n, cap, "\n");
    return n;
  }
  if (sf_streq(leaf, "subsystem_device")) {
    sf_cat(out, &n, cap, "0x");
    sf_hex(out, &n, cap, pdev.subsys_device_id, 4, 0);
    sf_cat(out, &n, cap, "\n");
    return n;
  }
  if (sf_streq(leaf, "class")) {
    sf_cat(out, &n, cap, "0x");
    sf_hex(out, &n, cap, pdev.pci_class & 0x00FFFFFFU, 6, 0);
    sf_cat(out, &n, cap, "\n");
    return n;
  }
  if (sf_streq(leaf, "revision")) {
    sf_cat(out, &n, cap, "0x");
    sf_hex(out, &n, cap, pdev.revision, 2, 0);
    sf_cat(out, &n, cap, "\n");
    return n;
  }
  if ((pdev.is_gpu || ((pdev.pci_class >> 16) == 0x03U)) && sf_streq(leaf, "boot_vga")) {
    sf_cat(out, &n, cap, "1\n");
    return n;
  }
  if (sf_streq(leaf, "uevent")) {
    uint32_t cls = pdev.pci_class & 0x00FFFFFFU;
    if (pdev.driver[0]) {
      sf_cat(out, &n, cap, "DRIVER=");
      sf_cat(out, &n, cap, pdev.driver);
      sf_cat(out, &n, cap, "\n");
    }
    sf_cat(out, &n, cap, "PCI_CLASS=");
    sf_hex_min(out, &n, cap, cls, 1);
    sf_cat(out, &n, cap, "\nPCI_ID=");
    sf_hex(out, &n, cap, pdev.vendor_id, 4, 1);
    sf_cat(out, &n, cap, ":");
    sf_hex(out, &n, cap, pdev.device_id, 4, 1);
    sf_cat(out, &n, cap, "\nPCI_SUBSYS_ID=");
    sf_hex(out, &n, cap, pdev.subsys_vendor_id, 4, 1);
    sf_cat(out, &n, cap, ":");
    sf_hex(out, &n, cap, pdev.subsys_device_id, 4, 1);
    sf_cat(out, &n, cap, "\nPCI_SLOT_NAME=");
    sf_cat(out, &n, cap, bdf);
    sf_cat(out, &n, cap, "\nMODALIAS=pci:v0000");
    sf_hex(out, &n, cap, pdev.vendor_id, 4, 1);
    sf_cat(out, &n, cap, "d0000");
    sf_hex(out, &n, cap, pdev.device_id, 4, 1);
    sf_cat(out, &n, cap, "sv0000");
    sf_hex(out, &n, cap, pdev.subsys_vendor_id, 4, 1);
    sf_cat(out, &n, cap, "sd0000");
    sf_hex(out, &n, cap, pdev.subsys_device_id, 4, 1);
    sf_cat(out, &n, cap, "bc");
    sf_hex(out, &n, cap, (cls >> 16) & 0xFFU, 2, 0);
    sf_cat(out, &n, cap, "sc");
    sf_hex(out, &n, cap, (cls >> 8) & 0xFFU, 2, 0);
    sf_cat(out, &n, cap, "i");
    sf_hex(out, &n, cap, cls & 0xFFU, 2, 0);
    sf_cat(out, &n, cap, "\n");
    return n;
  }
  if (sf_streq(leaf, "config")) {
    if (cap < (int)SYSFS_PCI_CONFIG_SIZE) return -1;
    if (pdev.has_config) {
      for (uint32_t i = 0; i < SYSFS_PCI_CONFIG_SIZE; i++) buf[i] = pdev.config[i];
      return (int)SYSFS_PCI_CONFIG_SIZE;
    }
    for (uint32_t i = 0; i < SYSFS_PCI_CONFIG_SIZE; i++) buf[i] = 0;
    buf[0x00] = (uint8_t)(pdev.vendor_id & 0xFFU);
    buf[0x01] = (uint8_t)((pdev.vendor_id >> 8) & 0xFFU);
    buf[0x02] = (uint8_t)(pdev.device_id & 0xFFU);
    buf[0x03] = (uint8_t)((pdev.device_id >> 8) & 0xFFU);
    buf[0x04] = 0x06U; /* PCI_COMMAND: Memory + Bus Master */
    buf[0x06] = 0x10U; /* PCI_STATUS: Capabilities List */
    buf[0x08] = pdev.revision;
    buf[0x09] = (uint8_t)(pdev.pci_class & 0xFFU);
    buf[0x0A] = (uint8_t)((pdev.pci_class >> 8) & 0xFFU);
    buf[0x0B] = (uint8_t)((pdev.pci_class >> 16) & 0xFFU);
    buf[0x2C] = (uint8_t)(pdev.subsys_vendor_id & 0xFFU);
    buf[0x2D] = (uint8_t)((pdev.subsys_vendor_id >> 8) & 0xFFU);
    buf[0x2E] = (uint8_t)(pdev.subsys_device_id & 0xFFU);
    buf[0x2F] = (uint8_t)((pdev.subsys_device_id >> 8) & 0xFFU);
    return (int)SYSFS_PCI_CONFIG_SIZE;
  }
  if (pdev.is_gpu && sf_streq(leaf, "drm/card0/dev")) {
    sf_cat(out, &n, cap, "226:0\n");
    return n;
  }
  if (pdev.is_gpu && sf_streq(leaf, "drm/card0/uevent")) {
    sf_cat(out, &n, cap, "MAJOR=226\nMINOR=0\nDEVNAME=dri/card0\nDEVTYPE=drm_minor\n");
    return n;
  }
  if (pdev.is_gpu && pdev.has_render && sf_streq(leaf, "drm/renderD128/dev")) {
    sf_cat(out, &n, cap, "226:128\n");
    return n;
  }
  if (pdev.is_gpu && pdev.has_render && sf_streq(leaf, "drm/renderD128/uevent")) {
    sf_cat(out, &n, cap, "MAJOR=226\nMINOR=128\nDEVNAME=dri/renderD128\nDEVTYPE=drm_minor\n");
    return n;
  }

  return -1;
}

/* ---- Directory classification & getdents64 ------------------------------- */

enum sf_dir_kind {
  SF_DIR_NONE = 0,
  SF_DIR_SYS,
  SF_DIR_DEV,
  SF_DIR_DEV_CHAR,
  SF_DIR_CLASS,
  SF_DIR_CLASS_DRM,
  SF_DIR_BUS,
  SF_DIR_BUS_PCI,
  SF_DIR_BUS_PCI_DEVICES,
  SF_DIR_BUS_PCI_DRIVERS,
  SF_DIR_BUS_PCI_DRV_SELF,
  SF_DIR_DEVICES,
  SF_DIR_DEVICES_PCI0,
  SF_DIR_PCI_DEV,
  SF_DIR_PCI_DRM,
  SF_DIR_DRM_NODE,
  SF_DIR_SYSTEM,
  SF_DIR_SYS_CPU,
  SF_DIR_CPU_ID,
  SF_DIR_CPU_FREQ,
};

static enum sf_dir_kind sf_classify_dir(const struct linux_sysfs_gpu_info *g,
                                        const char *canon,
                                        struct linux_sysfs_pci_dev *pdev_out,
                                        uint32_t *cpu_id_out) {
  if (sf_streq(canon, "/sys")) return SF_DIR_SYS;
  if (sf_streq(canon, "/sys/dev")) return SF_DIR_DEV;
  if (sf_streq(canon, "/sys/dev/char")) return SF_DIR_DEV_CHAR;
  if (sf_streq(canon, "/sys/class")) return SF_DIR_CLASS;
  if (g->present && sf_streq(canon, "/sys/class/drm")) return SF_DIR_CLASS_DRM;
  if (sf_streq(canon, "/sys/bus")) return SF_DIR_BUS;
  if (sf_streq(canon, "/sys/bus/pci")) return SF_DIR_BUS_PCI;
  if (sf_streq(canon, "/sys/bus/pci/devices")) return SF_DIR_BUS_PCI_DEVICES;
  if (sf_streq(canon, "/sys/bus/pci/drivers")) return SF_DIR_BUS_PCI_DRIVERS;
  if (sf_streq(canon, "/sys/devices")) return SF_DIR_DEVICES;
  if (sf_streq(canon, "/sys/devices/pci0000:00")) return SF_DIR_DEVICES_PCI0;
  if (sf_streq(canon, "/sys/devices/system")) return SF_DIR_SYSTEM;
  if (sf_streq(canon, "/sys/devices/system/cpu")) return SF_DIR_SYS_CPU;

  const char *r = 0;
  if (sf_prefix(canon, "/sys/devices/system/cpu/cpu", &r)) {
    uint32_t cid = 0;
    const char *tail = 0;
    if (sf_parse_u32(r, &cid, &tail) && cid < sf_cpu_count()) {
      if (cpu_id_out) *cpu_id_out = cid;
      if (tail[0] == '\0') return SF_DIR_CPU_ID;
      if (sf_streq(tail, "/cpufreq")) return SF_DIR_CPU_FREQ;
    }
    return SF_DIR_NONE;
  }

  if (g->present && g->driver[0]) {
    char drv_path[64];
    int n = 0;
    sf_cat(drv_path, &n, (int)sizeof(drv_path), "/sys/bus/pci/drivers/");
    sf_cat(drv_path, &n, (int)sizeof(drv_path), g->driver);
    if (sf_streq(canon, drv_path)) return SF_DIR_BUS_PCI_DRV_SELF;
  }

  if (sf_prefix(canon, "/sys/devices/pci0000:00/", &r)) {
    uint8_t bus = 0, slot = 0, func = 0;
    const char *tail = 0;
    struct linux_sysfs_pci_dev pdev;
    if (!sf_parse_bdf(r, &bus, &slot, &func, &tail) ||
        !sf_pci_lookup_bdf(g, bus, slot, func, &pdev))
      return SF_DIR_NONE;
    if (pdev_out) *pdev_out = pdev;
    if (tail[0] == '\0') return SF_DIR_PCI_DEV;
    if (pdev.is_gpu) {
      if (sf_streq(tail, "/drm")) return SF_DIR_PCI_DRM;
      if (sf_streq(tail, "/drm/card0")) return SF_DIR_DRM_NODE;
      if (pdev.has_render && sf_streq(tail, "/drm/renderD128")) return SF_DIR_DRM_NODE;
    }
  }
  return SF_DIR_NONE;
}

int linux_sysfs_drm_is_file(const char *path) {
  if (!path) return 0;
  struct linux_sysfs_gpu_info g;
  (void)linux_sysfs_drm_get_gpu(&g);
  char canon[SYSFS_PATH_CAP];
  if (!sf_canonicalize(&g, path, 1, canon, sizeof(canon)))
    return 0;
  uint8_t tmp[SYSFS_TEXT_CAP];
  return sf_render_file(&g, canon, tmp, (int)sizeof(tmp)) >= 0 ? 1 : 0;
}

int linux_sysfs_drm_is_dir(const char *path) {
  if (!path) return 0;
  struct linux_sysfs_gpu_info g;
  (void)linux_sysfs_drm_get_gpu(&g);
  char canon[SYSFS_PATH_CAP];
  if (!sf_canonicalize(&g, path, 1, canon, sizeof(canon)))
    return 0;
  return sf_classify_dir(&g, canon, 0, 0) != SF_DIR_NONE ? 1 : 0;
}

int linux_sysfs_drm_stat(const char *path, int follow_links,
                         uint32_t *mode_out, uint64_t *ino_out,
                         int64_t *size_out) {
  if (!path) return 0;
  struct linux_sysfs_gpu_info g;
  (void)linux_sysfs_drm_get_gpu(&g);

  if (!follow_links) {
    char tgt[128];
    int l = linux_sysfs_drm_readlink(path, tgt, (int)sizeof(tgt));
    if (l > 0) {
      if (mode_out) *mode_out = K_S_IFLNK | 0777u;
      if (ino_out) *ino_out = sf_hash_ino(path);
      if (size_out) *size_out = (int64_t)l;
      return 1;
    }
  }

  char canon[SYSFS_PATH_CAP];
  if (!sf_canonicalize(&g, path, 1, canon, sizeof(canon)))
    return 0;

  if (sf_classify_dir(&g, canon, 0, 0) != SF_DIR_NONE) {
    if (mode_out) *mode_out = K_S_IFDIR | 0555u;
    if (ino_out) *ino_out = sf_hash_ino(canon);
    if (size_out) *size_out = 0;
    return 1;
  }

  uint8_t tmp[SYSFS_TEXT_CAP];
  int flen = sf_render_file(&g, canon, tmp, (int)sizeof(tmp));
  if (flen >= 0) {
    if (mode_out) *mode_out = K_S_IFREG | 0444u;
    if (ino_out) *ino_out = sf_hash_ino(canon);
    /* Regular sysfs binary config reports 256; text files report exact length
     * (Linux sysfs reports 4096 or exact size; exact length lets readers
     * pre-size buffers cleanly). */
    if (size_out) *size_out = (int64_t)flen;
    return 1;
  }

  return 0;
}

int linux_sysfs_drm_read(const char *path, uint64_t offset, void *out, int len) {
  if (!path || !out || len < 0) return -1;
  struct linux_sysfs_gpu_info g;
  (void)linux_sysfs_drm_get_gpu(&g);
  char canon[SYSFS_PATH_CAP];
  if (!sf_canonicalize(&g, path, 1, canon, sizeof(canon)))
    return -1;
  uint8_t tmp[SYSFS_TEXT_CAP];
  int total = sf_render_file(&g, canon, tmp, (int)sizeof(tmp));
  if (total < 0) return -1;
  if (offset >= (uint64_t)total || len == 0) return 0;
  int rem = total - (int)offset;
  int chunk = rem < len ? rem : len;
  uint8_t *dst = (uint8_t *)out;
  for (int i = 0; i < chunk; i++) dst[i] = tmp[offset + (uint64_t)i];
  return chunk;
}

struct sf_dirent {
  const char *name;
  uint8_t     dtype;
};

int linux_sysfs_drm_getdents64(const char *path, uint32_t *cursor,
                               void *ubuf, int bufsize) {
  if (!path || !cursor || !ubuf || bufsize <= 0) return -1;
  struct linux_sysfs_gpu_info g;
  (void)linux_sysfs_drm_get_gpu(&g);
  char canon[SYSFS_PATH_CAP];
  if (!sf_canonicalize(&g, path, 1, canon, sizeof(canon)))
    return -1;

  struct linux_sysfs_pci_dev pdev;
  uint32_t cid = 0;
  enum sf_dir_kind dk = sf_classify_dir(&g, canon, &pdev, &cid);
  if (dk == SF_DIR_NONE) return -1;
  (void)cid;

  char bdf_pool[LINUX_SYSFS_PCI_MAX_DEVS][20];
  char cpu_pool[16][8];
  struct sf_dirent ents[LINUX_SYSFS_PCI_MAX_DEVS + 8];
  uint32_t cnt = 0;
  ents[cnt++] = (struct sf_dirent){ ".", SYSFS_DT_DIR };
  ents[cnt++] = (struct sf_dirent){ "..", SYSFS_DT_DIR };

  switch (dk) {
  case SF_DIR_SYS:
    ents[cnt++] = (struct sf_dirent){ "bus", SYSFS_DT_DIR };
    ents[cnt++] = (struct sf_dirent){ "class", SYSFS_DT_DIR };
    ents[cnt++] = (struct sf_dirent){ "dev", SYSFS_DT_DIR };
    ents[cnt++] = (struct sf_dirent){ "devices", SYSFS_DT_DIR };
    break;
  case SF_DIR_DEV:
    ents[cnt++] = (struct sf_dirent){ "char", SYSFS_DT_DIR };
    break;
  case SF_DIR_DEV_CHAR:
    if (g.present) {
      ents[cnt++] = (struct sf_dirent){ "226:0", SYSFS_DT_LNK };
      if (g.has_render)
        ents[cnt++] = (struct sf_dirent){ "226:128", SYSFS_DT_LNK };
    }
    break;
  case SF_DIR_CLASS:
    if (g.present)
      ents[cnt++] = (struct sf_dirent){ "drm", SYSFS_DT_DIR };
    break;
  case SF_DIR_CLASS_DRM:
    ents[cnt++] = (struct sf_dirent){ "card0", SYSFS_DT_LNK };
    if (g.has_render)
      ents[cnt++] = (struct sf_dirent){ "renderD128", SYSFS_DT_LNK };
    break;
  case SF_DIR_BUS:
    ents[cnt++] = (struct sf_dirent){ "pci", SYSFS_DT_DIR };
    break;
  case SF_DIR_BUS_PCI:
    ents[cnt++] = (struct sf_dirent){ "devices", SYSFS_DT_DIR };
    ents[cnt++] = (struct sf_dirent){ "drivers", SYSFS_DT_DIR };
    break;
  case SF_DIR_BUS_PCI_DEVICES: {
    int nb = sf_pci_list_bdfs(&g, bdf_pool);
    for (int i = 0; i < nb && cnt < (uint32_t)(sizeof(ents) / sizeof(ents[0])); i++)
      ents[cnt++] = (struct sf_dirent){ bdf_pool[i], SYSFS_DT_LNK };
    break;
  }
  case SF_DIR_BUS_PCI_DRIVERS:
    if (g.present && g.driver[0])
      ents[cnt++] = (struct sf_dirent){ g.driver, SYSFS_DT_DIR };
    break;
  case SF_DIR_BUS_PCI_DRV_SELF:
    break;
  case SF_DIR_DEVICES:
    ents[cnt++] = (struct sf_dirent){ "pci0000:00", SYSFS_DT_DIR };
    ents[cnt++] = (struct sf_dirent){ "system", SYSFS_DT_DIR };
    break;
  case SF_DIR_DEVICES_PCI0: {
    int nb = sf_pci_list_bdfs(&g, bdf_pool);
    for (int i = 0; i < nb && cnt < (uint32_t)(sizeof(ents) / sizeof(ents[0])); i++)
      ents[cnt++] = (struct sf_dirent){ bdf_pool[i], SYSFS_DT_DIR };
    break;
  }
  case SF_DIR_PCI_DEV:
    if (pdev.is_gpu)
      ents[cnt++] = (struct sf_dirent){ "drm", SYSFS_DT_DIR };
    ents[cnt++] = (struct sf_dirent){ "vendor", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "device", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "subsystem_vendor", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "subsystem_device", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "class", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "revision", SYSFS_DT_REG };
    if (pdev.is_gpu || ((pdev.pci_class >> 16) == 0x03U))
      ents[cnt++] = (struct sf_dirent){ "boot_vga", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "uevent", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "config", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "subsystem", SYSFS_DT_LNK };
    if (pdev.driver[0])
      ents[cnt++] = (struct sf_dirent){ "driver", SYSFS_DT_LNK };
    break;
  case SF_DIR_PCI_DRM:
    ents[cnt++] = (struct sf_dirent){ "card0", SYSFS_DT_DIR };
    if (pdev.has_render)
      ents[cnt++] = (struct sf_dirent){ "renderD128", SYSFS_DT_DIR };
    break;
  case SF_DIR_DRM_NODE:
    ents[cnt++] = (struct sf_dirent){ "device", SYSFS_DT_LNK };
    ents[cnt++] = (struct sf_dirent){ "dev", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "uevent", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "subsystem", SYSFS_DT_LNK };
    break;
  case SF_DIR_SYSTEM:
    ents[cnt++] = (struct sf_dirent){ "cpu", SYSFS_DT_DIR };
    ents[cnt++] = (struct sf_dirent){ "node", SYSFS_DT_DIR };
    break;
  case SF_DIR_SYS_CPU: {
    ents[cnt++] = (struct sf_dirent){ "online", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "possible", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "present", SYSFS_DT_REG };
    uint32_t ncpu = sf_cpu_count();
    if (ncpu > 16u) ncpu = 16u;
    for (uint32_t c = 0; c < ncpu && cnt < (uint32_t)(sizeof(ents) / sizeof(ents[0])); c++) {
      int cn = 0;
      sf_cat(cpu_pool[c], &cn, 8, "cpu");
      if (c >= 10u) {
        cpu_pool[c][cn++] = (char)('0' + (c / 10u));
        cpu_pool[c][cn++] = (char)('0' + (c % 10u));
      } else {
        cpu_pool[c][cn++] = (char)('0' + c);
      }
      cpu_pool[c][cn] = '\0';
      ents[cnt++] = (struct sf_dirent){ cpu_pool[c], SYSFS_DT_DIR };
    }
    break;
  }
  case SF_DIR_CPU_ID:
    ents[cnt++] = (struct sf_dirent){ "cpufreq", SYSFS_DT_DIR };
    ents[cnt++] = (struct sf_dirent){ "cpu_capacity", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "topology", SYSFS_DT_DIR };
    ents[cnt++] = (struct sf_dirent){ "cache", SYSFS_DT_DIR };
    break;
  case SF_DIR_CPU_FREQ:
    ents[cnt++] = (struct sf_dirent){ "cpuinfo_max_freq", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "cpuinfo_min_freq", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "scaling_cur_freq", SYSFS_DT_REG };
    ents[cnt++] = (struct sf_dirent){ "scaling_max_freq", SYSFS_DT_REG };
    break;
  default:
    return -1;
  }

  int used = 0;
  uint32_t from = *cursor;
  for (uint32_t q = from; q < cnt && used < bufsize; q++) {
    const char *nm = ents[q].name;
    int nl = sf_strlen(nm);
    int reclen = (19 + nl + 1 + 7) & ~7;
    if (used + reclen > bufsize) break;
    uint8_t *pb = (uint8_t *)ubuf + used;
    uint64_t ino = sf_hash_ino(canon) + q + 1ULL;
    uint64_t off = (uint64_t)(q + 1u);
    for (int k = 0; k < 8; k++) pb[k] = (uint8_t)(ino >> (k * 8));
    for (int k = 0; k < 8; k++) pb[8 + k] = (uint8_t)(off >> (k * 8));
    pb[16] = (uint8_t)(reclen & 0xFF);
    pb[17] = (uint8_t)((reclen >> 8) & 0xFF);
    pb[18] = ents[q].dtype;
    for (int k = 0; k < nl; k++) pb[19 + k] = (uint8_t)nm[k];
    pb[19 + nl] = 0;
    for (int k = 20 + nl; k < reclen; k++) pb[k] = 0;
    used += reclen;
    *cursor = q + 1u;
  }
  return used;
}

#ifdef KERNEL_MODE_UNIT_TEST
#include "unit_test.h"

void linux_sysfs_drm_test_suite(void) {
  uart_puts("\n=== Linux Sysfs DRM PCI Discovery Unit Tests ===\n");
  tests_run++;

  struct linux_sysfs_gpu_info ada = {
    .present = 1,
    .has_render = 1,
    .vendor_id = 0x10DEU,
    .device_id = 0x26B1U,
    .subsys_vendor_id = 0x10DEU,
    .subsys_device_id = 0x16A1U,
    .pci_class = 0x030000U,
    .revision = 0xA1U,
    .bus = 0x21U,
    .slot = 0x00U,
    .func = 0U,
    .driver = "nouveau",
  };
  linux_sysfs_drm_set_override(&ada);

  char buf[256];
  int n = linux_sysfs_drm_readlink("/sys/dev/char/226:0", buf, (int)sizeof(buf) - 1);
  EXPECT_EQ(n > 0, 1);
  buf[n] = '\0';
  EXPECT_EQ(sf_streq(buf, "../../devices/pci0000:00/0000:21:00.0/drm/card0"), 1);

  n = linux_sysfs_drm_readlink("/sys/dev/char/226:128", buf, (int)sizeof(buf) - 1);
  EXPECT_EQ(n > 0, 1);
  buf[n] = '\0';
  EXPECT_EQ(sf_streq(buf, "../../devices/pci0000:00/0000:21:00.0/drm/renderD128"), 1);

  n = linux_sysfs_drm_readlink("/sys/dev/char/226:0/device/subsystem", buf, (int)sizeof(buf) - 1);
  EXPECT_EQ(n > 0, 1);
  buf[n] = '\0';
  EXPECT_EQ(sf_streq(buf, "../../../bus/pci"), 1);

  /* lstat vs stat on symlink */
  uint32_t m_lstat = 0, m_stat = 0;
  EXPECT_EQ(linux_sysfs_drm_stat("/sys/dev/char/226:0", 0, &m_lstat, 0, 0), 1);
  EXPECT_EQ((m_lstat & 0170000u), K_S_IFLNK);
  EXPECT_EQ(linux_sysfs_drm_stat("/sys/dev/char/226:0", 1, &m_stat, 0, 0), 1);
  EXPECT_EQ((m_stat & 0170000u), K_S_IFDIR);

  /* Read PCI vendor/device/subsystem through symlink path */
  n = linux_sysfs_drm_read("/sys/dev/char/226:0/device/vendor", 0, buf, (int)sizeof(buf) - 1);
  EXPECT_EQ(n, 7);
  buf[n] = '\0';
  EXPECT_EQ(sf_streq(buf, "0x10de\n"), 1);

  n = linux_sysfs_drm_read("/sys/dev/char/226:128/device/device", 0, buf, (int)sizeof(buf) - 1);
  EXPECT_EQ(n, 7);
  buf[n] = '\0';
  EXPECT_EQ(sf_streq(buf, "0x26b1\n"), 1);

  n = linux_sysfs_drm_read("/sys/dev/char/226:0/device/subsystem_device", 0, buf, (int)sizeof(buf) - 1);
  EXPECT_EQ(n, 7);
  buf[n] = '\0';
  EXPECT_EQ(sf_streq(buf, "0x16a1\n"), 1);

  /* Binary 256-byte PCI config space header */
  uint8_t cfg[256];
  n = linux_sysfs_drm_read("/sys/dev/char/226:128/device/config", 0, cfg, 256);
  EXPECT_EQ(n, 256);
  EXPECT_EQ((uint16_t)(cfg[0] | ((uint16_t)cfg[1] << 8)), 0x10DEU);
  EXPECT_EQ((uint16_t)(cfg[2] | ((uint16_t)cfg[3] << 8)), 0x26B1U);

  /* Non-existent /sys/devices/pci0000:00/subsystem must return 0 (ENOENT) */
  EXPECT_EQ(linux_sysfs_drm_stat("/sys/devices/pci0000:00/subsystem", 0, 0, 0, 0), 0);

  /* General multi-device /sys/bus/pci/devices enumeration + cpufreq/cpu_capacity */
  struct linux_sysfs_pci_dev pdevs[2] = {
    {
      .bus = 0x00, .slot = 0x00, .func = 0,
      .vendor_id = 0x8086U, .device_id = 0x29C0U,
      .subsys_vendor_id = 0x1AF4U, .subsys_device_id = 0x1100U,
      .pci_class = 0x060000U, .revision = 0x00U,
    },
    {
      .bus = 0x00, .slot = 0x03, .func = 0,
      .vendor_id = 0x1AF4U, .device_id = 0x1000U,
      .subsys_vendor_id = 0x1AF4U, .subsys_device_id = 0x0001U,
      .pci_class = 0x020000U, .revision = 0x00U,
      .driver = "virtio-net",
    },
  };
  linux_sysfs_pci_set_override(pdevs, 2);

  n = linux_sysfs_drm_read("/sys/bus/pci/devices/0000:00:00.0/vendor", 0, buf, (int)sizeof(buf) - 1);
  EXPECT_EQ(n, 7);
  buf[n] = '\0';
  EXPECT_EQ(sf_streq(buf, "0x8086\n"), 1);

  n = linux_sysfs_drm_read("/sys/bus/pci/devices/0000:00:03.0/class", 0, buf, (int)sizeof(buf) - 1);
  EXPECT_EQ(n, 9);
  buf[n] = '\0';
  EXPECT_EQ(sf_streq(buf, "0x020000\n"), 1);

  n = linux_sysfs_drm_read("/sys/bus/pci/devices/0000:00:03.0/config", 0, cfg, 256);
  EXPECT_EQ(n, 256);
  EXPECT_EQ((uint16_t)(cfg[0] | ((uint16_t)cfg[1] << 8)), 0x1AF4U);
  EXPECT_EQ((uint16_t)(cfg[2] | ((uint16_t)cfg[3] << 8)), 0x1000U);

  /* CPU cpufreq & cpu_capacity probes */
  n = linux_sysfs_drm_read("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", 0, buf, (int)sizeof(buf) - 1);
  EXPECT_EQ(n, 8);
  buf[n] = '\0';
  EXPECT_EQ(sf_streq(buf, "2400000\n"), 1);

  n = linux_sysfs_drm_read("/sys/devices/system/cpu/cpu0/cpu_capacity", 0, buf, (int)sizeof(buf) - 1);
  EXPECT_EQ(n, 5);
  buf[n] = '\0';
  EXPECT_EQ(sf_streq(buf, "1024\n"), 1);

  EXPECT_EQ(linux_sysfs_drm_is_dir("/sys/devices/system/cpu/cpu0/cpufreq"), 1);

  linux_sysfs_pci_set_override(0, 0);
  linux_sysfs_drm_set_override(0);
}
#endif
