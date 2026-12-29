#!/usr/bin/env python3
"""Create or inject a preallocated Linux v1 ("SWAPSPACE2") swapfile / swap image.

Pure Python, zero sudo, works identically on macOS and Linux.

Examples:
  # Create a 32 MiB preallocated swapfile with SWAPSPACE2 header
  python3 tools/mkswapfile.py --out swapfile --size-mb 32

  # Create a 16 MiB swapfile inside an existing GPT+ext2 disk.img (at /swapfile)
  python3 tools/mkswapfile.py --inject-disk disk.img --size-mb 16
"""

from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile

PAGE_SIZE = 4096
SECTOR_SIZE = 512
SWAP_VERSION = 1
SWAP_MAGIC = b"SWAPSPACE2"
GPT_ENTRY_SZ = 128
# HobbyOS supports up to 32 GiB swap areas (8,388,608 4 KiB usable slots).
MAX_SWAP_MB = 32768
MAX_SWAP_BYTES = MAX_SWAP_MB * 1024 * 1024


def make_swap_header(total_pages: int, label: str = "") -> bytes:
    """Build a 4096-byte Linux v1 swap header page."""
    if total_pages < 2:
        raise ValueError("swap area must be at least 2 pages (8 KiB)")
    hdr = bytearray(PAGE_SIZE)
    last_page = total_pages - 1
    struct.pack_into("<III", hdr, 1024, SWAP_VERSION, last_page, 0)
    if label:
        lb = label.encode("utf-8")[:15]
        hdr[1052 : 1052 + len(lb)] = lb
    hdr[4086:4096] = SWAP_MAGIC
    return bytes(hdr)


def write_swap_image(out_path: str, size_bytes: int, label: str = "") -> int:
    """Write a non-sparse swap file/image with Linux v1 SWAPSPACE2 header.

    Payload pages (1..total_pages-1) are filled with a non-zero sentinel byte
    (0x5A) rather than zeros so e2fsprogs `debugfs write` / `mke2fs -d` never
    punch sparse holes for all-zero blocks (swapon rejects sparse swapfiles).
    """
    if size_bytes < 2 * PAGE_SIZE or (size_bytes % PAGE_SIZE) != 0:
        raise ValueError("size must be a multiple of 4096 bytes and >= 8192")
    if size_bytes > MAX_SWAP_BYTES:
        raise ValueError(
            f"swap area exceeds HobbyOS's {MAX_SWAP_MB} MiB (32 GiB) maximum"
        )
    total_pages = size_bytes // PAGE_SIZE
    hdr = make_swap_header(total_pages, label=label)

    fill_chunk = b"\x5A" * (1024 * 1024)
    remaining = size_bytes - PAGE_SIZE

    parent = os.path.dirname(os.path.abspath(out_path))
    if parent:
        os.makedirs(parent, exist_ok=True)

    with open(out_path, "wb") as f:
        f.write(hdr)
        while remaining > 0:
            n = min(remaining, len(fill_chunk))
            f.write(fill_chunk[:n])
            remaining -= n
    return total_pages - 1


def find_tool(names: list[str]) -> str | None:
    # Homebrew's keg-only e2fsprogs FIRST: the Android SDK's e2fsprogs
    # (1.42) cannot read metadata_csum images and fails e2fsck -fn with
    # "Get a newer version of e2fsck!" when it shadows the Homebrew one
    # on PATH (mirrors tools/mkdisk_ext2.py find_tool).
    search_path = os.pathsep.join(
        [
            "/opt/homebrew/opt/e2fsprogs/sbin",
            "/opt/homebrew/opt/e2fsprogs/bin",
            os.environ.get("PATH", ""),
            "/opt/homebrew/sbin",
            "/opt/homebrew/bin",
            "/usr/local/sbin",
            "/usr/local/bin",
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


def find_gpt_ext2_part(disk_path: str) -> tuple[int, int] | None:
    """Locate the Linux ext2/ext4 root partition (lba_start, lba_count) in GPT."""
    linux_fs_guid = bytes(
        [
            0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47,
            0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4,
        ]
    )
    with open(disk_path, "rb") as f:
        f.seek(SECTOR_SIZE)
        hdr = f.read(SECTOR_SIZE)
        if len(hdr) < 92 or hdr[:8] != b"EFI PART":
            return None
        part_lba, num_entries, ent_sz = struct.unpack_from("<QII", hdr, 72)
        f.seek(part_lba * SECTOR_SIZE)
        table = f.read(num_entries * ent_sz)
        for i in range(num_entries):
            e = table[i * ent_sz : (i + 1) * ent_sz]
            if len(e) < 48:
                break
            if e[:16] == linux_fs_guid:
                first_lba, last_lba = struct.unpack_from("<QQ", e, 32)
                if first_lba > 0 and last_lba >= first_lba:
                    return (first_lba, last_lba - first_lba + 1)
    return None


def inject_into_ext2_img(
    ext2_img: str, swapfile_path: str, dest_name: str = "/swapfile"
) -> None:
    """Write a host swapfile into an ext2/ext4 image via debugfs (no sudo)."""
    debugfs = find_tool(["debugfs"])
    if not debugfs:
        raise RuntimeError("debugfs (e2fsprogs) not found on PATH")
    e2fsck = find_tool(["e2fsck", "fsck.ext2"])

    dest_name = "/" + dest_name.lstrip("/")
    cmds = f"rm {dest_name}\nwrite {swapfile_path} {dest_name}\nset_inode_field {dest_name} mode 0100600\n"
    res = subprocess.run(
        [debugfs, "-w", "-f", "-", ext2_img],
        input=cmds,
        text=True,
        capture_output=True,
    )
    if res.returncode != 0:
        raise RuntimeError(f"debugfs failed: {res.stderr.strip()}")

    # Verify every 4 KiB page has a real allocated ext2 data block (no holes).
    want_pages = os.path.getsize(swapfile_path) // PAGE_SIZE
    blk_res = subprocess.run(
        [debugfs, "-R", f"blocks {dest_name}", ext2_img],
        text=True,
        capture_output=True,
        check=True,
    )
    alloc_blocks = len(blk_res.stdout.split())
    if alloc_blocks < want_pages:
        raise RuntimeError(
            f"{dest_name} is sparse after debugfs write: "
            f"allocated {alloc_blocks} blocks < {want_pages} pages"
        )
    if e2fsck:
        subprocess.run([e2fsck, "-fn", ext2_img], check=True, stdout=subprocess.DEVNULL)


def inject_into_disk_img(
    disk_path: str, size_bytes: int, dest_name: str = "/swapfile"
) -> int:
    """Create a formatted swapfile and inject it into disk.img's ext2 root or FAT16."""
    part = find_gpt_ext2_part(disk_path)
    with tempfile.TemporaryDirectory(prefix="mkswap_") as tmpdir:
        sf = os.path.join(tmpdir, "swapfile")
        slots = write_swap_image(sf, size_bytes, label="HOBBYSWAP")

        if part is not None:
            p_start, p_secs = part
            p_img = os.path.join(tmpdir, "root.ext2")
            with open(disk_path, "rb") as df, open(p_img, "wb") as pf:
                df.seek(p_start * SECTOR_SIZE)
                rem = p_secs * SECTOR_SIZE
                while rem > 0:
                    chunk = df.read(min(rem, 4 * 1024 * 1024))
                    if not chunk:
                        break
                    pf.write(chunk)
                    rem -= len(chunk)
            inject_into_ext2_img(p_img, sf, dest_name=dest_name)
            with open(disk_path, "r+b") as df, open(p_img, "rb") as pf:
                df.seek(p_start * SECTOR_SIZE)
                while True:
                    chunk = pf.read(4 * 1024 * 1024)
                    if not chunk:
                        break
                    df.write(chunk)
            return slots

        # Fallback: unpartitioned FAT16 disk image
        mcopy = find_tool(["mcopy"])
        if not mcopy:
            raise RuntimeError("mcopy not found for FAT16 disk injection")
        env = os.environ.copy()
        env["MTOOLS_SKIP_CHECK"] = "1"
        fat_dest = "::/" + dest_name.lstrip("/")
        subprocess.run(
            [mcopy, "-o", "-i", disk_path, sf, fat_dest],
            check=True,
            env=env,
            stdout=subprocess.DEVNULL,
        )
        return slots


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Create or inject a formatted Linux v1 (SWAPSPACE2) swapfile"
    )
    grp = ap.add_mutually_exclusive_group(required=True)
    grp.add_argument("--out", help="Write standalone swapfile/partition image to this path")
    grp.add_argument(
        "--inject-disk",
        help="Inject formatted swapfile into an existing disk.img (GPT ext2 or raw FAT16)",
    )
    sz = ap.add_mutually_exclusive_group(required=True)
    sz.add_argument("--size-mb", type=int, help="Swap size in MiB (>= 1)")
    sz.add_argument("--size-kb", type=int, help="Swap size in KiB (>= 8, multiple of 4)")
    ap.add_argument(
        "--dest",
        default="/swapfile",
        help="Path inside disk image for --inject-disk (default: /swapfile)",
    )
    ap.add_argument("--label", default="HOBBYSWAP", help="Optional swap header label")
    ap.add_argument("--quiet", action="store_true", help="Suppress summary output")
    args = ap.parse_args(argv)

    if args.size_mb is not None:
        if args.size_mb > MAX_SWAP_MB:
            print(
                f"mkswapfile: --size-mb exceeds the {MAX_SWAP_MB} MiB "
                "(32 GiB) HobbyOS swap maximum",
                file=sys.stderr,
            )
            return 2
        size_bytes = args.size_mb * 1024 * 1024
    else:
        size_bytes = args.size_kb * 1024
    if size_bytes > MAX_SWAP_BYTES:
        print(
            f"mkswapfile: swap size exceeds the {MAX_SWAP_MB} MiB "
            "(32 GiB) HobbyOS swap maximum",
            file=sys.stderr,
        )
        return 2

    if args.out:
        slots = write_swap_image(args.out, size_bytes, label=args.label)
        if not args.quiet:
            print(
                f"[mkswapfile] {args.out}: {size_bytes // 1024} KiB "
                f"({slots} usable 4 KiB slots, SWAPSPACE2)"
            )
    else:
        slots = inject_into_disk_img(args.inject_disk, size_bytes, dest_name=args.dest)
        if not args.quiet:
            print(
                f"[mkswapfile] injected {args.dest} into {args.inject_disk}: "
                f"{size_bytes // 1024} KiB ({slots} usable 4 KiB slots, SWAPSPACE2)"
            )
    return 0


if __name__ == "__main__":
    sys.exit(main())
