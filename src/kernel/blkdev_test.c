#if defined(BLKDEV_HOST_TEST) || defined(HOST_TEST)

#include "blkdev.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct mock_disk {
  uint8_t *data;
  uint64_t sectors;
  int fail_io;
};

static int mock_read(void *ctx, uint64_t sector, void *buf, uint32_t count) {
  struct mock_disk *m = (struct mock_disk *)ctx;
  if (!m || m->fail_io) return -1;
  if (sector >= m->sectors || (uint64_t)count > m->sectors - sector) return -1;
  memcpy(buf, m->data + sector * BLKDEV_SECTOR_SIZE,
         (size_t)count * BLKDEV_SECTOR_SIZE);
  return 0;
}

static int mock_write(void *ctx, uint64_t sector, const void *buf,
                      uint32_t count) {
  struct mock_disk *m = (struct mock_disk *)ctx;
  if (!m || m->fail_io) return -1;
  if (sector >= m->sectors || (uint64_t)count > m->sectors - sector) return -1;
  memcpy(m->data + sector * BLKDEV_SECTOR_SIZE, buf,
         (size_t)count * BLKDEV_SECTOR_SIZE);
  return 0;
}

static void test_registration_and_proc_disks(void) {
  blkdev_init();
  assert(blkdev_count() == 0);
  assert(blkdev_get(0) == NULL);
  assert(blkdev_get_boot_id() == -1);

  static uint8_t buf0[64 * 512];
  static uint8_t buf1[32 * 512];
  static uint8_t buf2[16 * 512];
  memset(buf0, 0, sizeof(buf0));
  memset(buf1, 0, sizeof(buf1));
  memset(buf2, 0, sizeof(buf2));

  struct mock_disk d0 = {buf0, 64, 0};
  struct mock_disk d1 = {buf1, 32, 0};
  struct mock_disk d2 = {buf2, 16, 0};

  struct blkdev_ops rw_ops = {mock_read, mock_write};
  struct blkdev_ops ro_ops = {mock_read, NULL};

  int id0 = blkdev_register(BLKDEV_BUS_NVME, "QEMU NVMe Ctrl  ", 64, 512, 0, 0,
                            &rw_ops, &d0);
  int id1 = blkdev_register(BLKDEV_BUS_SATA, "AHCI SATA Disk", 32, 512, 0, 0,
                            &rw_ops, &d1);
  int id2 = blkdev_register(BLKDEV_BUS_USB, "USB Flash Drive", 16, 512, 1, 1,
                            &ro_ops, &d2);
  assert(id0 == 0);
  assert(id1 == 1);
  assert(id2 == 2);
  assert(blkdev_count() == 3);

  assert(blkdev_mark_boot(0) == 0);
  assert(blkdev_get_boot_id() == 0);
  assert(blkdev_mark_boot(99) < 0);

  const struct blkdev_info *i0 = blkdev_get(0);
  const struct blkdev_info *i1 = blkdev_get(1);
  const struct blkdev_info *i2 = blkdev_get(2);
  assert(i0 && i1 && i2);
  assert(strcmp(i0->model, "QEMU_NVMe_Ctrl") == 0);
  assert(strcmp(i1->model, "AHCI_SATA_Disk") == 0);
  assert(strcmp(i2->model, "USB_Flash_Drive") == 0);
  assert(i0->boot == 1 && i0->removable == 0 && i0->ro == 0);
  assert(i1->boot == 0 && i1->removable == 0 && i1->ro == 0);
  assert(i2->boot == 0 && i2->removable == 1 && i2->ro == 1);

  assert(blkdev_find_by_path("/dev/disk0") == 0);
  assert(blkdev_find_by_path("/dev/disk1") == 1);
  assert(blkdev_find_by_path("/dev/disk2") == 2);
  assert(blkdev_find_by_path("/dev/disk3") == -1);
  assert(blkdev_find_by_path("/dev/disk01") == -1);
  assert(blkdev_find_by_path("/dev/sda") == -1);
  assert(blkdev_find_by_path(NULL) == -1);

  char proc_buf[1024];
  int plen = blkdev_format_proc_disks(proc_buf, sizeof(proc_buf));
  assert(plen > 0);
  const char *expected =
      "dev=/dev/disk0 bus=nvme sectors=64 sector_size=512 boot=1 removable=0 ro=0 model=QEMU_NVMe_Ctrl\n"
      "dev=/dev/disk1 bus=sata sectors=32 sector_size=512 boot=0 removable=0 ro=0 model=AHCI_SATA_Disk\n"
      "dev=/dev/disk2 bus=usb sectors=16 sector_size=512 boot=0 removable=1 ro=1 model=USB_Flash_Drive\n";
  assert(strcmp(proc_buf, expected) == 0);

  /* Truncation safety on small buffer */
  char small[40];
  int slen = blkdev_format_proc_disks(small, sizeof(small));
  assert(slen == 0 && small[0] == '\0');
  assert(blkdev_format_proc_disks(NULL, 10) == -1);
  assert(blkdev_format_proc_disks(small, 0) == -1);
}

static void test_io_bounds_and_protection(void) {
  blkdev_init();
  static uint8_t b0[16 * 512];
  static uint8_t b1[16 * 512];
  static uint8_t b2[16 * 512];
  memset(b0, 0xAA, sizeof(b0));
  memset(b1, 0x00, sizeof(b1));
  memset(b2, 0x55, sizeof(b2));

  struct mock_disk d0 = {b0, 16, 0};
  struct mock_disk d1 = {b1, 16, 0};
  struct mock_disk d2 = {b2, 16, 0};
  struct blkdev_ops ops = {mock_read, mock_write};

  assert(blkdev_register(BLKDEV_BUS_VIRTIO, "VirtIO Boot", 16, 512, 0, 0, &ops, &d0) == 0);
  assert(blkdev_register(BLKDEV_BUS_VIRTIO, "VirtIO Target", 16, 512, 0, 0, &ops, &d1) == 1);
  assert(blkdev_register(BLKDEV_BUS_USB, "ReadOnly USB", 16, 512, 1, 1, &ops, &d2) == 2);
  assert(blkdev_mark_boot(0) == 0);

  uint8_t sec[512];
  uint8_t pat[512];
  memset(pat, 0x3C, sizeof(pat));

  /* Boot disk protection: reads succeed, user writes rejected, kernel write works */
  assert(blkdev_read(0, 0, sec, 1) == BLKDEV_OK);
  assert(sec[0] == 0xAA);
  assert(blkdev_write(0, 0, pat, 1) == BLKDEV_ERR_PERM);
  assert(blkdev_write(0, 5, pat, 1) == BLKDEV_ERR_PERM);
  assert(b0[0] == 0xAA);
  assert(blkdev_write_kernel(0, 5, pat, 1) == BLKDEV_OK);
  assert(b0[5 * 512] == 0x3C);

  /* Read-only disk protection: both blkdev_write and blkdev_write_kernel rejected */
  assert(blkdev_write(2, 0, pat, 1) == BLKDEV_ERR_ROFS);
  assert(blkdev_write_kernel(2, 0, pat, 1) == BLKDEV_ERR_ROFS);
  assert(b2[0] == 0x55);

  /* Target disk read/write */
  assert(blkdev_write(1, 0, pat, 1) == BLKDEV_OK);
  assert(blkdev_read(1, 0, sec, 1) == BLKDEV_OK);
  assert(memcmp(sec, pat, 512) == 0);

  /* Bounds and integer overflow checks */
  assert(blkdev_read(1, 16, sec, 1) == BLKDEV_ERR_INVAL);
  assert(blkdev_read(1, 15, sec, 2) == BLKDEV_ERR_INVAL);
  assert(blkdev_read(1, UINT64_MAX - 1, sec, 4) == BLKDEV_ERR_INVAL);
  assert(blkdev_read(1, 0, sec, 0) == BLKDEV_ERR_INVAL);
  assert(blkdev_read(1, 0, NULL, 1) == BLKDEV_ERR_INVAL);
  assert(blkdev_write(1, 16, pat, 1) == BLKDEV_ERR_INVAL);
  assert(blkdev_write(1, UINT64_MAX, pat, 2) == BLKDEV_ERR_INVAL);
  assert(blkdev_read(-1, 0, sec, 1) == BLKDEV_ERR_INVAL);
  assert(blkdev_read(99, 0, sec, 1) == BLKDEV_ERR_INVAL);

  /* I/O error propagation */
  d1.fail_io = 1;
  assert(blkdev_read(1, 0, sec, 1) == BLKDEV_ERR_IO);
  assert(blkdev_write(1, 0, pat, 1) == BLKDEV_ERR_IO);
}

static void test_max_capacity_and_validation(void) {
  blkdev_init();
  static uint8_t backing[512];
  struct mock_disk d = {backing, 1, 0};
  struct blkdev_ops ops = {mock_read, mock_write};

  /* Invalid registrations rejected */
  assert(blkdev_register(BLKDEV_BUS_NVME, "bad", 0, 512, 0, 0, &ops, &d) == BLKDEV_ERR_INVAL);
  assert(blkdev_register(BLKDEV_BUS_NVME, "bad", 10, 4096, 0, 0, &ops, &d) == BLKDEV_ERR_INVAL);
  assert(blkdev_register(BLKDEV_BUS_NVME, "bad", 10, 512, 0, 0, NULL, &d) == BLKDEV_ERR_INVAL);
  struct blkdev_ops no_rd = {NULL, mock_write};
  assert(blkdev_register(BLKDEV_BUS_NVME, "bad", 10, 512, 0, 0, &no_rd, &d) == BLKDEV_ERR_INVAL);

  /* Fill all 16 slots */
  for (int i = 0; i < BLKDEV_MAX; i++) {
    int id = blkdev_register(BLKDEV_BUS_UNKNOWN, NULL, 1, 512, 0, 0, &ops, &d);
    assert(id == i);
  }
  assert(blkdev_count() == BLKDEV_MAX);
  assert(blkdev_register(BLKDEV_BUS_NVME, "overflow", 1, 512, 0, 0, &ops, &d) == BLKDEV_ERR_NOSPC);
  assert(blkdev_find_by_path("/dev/disk15") == 15);
  assert(blkdev_find_by_path("/dev/disk16") == -1);
}

int main(void) {
  test_registration_and_proc_disks();
  test_io_bounds_and_protection();
  test_max_capacity_and_validation();
  printf("blkdev_test: ALL PASS\n");
  return 0;
}

#else
typedef int blkdev_test_host_only_tu_t;
#endif
