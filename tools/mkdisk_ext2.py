#!/usr/bin/env python3
"""Build a GPT + protective-MBR disk image with:
  - Partition 1: sectors 2048..133119 (64 MiB FAT16 EFI System Partition)
  - Partition 2: sectors 133120..end   (ext4 or ext2 root filesystem, 4 KiB blocks)

Pure userspace: uses mkfs.fat, mtools (mmd/mcopy), and e2fsprogs (mke2fs/e2fsck).
No sudo or loop mounts required.
"""

from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib

_TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)
from app_installer_stage import stage_app_scripts_and_menu  # noqa: E402

SECTOR_SIZE = 512
P1_START_LBA = 2048
P1_SECTORS = 131072  # 64 MiB
P1_END_LBA = P1_START_LBA + P1_SECTORS - 1  # 133119
P2_START_LBA = 133120  # 65 MiB (1 MiB aligned + 64 MiB)
GPT_ENTRIES = 128
GPT_ENTRY_SZ = 128
GPT_ARRAY_SECTORS = (GPT_ENTRIES * GPT_ENTRY_SZ) // SECTOR_SIZE  # 32 sectors
GPT_HEADER_SZ = 92

# Mixed-endian GPT Type GUIDs (RFC 4122 / UEFI spec)
# ESP: C12A7328-F81F-11D2-BA4B-00A0C93EC93B
GUID_ESP = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").bytes_le
# Linux filesystem data: 0FC63DAF-8483-4772-8E79-3D69D8477DE4
GUID_LINUX_FS = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4").bytes_le
# Linux swap: 0657FD6D-A4AB-43C4-84E5-0933C84B4F4F
GUID_LINUX_SWAP = uuid.UUID("0657FD6D-A4AB-43C4-84E5-0933C84B4F4F").bytes_le


def find_tool(names: list[str], extra_dirs: list[str]) -> str | None:
    search_path = os.pathsep.join(
        # Homebrew's keg-only e2fsprogs first: the Android SDK's mke2fs is
        # older than any e2fsck that understands metadata_csum images.
        ["/opt/homebrew/opt/e2fsprogs/sbin",
         "/opt/homebrew/opt/e2fsprogs/bin"]
        + [os.environ.get("PATH", "")]
        + extra_dirs
        + [
            "/opt/homebrew/bin",
            "/opt/homebrew/sbin",
            "/usr/local/bin",
            "/usr/local/sbin",
            "/usr/sbin",
            "/sbin",
            "/usr/bin",
            "/bin",
            os.path.expanduser("~/Library/Android/sdk/platform-tools"),
            os.path.expanduser("~/Library/Android/sdk/emulator/bin64"),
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
    # Extensionless ELF or script check (peek magic)
    return False


def protected_mode(rel_path: str, is_dir: bool = False) -> int | None:
    """Restrictive mode to enforce for secret/SSH paths (None = ordinary)."""
    rel = rel_path.replace(os.sep, "/")
    if rel in ("etc/shadow", "etc/gshadow"):
        return 0o640
    if rel.startswith("etc/ssh/") and os.path.basename(rel).endswith("_key"):
        return 0o600
    if rel == "home/hobby/.ssh":
        return 0o700
    if rel.startswith("home/hobby/.ssh/"):
        return 0o700 if is_dir else 0o600
    return None


def ensure_stage_permissions(root_dir: str) -> None:
    """ext2_vfs_read_image requires execute permission (mode & 0111) to exec images."""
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


def _dbg_quote(path: str) -> str:
    return '"' + path.replace("\\", "\\\\").replace('"', '\\"') + '"'


def normalize_image_ownership(image_path: str, root_dir: str) -> None:
    """Force standard root:root ownership inside a native ext image.

    The rootfs tree is staged by the build user (e.g. uid 1000), and mke2fs -d
    copies that ownership.  On HobbyOS Linux-ABI, DAC lets the owner write
    root-executed files, so a root:root-normalized image is required: only
    /home/hobby (the SSH login user), /tmp and /var/tmp stay 1000:1000.
    Runs as a debugfs batch after mke2fs (no root/loop mounts needed).
    """
    debugfs = find_tool(["debugfs"], [])
    if not debugfs:
        raise RuntimeError("mkdisk_ext2: debugfs (e2fsprogs) is required for ownership normalization")
    lines = ["sif / uid 0", "sif / gid 0"]
    for cur, dirs, files in os.walk(root_dir, followlinks=False):
        rel_cur = os.path.relpath(cur, root_dir).replace(os.sep, "/")
        for name in list(dirs) + list(files):
            rel = name if rel_cur == "." else f"{rel_cur}/{name}"
            keep_user = (
                rel == "home/hobby" or rel.startswith("home/hobby/") or
                rel == "tmp" or rel.startswith("tmp/") or
                rel == "var/tmp" or rel.startswith("var/tmp/")
            )
            uid = 1000 if keep_user else 0
            q = _dbg_quote("/" + rel)
            lines.append(f"sif {q} uid {uid}")
            lines.append(f"sif {q} gid {uid}")
    cmd_path = image_path + ".own.cmd"
    with open(cmd_path, "w") as f:
        f.write("\n".join(lines) + "\n")
    try:
        res = subprocess.run([debugfs, "-w", "-f", cmd_path, image_path],
                             capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(f"mkdisk_ext2: debugfs ownership normalization failed: {res.stderr[-800:]}")
    finally:
        try:
            os.unlink(cmd_path)
        except OSError:
            pass


def populate_fat16_esp(
    esp_img: str,
    esp_dir: str,
    mkfs_fat: str,
    mmd: str,
    mcopy: str,
) -> None:
    with open(esp_img, "wb") as f:
        f.truncate(P1_SECTORS * SECTOR_SIZE)

    subprocess.run(
        [mkfs_fat, "-F", "16", "-R", "8", "-n", "HOBBYBOOT", esp_img],
        check=True,
        stdout=subprocess.DEVNULL,
    )

    if not esp_dir or not os.path.isdir(esp_dir):
        return

    env = os.environ.copy()
    env["MTOOLS_SKIP_CHECK"] = "1"

    # Collect directories sorted by depth so parent dirs are created first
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
EXT2_FEATURES = "filetype,sparse_super,large_file,^dir_index,^resize_inode,^ext_attr"


def populate_ext_root(
    p2_img: str,
    p2_sectors: int,
    root_dir: str,
    fs_type: str,
    mke2fs: str,
    e2fsck: str | None,
) -> None:
    p2_blocks = p2_sectors // 8  # 4096-byte blocks
    with open(p2_img, "wb") as f:
        f.truncate(p2_blocks * 4096)

    ensure_stage_permissions(root_dir)

    if fs_type == "ext4":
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
            "HOBBYROOT",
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
    else:
        cmd = [
            mke2fs,
            "-t",
            "ext2",
            "-b",
            "4096",
            "-O",
            EXT2_FEATURES,
            "-m",
            "0",
            "-L",
            "HOBBYROOT",
            "-F",
            "-q",
            "-d",
            root_dir,
            p2_img,
            str(p2_blocks),
        ]
        subprocess.run(cmd, check=True)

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
    p2_end_lba: int, p3_range: tuple[int, int] | None = None
) -> bytes:
    ents = bytearray(GPT_ENTRIES * GPT_ENTRY_SZ)
    ns = uuid.UUID("6ba7b810-9dad-11d1-80b4-00c04fd430c8")

    # Entry 0: EFI System Partition (sectors 2048..133119)
    ents[0:16] = GUID_ESP
    ents[16:32] = uuid.uuid5(ns, "hobbyos-esp-part").bytes_le
    struct.pack_into("<QQQ", ents, 32, P1_START_LBA, P1_END_LBA, 0)
    name0 = "EFI System Partition".encode("utf-16-le")[:72]
    ents[56 : 56 + len(name0)] = name0

    # Entry 1: ext2 root partition (sectors 133120..p2_end_lba)
    off = GPT_ENTRY_SZ
    ents[off : off + 16] = GUID_LINUX_FS
    ents[off + 16 : off + 32] = uuid.uuid5(ns, "hobbyos-ext2-root").bytes_le
    struct.pack_into("<QQQ", ents, off + 32, P2_START_LBA, p2_end_lba, 0)
    name1 = "HobbyOS Root".encode("utf-16-le")[:72]
    ents[off + 56 : off + 56 + len(name1)] = name1

    # Optional Entry 2: Linux Swap partition
    if p3_range is not None:
        p3_start, p3_end = p3_range
        off2 = 2 * GPT_ENTRY_SZ
        ents[off2 : off2 + 16] = GUID_LINUX_SWAP
        ents[off2 + 16 : off2 + 32] = uuid.uuid5(ns, "hobbyos-linux-swap").bytes_le
        struct.pack_into("<QQQ", ents, off2 + 32, p3_start, p3_end, 0)
        name2 = "HobbyOS Swap".encode("utf-16-le")[:72]
        ents[off2 + 56 : off2 + 56 + len(name2)] = name2

    return bytes(ents)


def make_protective_mbr(total_sectors: int) -> bytes:
    mbr = bytearray(SECTOR_SIZE)
    lba_len = min(total_sectors - 1, 0xFFFFFFFF)
    # Single protective GPT partition entry at offset 446
    mbr[446 + 0] = 0x00  # non-bootable
    mbr[446 + 1 : 446 + 4] = bytes([0x00, 0x02, 0x00])  # CHS start
    mbr[446 + 4] = 0xEE  # Protective GPT MBR type
    mbr[446 + 5 : 446 + 8] = bytes([0xFF, 0xFF, 0xFF])  # CHS end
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


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Create GPT FAT16-ESP + ext4/ext2-root disk.img")
    ap.add_argument("--out", required=True, help="Output disk image path")
    ap.add_argument("--esp-dir", required=True, help="Staging dir for Partition 1 (ESP)")
    ap.add_argument("--root-dir", required=True, help="Staging dir for Partition 2 (ext4/ext2 /)")
    ap.add_argument(
        "--fs",
        choices=["ext4", "ext2"],
        default="ext4",
        help="Root filesystem format for Partition 2 (default: ext4)",
    )
    ap.add_argument(
        "--disk-mb",
        type=int,
        default=1024,
        help="Total disk size in MiB (automatically grown if root-dir needs more)",
    )
    ap.add_argument(
        "--swapfile-mb",
        type=int,
        default=0,
        help="Inject a preallocated SWAPSPACE2 /swapfile of this size (MiB) into Partition 2",
    )
    ap.add_argument(
        "--swap-part-mb",
        type=int,
        default=0,
        help="Add a formatted SWAPSPACE2 GPT Partition 3 (Linux Swap) of this size (MiB)",
    )
    ap.add_argument("--quiet", action="store_true", help="Suppress summary output")
    args = ap.parse_args(argv)

    if args.swapfile_mb < 0 or args.swap_part_mb < 0:
        print("mkdisk_ext2.py: swap sizes cannot be negative", file=sys.stderr)
        return 1
    if args.swapfile_mb > 32768 or args.swap_part_mb > 32768:
        print(
            "mkdisk_ext2.py: swap size exceeds HobbyOS's 32768 MiB (32 GiB) maximum",
            file=sys.stderr,
        )
        return 1
    mkfs_fat = find_tool(["mkfs.fat", "mkdosfs"], [])
    mmd = find_tool(["mmd"], [])
    mcopy = find_tool(["mcopy"], [])
    mke2fs = find_tool(["mke2fs", "mkfs.ext4", "mkfs.ext2"], [])
    e2fsck = find_tool(["e2fsck", "fsck.ext4", "fsck.ext2"], [])

    missing = []
    if not mkfs_fat:
        missing.append("mkfs.fat")
    if not mmd:
        missing.append("mmd")
    if not mcopy:
        missing.append("mcopy")
    if not mke2fs:
        missing.append("mke2fs")
    if missing:
        print(f"mkdisk_ext2.py: missing required host tools: {', '.join(missing)}", file=sys.stderr)
        return 1
    if not os.path.isdir(args.root_dir):
        print(f"mkdisk_ext2.py: --root-dir is not a directory: {args.root_dir}", file=sys.stderr)
        return 1

    # Every HobbyOS disk image ships the Chrome/Steam installer scripts and
    # their IceWM Start-menu entries -- stage them even when this builder is
    # invoked directly on a rootfs tree that predates them.
    stage_app_scripts_and_menu(args.root_dir)

    # Calculate disk size: respect --disk-mb, and ensure at least root_bytes * 1.35 + 160 MiB
    content_bytes = dir_tree_bytes(args.root_dir)
    if args.swapfile_mb > 0:
        content_bytes += args.swapfile_mb * 1024 * 1024
    swap_part_mb = max(0, args.swap_part_mb)
    min_mb = ((content_bytes * 135) // 100 // (1024 * 1024)) + 160 + swap_part_mb
    disk_mb = max(args.disk_mb, min_mb, 256)
    total_sectors = (disk_mb * 1024 * 1024) // SECTOR_SIZE

    # Reserve 33 sectors at end of disk for backup GPT array (32) + backup header (1)
    # and align Partition 2 (and optional Partition 3) to 4 KiB blocks (8 sectors).
    backup_array_lba = total_sectors - (GPT_ARRAY_SECTORS + 1)
    backup_hdr_lba = total_sectors - 1
    p3_sectors = (swap_part_mb * 1024 * 1024) // SECTOR_SIZE
    p3_sectors = (p3_sectors // 8) * 8
    max_p2_sectors = backup_array_lba - P2_START_LBA - p3_sectors
    p2_sectors = (max_p2_sectors // 8) * 8
    if p2_sectors < 16384:
        print("mkdisk_ext2.py: Partition 2 too small", file=sys.stderr)
        return 1
    p2_end_lba = P2_START_LBA + p2_sectors - 1
    p3_range: tuple[int, int] | None = None
    if p3_sectors >= 16:
        p3_start_lba = p2_end_lba + 1
        p3_end_lba = p3_start_lba + p3_sectors - 1
        p3_range = (p3_start_lba, p3_end_lba)
    first_usable = 34
    last_usable = backup_array_lba - 1

    with tempfile.TemporaryDirectory(prefix="mkdisk_ext2_") as tmpdir:
        esp_img = os.path.join(tmpdir, "esp.img")
        p2_img = os.path.join(tmpdir, f"root.{args.fs}")
        p3_img: str | None = None

        populate_fat16_esp(esp_img, args.esp_dir, mkfs_fat, mmd, mcopy)
        populate_ext_root(p2_img, p2_sectors, args.root_dir, args.fs, mke2fs, e2fsck)

        if args.swapfile_mb > 0 or p3_range is not None:
            sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
            import mkswapfile

            if args.swapfile_mb > 0:
                sf_tmp = os.path.join(tmpdir, "swapfile")
                mkswapfile.write_swap_image(
                    sf_tmp, args.swapfile_mb * 1024 * 1024, label="HOBBYSWAP"
                )
                mkswapfile.inject_into_ext2_img(p2_img, sf_tmp, dest_name="/swapfile")

            if p3_range is not None:
                p3_img = os.path.join(tmpdir, "swap.part")
                mkswapfile.write_swap_image(
                    p3_img, p3_sectors * SECTOR_SIZE, label="HOBBYSWAP"
                )

        ents = make_gpt_entries(p2_end_lba, p3_range=p3_range)
        array_crc = zlib.crc32(ents) & 0xFFFFFFFF
        ns = uuid.UUID("6ba7b810-9dad-11d1-80b4-00c04fd430c8")
        disk_guid = uuid.uuid5(ns, "hobbyos-gpt-disk").bytes_le

        pri_hdr = make_gpt_header(
            1, backup_hdr_lba, first_usable, last_usable, disk_guid, 2, array_crc
        )
        bak_hdr = make_gpt_header(
            backup_hdr_lba,
            1,
            first_usable,
            last_usable,
            disk_guid,
            backup_array_lba,
            array_crc,
        )
        pmbr = make_protective_mbr(total_sectors)

        out_tmp = args.out + ".tmp"
        with open(out_tmp, "wb") as df:
            df.truncate(total_sectors * SECTOR_SIZE)
            df.seek(0)
            df.write(pmbr)
            df.write(pri_hdr)
            df.write(ents)

            copy_image_into(df, esp_img, P1_START_LBA * SECTOR_SIZE)
            copy_image_into(df, p2_img, P2_START_LBA * SECTOR_SIZE)
            if p3_img is not None and p3_range is not None:
                copy_image_into(df, p3_img, p3_range[0] * SECTOR_SIZE)

            df.seek(backup_array_lba * SECTOR_SIZE)
            df.write(ents)
            df.write(bak_hdr)

        os.replace(out_tmp, args.out)

    if not args.quiet:
        e2_note = "verified with e2fsck -fn" if e2fsck else "e2fsck not found (skipped)"
        sw_note = ""
        if args.swapfile_mb > 0:
            sw_note += f", /swapfile {args.swapfile_mb} MiB"
        if p3_range is not None:
            sw_note += f", p3 swap {p3_range[0]}..{p3_range[1]}"
        print(
            f"[mkdisk_ext2] {args.out}: {disk_mb} MiB GPT "
            f"(p1 ESP FAT16 {P1_START_LBA}..{P1_END_LBA}, "
            f"p2 {args.fs} {P2_START_LBA}..{p2_end_lba}{sw_note}, {e2_note})"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
