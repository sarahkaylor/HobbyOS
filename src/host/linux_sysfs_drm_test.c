/*
 * Host test for src/kernel/linux_compat_sysfs_drm.c (Gate C7 GPU PCI discovery).
 * Verifies exact Chrome / libudev / libdrm sysfs discovery paths for:
 *   - NVIDIA RTX 6000 Ada (10de:26b1, subsys 10de:16a1, BDF 0000:21:00.0)
 *   - NVIDIA RTX 4090     (10de:2684, subsys 10de:16b8, BDF 0000:01:00.0)
 *   - virtio-gpu fallback (1af4:1050, no render node mode too)
 *   - symlink traversal, lstat vs stat, getdents64, binary 256B PCI config,
 *     offset reads, and negative missing-path handling.
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "linux_compat_sysfs_drm.h"

#define T_S_IFMT  0170000u
#define T_S_IFREG 0100000u
#define T_S_IFDIR 0040000u
#define T_S_IFLNK 0120000u

static void assert_read_str(const char *path, const char *expected) {
  char buf[512];
  memset(buf, 0, sizeof(buf));
  int n = linux_sysfs_drm_read(path, 0, buf, (int)sizeof(buf) - 1);
  assert(n == (int)strlen(expected));
  assert(strcmp(buf, expected) == 0);
}

static void assert_readlink_str(const char *path, const char *expected) {
  char buf[256];
  memset(buf, 0, sizeof(buf));
  int n = linux_sysfs_drm_readlink(path, buf, (int)sizeof(buf) - 1);
  assert(n == (int)strlen(expected));
  assert(strcmp(buf, expected) == 0);
}

static int dir_has_entry(const char *dir, const char *needle, uint8_t want_dtype) {
  uint8_t buf[1024];
  uint32_t cursor = 0;
  int found = 0;
  for (;;) {
    int n = linux_sysfs_drm_getdents64(dir, &cursor, buf, (int)sizeof(buf));
    assert(n >= 0);
    if (n == 0) break;
    int off = 0;
    while (off < n) {
      uint16_t reclen = (uint16_t)(buf[off + 16] | ((uint16_t)buf[off + 17] << 8));
      uint8_t dtype = buf[off + 18];
      const char *name = (const char *)(buf + off + 19);
      assert(reclen >= 24 && (reclen & 7) == 0);
      if (strcmp(name, needle) == 0 && dtype == want_dtype)
        found = 1;
      off += reclen;
    }
  }
  return found;
}

static void test_rtx6000_ada(void) {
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

  /* Exact Chrome C0 symlink paths */
  assert_readlink_str("/sys/dev/char/226:0", "../../devices/pci0000:00/0000:21:00.0/drm/card0");
  assert_readlink_str("/sys/dev/char/226:128", "../../devices/pci0000:00/0000:21:00.0/drm/renderD128");
  assert_readlink_str("/sys/class/drm/card0", "../../devices/pci0000:00/0000:21:00.0/drm/card0");
  assert_readlink_str("/sys/class/drm/renderD128", "../../devices/pci0000:00/0000:21:00.0/drm/renderD128");
  assert_readlink_str("/sys/dev/char/226:0/device", "../../../0000:21:00.0");
  assert_readlink_str("/sys/dev/char/226:128/device", "../../../0000:21:00.0");
  assert_readlink_str("/sys/dev/char/226:0/device/subsystem", "../../../bus/pci");
  assert_readlink_str("/sys/dev/char/226:128/device/subsystem", "../../../bus/pci");
  assert_readlink_str("/sys/devices/pci0000:00/0000:21:00.0/subsystem", "../../../bus/pci");
  assert_readlink_str("/sys/devices/pci0000:00/0000:21:00.0/driver", "../../../bus/pci/drivers/nouveau");
  assert_readlink_str("/sys/bus/pci/devices/0000:21:00.0", "../../../devices/pci0000:00/0000:21:00.0");

  /* lstat vs stat on symlinks */
  uint32_t m = 0;
  int64_t sz = 0;
  assert(linux_sysfs_drm_stat("/sys/dev/char/226:0", 0, &m, 0, &sz) == 1);
  assert((m & T_S_IFMT) == T_S_IFLNK && sz > 0);
  assert(linux_sysfs_drm_stat("/sys/dev/char/226:0", 1, &m, 0, &sz) == 1);
  assert((m & T_S_IFMT) == T_S_IFDIR);
  assert(linux_sysfs_drm_stat("/sys/dev/char/226:0/device", 0, &m, 0, &sz) == 1);
  assert((m & T_S_IFMT) == T_S_IFLNK);
  assert(linux_sysfs_drm_stat("/sys/dev/char/226:0/device", 1, &m, 0, &sz) == 1);
  assert((m & T_S_IFMT) == T_S_IFDIR);

  /* PCI identification files via every alias Chrome & libdrm use */
  assert_read_str("/sys/dev/char/226:0/device/vendor", "0x10de\n");
  assert_read_str("/sys/dev/char/226:0/device/device", "0x26b1\n");
  assert_read_str("/sys/dev/char/226:0/device/subsystem_vendor", "0x10de\n");
  assert_read_str("/sys/dev/char/226:0/device/subsystem_device", "0x16a1\n");
  assert_read_str("/sys/dev/char/226:0/device/class", "0x030000\n");
  assert_read_str("/sys/dev/char/226:0/device/revision", "0xa1\n");
  assert_read_str("/sys/dev/char/226:0/device/boot_vga", "1\n");
  assert_read_str("/sys/dev/char/226:128/device/device", "0x26b1\n");
  assert_read_str("/sys/class/drm/renderD128/device/vendor", "0x10de\n");
  assert_read_str("/sys/bus/pci/devices/0000:21:00.0/device", "0x26b1\n");
  assert_read_str("/sys/bus/pci/devices/0000:21:00.0/class", "0x030000\n");
  assert_read_str("/sys/devices/pci0000:00/0000:21:00.0/drm/card0/dev", "226:0\n");
  assert_read_str("/sys/devices/pci0000:00/0000:21:00.0/drm/renderD128/dev", "226:128\n");
  assert_read_str("/sys/dev/char/226:0/uevent",
                  "MAJOR=226\nMINOR=0\nDEVNAME=dri/card0\nDEVTYPE=drm_minor\n");
  assert_read_str("/sys/dev/char/226:128/uevent",
                  "MAJOR=226\nMINOR=128\nDEVNAME=dri/renderD128\nDEVTYPE=drm_minor\n");

  /* PCI device uevent contains DRIVER, PCI_ID, PCI_SUBSYS_ID, PCI_SLOT_NAME, MODALIAS */
  char uev[512];
  memset(uev, 0, sizeof(uev));
  int un = linux_sysfs_drm_read("/sys/dev/char/226:0/device/uevent", 0, uev, (int)sizeof(uev) - 1);
  assert(un > 0);
  assert(strstr(uev, "DRIVER=nouveau\n") != NULL);
  assert(strstr(uev, "PCI_ID=10DE:26B1\n") != NULL);
  assert(strstr(uev, "PCI_SUBSYS_ID=10DE:16A1\n") != NULL);
  assert(strstr(uev, "PCI_SLOT_NAME=0000:21:00.0\n") != NULL);
  assert(strstr(uev, "MODALIAS=pci:v000010DEd000026B1sv000010DEsd000016A1bc03sc00i00\n") != NULL);

  /* Offset/chunked read works identically */
  char chunk[16];
  memset(chunk, 0, sizeof(chunk));
  assert(linux_sysfs_drm_read("/sys/dev/char/226:0/device/device", 2, chunk, 4) == 4);
  assert(strcmp(chunk, "26b1") == 0);
  assert(linux_sysfs_drm_read("/sys/dev/char/226:0/device/device", 100, chunk, 4) == 0);

  /* Binary 256-byte PCI config space header for libdrm drmParsePciDeviceInfo */
  uint8_t cfg[256];
  memset(cfg, 0xAA, sizeof(cfg));
  assert(linux_sysfs_drm_stat("/sys/dev/char/226:128/device/config", 1, &m, 0, &sz) == 1);
  assert((m & T_S_IFMT) == T_S_IFREG && sz == 256);
  assert(linux_sysfs_drm_read("/sys/dev/char/226:128/device/config", 0, cfg, 256) == 256);
  assert((uint16_t)(cfg[0x00] | ((uint16_t)cfg[0x01] << 8)) == 0x10DEU);
  assert((uint16_t)(cfg[0x02] | ((uint16_t)cfg[0x03] << 8)) == 0x26B1U);
  assert(cfg[0x08] == 0xA1U);
  assert(cfg[0x0B] == 0x03U && cfg[0x0A] == 0x00U && cfg[0x09] == 0x00U);
  assert((uint16_t)(cfg[0x2C] | ((uint16_t)cfg[0x2D] << 8)) == 0x10DEU);
  assert((uint16_t)(cfg[0x2E] | ((uint16_t)cfg[0x2F] << 8)) == 0x16A1U);

  /* Directory enumeration (getdents64) */
  assert(dir_has_entry("/sys/dev/char", "226:0", 10));
  assert(dir_has_entry("/sys/dev/char", "226:128", 10));
  assert(dir_has_entry("/sys/class/drm", "card0", 10));
  assert(dir_has_entry("/sys/class/drm", "renderD128", 10));
  assert(dir_has_entry("/sys/bus/pci/devices", "0000:21:00.0", 10));
  assert(dir_has_entry("/sys/dev/char/226:0/device/drm", "card0", 4));
  assert(dir_has_entry("/sys/dev/char/226:0/device/drm", "renderD128", 4));
  assert(dir_has_entry("/sys/devices/pci0000:00/0000:21:00.0", "vendor", 8));
  assert(dir_has_entry("/sys/devices/pci0000:00/0000:21:00.0", "config", 8));

  /* Negative checks: non-existent paths & parent walk stop */
  assert(linux_sysfs_drm_stat("/sys/devices/pci0000:00/subsystem", 0, 0, 0, 0) == 0);
  assert(linux_sysfs_drm_stat("/sys/dev/char/226:1", 0, 0, 0, 0) == 0);
  assert(linux_sysfs_drm_read("/sys/dev/char/226:0/device/nonexistent", 0, uev, 32) == -1);
  printf("[PASS] test_rtx6000_ada\n");
}

static void test_virtio_gpu_fallback_no_render(void) {
  struct linux_sysfs_gpu_info vgpu = {
    .present = 1,
    .has_render = 0,
    .vendor_id = 0x1AF4U,
    .device_id = 0x1050U,
    .subsys_vendor_id = 0x1AF4U,
    .subsys_device_id = 0x1100U,
    .pci_class = 0x030000U,
    .revision = 0x01U,
    .bus = 0x00U,
    .slot = 0x02U,
    .func = 0U,
    .driver = "virtio-pci",
  };
  linux_sysfs_drm_set_override(&vgpu);

  assert_read_str("/sys/dev/char/226:0/device/vendor", "0x1af4\n");
  assert_read_str("/sys/dev/char/226:0/device/device", "0x1050\n");
  assert_readlink_str("/sys/dev/char/226:0", "../../devices/pci0000:00/0000:00:02.0/drm/card0");
  assert(dir_has_entry("/sys/class/drm", "card0", 10));
  assert(!dir_has_entry("/sys/class/drm", "renderD128", 10));
  /* When has_render == 0, 226:128 and renderD128 must NOT exist */
  assert(linux_sysfs_drm_stat("/sys/dev/char/226:128", 0, 0, 0, 0) == 0);
  assert(linux_sysfs_drm_stat("/sys/class/drm/renderD128", 0, 0, 0, 0) == 0);
  printf("[PASS] test_virtio_gpu_fallback_no_render\n");
}

static void test_no_gpu_present(void) {
  struct linux_sysfs_gpu_info none = { .present = 0 };
  linux_sysfs_drm_set_override(&none);
  assert(linux_sysfs_drm_stat("/sys/dev/char/226:0", 0, 0, 0, 0) == 0);
  assert(linux_sysfs_drm_is_dir("/sys/class/drm") == 0);
  assert(linux_sysfs_drm_readlink("/sys/dev/char/226:0", (char[64]){0}, 64) == 0);
  linux_sysfs_drm_set_override(NULL);
  printf("[PASS] test_no_gpu_present\n");
}

static void test_general_pci_and_cpu_probes(void) {
  struct linux_sysfs_gpu_info gpu = {
    .present = 1,
    .has_render = 1,
    .vendor_id = 0x10DEU,
    .device_id = 0x2684U,
    .subsys_vendor_id = 0x10DEU,
    .subsys_device_id = 0x16B8U,
    .pci_class = 0x030000U,
    .revision = 0xA1U,
    .bus = 0x01U,
    .slot = 0x00U,
    .func = 0U,
    .driver = "nouveau",
  };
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
  linux_sysfs_drm_set_override(&gpu);
  linux_sysfs_pci_set_override(pdevs, 2);

  assert(dir_has_entry("/sys/bus/pci/devices", "0000:00:00.0", 10));
  assert(dir_has_entry("/sys/bus/pci/devices", "0000:00:03.0", 10));
  assert(dir_has_entry("/sys/bus/pci/devices", "0000:01:00.0", 10));
  assert(dir_has_entry("/sys/devices/pci0000:00", "0000:00:00.0", 4));
  assert(dir_has_entry("/sys/devices/pci0000:00", "0000:00:03.0", 4));
  assert(dir_has_entry("/sys/devices/pci0000:00", "0000:01:00.0", 4));

  assert_readlink_str("/sys/bus/pci/devices/0000:00:00.0", "../../../devices/pci0000:00/0000:00:00.0");
  assert_readlink_str("/sys/bus/pci/devices/0000:00:03.0", "../../../devices/pci0000:00/0000:00:03.0");
  assert_read_str("/sys/bus/pci/devices/0000:00:00.0/vendor", "0x8086\n");
  assert_read_str("/sys/bus/pci/devices/0000:00:00.0/device", "0x29c0\n");
  assert_read_str("/sys/bus/pci/devices/0000:00:00.0/class", "0x060000\n");
  assert_read_str("/sys/bus/pci/devices/0000:00:03.0/vendor", "0x1af4\n");
  assert_read_str("/sys/bus/pci/devices/0000:00:03.0/device", "0x1000\n");
  assert_read_str("/sys/bus/pci/devices/0000:00:03.0/class", "0x020000\n");
  assert_read_str("/sys/bus/pci/devices/0000:01:00.0/device", "0x2684\n");

  uint8_t cfg[256];
  memset(cfg, 0, sizeof(cfg));
  assert(linux_sysfs_drm_read("/sys/bus/pci/devices/0000:00:03.0/config", 0, cfg, 256) == 256);
  assert((uint16_t)(cfg[0] | ((uint16_t)cfg[1] << 8)) == 0x1AF4U);
  assert((uint16_t)(cfg[2] | ((uint16_t)cfg[3] << 8)) == 0x1000U);
  assert(cfg[0x0B] == 0x02U && cfg[0x0A] == 0x00U);

  /* Non-GPU PCI device must not expose boot_vga or drm */
  assert(linux_sysfs_drm_stat("/sys/bus/pci/devices/0000:00:03.0/boot_vga", 1, 0, 0, 0) == 0);
  assert(linux_sysfs_drm_is_dir("/sys/bus/pci/devices/0000:00:03.0/drm") == 0);

  /* CPU cpufreq & cpu_capacity probes */
  uint32_t m = 0;
  int64_t sz = 0;
  assert(linux_sysfs_drm_is_dir("/sys/devices/system") == 1);
  assert(linux_sysfs_drm_is_dir("/sys/devices/system/cpu") == 1);
  assert(linux_sysfs_drm_is_dir("/sys/devices/system/cpu/cpu0") == 1);
  assert(linux_sysfs_drm_is_dir("/sys/devices/system/cpu/cpu0/cpufreq") == 1);
  assert(dir_has_entry("/sys/devices/system/cpu", "cpu0", 4));
  assert(dir_has_entry("/sys/devices/system/cpu/cpu0", "cpufreq", 4));
  assert(dir_has_entry("/sys/devices/system/cpu/cpu0", "cpu_capacity", 8));
  assert(dir_has_entry("/sys/devices/system/cpu/cpu0/cpufreq", "cpuinfo_max_freq", 8));
  assert(linux_sysfs_drm_stat("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", 1, &m, 0, &sz) == 1);
  assert((m & T_S_IFMT) == T_S_IFREG && sz == 8);
  assert_read_str("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", "2400000\n");
  assert(linux_sysfs_drm_stat("/sys/devices/system/cpu/cpu0/cpu_capacity", 1, &m, 0, &sz) == 1);
  assert((m & T_S_IFMT) == T_S_IFREG && sz == 5);
  assert_read_str("/sys/devices/system/cpu/cpu0/cpu_capacity", "1024\n");

  linux_sysfs_pci_set_override(NULL, 0);
  linux_sysfs_drm_set_override(NULL);
  printf("[PASS] test_general_pci_and_cpu_probes\n");
}

int main(void) {
  test_rtx6000_ada();
  test_virtio_gpu_fallback_no_render();
  test_no_gpu_present();
  test_general_pci_and_cpu_probes();
  printf("ALL linux_sysfs_drm_test PASSED!\n");
  return 0;
}
