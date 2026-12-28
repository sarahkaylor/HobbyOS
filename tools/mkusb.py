#!/usr/bin/env python3
"""Build a bootable HobbyOS USB installer disk image (hobbyos-usb.img).

Pure userspace (no sudo or loop mounts required). Uses mkfs.fat, mtools
(mmd/mcopy), e2fsprogs (mke2fs/e2fsck), and optionally compiles the host
Limine CLI from bootloader/limine.c for legacy BIOS + UEFI hybrid booting.

Layout (Protective MBR + GPT):
  - Partition 1 (FAT16 ESP, label HOBBYUSB, 64-128 MiB):
      /EFI/BOOT/BOOTX64.EFI, /EFI/BOOT/BOOTAA64.EFI
      /boot/hobbyos.elf (x86_64) and/or /boot/hobbyos.bin (ARM64)
      /boot/limine.conf (3-entry installer/live menu, timeout: 5)
      /boot/limine-bios.sys (when BIOS boot is enabled)
      /boot/INSTALL.MODE (optional, with --auto-installer)
  - Partition 2 (ext4 live rootfs, label HOBBYUSB_ROOT):
      Full HobbyOS rootfs + /INSTALL.BIN, /sbin/hobbyos-install, /FBCON.BIN
      + /boot-assets/ (clean offline copies of kernels, EFI loaders, limine)
  - Partition 3 (optional 1 MiB BIOS Boot Partition, GUID 21686148-...):
      Receives Limine stage 2 via `limine bios-install` for legacy BIOS PCs.
"""

from __future__ import annotations

import argparse
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib

_TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)
from app_installer_stage import (  # noqa: E402
    APP_INSTALLER_FILES,
    INSTALLER_SCRIPT_NAMES,
    stage_app_scripts_and_menu,
)
from mkdisk_ext2 import normalize_image_ownership, protected_mode  # noqa: E402

SECTOR_SIZE = 512
P1_START_LBA = 2048  # 1 MiB aligned
GPT_ENTRIES = 128
GPT_ENTRY_SZ = 128
GPT_ARRAY_SECTORS = (GPT_ENTRIES * GPT_ENTRY_SZ) // SECTOR_SIZE  # 32
GPT_HEADER_SZ = 92

# Mixed-endian GPT Type GUIDs (RFC 4122 / UEFI spec)
GUID_ESP = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").bytes_le
GUID_LINUX_FS = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4").bytes_le
# BIOS Boot Partition: 21686148-6449-6E6F-744E-656564454649 ("Hah!IdontNeedEFI")
GUID_BIOS_BOOT = uuid.UUID("21686148-6449-6E6F-744E-656564454649").bytes_le

EXT4_FEATURES = (
    "filetype,extents,64bit,flex_bg,sparse_super,large_file,"
    "huge_file,dir_nlink,extra_isize,metadata_csum,has_journal,"
    "^dir_index,^orphan_file"
)
EXT4_FEATURES_NO_ORPHAN = (
    "filetype,extents,64bit,flex_bg,sparse_super,large_file,"
    "huge_file,dir_nlink,extra_isize,metadata_csum,has_journal,"
    "^dir_index"
)


def repo_root() -> str:
    return os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def find_tool(names: list[str], extra_dirs: list[str] | None = None) -> str | None:
    search_path = os.pathsep.join(
        [
            "/opt/homebrew/opt/e2fsprogs/sbin",
            "/opt/homebrew/opt/e2fsprogs/bin",
            "/opt/homebrew/opt/llvm/bin",
            os.environ.get("PATH", ""),
        ]
        + (extra_dirs or [])
        + [
            "/opt/homebrew/bin",
            "/opt/homebrew/sbin",
            "/usr/local/opt/e2fsprogs/sbin",
            "/usr/local/bin",
            "/usr/local/sbin",
            "/usr/sbin",
            "/sbin",
            "/usr/bin",
            "/bin",
        ]
    )
    for name in names:
        hit = shutil.which(name, path=search_path)
        if hit:
            return hit
    return None


def dir_tree_bytes(path: str) -> int:
    total = 0
    for root, dirs, files in os.walk(path, followlinks=False):
        total += 4096 * (len(dirs) + 1)
        for fn in files:
            fp = os.path.join(root, fn)
            try:
                st = os.lstat(fp)
                total += ((st.st_size + 4095) // 4096) * 4096 + 4096
            except OSError:
                pass
    return total


def is_exec_candidate(rel_path: str, st_mode: int) -> bool:
    if st_mode & 0o111:
        return True
    name = os.path.basename(rel_path)
    upper = name.upper()
    parts = rel_path.replace("\\", "/").split("/")
    if upper.endswith((".BIN", ".ELF", ".SO", ".SH")):
        return True
    if ".SO." in upper or ".so." in name or name.endswith(".so"):
        return True
    if name.startswith("ld-"):
        return True
    if len(parts) >= 2 and parts[-2] in ("bin", "sbin", "libexec", "BIN", "TOOLS"):
        return True
    return False


def ensure_stage_permissions(root_dir: str) -> None:
    """Ensure binaries/scripts retain execute permission (0755) for HobbyOS VFS."""
    for cur, dirs, files in os.walk(root_dir, followlinks=False):
        for d in dirs:
            dp = os.path.join(cur, d)
            if not os.path.islink(dp):
                rel_d = os.path.relpath(dp, root_dir).replace(os.sep, "/")
                pm = protected_mode(rel_d, True)
                os.chmod(dp, pm if pm is not None else 0o755)
        for fn in files:
            fp = os.path.join(cur, fn)
            if os.path.islink(fp):
                continue
            rel = os.path.relpath(fp, root_dir).replace(os.sep, "/")
            pm = protected_mode(rel)
            if pm is not None:
                os.chmod(fp, pm)
                continue
            st = os.lstat(fp)
            exec_bit = is_exec_candidate(rel, st.st_mode)
            if not exec_bit:
                try:
                    with open(fp, "rb") as f:
                        magic = f.read(4)
                    if magic == b"\x7fELF" or magic[:2] == b"#!":
                        exec_bit = True
                except OSError:
                    pass
            os.chmod(fp, 0o755 if exec_bit else 0o644)


SLIM_SKIP_DIRS = {
    "_e2r_tmp",
    "TOOLS",
    "SRC",
    "src",
    "tests",
    "third_party",
    "libreoffice",
    "GAMES",
    "TESTDIR",
}

SLIM_SKIP_FILES = {
    "BROWSER.BIN",
    "BIG.BIN",
    "DOOM1.WAD",
    "DOOM.BIN",
    "DOOML.BIN",
    "DOOM.ELF",
    "SRC.TAR",
    "BUILD_KERNEL.SH",
    "SOFFICE.BIN",
    "SWRITER.BIN",
    "SCALC.BIN",
    "SIMPRESS.BIN",
    "SDRAW.BIN",
    "SMATH.BIN",
    "SBASE.BIN",
    "NES.BIN",
    "SELFHOST.BIN",
    "DEJAVU.TTF",
    "PAROLE.BIN",
    "GTK.BIN",
    "VLC.BIN",
    "STAGE4K.BIN",
    "OOMSWAP.BIN",
    "STRESS.BIN",
    "TORTURE.BIN",
    "GFXBENCH.BIN",
    "GRAPHICS.BIN",
    "TIMEOUT.BIN",
    "SPAWN.BIN",
    "SPAWNEX.BIN",
    "PROCCHLD.BIN",
    "SUBPRB.BIN",
    "PIPEPRB.BIN",
    "MONITORT.BIN",
    "ICUSMK.BIN",
    "NETFIX.BIN",
    "EXT2ROOT.BIN",
    "POLLBRK.BIN",
    "HDYN.BIN",
    "LSDYN.BIN",
    "CATDYN.BIN",
    "MEMTEST.BIN",
    "FILEIO.BIN",
    "FORKTEST.BIN",
    "HEAPTEST.BIN",
    "SMPTEST.BIN",
    "PIPETEST.BIN",
    "NETTEST.BIN",
    "NFSTEST.BIN",
    "BLKTEST.BIN",
    "ERRTEST.BIN",
    "CXXSMOKE.BIN",
    "POLLTST.BIN",
    "SOCK2TST.BIN",
    "RANDTST.BIN",
    "DNSTST.BIN",
    "SQLTEST.BIN",
    "HOME.HTM",
    "TALL.HTM",
    "E2E.TXT",
    "DRAGME.TXT",
}

SLIM_KEEP_FILES = {
    "NES.BIN",
    "TEST.BIN",
    "CATDYN.BIN",
    "HDYN.BIN",
    "LSDYN.BIN",
    "BUILD_KERNEL.SH",
    "SELFHOST.BIN",
    "INSTALL.BIN",
    "FBCON.BIN",
    "DESKTOP.BIN",
    "CONSOLE.BIN",
    "SH.BIN",
    "SHELL.BIN",
    "LS.BIN",
    "CAT.BIN",
    "CP.BIN",
    "MV.BIN",
    "RM.BIN",
    "MKDIR.BIN",
    "TOUCH.BIN",
    "EDITOR.BIN",
    "PS.BIN",
    "FREE.BIN",
    "UPTIME.BIN",
    "KILL.BIN",
    "PING.BIN",
    "NC.BIN",
    "IFCONFIG.BIN",
    "FSCKEXT4.BIN",
    "LIBC.SO",
    "LDHOBBY.SO",
    "NANO.BIN",
    "GREP.BIN",
    "LESS.BIN",
    "HEAD.BIN",
    "TAIL.BIN",
    "SORT.BIN",
    "UNIQ.BIN",
    "WC.BIN",
    "SED.BIN",
    "FIND.BIN",
    "DIFF.BIN",
    "XSESSION.BIN",
    "XHOBBY.BIN",
    "ICEWM.BIN",
    "ICEWMBG.BIN",
    "ICEWMHNT.BIN",
    "ICESH.BIN",
    "HBHOST.BIN",
    "XCALCR.BIN",
    "XEYESR.BIN",
    "SYSMON.BIN",
}


# Files inside directories normally excluded by --slim that are owned by the
# seeded dpkg database (hobbyos-build-tools, hobbyos-games) and must survive so
# dpkg --verify stays clean on an installed system.
SLIM_KEEP_REL = {
    "TOOLS/MAKE.BIN",
    "TOOLS/MCOPY.BIN",
    "TOOLS/MDEL.BIN",
    "TOOLS/MMD.BIN",
    "TOOLS/MKFSFAT.BIN",
    "TOOLS/TAR.BIN",
    "GAMES/XNIBBLER.BIN",
}


def is_slim_excluded(rel_f: str) -> bool:
    name = os.path.basename(rel_f)
    upper = name.upper()
    if upper in SLIM_KEEP_FILES:
        return False
    if upper in SLIM_SKIP_FILES:
        return True
    if "/" not in rel_f and upper.endswith(("_T.BIN", "TEST.BIN", "TEST2.BIN", "TEST3.BIN", "TST.BIN")):
        return True
    return False


def _preserve_owner_mode(sp: str, dp: str, st: os.stat_result) -> None:
    """Copy ownership + full mode bits (setuid/setgid/sticky) as root.

    chown() clears setuid/setgid, so apply the owner first and the mode last.
    No-op for non-root callers (mkusb has always produced root-owned trees)."""
    if os.geteuid() != 0:
        return
    try:
        os.chown(dp, st.st_uid, st.st_gid, follow_symlinks=False)
    except OSError:
        return
    if not os.path.islink(dp):
        try:
            os.chmod(dp, stat.S_IMODE(st.st_mode))
        except OSError:
            pass


def copy_tree_clean(src: str, dst: str, slim: bool = False, preserve: bool = False) -> None:
    """Copy a rootfs directory tree into dst, skipping transient/boot-marker paths.

    preserve=True keeps ownership and mode bits (needed for a Debian userspace
    rootfs with setuid helpers and uid-1000 home directories) instead of the
    flatten-to-root-0755/0644 behaviour used for the native HobbyOS rootfs."""
    skip_top = {"_e2r_tmp"} | (SLIM_SKIP_DIRS if slim else set())
    skip_rel = {"boot/INSTALL.MODE", "INSTALL.MODE"}
    for cur, dirs, files in os.walk(src, followlinks=False):
        rel_cur = os.path.relpath(cur, src)
        if rel_cur == ".":
            dirs[:] = [d for d in dirs if d not in skip_top]
            dst_cur = dst
        else:
            dst_cur = os.path.join(dst, rel_cur)
        os.makedirs(dst_cur, exist_ok=True)
        if preserve and rel_cur != ".":
            try:
                _preserve_owner_mode(cur, dst_cur, os.lstat(cur))
            except OSError:
                pass
        for d in dirs:
            sp = os.path.join(cur, d)
            dp = os.path.join(dst_cur, d)
            if os.path.islink(sp):
                if os.path.lexists(dp):
                    os.unlink(dp)
                os.symlink(os.readlink(sp), dp)
                if preserve:
                    _preserve_owner_mode(sp, dp, os.lstat(sp))
        for fn in files:
            rel_f = fn if rel_cur == "." else f"{rel_cur}/{fn}".replace("\\", "/")
            if rel_f in skip_rel:
                continue
            if slim and is_slim_excluded(rel_f):
                continue
            sp = os.path.join(cur, fn)
            dp = os.path.join(dst_cur, fn)
            st = os.lstat(sp)
            if stat.S_ISLNK(st.st_mode):
                if os.path.lexists(dp):
                    os.unlink(dp)
                os.symlink(os.readlink(sp), dp)
                if preserve:
                    _preserve_owner_mode(sp, dp, st)
            elif stat.S_ISREG(st.st_mode):
                shutil.copy2(sp, dp)
                if preserve:
                    _preserve_owner_mode(sp, dp, st)
            else:
                # Skip device nodes, FIFOs, and sockets (e.g. /dev/ptmx in a
                # Debian chroot) rather than failing shutil.copy2 with ENODEV.
                continue

    if slim:
        for rel in sorted(SLIM_KEEP_REL):
            sp = os.path.join(src, *rel.split("/"))
            dp = os.path.join(dst, *rel.split("/"))
            if os.path.isfile(sp):
                os.makedirs(os.path.dirname(dp), exist_ok=True)
                if os.path.lexists(dp):
                    os.unlink(dp)
                shutil.copy2(sp, dp)


def generate_usb_limine_conf(
    primary_arch: str,
    has_x64: bool,
    has_arm: bool,
    timeout_s: int,
    auto_cmdline: str | None,
) -> str:
    """Generate a Linux-distro-style Limine boot menu for the USB installer."""
    lines = [
        f"timeout: {timeout_s}",
        "default_entry: 1",
        "",
    ]

    def add_arch_entries(arch: str, suffix: str) -> None:
        if arch == "intel":
            proto = "multiboot1"
            kpath = "boot():/boot/hobbyos.elf"
        else:
            proto = "linux"
            kpath = "boot():/boot/hobbyos.bin"

        curses_cmd = auto_cmdline if auto_cmdline else "hobbyos.installer=1"
        lines.extend([
            f"/Install HobbyOS (Curses Wizard){suffix}",
            f"protocol: {proto}",
            f"path: {kpath}",
            f"cmdline: {curses_cmd}",
            "",
            f"/Install HobbyOS (Serial Console){suffix}",
            f"protocol: {proto}",
            f"path: {kpath}",
            "cmdline: hobbyos.installer=1 hobbyos.console=serial",
            "",
            f"/Try HobbyOS Live Desktop{suffix}",
            f"protocol: {proto}",
            f"path: {kpath}",
            "",
        ])

    order: list[tuple[str, str]] = []
    if primary_arch == "arm":
        if has_arm:
            order.append(("arm", " [ARM64]" if has_x64 else ""))
        if has_x64:
            order.append(("intel", " [x86_64]" if has_arm else ""))
    else:
        if has_x64:
            order.append(("intel", " [x86_64]" if has_arm else ""))
        if has_arm:
            order.append(("arm", " [ARM64]" if has_x64 else ""))

    for arch_id, suffix in order:
        add_arch_entries(arch_id, suffix)

    return "\n".join(lines)


def generate_installed_limine_conf(arch: str) -> str:
    """Generate clean installed /boot/limine.conf template (no installer flags)."""
    if arch == "arm":
        return (
            "timeout: 0\n"
            "default_entry: 1\n\n"
            "/HobbyOS (ARM AArch64)\n"
            "protocol: linux\n"
            "path: boot():/boot/hobbyos.bin\n"
        )
    return (
        "timeout: 0\n"
        "default_entry: 1\n\n"
        "/HobbyOS (Intel x86_64)\n"
        "protocol: multiboot1\n"
        "path: boot():/boot/hobbyos.elf\n"
    )


def populate_fat16_esp(
    esp_img: str,
    esp_sectors: int,
    esp_dir: str,
    mkfs_fat: str,
    mmd: str,
    mcopy: str,
    fsck_fat: str | None,
) -> None:
    with open(esp_img, "wb") as f:
        f.truncate(esp_sectors * SECTOR_SIZE)

    subprocess.run(
        [mkfs_fat, "-F", "16", "-R", "8", "-n", "HOBBYUSB", esp_img],
        check=True,
        stdout=subprocess.DEVNULL,
    )

    env = os.environ.copy()
    env["MTOOLS_SKIP_CHECK"] = "1"

    rel_dirs: list[str] = []
    rel_files: list[tuple[str, str]] = []
    for cur, dirs, files in os.walk(esp_dir):
        dirs.sort()
        files.sort()
        rel_cur = os.path.relpath(cur, esp_dir)
        if rel_cur != ".":
            rel_dirs.append(rel_cur.replace("\\", "/"))
        for fn in files:
            fp = os.path.join(cur, fn)
            rel_f = fn if rel_cur == "." else f"{rel_cur}/{fn}".replace("\\", "/")
            rel_files.append((fp, rel_f))

    for d in rel_dirs:
        subprocess.run(
            [mmd, "-D", "s", "-i", esp_img, f"::/{d}"],
            check=True,
            env=env,
            stdout=subprocess.DEVNULL,
        )

    for src_fp, rel_f in rel_files:
        subprocess.run(
            [mcopy, "-o", "-i", esp_img, src_fp, f"::/{rel_f}"],
            check=True,
            env=env,
            stdout=subprocess.DEVNULL,
        )

    if fsck_fat:
        subprocess.run(
            [fsck_fat, "-n", esp_img],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )


def populate_ext4_root(
    p2_img: str,
    p2_sectors: int,
    root_dir: str,
    mke2fs: str,
    e2fsck: str | None,
    preserve: bool = False,
) -> None:
    p2_blocks = p2_sectors // 8  # 4096-byte blocks
    with open(p2_img, "wb") as f:
        f.truncate(p2_blocks * 4096)

    if not preserve:
        ensure_stage_permissions(root_dir)

    cmd = [
        mke2fs,
        "-t",
        "ext4",
        "-b",
        "4096",
        "-I",
        "256",
        "-O",
        EXT4_FEATURES,
        "-m",
        "0",
        "-L",
        "HOBBYUSB_ROOT",
        "-F",
        "-q",
        "-d",
        root_dir,
        p2_img,
        str(p2_blocks),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        if "orphan_file" in (res.stderr or ""):
            cmd[cmd.index(EXT4_FEATURES)] = EXT4_FEATURES_NO_ORPHAN
            subprocess.run(cmd, check=True)
        else:
            if res.stdout:
                sys.stdout.write(res.stdout)
            if res.stderr:
                sys.stderr.write(res.stderr)
            raise subprocess.CalledProcessError(res.returncode, cmd)

    if not preserve:
        normalize_image_ownership(p2_img, root_dir)

    if e2fsck:
        subprocess.run([e2fsck, "-fn", p2_img], check=True, stdout=subprocess.DEVNULL)


def make_gpt_header(
    my_lba: int,
    alt_lba: int,
    first_usable: int,
    last_usable: int,
    disk_guid: bytes,
    part_entry_lba: int,
    array_crc: int,
) -> bytes:
    hdr = bytearray(SECTOR_SIZE)
    hdr[0:8] = b"EFI PART"
    struct.pack_into("<IIII", hdr, 8, 0x00010000, GPT_HEADER_SZ, 0, 0)
    struct.pack_into("<QQQQ", hdr, 24, my_lba, alt_lba, first_usable, last_usable)
    hdr[56:72] = disk_guid
    struct.pack_into("<QIII", hdr, 72, part_entry_lba, GPT_ENTRIES, GPT_ENTRY_SZ, array_crc)
    crc = zlib.crc32(hdr[:GPT_HEADER_SZ]) & 0xFFFFFFFF
    struct.pack_into("<I", hdr, 16, crc)
    return bytes(hdr)


def make_gpt_entries(
    p1_end_lba: int,
    p2_start_lba: int,
    p2_end_lba: int,
    p3_range: tuple[int, int] | None,
) -> bytes:
    ents = bytearray(GPT_ENTRIES * GPT_ENTRY_SZ)
    ns = uuid.UUID("6ba7b810-9dad-11d1-80b4-00c04fd430c8")

    # Entry 0: FAT16 ESP (HOBBYUSB)
    ents[0:16] = GUID_ESP
    ents[16:32] = uuid.uuid5(ns, "hobbyusb-esp-part").bytes_le
    struct.pack_into("<QQQ", ents, 32, P1_START_LBA, p1_end_lba, 0)
    name0 = "HOBBYUSB".encode("utf-16-le")[:72]
    ents[56 : 56 + len(name0)] = name0

    # Entry 1: ext4 live rootfs (HOBBYUSB_ROOT)
    off1 = GPT_ENTRY_SZ
    ents[off1 : off1 + 16] = GUID_LINUX_FS
    ents[off1 + 16 : off1 + 32] = uuid.uuid5(ns, "hobbyusb-ext4-root").bytes_le
    struct.pack_into("<QQQ", ents, off1 + 32, p2_start_lba, p2_end_lba, 0)
    name1 = "HOBBYUSB_ROOT".encode("utf-16-le")[:72]
    ents[off1 + 56 : off1 + 56 + len(name1)] = name1

    # Entry 2 (optional): BIOS Boot Partition for Limine BIOS stage 2
    if p3_range is not None:
        p3_start, p3_end = p3_range
        off2 = 2 * GPT_ENTRY_SZ
        ents[off2 : off2 + 16] = GUID_BIOS_BOOT
        ents[off2 + 16 : off2 + 32] = uuid.uuid5(ns, "hobbyusb-bios-boot").bytes_le
        # Legacy BIOS bootable attribute bit 2 is optional; keep 0
        struct.pack_into("<QQQ", ents, off2 + 32, p3_start, p3_end, 0)
        name2 = "BIOS Boot Partition".encode("utf-16-le")[:72]
        ents[off2 + 56 : off2 + 56 + len(name2)] = name2

    return bytes(ents)


def make_protective_mbr(total_sectors: int) -> bytes:
    mbr = bytearray(SECTOR_SIZE)
    lba_len = min(total_sectors - 1, 0xFFFFFFFF)
    mbr[446 + 0] = 0x00
    mbr[446 + 1 : 446 + 4] = bytes([0x00, 0x02, 0x00])
    mbr[446 + 4] = 0xEE
    mbr[446 + 5 : 446 + 8] = bytes([0xFF, 0xFF, 0xFF])
    struct.pack_into("<II", mbr, 446 + 8, 1, lba_len)
    mbr[510] = 0x55
    mbr[511] = 0xAA
    return bytes(mbr)


def copy_image_into(dst_f, src_path: str, offset_bytes: int) -> None:
    dst_f.seek(offset_bytes)
    with open(src_path, "rb") as sf:
        while True:
            chunk = sf.read(4 * 1024 * 1024)
            if not chunk:
                break
            dst_f.write(chunk)


def resolve_host_limine(root: str, quiet: bool) -> str | None:
    """Return path to host `limine` CLI binary, compiling bootloader/limine.c if needed."""
    cached = os.path.join(root, "obj", "host", "limine")
    limine_c = os.path.join(root, "bootloader", "limine.c")
    if not os.path.isfile(limine_c):
        return None
    if os.path.isfile(cached) and os.access(cached, os.X_OK):
        if os.path.getmtime(cached) >= os.path.getmtime(limine_c):
            return cached

    host_cc_sh = os.path.join(root, "tools", "host", "host-cc.sh")
    cc = host_cc_sh if os.path.isfile(host_cc_sh) and os.access(host_cc_sh, os.X_OK) else find_tool(["cc", "clang", "gcc"])
    if not cc:
        return None

    os.makedirs(os.path.dirname(cached), exist_ok=True)
    res = subprocess.run(
        [cc, "-O2", "-std=c99", limine_c, "-o", cached],
        capture_output=True,
        text=True,
    )
    if res.returncode != 0:
        if not quiet:
            print(f"[mkusb] warning: failed to build host limine tool (BIOS boot skipped): {res.stderr.strip()}", file=sys.stderr)
        return None
    return cached


def prepare_x64_boot_elf(kernel_elf: str, dst_elf: str, objcopy: str | None) -> None:
    """Strip DWARF debug info so Limine multiboot1 loader never exhausts section slots."""
    if objcopy:
        res = subprocess.run([objcopy, "--strip-debug", kernel_elf, dst_elf], capture_output=True)
        if res.returncode == 0 and os.path.isfile(dst_elf):
            return
    shutil.copy2(kernel_elf, dst_elf)


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(
        description="Create a bootable GPT FAT16-ESP + ext4-live-rootfs USB image (hobbyos-usb.img)"
    )
    ap.add_argument("--out", default="hobbyos-usb.img", help="Output USB image path (default: hobbyos-usb.img)")
    ap.add_argument(
        "--arch",
        choices=["arm", "intel", "both"],
        default="intel",
        help="Primary target architecture or 'both' for dual-arch USB (default: intel)",
    )
    ap.add_argument("--root-dir", default=None, help="Staging dir for live rootfs (e.g., obj/intel/rootfs_stage)")
    ap.add_argument("--x64-kernel", default=None, help="Path to x86_64 kernel ELF (hobbyos.elf)")
    ap.add_argument("--arm-kernel", default=None, help="Path to ARM64 kernel flat binary (hobbyos.bin) or ELF")
    ap.add_argument("--install-bin", default=None, help="Path to INSTALL.BIN binary")
    ap.add_argument("--fbcon-bin", default=None, help="Path to FBCON.BIN binary")
    ap.add_argument(
        "--esp-mb",
        type=int,
        default=64,
        help="Partition 1 (FAT16 ESP) size in MiB (64..128, default: 64)",
    )
    ap.add_argument(
        "--disk-mb",
        type=int,
        default=0,
        help="Total USB image size in MiB (0 = auto-sized with headroom)",
    )
    ap.add_argument(
        "--timeout",
        type=int,
        default=None,
        help="Limine boot menu timeout in seconds (default: 5, or 0 with --auto-installer)",
    )
    ap.add_argument(
        "--auto-installer",
        nargs="?",
        const="hobbyos.installer=1",
        default=None,
        metavar="CMDLINE",
        help="Write /boot/INSTALL.MODE (with optional cmdline args) for direct-to-installer boot",
    )
    ap.add_argument(
        "--bios",
        dest="bios",
        action="store_true",
        default=None,
        help="Enable Limine legacy BIOS boot stage installation (default: auto when x86_64 kernel present)",
    )
    ap.add_argument(
        "--no-bios",
        dest="bios",
        action="store_false",
        help="Skip Limine legacy BIOS boot installation (UEFI-only GPT)",
    )
    ap.add_argument(
        "--slim",
        action="store_true",
        help="Exclude bulky non-boot payloads (TOOLS, BROWSER.BIN, SRC.TAR, DOOM1.WAD, tests) for fast USB/E2E images",
    )
    ap.add_argument(
        "--preserve-rootfs",
        action="store_true",
        help="Keep file ownership and full mode bits (setuid/setgid/sticky) from --root-dir (for a Debian userspace rootfs)",
    )
    ap.add_argument("--dry-run", action="store_true", help="Validate inputs and print planned layout without writing")
    ap.add_argument("--quiet", action="store_true", help="Suppress summary output")
    return ap.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    root = repo_root()

    if args.esp_mb < 64 or args.esp_mb > 128:
        print(f"mkusb.py: --esp-mb must be between 64 and 128, got {args.esp_mb}", file=sys.stderr)
        return 1

    mkfs_fat = find_tool(["mkfs.fat", "mkdosfs"])
    mmd = find_tool(["mmd"])
    mcopy = find_tool(["mcopy"])
    mke2fs = find_tool(["mke2fs", "mkfs.ext4"])
    e2fsck = find_tool(["e2fsck", "fsck.ext4"])
    fsck_fat = find_tool(["fsck.fat", "dosfsck"])
    objcopy = find_tool(["llvm-objcopy", "objcopy"])

    missing = []
    for tool_name, hit in [("mkfs.fat", mkfs_fat), ("mmd", mmd), ("mcopy", mcopy), ("mke2fs", mke2fs)]:
        if not hit:
            missing.append(tool_name)
    if missing:
        print(f"mkusb.py: missing required host tools: {', '.join(missing)}", file=sys.stderr)
        return 1

    boot_x64_efi = os.path.join(root, "bootloader", "BOOTX64.EFI")
    boot_aa64_efi = os.path.join(root, "bootloader", "BOOTAA64.EFI")
    bios_sys = os.path.join(root, "bootloader", "limine-bios.sys")

    if not os.path.isfile(boot_x64_efi) and not os.path.isfile(boot_aa64_efi):
        print("mkusb.py: missing bootloader/BOOTX64.EFI and bootloader/BOOTAA64.EFI", file=sys.stderr)
        return 1

    # Auto-detect kernels and installer binaries if not explicitly passed
    x64_kernel = args.x64_kernel
    if x64_kernel is None and args.arch in ("intel", "both"):
        for cand in [os.path.join(root, "obj", "intel", "hobbyos.elf"), os.path.join(root, "hobbyos.elf")]:
            if os.path.isfile(cand):
                x64_kernel = cand
                break

    arm_kernel = args.arm_kernel
    if arm_kernel is None and args.arch in ("arm", "both"):
        for cand in [
            os.path.join(root, "obj", "arm", "hobbyos.bin"),
            os.path.join(root, "hobbyos.bin"),
            os.path.join(root, "obj", "arm", "hobbyos.elf"),
        ]:
            if os.path.isfile(cand):
                arm_kernel = cand
                break

    for label, path in [("x86_64 kernel", x64_kernel), ("ARM64 kernel", arm_kernel)]:
        if path is not None and not os.path.isfile(path):
            print(f"mkusb.py: {label} not found: {path}", file=sys.stderr)
            return 1

    if args.root_dir is not None and not os.path.isdir(args.root_dir):
        print(f"mkusb.py: --root-dir does not exist: {args.root_dir}", file=sys.stderr)
        return 1

    install_bin = args.install_bin
    if install_bin is None:
        arch_hint = "arm" if args.arch == "arm" else "intel"
        for cand in [
            os.path.join(root, "obj", arch_hint, "install.bin"),
            os.path.join(root, "obj", "intel", "install.bin"),
            os.path.join(root, "obj", "arm", "install.bin"),
        ]:
            if os.path.isfile(cand):
                install_bin = cand
                break
    elif not os.path.isfile(install_bin):
        print(f"mkusb.py: --install-bin not found: {install_bin}", file=sys.stderr)
        return 1

    fbcon_bin = args.fbcon_bin
    if fbcon_bin is None:
        arch_hint = "arm" if args.arch == "arm" else "intel"
        for cand in [
            os.path.join(root, "obj", arch_hint, "fbcon.bin"),
            os.path.join(root, "obj", "intel", "fbcon.bin"),
            os.path.join(root, "obj", "arm", "fbcon.bin"),
        ]:
            if os.path.isfile(cand):
                fbcon_bin = cand
                break
    elif not os.path.isfile(fbcon_bin):
        print(f"mkusb.py: --fbcon-bin not found: {fbcon_bin}", file=sys.stderr)
        return 1

    has_x64 = x64_kernel is not None
    has_arm = arm_kernel is not None
    if not has_x64 and not has_arm:
        print(
            "mkusb.py: no kernel found (pass --x64-kernel and/or --arm-kernel, or build with make first)",
            file=sys.stderr,
        )
        return 1

    enable_bios = bool(has_x64 and os.path.isfile(bios_sys)) if args.bios is None else args.bios
    if enable_bios and not os.path.isfile(bios_sys):
        print("mkusb.py: --bios requested but bootloader/limine-bios.sys is missing", file=sys.stderr)
        return 1

    limine_bin = resolve_host_limine(root, args.quiet) if (enable_bios and not args.dry_run) else None
    if enable_bios and not args.dry_run and not limine_bin:
        enable_bios = False

    timeout_s = args.timeout if args.timeout is not None else (0 if args.auto_installer else 5)
    p1_sectors = args.esp_mb * 1024 * 1024 // SECTOR_SIZE
    p1_end_lba = P1_START_LBA + p1_sectors - 1
    p2_start_lba = p1_end_lba + 1  # 1 MiB aligned (2048 + N * 2048)

    # Estimate Partition 2 content bytes before creating staging temp dir
    if args.root_dir and not args.slim:
        est_bytes = dir_tree_bytes(args.root_dir)
    elif args.root_dir and args.slim:
        est_bytes = 24 * 1024 * 1024
    else:
        est_bytes = 4 * 1024 * 1024
    for extra in (x64_kernel, arm_kernel, install_bin, fbcon_bin, boot_x64_efi, boot_aa64_efi):
        if extra and os.path.isfile(extra):
            est_bytes += os.path.getsize(extra) * 2
    est_bytes += 16 * 1024 * 1024  # overhead for /boot-assets, journal, metadata
    bios_mb = 1 if enable_bios else 0
    min_mb = max(args.esp_mb + 64 + bios_mb, ((est_bytes * 140) // 100 // (1024 * 1024)) + args.esp_mb + 32 + bios_mb)
    disk_mb = max(args.disk_mb, min_mb, 160)

    total_sectors = (disk_mb * 1024 * 1024) // SECTOR_SIZE
    backup_array_lba = total_sectors - (GPT_ARRAY_SECTORS + 1)
    backup_hdr_lba = total_sectors - 1
    p3_sectors = 2048 if enable_bios else 0  # 1 MiB BIOS boot partition
    max_p2_sectors = backup_array_lba - p2_start_lba - p3_sectors
    p2_sectors = (max_p2_sectors // 8) * 8
    if p2_sectors < 16384:
        print("mkusb.py: Partition 2 too small (increase --disk-mb)", file=sys.stderr)
        return 1
    p2_end_lba = p2_start_lba + p2_sectors - 1
    p3_range: tuple[int, int] | None = None
    if enable_bios:
        p3_start = p2_end_lba + 1
        p3_end = p3_start + p3_sectors - 1
        p3_range = (p3_start, p3_end)

    if args.dry_run:
        print(f"[mkusb --dry-run] out={args.out} arch={args.arch} disk_mb={disk_mb}")
        print(f"  p1 ESP FAT16 (HOBBYUSB):      LBA {P1_START_LBA}..{p1_end_lba} ({args.esp_mb} MiB)")
        print(f"  p2 ext4 root (HOBBYUSB_ROOT): LBA {p2_start_lba}..{p2_end_lba} ({(p2_sectors * 512) // (1024 * 1024)} MiB)")
        if p3_range:
            print(f"  p3 BIOS Boot (Limine):        LBA {p3_range[0]}..{p3_range[1]} (1 MiB)")
        print(f"  x86_64 kernel: {x64_kernel or 'none'}")
        print(f"  ARM64 kernel:  {arm_kernel or 'none'}")
        print(f"  INSTALL.BIN:   {install_bin or 'not staged (missing)'}")
        print(f"  FBCON.BIN:     {fbcon_bin or 'not staged (missing)'}")
        print(f"  auto-install:  {args.auto_installer or 'disabled'}")
        print(f"  BIOS Limine:   {'enabled' if enable_bios else 'disabled'}")
        print(f"  tools: mkfs.fat={mkfs_fat} mke2fs={mke2fs} e2fsck={e2fsck or 'none'} fsck.fat={fsck_fat or 'none'}")
        return 0

    with tempfile.TemporaryDirectory(prefix="mkusb_") as tmpdir:
        esp_dir = os.path.join(tmpdir, "esp")
        root_dir = os.path.join(tmpdir, "root")
        os.makedirs(os.path.join(esp_dir, "EFI", "BOOT"), exist_ok=True)
        os.makedirs(os.path.join(esp_dir, "boot"), exist_ok=True)
        os.makedirs(root_dir, exist_ok=True)

        # Populate ESP staging directory
        if os.path.isfile(boot_x64_efi):
            shutil.copy2(boot_x64_efi, os.path.join(esp_dir, "EFI", "BOOT", "BOOTX64.EFI"))
        if os.path.isfile(boot_aa64_efi):
            shutil.copy2(boot_aa64_efi, os.path.join(esp_dir, "EFI", "BOOT", "BOOTAA64.EFI"))

        esp_x64_elf = os.path.join(esp_dir, "boot", "hobbyos.elf")
        esp_arm_bin = os.path.join(esp_dir, "boot", "hobbyos.bin")

        if x64_kernel:
            prepare_x64_boot_elf(x64_kernel, esp_x64_elf, objcopy)
        if arm_kernel:
            # Check if ARM kernel is ELF and needs objcopy -O binary
            with open(arm_kernel, "rb") as kf:
                magic = kf.read(4)
            if magic == b"\x7fELF" and objcopy:
                subprocess.run([objcopy, "-O", "binary", arm_kernel, esp_arm_bin], check=True)
            else:
                shutil.copy2(arm_kernel, esp_arm_bin)

        if enable_bios and os.path.isfile(bios_sys):
            shutil.copy2(bios_sys, os.path.join(esp_dir, "boot", "limine-bios.sys"))

        limine_cfg = generate_usb_limine_conf(
            args.arch, has_x64, has_arm, timeout_s, args.auto_installer
        )
        with open(os.path.join(esp_dir, "boot", "limine.conf"), "w", encoding="utf-8") as cf:
            cf.write(limine_cfg)

        if args.auto_installer is not None:
            mode_content = args.auto_installer.strip() + "\n"
            with open(os.path.join(esp_dir, "boot", "INSTALL.MODE"), "w", encoding="utf-8") as imf:
                imf.write(mode_content)
            # ESP is mounted at /boot in VFS, so ::/INSTALL.MODE resolves as /boot/INSTALL.MODE
            with open(os.path.join(esp_dir, "INSTALL.MODE"), "w", encoding="utf-8") as imf2:
                imf2.write(mode_content)

        # Populate live rootfs staging directory
        if args.root_dir:
            copy_tree_clean(args.root_dir, root_dir, slim=args.slim, preserve=args.preserve_rootfs)
        for d in ("bin", "sbin", "etc", "boot", "dev", "proc", "tmp", "mnt", "home", "TERMINFO/h"):
            os.makedirs(os.path.join(root_dir, d), exist_ok=True)

        # Chrome/Steam installer scripts + IceWM Start-menu launchers are part
        # of the USB installer rootfs (and therefore of every installed system).
        staged_apps = stage_app_scripts_and_menu(root_dir)
        if not args.quiet:
            print(f"[mkusb] staged Chrome/Steam installer scripts + IceWM entries ({staged_apps} files)")

        if install_bin:
            shutil.copy2(install_bin, os.path.join(root_dir, "INSTALL.BIN"))
            shutil.copy2(install_bin, os.path.join(root_dir, "sbin", "hobbyos-install"))
        if fbcon_bin:
            shutil.copy2(fbcon_bin, os.path.join(root_dir, "FBCON.BIN"))

        # Ensure hbterm and hbterm-color terminfo entries are available for curses wizard
        hbterm_dst = os.path.join(root_dir, "TERMINFO", "h", "hbterm")
        if not os.path.isfile(hbterm_dst):
            for arch_dir in ("arm", "intel"):
                cand = os.path.join(root, "third_party", "x11", "build", arch_dir, "disk", "TERMINFO", "h", "hbterm")
                if os.path.isfile(cand):
                    shutil.copy2(cand, hbterm_dst)
                    break

        hbterm_color_dst = os.path.join(root_dir, "TERMINFO", "h", "hbterm-color")
        if not os.path.isfile(hbterm_color_dst):
            tic = find_tool(["tic"])
            if tic:
                ti_src = os.path.join(tmpdir, "hbterm-color.ti")
                ti_out = os.path.join(tmpdir, "terminfo-out")
                os.makedirs(ti_out, exist_ok=True)
                with open(ti_src, "w", encoding="utf-8") as tf:
                    tf.write(
                        "hbterm-color|HobbyOS color framebuffer terminal,\n"
                        "\tam, msgr, xenl, xon,\n"
                        "\tcols#80, it#8, lines#24, vt#3,\n"
                        "\tcolors#8, pairs#64,\n"
                        "\tbel=^G, bold=\\E[1m, civis=\\E[?25l, clear=\\E[H\\E[2J,\n"
                        "\tcnorm=\\E[?25h, cr=^M, cub1=^H, cud1=^J, cuf1=\\E[C,\n"
                        "\tcup=\\E[%i%p1%d;%p2%dH, cuu1=\\E[A, ed=\\E[J, el=\\E[K,\n"
                        "\tel1=\\E[1K, home=\\E[H, ind=^J, kbs=^H, kcbt=\\E[Z, kcub1=\\EOD,\n"
                        "\tkcud1=\\EOB, kcuf1=\\EOC, kcuu1=\\EOA, kdch1=\\E[3~, kend=\\E[F,\n"
                        "\tkf1=\\E[11~, kf10=\\E[21~, kf11=\\E[23~, kf12=\\E[24~,\n"
                        "\tkf2=\\E[12~, kf3=\\E[13~, kf4=\\E[14~, kf5=\\E[15~, kf6=\\E[17~,\n"
                        "\tkf7=\\E[18~, kf8=\\E[19~, kf9=\\E[20~, khome=\\E[H,\n"
                        "\tkich1=\\E[2~, knp=\\E[6~, kpp=\\E[5~, op=\\E[39;49m, rev=\\E[7m,\n"
                        "\trmacs=\\E(B, rmkx=\\E[?1l\\E>, rmso=\\E[0m, rmul=\\E[0m,\n"
                        "\tsetab=\\E[4%p1%dm, setaf=\\E[3%p1%dm, sgr0=\\E[0m,\n"
                        "\tsmacs=\\E(0, smkx=\\E[?1h\\E=, smso=\\E[7m, smul=\\E[4m,\n"
                        "\tacsc=``aaffggiijjkkllmmnnooppqqrrssttuuvvwwxxyyzz{{||}}~~,\n"
                    )
                tic_res = subprocess.run([tic, "-x", "-o", ti_out, ti_src], capture_output=True, text=True)
                if tic_res.returncode == 0:
                    for sub in ("h", "68"):
                        c_path = os.path.join(ti_out, sub, "hbterm-color")
                        if os.path.isfile(c_path):
                            shutil.copy2(c_path, hbterm_color_dst)
                            break

        # Populate /boot-assets/ so the offline installer works with zero network
        ba_dir = os.path.join(root_dir, "boot-assets")
        os.makedirs(os.path.join(ba_dir, "EFI", "BOOT"), exist_ok=True)
        os.makedirs(os.path.join(ba_dir, "boot"), exist_ok=True)

        if os.path.isfile(boot_x64_efi):
            shutil.copy2(boot_x64_efi, os.path.join(ba_dir, "BOOTX64.EFI"))
            shutil.copy2(boot_x64_efi, os.path.join(ba_dir, "EFI", "BOOT", "BOOTX64.EFI"))
        if os.path.isfile(boot_aa64_efi):
            shutil.copy2(boot_aa64_efi, os.path.join(ba_dir, "BOOTAA64.EFI"))
            shutil.copy2(boot_aa64_efi, os.path.join(ba_dir, "EFI", "BOOT", "BOOTAA64.EFI"))
        if x64_kernel and os.path.isfile(esp_x64_elf):
            shutil.copy2(esp_x64_elf, os.path.join(ba_dir, "hobbyos.elf"))
            shutil.copy2(esp_x64_elf, os.path.join(ba_dir, "boot", "hobbyos.elf"))
        if arm_kernel and os.path.isfile(esp_arm_bin):
            shutil.copy2(esp_arm_bin, os.path.join(ba_dir, "hobbyos.bin"))
            shutil.copy2(esp_arm_bin, os.path.join(ba_dir, "boot", "hobbyos.bin"))
        if os.path.isfile(bios_sys):
            shutil.copy2(bios_sys, os.path.join(ba_dir, "limine-bios.sys"))
            shutil.copy2(bios_sys, os.path.join(ba_dir, "boot", "limine-bios.sys"))

        inst_arch = "arm" if (args.arch == "arm" or (has_arm and not has_x64)) else "intel"
        clean_limine = generate_installed_limine_conf(inst_arch)
        with open(os.path.join(ba_dir, "limine.conf"), "w", encoding="utf-8") as lf:
            lf.write(clean_limine)
        with open(os.path.join(ba_dir, "boot", "limine.conf"), "w", encoding="utf-8") as lf:
            lf.write(clean_limine)
        if has_x64:
            with open(os.path.join(ba_dir, "limine-x64.conf"), "w", encoding="utf-8") as lf:
                lf.write(generate_installed_limine_conf("intel"))
        if has_arm:
            with open(os.path.join(ba_dir, "limine-arm.conf"), "w", encoding="utf-8") as lf:
                lf.write(generate_installed_limine_conf("arm"))

        # Recompute disk size if staged rootfs grew beyond initial estimate
        actual_bytes = dir_tree_bytes(root_dir)
        req_mb = ((actual_bytes * 135) // 100 // (1024 * 1024)) + args.esp_mb + 32 + bios_mb
        if req_mb > disk_mb:
            disk_mb = req_mb
            total_sectors = (disk_mb * 1024 * 1024) // SECTOR_SIZE
            backup_array_lba = total_sectors - (GPT_ARRAY_SECTORS + 1)
            backup_hdr_lba = total_sectors - 1
            max_p2_sectors = backup_array_lba - p2_start_lba - p3_sectors
            p2_sectors = (max_p2_sectors // 8) * 8
            p2_end_lba = p2_start_lba + p2_sectors - 1
            if enable_bios:
                p3_start = p2_end_lba + 1
                p3_range = (p3_start, p3_start + p3_sectors - 1)

        esp_img = os.path.join(tmpdir, "esp.img")
        p2_img = os.path.join(tmpdir, "root.ext4")
        populate_fat16_esp(esp_img, p1_sectors, esp_dir, mkfs_fat, mmd, mcopy, fsck_fat)
        populate_ext4_root(p2_img, p2_sectors, root_dir, mke2fs, e2fsck, preserve=args.preserve_rootfs)

        ents = make_gpt_entries(p1_end_lba, p2_start_lba, p2_end_lba, p3_range)
        array_crc = zlib.crc32(ents) & 0xFFFFFFFF
        ns = uuid.UUID("6ba7b810-9dad-11d1-80b4-00c04fd430c8")
        disk_guid = uuid.uuid5(ns, "hobbyos-usb-gpt-disk").bytes_le

        first_usable = 34
        last_usable = backup_array_lba - 1
        pri_hdr = make_gpt_header(1, backup_hdr_lba, first_usable, last_usable, disk_guid, 2, array_crc)
        bak_hdr = make_gpt_header(backup_hdr_lba, 1, first_usable, last_usable, disk_guid, backup_array_lba, array_crc)
        pmbr = make_protective_mbr(total_sectors)

        out_dir = os.path.dirname(os.path.abspath(args.out))
        if out_dir:
            os.makedirs(out_dir, exist_ok=True)
        out_tmp = args.out + ".tmp"
        with open(out_tmp, "wb") as df:
            df.truncate(total_sectors * SECTOR_SIZE)
            df.seek(0)
            df.write(pmbr)
            df.write(pri_hdr)
            df.write(ents)

            copy_image_into(df, esp_img, P1_START_LBA * SECTOR_SIZE)
            copy_image_into(df, p2_img, p2_start_lba * SECTOR_SIZE)

            df.seek(backup_array_lba * SECTOR_SIZE)
            df.write(ents)
            df.write(bak_hdr)

        if enable_bios and limine_bin and p3_range is not None:
            cmd = [
                limine_bin,
                "bios-install",
                "--no-gpt-to-mbr-isohybrid-conversion",
                "--quiet",
                out_tmp,
                "3",
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            if res.returncode != 0:
                print(
                    f"mkusb.py: warning: limine bios-install failed ({res.stderr.strip()}); continuing UEFI-only",
                    file=sys.stderr,
                )
                enable_bios = False

        os.replace(out_tmp, args.out)

    if not args.quiet:
        e2_note = "e2fsck -fn OK" if e2fsck else "e2fsck not found (skipped)"
        bios_note = " + BIOS Limine (p3)" if enable_bios else ""
        auto_note = f" [INSTALL.MODE: {args.auto_installer}]" if args.auto_installer else ""
        print(
            f"[mkusb] {args.out}: {disk_mb} MiB GPT USB image "
            f"(p1 ESP HOBBYUSB {P1_START_LBA}..{p1_end_lba}, "
            f"p2 ext4 HOBBYUSB_ROOT {p2_start_lba}..{p2_end_lba}{bios_note}, {e2_note}){auto_note}"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
