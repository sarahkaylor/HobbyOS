#!/usr/bin/env python3
"""Inject files/directories into HobbyOS disk.img regardless of partition format.

Auto-detects:
  - Raw FAT16 at LBA 0 (ROOT_FS=fat16 legacy images): uses mcopy / mmd / mdir
  - GPT or MBR partitioned ext4/ext2 root + FAT16 ESP (ROOT_FS=ext4 default):
      * Uses `debugfs -w` on Partition 2 when available (Linux / e2fsprogs),
      * Falls back cleanly to a pure-Python ext2/ext4 reader/ext2 injector
        when `debugfs` is absent (refuses checksummed/extent ext4 writes
        without debugfs rather than corrupting metadata_csum).
      * Uses `mcopy` / `mmd` on Partition 1 when `--esp` is passed.

Subcommands:
  probe <disk.img>
  put   <disk.img> [--esp] [--mode 0755|0644] <host_src> <guest_dst> [...]
  mkdir <disk.img> [--esp] <guest_dir> [...]
  cat   <disk.img> [--esp] <guest_path>
  ls    <disk.img> [--esp] [<guest_dir>]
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

SECTOR_SIZE = 512
GUID_ESP = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").bytes_le
GUID_LINUX_FS = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4").bytes_le

EXT2_MAGIC = 0xEF53
EXT2_ROOT_INO = 2
EXT2_FT_REG_FILE = 1
EXT2_FT_DIR = 2
EXT2_S_IFREG = 0x8000
EXT2_S_IFDIR = 0x4000

EXT4_EXTENTS_FL = 0x00080000
EXT4_EXT_MAGIC = 0xF30A
EXT4_INCOMPAT_EXTENTS = 0x0040
EXT4_INCOMPAT_64BIT = 0x0080
EXT4_INCOMPAT_FLEX_BG = 0x0200
EXT4_INCOMPAT_CSUM_SEED = 0x2000
EXT4_RO_COMPAT_HUGE_FILE = 0x0008
EXT4_RO_COMPAT_GDT_CSUM = 0x0010
EXT4_RO_COMPAT_DIR_NLINK = 0x0020
EXT4_RO_COMPAT_EXTRA_ISIZE = 0x0040
EXT4_RO_COMPAT_METADATA_CSUM = 0x0400


def find_tool(names: list[str]) -> str | None:
    search_path = os.pathsep.join(
        [
            os.environ.get("PATH", ""),
            "/opt/homebrew/bin",
            "/opt/homebrew/sbin",
            "/opt/homebrew/opt/e2fsprogs/sbin",
            "/opt/homebrew/opt/e2fsprogs/bin",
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


def norm_guest_path(p: str) -> str:
    if p.startswith("::"):
        p = p[2:]
    p = "/" + p.lstrip("/")
    while "//" in p:
        p = p.replace("//", "/")
    if len(p) > 1 and p.endswith("/"):
        p = p[:-1]
    return p


def is_exec_dest(guest_path: str, host_src: str | None = None) -> bool:
    name = os.path.basename(guest_path)
    upper = name.upper()
    if upper.endswith((".BIN", ".ELF", ".SO", ".SH")):
        return True
    if ".SO." in upper or ".so." in name or name.endswith(".so"):
        return True
    if name.startswith("ld-"):
        return True
    if host_src and os.path.exists(host_src):
        st = os.stat(host_src)
        if st.st_mode & 0o111:
            return True
        try:
            with open(host_src, "rb") as f:
                m = f.read(4)
            if m == b"\x7fELF" or m[:2] == b"#!":
                return True
        except OSError:
            pass
    return False


def is_fat16_bpb(sec0: bytes) -> bool:
    if len(sec0) < 512 or sec0[510] != 0x55 or sec0[511] != 0xAA:
        return False
    if not ((sec0[0] == 0xEB and sec0[2] == 0x90) or sec0[0] == 0xE9):
        return False
    bps = struct.unpack_from("<H", sec0, 11)[0]
    spc = sec0[13]
    rsvd = struct.unpack_from("<H", sec0, 14)[0]
    nfats = sec0[16]
    root_ent = struct.unpack_from("<H", sec0, 17)[0]
    spf = struct.unpack_from("<H", sec0, 22)[0]
    if bps != 512 or spc == 0 or (spc & (spc - 1)) != 0 or rsvd == 0:
        return False
    if nfats == 0 or nfats > 4 or root_ent == 0 or spf == 0:
        return False
    return True


def probe_ext_fs_type(f, lba_start: int) -> str:
    f.seek(lba_start * SECTOR_SIZE + 1024)
    sb = f.read(1024)
    if len(sb) < 1024:
        return "ext2"
    magic = struct.unpack_from("<H", sb, 56)[0]
    if magic != EXT2_MAGIC:
        return "ext2"
    incompat = struct.unpack_from("<I", sb, 96)[0]
    ro_compat = struct.unpack_from("<I", sb, 100)[0]
    ext4_incompat = (
        EXT4_INCOMPAT_EXTENTS
        | EXT4_INCOMPAT_64BIT
        | EXT4_INCOMPAT_FLEX_BG
        | EXT4_INCOMPAT_CSUM_SEED
    )
    ext4_ro = (
        EXT4_RO_COMPAT_HUGE_FILE
        | EXT4_RO_COMPAT_GDT_CSUM
        | EXT4_RO_COMPAT_DIR_NLINK
        | EXT4_RO_COMPAT_EXTRA_ISIZE
        | EXT4_RO_COMPAT_METADATA_CSUM
    )
    if (incompat & ext4_incompat) or (ro_compat & ext4_ro):
        return "ext4"
    return "ext2"


def detect_layout(img_path: str) -> dict:
    with open(img_path, "rb") as f:
        sec0 = f.read(512)
        if len(sec0) < 512 or sec0[510] != 0x55 or sec0[511] != 0xAA:
            raise RuntimeError(f"{img_path}: missing MBR/BPB 0xAA55 signature")

        # Check protective MBR -> GPT
        for i in range(4):
            e = sec0[446 + i * 16 : 446 + (i + 1) * 16]
            lba_start = struct.unpack_from("<I", e, 8)[0]
            if e[4] == 0xEE and lba_start == 1:
                f.seek(512)
                hdr = f.read(512)
                if hdr[0:8] == b"EFI PART":
                    part_lba, nent, entsz = struct.unpack_from("<QII", hdr, 72)
                    f.seek(part_lba * 512)
                    arr = f.read(nent * entsz)
                    esp = None
                    ext2 = None
                    for k in range(nent):
                        ent = arr[k * entsz : (k + 1) * entsz]
                        tguid = ent[0:16]
                        flba, llba = struct.unpack_from("<QQ", ent, 32)
                        if flba == 0 or llba < flba:
                            continue
                        nsecs = llba - flba + 1
                        if tguid == GUID_ESP and esp is None:
                            esp = (flba, nsecs)
                        elif tguid == GUID_LINUX_FS and ext2 is None:
                            ext2 = (flba, nsecs)
                    if ext2 is not None:
                        fstype = probe_ext_fs_type(f, ext2[0])
                        return {"kind": f"gpt-{fstype}", "esp": esp, "root": ext2}

        if is_fat16_bpb(sec0):
            return {"kind": "fat16-raw", "esp": (0, os.path.getsize(img_path) // 512), "root": None}

        # Standard MBR partition table
        esp = None
        ext2 = None
        for i in range(4):
            e = sec0[446 + i * 16 : 446 + (i + 1) * 16]
            ptype = e[4]
            lba_start, lba_count = struct.unpack_from("<II", e, 8)
            if ptype == 0 or lba_count == 0:
                continue
            if ptype in (0x04, 0x06, 0x0E, 0xEF) and esp is None:
                esp = (lba_start, lba_count)
            elif ptype == 0x83 and ext2 is None:
                ext2 = (lba_start, lba_count)
        if ext2 is not None:
            fstype = probe_ext_fs_type(f, ext2[0])
            return {"kind": f"mbr-{fstype}", "esp": esp, "root": ext2}

    raise RuntimeError(f"{img_path}: unrecognized partition/filesystem layout")


# ---------------------------------------------------------------------------
# Pure-Python in-place ext2 manipulator (fallback when debugfs is absent)
# ---------------------------------------------------------------------------


class PureExt2:
    def __init__(self, f, base_byte: int):
        self.f = f
        self.base = base_byte
        sb = self._pread(1024, 1024)
        magic = struct.unpack_from("<H", sb, 56)[0]
        if magic != EXT2_MAGIC:
            raise RuntimeError(f"not an ext2/ext4 partition (magic=0x{magic:x})")
        (
            self.inodes_count,
            blocks_lo,
            _r_blocks,
            free_blocks_lo,
            self.free_inodes,
            self.first_data_block,
            self.log_block_size,
            _log_frag_size,
            self.blocks_per_group,
            _frags_per_group,
            self.inodes_per_group,
        ) = struct.unpack_from("<IIIIIIIIIII", sb, 0)
        self.inode_size = struct.unpack_from("<H", sb, 88)[0] or 128
        self.rev_level = struct.unpack_from("<I", sb, 76)[0]
        self.feature_incompat = struct.unpack_from("<I", sb, 96)[0]
        self.feature_ro_compat = struct.unpack_from("<I", sb, 100)[0]
        self.has_filetype = bool(self.feature_incompat & 0x2)
        self.has_extents = bool(self.feature_incompat & EXT4_INCOMPAT_EXTENTS)
        self.is_64bit = bool(self.feature_incompat & EXT4_INCOMPAT_64BIT)
        self.has_metadata_csum = bool(self.feature_ro_compat & EXT4_RO_COMPAT_METADATA_CSUM)
        s_desc_size = struct.unpack_from("<H", sb, 0xFE)[0]
        self.desc_size = s_desc_size if (self.is_64bit and s_desc_size >= 64) else 32
        if self.is_64bit:
            blocks_hi = struct.unpack_from("<I", sb, 0x150)[0]
            free_blocks_hi = struct.unpack_from("<I", sb, 0x158)[0]
            self.blocks_count = blocks_lo | (blocks_hi << 32)
            self.free_blocks = free_blocks_lo | (free_blocks_hi << 32)
        else:
            self.blocks_count = blocks_lo
            self.free_blocks = free_blocks_lo
        self.block_size = 1024 << self.log_block_size
        self.num_groups = (self.blocks_count - self.first_data_block + self.blocks_per_group - 1) // self.blocks_per_group
        self.gdt_block = self.first_data_block + 1
        self.sb_dirty = False

    def _pread(self, off: int, n: int) -> bytes:
        self.f.seek(self.base + off)
        return self.f.read(n)

    def _pwrite(self, off: int, data: bytes) -> None:
        self.f.seek(self.base + off)
        self.f.write(data)

    def read_block(self, blk: int) -> bytearray:
        return bytearray(self._pread(blk * self.block_size, self.block_size))

    def write_block(self, blk: int, data: bytes | bytearray) -> None:
        assert len(data) == self.block_size
        self._pwrite(blk * self.block_size, bytes(data))

    def flush_sb_counts(self) -> None:
        if self.sb_dirty:
            sb = bytearray(self._pread(1024, 1024))
            struct.pack_into("<II", sb, 12, self.free_blocks, self.free_inodes)
            self._pwrite(1024, bytes(sb))
            # Also update sparse superblock backups if needed? Keeping primary consistent is e2fsck clean
            self.sb_dirty = False

    def read_bgd(self, grp: int) -> dict:
        off = self.gdt_block * self.block_size + grp * self.desc_size
        raw = self._pread(off, self.desc_size)
        bbm_lo, ibm_lo, itbl_lo, fb_lo, fi_lo, udirs_lo = struct.unpack_from("<IIIHHH", raw, 0)
        if self.desc_size >= 64:
            bbm_hi, ibm_hi, itbl_hi, fb_hi, fi_hi, udirs_hi = struct.unpack_from("<IIIHHH", raw, 32)
            return {
                "bbm": bbm_lo | (bbm_hi << 32),
                "ibm": ibm_lo | (ibm_hi << 32),
                "itbl": itbl_lo | (itbl_hi << 32),
                "free_blocks": fb_lo | (fb_hi << 16),
                "free_inodes": fi_lo | (fi_hi << 16),
                "used_dirs": udirs_lo | (udirs_hi << 16),
            }
        return {
            "bbm": bbm_lo,
            "ibm": ibm_lo,
            "itbl": itbl_lo,
            "free_blocks": fb_lo,
            "free_inodes": fi_lo,
            "used_dirs": udirs_lo,
        }

    def write_bgd(self, grp: int, d: dict) -> None:
        off = self.gdt_block * self.block_size + grp * self.desc_size
        raw = bytearray(self._pread(off, self.desc_size))
        struct.pack_into(
            "<IIIHHH",
            raw,
            0,
            d["bbm"] & 0xFFFFFFFF,
            d["ibm"] & 0xFFFFFFFF,
            d["itbl"] & 0xFFFFFFFF,
            d["free_blocks"] & 0xFFFF,
            d["free_inodes"] & 0xFFFF,
            d["used_dirs"] & 0xFFFF,
        )
        if self.desc_size >= 64:
            struct.pack_into(
                "<IIIHHH",
                raw,
                32,
                (d["bbm"] >> 32) & 0xFFFFFFFF,
                (d["ibm"] >> 32) & 0xFFFFFFFF,
                (d["itbl"] >> 32) & 0xFFFFFFFF,
                (d["free_blocks"] >> 16) & 0xFFFF,
                (d["free_inodes"] >> 16) & 0xFFFF,
                (d["used_dirs"] >> 16) & 0xFFFF,
            )
        self._pwrite(off, bytes(raw))

    def read_inode(self, ino: int) -> bytearray:
        grp = (ino - 1) // self.inodes_per_group
        idx = (ino - 1) % self.inodes_per_group
        bgd = self.read_bgd(grp)
        off = bgd["itbl"] * self.block_size + idx * self.inode_size
        return bytearray(self._pread(off, self.inode_size))

    def write_inode(self, ino: int, raw: bytearray) -> None:
        grp = (ino - 1) // self.inodes_per_group
        idx = (ino - 1) % self.inodes_per_group
        bgd = self.read_bgd(grp)
        off = bgd["itbl"] * self.block_size + idx * self.inode_size
        self._pwrite(off, bytes(raw))

    def alloc_block(self, pref_grp: int = 0) -> int:
        for step in range(self.num_groups):
            grp = (pref_grp + step) % self.num_groups
            bgd = self.read_bgd(grp)
            if bgd["free_blocks"] == 0:
                continue
            bm = self.read_block(bgd["bbm"])
            grp_start = self.first_data_block + grp * self.blocks_per_group
            grp_len = min(self.blocks_per_group, self.blocks_count - grp_start)
            for b in range(grp_len):
                byte_i, bit_i = b >> 3, b & 7
                if (bm[byte_i] & (1 << bit_i)) == 0:
                    bm[byte_i] |= 1 << bit_i
                    self.write_block(bgd["bbm"], bm)
                    bgd["free_blocks"] -= 1
                    self.write_bgd(grp, bgd)
                    self.free_blocks -= 1
                    self.sb_dirty = True
                    return grp_start + b
        raise RuntimeError("ext2 image out of space (no free blocks)")

    def free_block(self, blk: int) -> None:
        if blk == 0:
            return
        rel = blk - self.first_data_block
        grp = rel // self.blocks_per_group
        b = rel % self.blocks_per_group
        bgd = self.read_bgd(grp)
        bm = self.read_block(bgd["bbm"])
        byte_i, bit_i = b >> 3, b & 7
        if bm[byte_i] & (1 << bit_i):
            bm[byte_i] &= ~(1 << bit_i)
            self.write_block(bgd["bbm"], bm)
            bgd["free_blocks"] += 1
            self.write_bgd(grp, bgd)
            self.free_blocks += 1
            self.sb_dirty = True

    def alloc_inode(self, is_dir: bool, pref_grp: int = 0) -> int:
        for step in range(self.num_groups):
            grp = (pref_grp + step) % self.num_groups
            bgd = self.read_bgd(grp)
            if bgd["free_inodes"] == 0:
                continue
            bm = self.read_block(bgd["ibm"])
            for idx in range(self.inodes_per_group):
                byte_i, bit_i = idx >> 3, idx & 7
                if (bm[byte_i] & (1 << bit_i)) == 0:
                    bm[byte_i] |= 1 << bit_i
                    self.write_block(bgd["ibm"], bm)
                    bgd["free_inodes"] -= 1
                    if is_dir:
                        bgd["used_dirs"] += 1
                    self.write_bgd(grp, bgd)
                    self.free_inodes -= 1
                    self.sb_dirty = True
                    return grp * self.inodes_per_group + idx + 1
        raise RuntimeError("ext2 image out of inodes")

    def free_inode(self, ino: int) -> None:
        grp = (ino - 1) // self.inodes_per_group
        idx = (ino - 1) % self.inodes_per_group
        bgd = self.read_bgd(grp)
        bm = self.read_block(bgd["ibm"])
        byte_i, bit_i = idx >> 3, idx & 7
        if bm[byte_i] & (1 << bit_i):
            bm[byte_i] &= ~(1 << bit_i)
            self.write_block(bgd["ibm"], bm)
            bgd["free_inodes"] += 1
            self.write_bgd(grp, bgd)
            self.free_inodes += 1
            self.sb_dirty = True

    def _collect_extents(self, node: bytes | bytearray, blk_map: dict[int, int]) -> None:
        magic, entries, _max, depth = struct.unpack_from("<HHHH", node, 0)
        if magic != EXT4_EXT_MAGIC:
            raise RuntimeError(f"bad extent header magic=0x{magic:x}")
        if depth == 0:
            for i in range(entries):
                off = 12 + i * 12
                ee_block, ee_len, start_hi, start_lo = struct.unpack_from("<IHHI", node, off)
                unwritten = ee_len > 32768
                count = ee_len - 32768 if unwritten else ee_len
                pblk = start_lo | (start_hi << 32)
                for k in range(count):
                    blk_map[ee_block + k] = 0 if unwritten else (pblk + k)
        else:
            for i in range(entries):
                off = 12 + i * 12
                _ei_block, leaf_lo, leaf_hi, _unused = struct.unpack_from("<IIHH", node, off)
                leaf = leaf_lo | (leaf_hi << 32)
                self._collect_extents(self.read_block(leaf), blk_map)

    def inode_size_bytes(self, raw: bytearray) -> int:
        mode = struct.unpack_from("<H", raw, 0)[0]
        lo = struct.unpack_from("<I", raw, 4)[0]
        if (mode & 0xF000) == EXT2_S_IFREG:
            hi = struct.unpack_from("<I", raw, 108)[0]
            return lo | (hi << 32)
        return lo

    def inode_data_blocks(self, raw: bytearray) -> list[int]:
        size = self.inode_size_bytes(raw)
        if size == 0:
            return []
        nblks = (size + self.block_size - 1) // self.block_size
        flags = struct.unpack_from("<I", raw, 32)[0]
        if flags & EXT4_EXTENTS_FL:
            blk_map: dict[int, int] = {}
            self._collect_extents(raw[40:100], blk_map)
            return [blk_map.get(idx, 0) for idx in range(nblks)]
        ptrs_per = self.block_size // 4
        i_blocks = list(struct.unpack_from("<15I", raw, 40))
        out: list[int] = []
        for idx in range(nblks):
            if idx < 12:
                out.append(i_blocks[idx])
            elif idx < 12 + ptrs_per:
                ind = i_blocks[12]
                if ind == 0:
                    out.append(0)
                else:
                    buf = self.read_block(ind)
                    out.append(struct.unpack_from("<I", buf, (idx - 12) * 4)[0])
            elif idx < 12 + ptrs_per + ptrs_per * ptrs_per:
                dind = i_blocks[13]
                if dind == 0:
                    out.append(0)
                else:
                    rel = idx - 12 - ptrs_per
                    i1, i2 = rel // ptrs_per, rel % ptrs_per
                    buf1 = self.read_block(dind)
                    b1 = struct.unpack_from("<I", buf1, i1 * 4)[0]
                    if b1 == 0:
                        out.append(0)
                    else:
                        buf2 = self.read_block(b1)
                        out.append(struct.unpack_from("<I", buf2, i2 * 4)[0])
            else:
                raise RuntimeError("triple-indirect not needed for PureExt2 fallback")
        return out

    def free_inode_blocks(self, raw: bytearray) -> None:
        i_blocks = list(struct.unpack_from("<15I", raw, 40))
        ptrs_per = self.block_size // 4
        for idx in range(12):
            if i_blocks[idx]:
                self.free_block(i_blocks[idx])
        if i_blocks[12]:
            buf = self.read_block(i_blocks[12])
            for k in range(ptrs_per):
                b = struct.unpack_from("<I", buf, k * 4)[0]
                if b:
                    self.free_block(b)
            self.free_block(i_blocks[12])
        if i_blocks[13]:
            buf1 = self.read_block(i_blocks[13])
            for k in range(ptrs_per):
                b1 = struct.unpack_from("<I", buf1, k * 4)[0]
                if b1:
                    buf2 = self.read_block(b1)
                    for j in range(ptrs_per):
                        b2 = struct.unpack_from("<I", buf2, j * 4)[0]
                        if b2:
                            self.free_block(b2)
                    self.free_block(b1)
            self.free_block(i_blocks[13])

    def write_file_data(self, ino: int, raw: bytearray, data: bytes, mode: int) -> None:
        self.free_inode_blocks(raw)
        ptrs_per = self.block_size // 4
        nblks = (len(data) + self.block_size - 1) // self.block_size if data else 0
        pref_grp = (ino - 1) // self.inodes_per_group

        i_blocks = [0] * 15
        ind_buf = None
        dind_buf = None
        ind_sub_cache: dict[int, tuple[int, bytearray]] = {}
        sec_count = 0

        for idx in range(nblks):
            chunk = data[idx * self.block_size : (idx + 1) * self.block_size]
            if len(chunk) < self.block_size:
                chunk = chunk + b"\x00" * (self.block_size - len(chunk))
            pblk = self.alloc_block(pref_grp)
            self.write_block(pblk, chunk)
            sec_count += self.block_size // 512

            if idx < 12:
                i_blocks[idx] = pblk
            elif idx < 12 + ptrs_per:
                if i_blocks[12] == 0:
                    i_blocks[12] = self.alloc_block(pref_grp)
                    ind_buf = bytearray(self.block_size)
                    sec_count += self.block_size // 512
                struct.pack_into("<I", ind_buf, (idx - 12) * 4, pblk)
            else:
                rel = idx - 12 - ptrs_per
                i1, i2 = rel // ptrs_per, rel % ptrs_per
                if i1 >= ptrs_per:
                    raise RuntimeError("file exceeds double-indirect limit in PureExt2")
                if i_blocks[13] == 0:
                    i_blocks[13] = self.alloc_block(pref_grp)
                    dind_buf = bytearray(self.block_size)
                    sec_count += self.block_size // 512
                if i1 not in ind_sub_cache:
                    sb_blk = self.alloc_block(pref_grp)
                    sec_count += self.block_size // 512
                    struct.pack_into("<I", dind_buf, i1 * 4, sb_blk)
                    ind_sub_cache[i1] = (sb_blk, bytearray(self.block_size))
                _sb_blk, sbuf = ind_sub_cache[i1]
                struct.pack_into("<I", sbuf, i2 * 4, pblk)

        if ind_buf is not None:
            self.write_block(i_blocks[12], ind_buf)
        if dind_buf is not None:
            self.write_block(i_blocks[13], dind_buf)
            for _i1, (sb_blk, sbuf) in ind_sub_cache.items():
                self.write_block(sb_blk, sbuf)

        struct.pack_into("<H", raw, 0, EXT2_S_IFREG | (mode & 0o777))
        struct.pack_into("<I", raw, 4, len(data))
        struct.pack_into("<I", raw, 28, sec_count)
        struct.pack_into("<15I", raw, 40, *i_blocks)
        self.write_inode(ino, raw)

    def iter_dir(self, dir_ino: int):
        raw = self.read_inode(dir_ino)
        for blk in self.inode_data_blocks(raw):
            if blk == 0:
                continue
            buf = self.read_block(blk)
            off = 0
            while off + 8 <= self.block_size:
                ino, rec_len, name_len, ftype = struct.unpack_from("<IHBB", buf, off)
                if rec_len < 8 or off + rec_len > self.block_size:
                    break
                if ino != 0 and name_len > 0:
                    name = bytes(buf[off + 8 : off + 8 + name_len]).decode("utf-8", "replace")
                    yield blk, off, ino, rec_len, ftype, name
                off += rec_len

    def lookup(self, dir_ino: int, target: str) -> int | None:
        for _blk, _off, ino, _rl, _ft, name in self.iter_dir(dir_ino):
            if name == target:
                return ino
        return None

    def add_dirent(self, dir_ino: int, name: str, child_ino: int, ftype: int) -> None:
        name_b = name.encode("utf-8")
        need = ((8 + len(name_b) + 3) // 4) * 4
        raw = self.read_inode(dir_ino)
        blks = self.inode_data_blocks(raw)
        for blk in blks:
            buf = self.read_block(blk)
            off = 0
            while off + 8 <= self.block_size:
                ino, rec_len, name_len, _ft = struct.unpack_from("<IHBB", buf, off)
                if rec_len < 8 or off + rec_len > self.block_size:
                    break
                actual = 8 if ino == 0 else ((8 + name_len + 3) // 4) * 4
                avail = rec_len - (0 if ino == 0 else actual)
                if avail >= need:
                    if ino == 0:
                        struct.pack_into("<IHBB", buf, off, child_ino, rec_len, len(name_b), ftype if self.has_filetype else 0)
                        buf[off + 8 : off + 8 + len(name_b)] = name_b
                    else:
                        struct.pack_into("<H", buf, off + 4, actual)
                        noff = off + actual
                        struct.pack_into("<IHBB", buf, noff, child_ino, rec_len - actual, len(name_b), ftype if self.has_filetype else 0)
                        buf[noff + 8 : noff + 8 + len(name_b)] = name_b
                    self.write_block(blk, buf)
                    return
                off += rec_len

        # Need a new directory block
        nblk = self.alloc_block((dir_ino - 1) // self.inodes_per_group)
        nbuf = bytearray(self.block_size)
        struct.pack_into("<IHBB", nbuf, 0, child_ino, self.block_size, len(name_b), ftype if self.has_filetype else 0)
        nbuf[8 : 8 + len(name_b)] = name_b
        self.write_block(nblk, nbuf)

        idx = len(blks)
        if idx < 12:
            struct.pack_into("<I", raw, 40 + idx * 4, nblk)
        else:
            raise RuntimeError("directory >12 blocks in PureExt2 fallback")
        cur_sz = struct.unpack_from("<I", raw, 4)[0]
        cur_secs = struct.unpack_from("<I", raw, 28)[0]
        struct.pack_into("<I", raw, 4, cur_sz + self.block_size)
        struct.pack_into("<I", raw, 28, cur_secs + self.block_size // 512)
        self.write_inode(dir_ino, raw)

    def ensure_dir(self, path: str) -> int:
        parts = [p for p in norm_guest_path(path).split("/") if p]
        cur = EXT2_ROOT_INO
        for p in parts:
            nxt = self.lookup(cur, p)
            if nxt is None:
                nxt = self.alloc_inode(is_dir=True, pref_grp=(cur - 1) // self.inodes_per_group)
                blk = self.alloc_block((nxt - 1) // self.inodes_per_group)
                dbuf = bytearray(self.block_size)
                ft_dir = EXT2_FT_DIR if self.has_filetype else 0
                struct.pack_into("<IHBB", dbuf, 0, nxt, 12, 1, ft_dir)
                dbuf[8:9] = b"."
                struct.pack_into("<IHBB", dbuf, 12, cur, self.block_size - 12, 2, ft_dir)
                dbuf[20:22] = b".."
                self.write_block(blk, dbuf)

                d_raw = bytearray(self.inode_size)
                struct.pack_into("<H", d_raw, 0, EXT2_S_IFDIR | 0o755)
                struct.pack_into("<I", d_raw, 4, self.block_size)
                struct.pack_into("<H", d_raw, 26, 2)
                struct.pack_into("<I", d_raw, 28, self.block_size // 512)
                struct.pack_into("<I", d_raw, 40, blk)
                self.write_inode(nxt, d_raw)

                p_raw = self.read_inode(cur)
                p_links = struct.unpack_from("<H", p_raw, 26)[0]
                struct.pack_into("<H", p_raw, 26, p_links + 1)
                self.write_inode(cur, p_raw)

                self.add_dirent(cur, p, nxt, EXT2_FT_DIR)
            cur = nxt
        return cur

    def put_file(self, host_src: str, guest_dst: str, mode: int) -> None:
        gpath = norm_guest_path(guest_dst)
        parent = os.path.dirname(gpath)
        name = os.path.basename(gpath)
        if not name:
            raise RuntimeError(f"invalid destination path: {guest_dst}")
        with open(host_src, "rb") as sf:
            data = sf.read()
        p_ino = self.ensure_dir(parent)
        existing = self.lookup(p_ino, name)
        if existing is not None:
            raw = self.read_inode(existing)
            self.write_file_data(existing, raw, data, mode)
        else:
            ino = self.alloc_inode(is_dir=False, pref_grp=(p_ino - 1) // self.inodes_per_group)
            raw = bytearray(self.inode_size)
            struct.pack_into("<H", raw, 26, 1)  # i_links_count
            self.write_file_data(ino, raw, data, mode)
            self.add_dirent(p_ino, name, ino, EXT2_FT_REG_FILE)

    def read_file(self, guest_path: str) -> bytes:
        parts = [p for p in norm_guest_path(guest_path).split("/") if p]
        cur = EXT2_ROOT_INO
        for p in parts:
            nxt = self.lookup(cur, p)
            if nxt is None:
                raise FileNotFoundError(guest_path)
            cur = nxt
        raw = self.read_inode(cur)
        size = self.inode_size_bytes(raw)
        chunks = []
        rem = size
        for blk in self.inode_data_blocks(raw):
            take = min(rem, self.block_size)
            if blk == 0:
                chunks.append(b"\x00" * take)
            else:
                chunks.append(bytes(self.read_block(blk)[:take]))
            rem -= take
            if rem <= 0:
                break
        return b"".join(chunks)

    def list_dir(self, guest_dir: str) -> list[tuple[str, int, int]]:
        parts = [p for p in norm_guest_path(guest_dir).split("/") if p]
        cur = EXT2_ROOT_INO
        for p in parts:
            nxt = self.lookup(cur, p)
            if nxt is None:
                raise FileNotFoundError(guest_dir)
            cur = nxt
        out = []
        for _blk, _off, ino, _rl, _ft, name in self.iter_dir(cur):
            raw = self.read_inode(ino)
            mode = struct.unpack_from("<H", raw, 0)[0]
            size = self.inode_size_bytes(raw)
            out.append((name, mode, size))
        return out


# ---------------------------------------------------------------------------
# Slice helpers for FAT16 (--esp or fat16-raw) and debugfs-backed ext2
# ---------------------------------------------------------------------------


def extract_slice(disk_path: str, lba_start: int, lba_count: int, out_path: str) -> None:
    off = lba_start * SECTOR_SIZE
    rem = lba_count * SECTOR_SIZE
    with open(disk_path, "rb") as src, open(out_path, "wb") as dst:
        src.seek(off)
        while rem > 0:
            chunk = src.read(min(rem, 4 * 1024 * 1024))
            if not chunk:
                break
            dst.write(chunk)
            rem -= len(chunk)


def writeback_slice(disk_path: str, lba_start: int, lba_count: int, slice_path: str) -> None:
    off = lba_start * SECTOR_SIZE
    rem = lba_count * SECTOR_SIZE
    with open(slice_path, "rb") as src, open(disk_path, "r+b") as dst:
        dst.seek(off)
        while rem > 0:
            chunk = src.read(min(rem, 4 * 1024 * 1024))
            if not chunk:
                break
            dst.write(chunk)
            rem -= len(chunk)


def mtools_env() -> dict[str, str]:
    env = os.environ.copy()
    env["MTOOLS_SKIP_CHECK"] = "1"
    return env


def fat16_ensure_dirs(fat_img: str, guest_dir: str, mmd: str) -> None:
    parts = [p for p in norm_guest_path(guest_dir).split("/") if p]
    env = mtools_env()
    cur = ""
    for p in parts:
        cur += "/" + p
        subprocess.run(
            [mmd, "-D", "s", "-i", fat_img, f"::{cur}"],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        )


def run_fat16_op(img_path: str, part: tuple[int, int], raw_at_zero: bool, op: str, args_list: list[str]) -> int:
    mmd = find_tool(["mmd"])
    mcopy = find_tool(["mcopy"])
    mdir = find_tool(["mdir"])
    if not mmd or not mcopy or not mdir:
        raise RuntimeError("mtools (mmd/mcopy/mdir) required for FAT16 injection")

    env = mtools_env()
    if raw_at_zero:
        target = img_path
        tmpdir = None
    else:
        tmpdir = tempfile.TemporaryDirectory(prefix="disk_inj_esp_")
        target = os.path.join(tmpdir.name, "part.fat")
        extract_slice(img_path, part[0], part[1], target)

    try:
        if op == "mkdir":
            for d in args_list:
                fat16_ensure_dirs(target, d, mmd)
        elif op == "put":
            if len(args_list) % 2 != 0:
                raise RuntimeError("put requires <src> <dst> pairs")
            for i in range(0, len(args_list), 2):
                src, dst = args_list[i], norm_guest_path(args_list[i + 1])
                parent = os.path.dirname(dst)
                if parent and parent != "/":
                    fat16_ensure_dirs(target, parent, mmd)
                subprocess.run([mcopy, "-o", "-i", target, src, f"::{dst}"], env=env, check=True)
        elif op == "cat":
            dst = norm_guest_path(args_list[0])
            subprocess.run([mcopy, "-n", "-i", target, f"::{dst}", "-"], env=env, check=True)
        elif op == "ls":
            dst = norm_guest_path(args_list[0]) if args_list else "/"
            subprocess.run([mdir, "-i", target, f"::{dst}"], env=env, check=True)

        if not raw_at_zero and op in ("mkdir", "put"):
            writeback_slice(img_path, part[0], part[1], target)
    finally:
        if tmpdir is not None:
            tmpdir.cleanup()
    return 0


def ext2_debugfs_op(
    img_path: str,
    part: tuple[int, int],
    debugfs: str,
    op: str,
    items: list[str],
    explicit_mode: int | None,
) -> int:
    with tempfile.TemporaryDirectory(prefix="disk_inj_ext2_") as tmpdir:
        p2 = os.path.join(tmpdir, "root.ext2")
        extract_slice(img_path, part[0], part[1], p2)

        if op == "cat":
            g = norm_guest_path(items[0])
            out = os.path.join(tmpdir, "out.bin")
            subprocess.run([debugfs, "-R", f"dump {g} {out}", p2], check=True)
            with open(out, "rb") as f:
                sys.stdout.buffer.write(f.read())
            return 0

        if op == "ls":
            g = norm_guest_path(items[0]) if items else "/"
            subprocess.run([debugfs, "-R", f"ls -l {g}", p2], check=True)
            return 0

        # Ensure parent directories / targets exist via debugfs command batch
        cmds: list[str] = []
        created_dirs: set[str] = set()

        def queue_mkdir(gdir: str) -> None:
            parts = [p for p in norm_guest_path(gdir).split("/") if p]
            cur = ""
            for p in parts:
                cur += "/" + p
                if cur not in created_dirs:
                    cmds.append(f"mkdir {cur}")
                    created_dirs.add(cur)

        if op == "mkdir":
            for d in items:
                queue_mkdir(d)
        elif op == "put":
            if len(items) % 2 != 0:
                raise RuntimeError("put requires <src> <dst> pairs")
            for i in range(0, len(items), 2):
                src, dst = os.path.abspath(items[i]), norm_guest_path(items[i + 1])
                parent = os.path.dirname(dst)
                if parent and parent != "/":
                    queue_mkdir(parent)
                mode = (
                    explicit_mode
                    if explicit_mode is not None
                    else (0o755 if is_exec_dest(dst, src) else 0o644)
                )
                cmds.append(f"rm {dst}")
                cmds.append(f"write {src} {dst}")
                cmds.append(f"sif {dst} mode 0{0o100000 | mode:o}")

        cmd_file = os.path.join(tmpdir, "cmds.txt")
        with open(cmd_file, "w") as cf:
            cf.write("\n".join(cmds) + "\n")

        # debugfs returns 0 even if individual mkdir/rm lines note "already exists" or "not found"
        subprocess.run(
            [debugfs, "-w", "-f", cmd_file, p2],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        writeback_slice(img_path, part[0], part[1], p2)
    return 0


def ext2_python_op(
    img_path: str,
    part: tuple[int, int],
    op: str,
    items: list[str],
    explicit_mode: int | None,
) -> int:
    rw_mode = "r+b" if op in ("mkdir", "put") else "rb"
    with open(img_path, rw_mode) as f:
        fs = PureExt2(f, part[0] * SECTOR_SIZE)
        if op in ("mkdir", "put") and (fs.has_metadata_csum or fs.has_extents or fs.is_64bit):
            raise RuntimeError(
                "debugfs is required to write to ext4 images with metadata_csum/extents/64bit "
                "(PureExt2 fallback refuses ext4 writes to avoid corrupting checksums; "
                "install e2fsprogs or run with debugfs on PATH)"
            )
        if op == "mkdir":
            for d in items:
                fs.ensure_dir(d)
        elif op == "put":
            if len(items) % 2 != 0:
                raise RuntimeError("put requires <src> <dst> pairs")
            for i in range(0, len(items), 2):
                src, dst = items[i], norm_guest_path(items[i + 1])
                mode = (
                    explicit_mode
                    if explicit_mode is not None
                    else (0o755 if is_exec_dest(dst, src) else 0o644)
                )
                fs.put_file(src, dst, mode)
        elif op == "cat":
            sys.stdout.buffer.write(fs.read_file(items[0]))
        elif op == "ls":
            g = norm_guest_path(items[0]) if items else "/"
            for name, mode, sz in fs.list_dir(g):
                print(f"{mode:06o} {sz:10d} {name}")
        fs.flush_sb_counts()
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Format-aware disk.img injector")
    ap.add_argument("cmd", choices=["probe", "put", "mkdir", "cat", "ls"])
    ap.add_argument("disk", help="Path to disk.img")
    ap.add_argument("--esp", action="store_true", help="Target Partition 1 (ESP) instead of root")
    ap.add_argument("--mode", default=None, help="Octal file mode (e.g. 0755 or 0644)")
    ap.add_argument("--no-debugfs", action="store_true", help="Force PureExt2 path")
    ap.add_argument("args", nargs="*", help="Command arguments")
    ns = ap.parse_args()

    layout = detect_layout(ns.disk)
    if ns.cmd == "probe":
        print(layout["kind"])
        return 0

    explicit_mode = int(ns.mode, 8) if ns.mode is not None else None

    if layout["kind"] == "fat16-raw":
        return run_fat16_op(ns.disk, layout["esp"], True, ns.cmd, ns.args)

    if ns.esp:
        if layout["esp"] is None:
            raise RuntimeError(f"{ns.disk}: no ESP partition found")
        return run_fat16_op(ns.disk, layout["esp"], False, ns.cmd, ns.args)

    root_part = layout["root"]
    if root_part is None:
        raise RuntimeError(f"{ns.disk}: no ext2 root partition found")

    debugfs = None if ns.no_debugfs else find_tool(["debugfs"])
    if debugfs:
        return ext2_debugfs_op(ns.disk, root_part, debugfs, ns.cmd, ns.args, explicit_mode)
    return ext2_python_op(ns.disk, root_part, ns.cmd, ns.args, explicit_mode)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        print(f"disk_inject.py: command failed ({e.returncode}): {e.cmd}", file=sys.stderr)
        sys.exit(e.returncode or 1)
    except Exception as e:
        print(f"disk_inject.py: {e}", file=sys.stderr)
        sys.exit(1)
