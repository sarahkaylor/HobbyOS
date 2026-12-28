# QEMU / Proxmox guest agent (`hobbyos-qemu-guest-agent`)

HobbyOS can run as a first-class QEMU/Proxmox guest: the kernel exposes
virtio-serial ports as `/dev/virtio-ports/<name>`, and the native userland
agent `GUESTAGT.BIN` speaks the QEMU Guest Agent protocol over the port
`org.qemu.guest_agent.0`, so Proxmox's `qm agent`, `qm guest exec`, and
QEMU's `guest-*` QMP commands work against a HobbyOS VM.

## Components

| Piece | Location |
|---|---|
| virtio-serial driver | `src/kernel/virtio_serial.c`, `.h`; init/handshake in `src/kernel/main.c` |
| Device nodes | `src/kernel/fs.c` (`/dev/virtio-ports/`, `FILE_TYPE_VPORT`, major 241) |
| Agent binary | `src/user/qemuga.c` + `src/user/qemuga_proto.c` (JSON/base64) → `GUESTAGT.BIN` |
| Stager | `tools/qemuga/stage-qemuga-rootfs.sh` (copies to `/usr/local/sbin/hobbyos-guest-agent`, adds `@root /GUESTAGT.BIN` to `/XSTART.TXT`) |
| Package | `tools/pkg/pkgs/hobbyos-qemu-guest-agent.toml` (in `PKG_INSTALLED`), built into `obj/pkg/hobbyos-qemu-guest-agent_*.deb` and seeded in the signed archive |
| Host test | `src/host/qemuga_test.c` (`qemuga_test_host`) for the JSON/base64 helpers |
| Test client | `tools/qemuga/qga_client.py` (same handshake Proxmox uses) |

## Kernel driver

`virtio_serial_init()` probes PCI (`virtio-serial-pci`, modern or transitional)
or ARM virtio-mmio v1 for device id 3, negotiates `VIRTIO_F_VERSION_1` +
`MULTIPORT`, sets up the legacy/port-0 queues plus the control queue pair and
port-1 data queues, sends `DEVICE_READY`, and enumerates the `PORT_ADD` /
`PORT_READY` / `PORT_NAME` events until the single configured port is named.
`virtio_serial_handshake()` returns early when no device is present, so
ordinary QEMU command lines keep booting unchanged.  `/dev/virtio-ports/org.qemu.guest_agent.0`
is a character device (major 241); open/read/write/poll/close use the same
park (`PROC_STATE_BLOCKED` + 10 ms deadline) pattern as ptys.  Only one opener
is allowed per port (`EBUSY`), so the kernel autostart and the XSTART line can
coexist; the second agent exits quietly.

## Agent

The agent runs beside the desktop (kernel hook in `main.c` when a named port
exists, and the XSTART line for apt-installed images).  It uses newline-delimited
JSON with QMP-style `{"return": ...}` / `{"error": ...}` replies and answers
`guest-sync-delimited` with the leading `0xFF` sentinel.  Implemented commands:

- handshake/info: `guest-sync`, `guest-sync-delimited`, `guest-ping`,
  `guest-info`, `guest-get-osinfo`, `guest-get-host-name`, `guest-get-time`,
  `guest-set-time`, `guest-get-timezone`, `guest-get-users`
- host/VM state: `guest-get-vcpus`, `guest-network-get-interfaces` (ip, mask,
  gateway, MAC via `sysinfo(4)`), `guest-get-fsinfo` (`sysinfo(7)`)
- snapshot coordination: `guest-fsfreeze-status`, `guest-fsfreeze-freeze`,
  `guest-fsfreeze-freeze-list`, `guest-fsfreeze-thaw` (protocol-level freeze;
  HobbyOS has no VFS freeze yet)
- execution: `guest-exec`, `guest-exec-status` (native `fork`/`execv`; captures
  up to 8 KiB each of stdout/stderr, base64 in the status reply; input-data
  supported)
- files: `guest-file-open/close/read/write/seek/flush` (handle table of 16;
  read capped at 16 KiB per call)
- power: `guest-shutdown` (`powerdown`/`halt` → `SYS_POWEROFF`; `reboot` is
  rejected because HobbyOS has no warm-reboot path).

## QEMU command line

```sh
qemu-system-x86_64 ... \
  -chardev socket,id=qga,path=/tmp/qga.sock,server=on,wait=off \
  -device virtio-serial-pci,id=vser0 \
  -device virtserialport,chardev=qga,name=org.qemu.guest_agent.0
```

A local smoke test against the ARM `virt` machine:

```sh
qemu-system-aarch64 -M virt,gic-version=3,highmem=on -cpu host -accel hvf \
  -bios /opt/homebrew/share/qemu/edk2-aarch64-code.fd -display none -serial file:/tmp/ga.log \
  -drive if=none,file=disk.img,format=raw,id=hd0 -device virtio-blk-device,drive=hd0 \
  -netdev user,id=net0 -device virtio-net-device,netdev=net0 \
  -chardev socket,id=qga,path=/tmp/qga-arm.sock,server=on,wait=off \
  -device virtio-serial-device,id=vser0 \
  -device virtserialport,chardev=qga,name=org.qemu.guest_agent.0
python3 tools/qemuga/qga_client.py --socket /tmp/qga-arm.sock ping
python3 tools/qemuga/qga_client.py --socket /tmp/qga-arm.sock exec -- /HELLO.BIN
```

## Proxmox

Enable the agent on the VM (`agent: 1`) and use:

```sh
qm agent <vmid> ping
qm agent <vmid> get-osinfo
qm agent <vmid> network-get-interfaces
qm guest exec <vmid> -- /bin/sh -c 'uname -a'
```

Proxmox sends `guest-sync-delimited` followed by the command on the QGA unix
socket and expects the `0xFF`-prefixed sync reply; the agent's framing matches
`PVE::QMPClient`.  `guest-shutdown` intentionally sends no reply (Proxmox's
`$qga_allow_close_cmds` behavior) and powers the VM off via `SYS_POWEROFF`.
