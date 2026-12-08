#ifndef XHCI_H
#define XHCI_H

#include <stdint.h>

/*
 * xhci.h - x86_64 PCI xHCI USB 3.0 Host Controller + USB Mass Storage (BOT) driver.
 *
 * Scans PCI for xHCI controllers (class 0x0C, subclass 0x03, prog_if 0x30),
 * initializes root ports, enumerates USB Mass Storage Bulk-Only Transport
 * devices, and registers each with blkdev_register(BLKDEV_BUS_USB, ...).
 *
 * No-op on non-x86_64 architectures.
 */
int xhci_init(void);

#endif /* XHCI_H */
