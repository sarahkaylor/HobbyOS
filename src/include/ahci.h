#ifndef AHCI_H
#define AHCI_H

#include <stdint.h>

/*
 * ahci.h - x86_64 PCI AHCI / SATA controller driver.
 *
 * Scans PCI for AHCI controllers (class 0x01, subclass 0x06, prog_if 0x01),
 * initializes active SATA ports, identifies disks, and registers each with
 * blkdev_register(BLKDEV_BUS_SATA, ...).
 *
 * No-op on non-x86_64 architectures.
 */
int ahci_init(void);

#endif /* AHCI_H */
