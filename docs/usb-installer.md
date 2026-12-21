# HobbyOS Bootable USB Installer Guide

HobbyOS ships a complete, offline-capable USB installer (`hobbyos-usb.img`) that boots on real x86_64 UEFI/BIOS PCs, ARM64 UEFI machines, and QEMU virtual machines, detects NVMe/SATA/USB/VirtIO disks via `/dev/disk0`–`/dev/disk15` and `/proc/disks`, and installs a clean GPT + FAT16 ESP + ext4 rootfs system through an 8-step `ncursesw` wizard (`INSTALL.BIN`).

> Looking for quick step-by-step commands to build and flash a USB stick? See [Creating HobbyOS USB Installation Media](creating-usb-install-media.md).

---

## 1. USB Media Layout (`tools/mkusb.py`)

`tools/mkusb.py` constructs `hobbyos-usb.img` completely in userspace (no `sudo` or loop mounts required) using `mkfs.fat`, `mtools` (`mmd`/`mcopy`), `e2fsprogs` (`mke2fs`/`e2fsck`), and an optional host-compiled `limine` binary from `bootloader/limine.c`:

| Partition | GPT Type GUID | Format & Label | Contents |
|---|---|---|---|
| **Partition 1** | `C12A7328-F81F-11D2-BA4B-00A0C93EC93B` (ESP) | FAT16 (`HOBBYUSB`), 64–128 MiB | `/EFI/BOOT/BOOTX64.EFI`, `/EFI/BOOT/BOOTAA64.EFI`, `/boot/hobbyos.elf`, `/boot/hobbyos.bin`, `/boot/limine.conf`, `/boot/limine-bios.sys`, optional `/boot/INSTALL.MODE` |
| **Partition 2** | `0FC63DAF-8483-4772-8E79-3D69D8477DE4` (Linux FS) | ext4 (`HOBBYUSB_ROOT`), 4 KiB blocks | Full live HobbyOS rootfs, `/INSTALL.BIN`, `/sbin/hobbyos-install`, `/FBCON.BIN`, `/TERMINFO/h/hbterm`, `/boot-assets/`, `/usr/local/bin/hobbyos-{install,launch}-{chrome,steam}` |
| **Partition 3** *(optional)* | `21686148-6449-6E6F-744E-656564454649` (BIOS Boot) | Raw 1 MiB | Limine BIOS stage 2 (`limine bios-install`) for non-UEFI x86_64 PCs |

### Limine Boot Menu (`/boot/limine.conf`)

The USB ESP ships with a 5-second menu (`timeout: 5`, `default_entry: 1`):

1. **Install HobbyOS (Curses Wizard)** — passes `hobbyos.installer=1`
2. **Install HobbyOS (Serial Console)** — passes `hobbyos.installer=1 hobbyos.console=serial`
3. **Try HobbyOS Live Desktop** — boots the normal desktop session from the live USB

### `/boot-assets/` Offline Payload

Partition 2 stores clean copies of the kernel, EFI loaders (`BOOTX64.EFI`, `BOOTAA64.EFI`), `limine-bios.sys`, and clean installed `limine.conf` templates (`timeout: 0`, without installer cmdline flags) inside `/boot-assets/` so installation works 100% offline without mounting or modifying the USB ESP.

### App installers on the USB rootfs (IceWM Start menu)

Every USB image also carries the Google Chrome and Steam installer scripts in
`/usr/local/bin/` (`hobbyos-install-chrome`, `hobbyos-install-steam`) together
with their IceWM launchers (`hobbyos-launch-chrome`, `hobbyos-launch-steam`).
`gen-icewm-menu.sh` / `tools/mkusb.py` add **Install Google Chrome**,
**Install Steam**, **Google Chrome** and **Steam** to `/ICEWM/menu` and
`/ICEWM/toolbar`, so both installers are launchable from the desktop Start
menu on the live USB and on the installed system. See
[app-installers.md](app-installers.md) for details.

### Default Wine runtime on x86_64 images

Every x86_64 (`ARCH=intel`) USB image also carries the default Wine 11.0
runtime at `/CP/WINE` with `/usr/local/bin/{wine,wineserver,wineboot,winecfg}`
wrappers, inherited from the staged rootfs; the same tree is registered in the
image's dpkg database as the required `hobbyos-wine` package so it survives
installation and is updated by apt.  See [wine.md](wine.md).  ARM64 images do
not include the x86_64 Wine payload (the runtime is x86_64 Linux-ABI only).

### Default OpenSSH server + client on every image

Every HobbyOS USB image (x86_64 and ARM64) also carries OpenSSH 10.6p2 as the
required `hobbyos-openssh` package: `/usr/sbin/sshd` with its
`/usr/lib/openssh` privilege-separation helpers, the client tools,
`ssh-copy-id`, `/etc/ssh` configs and the boot-time
`/usr/local/sbin/hobbyos-sshd-start` launcher.  `sshd` starts automatically
from the desktop session (`/XSTART.TXT` on the native/USB rootfs;
`/usr/local/libexec/hobbyos-session-services.sh` on the Debian Chrome/Steam
rootfs) and accepts **public-key logins only** as `hobby` (uid 1000, Bash);
host keys (RSA 4096, ECDSA P-384, Ed25519) are generated on first start.
See [ssh.md](ssh.md).

---

## 2. Building the USB Image

```sh
# Build x86_64 (default) or ARM64 USB installer image
make ARCH=intel usb-image
make ARCH=arm usb-image

# Or invoke mkusb.py directly for custom options / dual-arch media:
python3 tools/mkusb.py --arch both \
  --x64-kernel obj/intel/hobbyos.elf \
  --arm-kernel obj/arm/hobbyos.bin \
  --out hobbyos-usb.img
```

Useful `tools/mkusb.py` flags:
- `--esp-mb <64..128>`: ESP partition size in MiB (default `64`).
- `--disk-mb <N>`: Override total image size in MiB (`0` = auto-sized with headroom).
- `--auto-installer [CMDLINE]`: Write `/boot/INSTALL.MODE` on the ESP and set `timeout: 0` for unattended boot testing.
- `--slim`: Exclude bulky non-boot payloads (`TOOLS`, `BROWSER.BIN`, `SRC.TAR`, `DOOM1.WAD`, `src`, `tests`, `libreoffice`) while keeping the IceWM desktop stack for fast USB / E2E images (`make usb-image` sets `USB_SLIM=1` and `DESKTOP=icewm` by default; pass `USB_SLIM=0` for a full USB image).
- `--bios` / `--no-bios`: Enable or disable Limine legacy BIOS stage installation (default: enabled automatically when an x86_64 kernel is staged).
- `--dry-run`: Validate inputs and print the partition geometry without writing an image.

On macOS, `e2fsprogs` is keg-only under Homebrew; `mkusb.py` automatically searches `/opt/homebrew/opt/e2fsprogs/sbin` for `mke2fs` and `e2fsck`.

---

## 3. Flashing a USB Drive (Real Hardware)

### macOS & Linux (`tools/flash_usb.sh`)

Use the interactive safety-checked flashing script:

```sh
# List removable USB drives and flash interactively
./tools/flash_usb.sh --image hobbyos-usb.img

# Specify a target device explicitly (still prompts for typed YES confirmation)
./tools/flash_usb.sh --image hobbyos-usb.img --device /dev/disk2   # macOS
./tools/flash_usb.sh --image hobbyos-usb.img --device /dev/sdb     # Linux

# Preview safety checks and commands without writing
./tools/flash_usb.sh --dry-run --image hobbyos-usb.img --device /dev/disk2
```

Safety checks enforced by `tools/flash_usb.sh`:
- **macOS**: runs `diskutil list external`, rejects `/dev/disk0`, rejects any disk reporting `Internal: Yes` / `Device Location: Internal`, converts `/dev/diskN` to `/dev/rdiskN` for `dd bs=4m status=progress`, unmounts before writing, and ejects via `diskutil eject`.
- **Linux**: runs `lsblk -d -o NAME,RM,SIZE,MODEL,TRAN`, refuses `RM=0` internal disks or disks with system mountpoints (`/`, `/boot`, `/home`, `/usr`, `/var`), unmounts partitions, writes with `dd bs=4M status=progress conv=fsync`, and runs `sync`.
- **Confirmation**: requires an explicit uppercase typed `YES` at an interactive terminal before touching any block device.

### Windows

1. Download **Rufus** or **balenaEtcher**.
2. Select `hobbyos-usb.img` and your target USB flash drive.
3. In Rufus, when prompted for write mode, choose **"Write in DD Image mode"** (do **not** use ISO mode, which alters the GPT + ESP layout).
4. Flash and safely eject the drive.

---

## 4. Booting on Real Hardware & Hardware Matrix

1. Insert the USB drive and open the firmware boot menu (`F12`, `F11`, `F8`, `Esc`, or `Option` depending on vendor).
2. Select the USB drive:
   - **UEFI (x86_64 / ARM64)**: firmware loads `/EFI/BOOT/BOOTX64.EFI` or `/EFI/BOOT/BOOTAA64.EFI`.
   - **Legacy BIOS (x86_64)**: Limine MBR stage 1 loads stage 2 from Partition 3 and `/boot/limine-bios.sys` from Partition 1.
3. On x86_64 UEFI PCs without VirtIO-GPU or Bochs BGA, the kernel automatically falls back to the UEFI GOP linear framebuffer provided by Multiboot1 (`mbi+88`, flags bit 12) and hosts `/INSTALL.BIN` inside `/FBCON.BIN` (a full-screen 8x16 VT100/ANSI framebuffer terminal).
4. For headless servers or debugging, select **Install HobbyOS (Serial Console)** to launch `/INSTALL.BIN` directly on UART/COM1.

### Supported Storage & Display Matrix

| Subsystem | Driver / Interface | Bus Label in `/proc/disks` | Notes |
|---|---|---|---|
| NVMe SSDs | `src/kernel/nvme.c` | `nvme` | Multi-controller & multi-namespace probing |
| SATA / AHCI | `src/kernel/ahci.c` (x86_64) | `sata` | Standard PCI AHCI HBA (class `0x01/0x06/0x01`) |
| USB 3.0 Mass Storage | `src/kernel/xhci.c` (x86_64) | `usb` | xHCI BOT SCSI LUNs, tagged `removable=1` |
| VirtIO Block (QEMU) | `src/kernel/virtio_blk.c` (ARM64) | `virtio` | Scans all VirtIO-blk MMIO slots (`disk0`..`diskN`) |
| Display (UEFI PC) | `virtio_gpu_x64.c` GOP fallback | — | Maps linear framebuffer via `ioremap_wc` |

All detected disks are exposed as `/dev/disk0`..`/dev/disk15` (supporting `open`, `lseek`, `read`, `write`, `pread`, `pwrite`, `fsync`, and `BLKSSZGET`/`BLKGETSIZE64`/`BLKRRPART` ioctls) and enumerated in `/proc/disks`. The live USB boot medium is tagged `boot=1` and protected against accidental overwrite.

---

## 5. Curses Installation Wizard Walkthrough (`INSTALL.BIN`)

When booted with `hobbyos.installer=1` (or `/boot/INSTALL.MODE`), the kernel skips the desktop session and runs `/INSTALL.BIN`:

1. **Step 1 — Welcome & Hardware Summary**: Displays detected CPU architecture, core count, RAM, and probed disks; choose *Start Guided Install*, *Drop to Shell*, or *Reboot*.
2. **Step 2 — Keyboard, Locale & Timezone**: Select keymap (`us`, etc.), locale (`en_US.UTF-8`), and timezone (`UTC`, etc.).
3. **Step 3 — Hostname & Network**: Set system hostname (`hobbyos`) and choose DHCP or static IPv4 (`IP/Mask/Gateway/DNS`) with live validation.
4. **Step 4 — Target Disk Selection**: Lists `/dev/disk0`..`/dev/disk15` with bus, size, model, and existing partition summary. The live USB drive is marked `[BOOT MEDIA]` and cannot be selected. Includes `[Rescan Disks]`.
5. **Step 5 — Partitioning Scheme**: Guided Entire Disk or Custom Sizes (`esp_mb`, `root_mb`, `swap_mb`, and swap partition vs `/swapfile`), shown with a proportional `[ESP | Root (ext4) | Swap]` layout bar.
6. **Step 6 — User Account & Desktop Environment**: Configure username, full name, user/root passwords, and IceWM (`icewm`, the sole permitted desktop environment).
7. **Step 7 — Review Summary & Destructive Confirmation**: Displays full plan and requires typing `YES` before partitioning begins.
8. **Step 8 — Live Install Progress & Verification**: Executes GPT write, FAT16 ESP format + EFI/kernel staging, ext4 root format + rootfs copy, `/etc` config generation (`/etc/hostname`, `/etc/fstab`, `/etc/hobbyos-install.conf`, `/etc/users.conf`, `/etc/network/interfaces`), clean `/boot/limine.conf`, and final `ext4_fsck_run()` verification, then offers *Reboot*, *Power Off*, or *Shell*.

---

## 6. Unattended & Automated Install Mode

For automated testing or scripted provisioning, `INSTALL.BIN` supports non-interactive execution:

```sh
/INSTALL.BIN --unattended \
  --target /dev/disk1 \
  --hostname hobbyos \
  --user hobby \
  --desktop icewm \
  --esp-mb 64 \
  --swap-mb 0
```

At boot, the kernel checks both:
- **Boot cmdline** (`hobbyos.installer=1`, `hobbyos.console=serial`, `hobbyos.auto_install=1`) from Multiboot1 `mbi+16` (x86_64) or FDT `/chosen/bootargs` (ARM64).
- **`/boot/INSTALL.MODE`** (or `/boot/boot/INSTALL.MODE` on the ESP).

When `hobbyos.auto_install=1` (or `auto_install=1` in `INSTALL.MODE`) is present, `/INSTALL.BIN` runs in `--unattended` mode against the specified `--target` (or auto-selects the first non-boot, non-read-only disk — e.g. `/dev/disk0` when NVMe is the internal target and xHCI USB is `/dev/disk1`, or `/dev/disk1` on ARM VirtIO) and cleanly powers off upon verified completion.

---

## 7. Host & Two-Disk QEMU End-to-End Tests

### Host Unit Tests

```sh
make installer_host_test
```

Builds and runs:
- `blkdev_test`: multi-disk registration, bounds checking, boot-disk protection, `/proc/disks` formatting.
- `install_engine_test`: full GPT + FAT16 + ext4 installation onto a sparse image, verified with `part_probe()`, `ext4_fsck_run()`, and host `e2fsck -fn`.
- `tui_host_test`: PTY-driven automated traversal of all 8 curses wizard steps.

### Two-Disk QEMU End-to-End Test

```sh
# Build USB image and run full 3-phase E2E test
make ARCH=arm usb-image installer_e2e_test
# Or run directly with custom options:
python3 tools/test_usb_installer_e2e.py --arch arm --usb-img hobbyos-usb.img
python3 tools/test_usb_installer_e2e.py --arch intel --usb-img hobbyos-usb.img --intel-usb-bus xhci --intel-target-bus nvme
```

The E2E harness executes three phases (with each QEMU boot strictly bounded under 30 seconds):
1. **Phase 1 (Install)**: Creates a blank 512 MiB `target.img`, boots QEMU with `hobbyos-usb.img` (disk 0) and `target.img` (disk 1) using `hobbyos.installer=1 hobbyos.console=serial hobbyos.auto_install=1`, and waits for clean install completion and poweroff.
2. **Phase 2 (Host Verification)**: Validates `target.img`'s Protective MBR and Primary/Backup GPT CRCs, runs `fsck.fat -n` on Partition 1, checks `/boot/limine.conf` has no installer flags, runs `e2fsck -fn` on Partition 2, and verifies `/etc/hostname` and `/etc/hobbyos-install.conf` via `debugfs`.
3. **Phase 3 (Standalone Target Boot)**: Detaches `hobbyos-usb.img` completely and boots QEMU directly from `target.img` alone, asserting clean boot-time `ext4_fsck` (`[FSCK] / (ext4): clean`) and `/` root mount without entering installer mode.
