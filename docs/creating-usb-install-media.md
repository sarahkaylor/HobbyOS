# Creating HobbyOS USB Installation Media

HobbyOS provides two scripts to build and write a bootable GPT USB installer drive (`hobbyos-usb.img`) that installs the IceWM desktop environment offline onto real x86_64 (UEFI or legacy BIOS) PCs, ARM64 UEFI machines, and QEMU virtual machines:

1. **`tools/mkusb.py`** — builds `hobbyos-usb.img` completely in userspace (no `sudo` or loop mounts required).
2. **`tools/flash_usb.sh`** — safely writes `hobbyos-usb.img` onto an external USB flash drive on macOS or Linux.

For internal layout details, partition geometry, and the 8-step `ncursesw` installer walkthrough, see [the USB Installer Reference](usb-installer.md).

---

## Prerequisites (Host Tools)

`tools/mkusb.py` requires the following tools on your host machine:

- `mkfs.fat` (or `mkdosfs` from `dosfstools`)
- `mmd` and `mcopy` (from `mtools`)
- `mke2fs` (from `e2fsprogs`; `e2fsck` and `fsck.fat` are used automatically for verification when present)

On macOS with Homebrew, `e2fsprogs` is keg-only under `/opt/homebrew/opt/e2fsprogs/sbin`. Prefix `PATH="/opt/homebrew/opt/e2fsprogs/sbin:$PATH"` when running `make` targets (when invoked directly, `tools/mkusb.py` searches that directory automatically).

---

## Step 1: Build the USB Image (`hobbyos-usb.img`)

### Recommended: Build via `make`

The `usb-image` target builds the kernel, IceWM desktop stack, `/INSTALL.BIN`, and `/FBCON.BIN`, then runs `tools/mkusb.py`:

```sh
# x86_64 PCs (UEFI + legacy BIOS hybrid)
make -j8 ARCH=intel usb-image

# ARM64 UEFI machines
make -j8 ARCH=arm usb-image
```

Notes:
- On macOS, run with Homebrew `e2fsprogs` on `PATH`:
  ```sh
  PATH="/opt/homebrew/opt/e2fsprogs/sbin:$PATH" make -j8 ARCH=intel usb-image
  ```
- `make usb-image` sets `DESKTOP=icewm` (the only permitted desktop in the installer) and `USB_SLIM=1` by default, keeping the full IceWM desktop stack while omitting bulky optional payloads (`TOOLS`, `SRC.TAR`, `DOOM1.WAD`, `tests`). Pass `USB_SLIM=0` to build a full-payload USB image.  Every USB image includes the required OpenSSH 10.6p2 server + client (`hobbyos-openssh`, key-only login as `hobby`; see [ssh.md](ssh.md)) and x86_64 USB images also include the required Wine 11.0 runtime at `/CP/WINE` and its launchers (see [wine.md](wine.md)).
- If you switch between `ARCH=intel` and `ARCH=arm` in the same checkout, remove stale root kernel images first so the wrong architecture is not staged:
  ```sh
  rm -f hobbyos.elf hobbyos.bin
  ```

### Custom or Dual-Arch Builds: Run `tools/mkusb.py` Directly

Once the kernels and rootfs staging directory exist (for example after building both `ARCH=intel` and `ARCH=arm`), you can invoke `tools/mkusb.py` directly—for example, to create a single dual-arch USB drive that boots both x86_64 and ARM64 machines:

```sh
python3 tools/mkusb.py --arch both \
  --x64-kernel obj/intel/hobbyos.elf \
  --arm-kernel obj/arm/hobbyos.bin \
  --out hobbyos-usb.img
```

Useful `tools/mkusb.py` options:
- `--out <path>` — output image path (default: `hobbyos-usb.img`).
- `--arch {arm,intel,both}` — target architecture or `both` for a dual-arch USB (default: `intel`).
- `--esp-mb <64..128>` — Partition 1 (FAT16 ESP) size in MiB (default: `64`).
- `--disk-mb <N>` — total image size in MiB (`0` = auto-sized with headroom).
- `--slim` — exclude bulky non-boot payloads (`TOOLS`, `SRC.TAR`, `DOOM1.WAD`, tests) while keeping IceWM and the installer.
- `--bios` / `--no-bios` — enable or disable Limine legacy BIOS stage installation (enabled automatically when an x86_64 kernel is staged).
- `--timeout <sec>` — Limine boot menu timeout in seconds (default: `5`).
- `--auto-installer [CMDLINE]` — write `/boot/INSTALL.MODE` and set `timeout: 0` for direct/unattended installer booting.
- `--dry-run` — validate inputs and print the planned GPT partition layout without writing an image.

---

## Step 2: Flash `hobbyos-usb.img` to a USB Drive

### macOS & Linux (`tools/flash_usb.sh`)

Plug in your USB drive and use `tools/flash_usb.sh`:

```sh
# 1. Preview detected external drives and the exact commands without writing anything
./tools/flash_usb.sh --dry-run --image hobbyos-usb.img

# 2. Flash interactively (lists external drives and prompts for device + confirmation)
./tools/flash_usb.sh --image hobbyos-usb.img

# Or specify the whole-disk device explicitly:
./tools/flash_usb.sh --image hobbyos-usb.img --device /dev/disk2   # macOS
./tools/flash_usb.sh --image hobbyos-usb.img --device /dev/sdb     # Linux
```

Built-in safety checks enforced by `tools/flash_usb.sh`:
- Verifies the image file exists, is at least 1 MiB, and carries a valid MBR (`0x55AA`) or GPT (`EFI PART`) boot signature.
- **macOS**: lists `diskutil list external`, refuses `/dev/disk0`, partition paths (such as `/dev/disk2s1`), and any internal/non-removable disk (`diskutil info`), unmounts the disk, writes via `/dev/rdiskN` (`dd bs=4m status=progress`), runs `sync`, and ejects via `diskutil eject`.
- **Linux**: checks `lsblk`, refuses partitions, non-removable disks (`RM != 1`), and any disk containing system mountpoints (`/`, `/boot`, `/home`, `/usr`, `/var`), unmounts partitions, writes with `dd bs=4M status=progress conv=fsync`, and runs `sync`.
- **Confirmation**: requires typing uppercase `YES` in an interactive terminal before overwriting any blocks.

### Windows

1. Download **Rufus** or **balenaEtcher**.
2. Select `hobbyos-usb.img` and your target USB flash drive.
3. In Rufus, when prompted for write mode, choose **"Write in DD Image mode"** (do **not** use ISO mode, which alters the GPT + ESP layout).
4. Flash and safely eject the drive.

---

## Step 3: Boot the USB Drive & Run the Installer

1. Insert the USB drive into the target machine and open its firmware boot menu (`F12`, `F11`, `F8`, `Esc`, or `Option` depending on the vendor).
2. Select the USB device.
3. At the 5-second Limine boot menu, choose:
   - **Install HobbyOS (Curses Wizard)** *(default)* — boots into the full-screen 8-step `ncursesw` installer inside `/FBCON.BIN`.
   - **Install HobbyOS (Serial Console)** — runs `/INSTALL.BIN` over UART/COM1 for headless systems or debugging.
   - **Try HobbyOS Live Desktop** — boots directly into the live IceWM desktop from the USB stick.

See [the USB Installer Reference](usb-installer.md) for the step-by-step installer walkthrough and supported hardware matrix.
