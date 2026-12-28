/* virtio_serial.h — virtio-serial (virtio console multiport) driver.
 *
 * Exposes named virtio-serial ports as /dev/virtio-ports/<name> so a native
 * HobbyOS guest agent (src/user/qemuga.c) can speak the QEMU Guest Agent
 * protocol over org.qemu.guest_agent.0.  Transport: modern virtio-pci on
 * x86_64 (QEMU's -device virtio-serial / Proxmox's qga) and virtio-mmio on
 * aarch64.  Queues are polled (no IRQ): the agent blocks in select() and the
 * kernel parks it with a short wake slice while userland reads.
 */
#ifndef VIRTIO_SERIAL_H
#define VIRTIO_SERIAL_H

#include <stdint.h>

/* Probe and initialise the device, exchange the multiport control handshake
 * and remember the named ports.  Returns 0 when a device is up. */
int virtio_serial_init(void);

/* Non-zero when at least one named port is available. */
int virtio_serial_present(void);

/* True when a port with this exact name was enumerated by the host. */
int virtio_serial_has_port(const char *name);

/* Open/close a port for userland (one open at a time, like Linux).
 * open returns the port id (>= 0) or -errno; release returns 0. */
int virtio_serial_port_open(const char *name);
int virtio_serial_port_release(int port_id);

/* IO on an open port.  read returns bytes, -EAGAIN when no data is queued.
 * write returns bytes written or -errno.  readable returns 1/0. */
int virtio_serial_port_read(int port_id, void *buf, int size);
int virtio_serial_port_write(int port_id, const void *buf, int size);
int virtio_serial_port_readable(int port_id);
void virtio_serial_port_poll(int port_id, int *r, int *w, int *e);

/* Drain device queues (control + data); called from read/poll/write. */
void virtio_serial_poll(void);

/* Boot handshake: send DEVICE_READY and poll for PORT_NAME. */
void virtio_serial_handshake(void);

#endif /* VIRTIO_SERIAL_H */
