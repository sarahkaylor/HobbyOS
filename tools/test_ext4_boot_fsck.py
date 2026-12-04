#!/usr/bin/env python3
"""Deterministic ARM64 headless QEMU boot-time ext4 integrity & recovery test.

Clones a GPT FAT16-ESP + ext4-root `disk.img` into a temporary directory (never
modifying the source image), injects deterministic filesystem faults into
Partition 2, boots HobbyOS in headless QEMU (HVF on Apple Silicon, TCG fallback
elsewhere, SMP=4), asserts boot `[FSCK]` serial markers, and validates repaired
Partition 2 images with `e2fsck -fn`.

Test cases:
  (a) clean       - Clean boot takes fast path (`[FSCK] / (ext4): clean`)
  (b) jbd2_replay - Dirty `s_state` + `INCOMPAT_RECOVER` + committed JBD2 txn
                    in inode 8 -> replays txn on boot, lands on home block,
                    `e2fsck -fn` rc=0
  (c) backup_sb   - Zeroed primary superblock -> restored from group-1 backup
                    (`backup_sb=1`), mounts `/`, `e2fsck -fn` rc=0
  (d) bitmap_drift- Leaked block bitmap bit + drifted GDT/SB free counts +
                    dirty `s_state` -> preen repair (`repaired`, `fixed=`),
                    `e2fsck -fn` rc=0
  (e) unfixed_ro  - Corrupt root inode CRC32C -> detects `unfixed errors` and
                    falls back to read-only mount (`mounting read-only`)
"""

from __future__ import annotations

import argparse
import os
import platform
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

# GPT Linux Filesystem Data GUID: 0FC63DAF-8483-4772-8E79-3D69D8477DE4 (LE wire)
GUID_LINUX_FS = bytes([
    0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47,
    0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4,
])

EXT2_VALID_FS = 0x0001
EXT4_INCOMPAT_RECOVER = 0x0004
EXT4_INCOMPAT_64BIT = 0x0080
EXT4_INCOMPAT_CSUM_SEED = 0x2000
EXT4_RO_METADATA_CSUM = 0x0400

JBD2_MAGIC = 0xC03B3998
JBD2_DESCRIPTOR_BLOCK = 1
JBD2_COMMIT_BLOCK = 2
JBD2_SB_V1 = 3
JBD2_SB_V2 = 4
JBD2_FLAG_ESCAPE = 1
JBD2_FLAG_SAME_UUID = 2
JBD2_FLAG_LAST_TAG = 8
JBD2_INCOMPAT_64BIT = 0x02
JBD2_INCOMPAT_CSUM_V2 = 0x08
JBD2_INCOMPAT_CSUM_V3 = 0x10

# Precomputed Castagnoli CRC32C table (0x82F63B78, un-inverted accumulator)
_CRC32C_TBL = []
for _i in range(256):
    _c = _i
    for _ in range(8):
        _c = (_c >> 1) ^ 0x82F63B78 if (_c & 1) else (_c >> 1)
    _CRC32C_TBL.append(_c)


def crc32c(crc: int, data: bytes | bytearray | memoryview) -> int:
    crc &= 0xFFFFFFFF
    tbl = _CRC32C_TBL
    for b in data:
        crc = tbl[(crc ^ b) & 0xFF] ^ (crc >> 8)
    return crc & 0xFFFFFFFF


def find_tool(names: list[str]) -> str | None:
    extra = [
        "/opt/homebrew/opt/e2fsprogs/sbin",
        "/usr/local/opt/e2fsprogs/sbin",
        "/opt/homebrew/bin",
        "/opt/homebrew/sbin",
        "/usr/sbin",
        "/sbin",
        "/usr/bin",
    ]
    path_dirs = os.environ.get("PATH", "").split(os.pathsep) + extra
    for d in path_dirs:
        if not d:
            continue
        for n in names:
            p = os.path.join(d, n)
            if os.path.isfile(p) and os.access(p, os.X_OK):
                return p
    return None


def find_edk2_aarch64() -> str | None:
    cands = [
        os.environ.get("EDK2_AARCH64", ""),
        "/opt/homebrew/share/qemu/edk2-aarch64-code.fd",
        "/usr/local/share/qemu/edk2-aarch64-code.fd",
        "/usr/share/AAVMF/AAVMF_CODE.fd",
        "/usr/share/qemu-efi-aarch64/QEMU_EFI.fd",
        "/usr/share/edk2/aarch64/QEMU_EFI.fd",
    ]
    for p in cands:
        if p and os.path.isfile(p):
            return p
    return None


def find_gpt_linux_part(img_path: str) -> tuple[int, int]:
    """Return (start_lba, nsectors) of Partition 2 (Linux FS) in GPT disk.img."""
    with open(img_path, "rb") as f:
        f.seek(512)
        hdr = f.read(512)
        if hdr[:8] != b"EFI PART":
            raise RuntimeError(f"{img_path}: missing GPT header at LBA 1")
        part_lba = struct.unpack_from("<Q", hdr, 72)[0]
        num_ent = struct.unpack_from("<I", hdr, 80)[0]
        ent_sz = struct.unpack_from("<I", hdr, 84)[0]
        f.seek(part_lba * 512)
        entries = f.read(num_ent * ent_sz)

    for i in range(num_ent):
        e = entries[i * ent_sz : (i + 1) * ent_sz]
        if e[:16] == GUID_LINUX_FS:
            first_lba = struct.unpack_from("<Q", e, 32)[0]
            last_lba = struct.unpack_from("<Q", e, 40)[0]
            return first_lba, (last_lba - first_lba + 1)
    raise RuntimeError(f"{img_path}: no GPT Linux Filesystem partition found")


def sb_csum_seed(sb: bytes | bytearray) -> int:
    incompat = struct.unpack_from("<I", sb, 0x60)[0]
    if incompat & EXT4_INCOMPAT_CSUM_SEED:
        return struct.unpack_from("<I", sb, 0x270)[0]
    return crc32c(0xFFFFFFFF, sb[0x68:0x78])


def sb_update_csum(sb: bytearray) -> None:
    ro = struct.unpack_from("<I", sb, 0x64)[0]
    if ro & EXT4_RO_METADATA_CSUM:
        cs = crc32c(0xFFFFFFFF, sb[:0x3FC])
        struct.pack_into("<I", sb, 0x3FC, cs)


def gdt_update_csum(sb: bytes | bytearray, g: int, gd: bytearray, desc_sz: int) -> None:
    ro = struct.unpack_from("<I", sb, 0x64)[0]
    if not (ro & EXT4_RO_METADATA_CSUM):
        return
    seed = sb_csum_seed(sb)
    crc = crc32c(seed, struct.pack("<I", g))
    crc = crc32c(crc, gd[:0x1E])
    crc = crc32c(crc, b"\x00\x00")
    if desc_sz > 0x20:
        crc = crc32c(crc, gd[0x20:desc_sz])
    struct.pack_into("<H", gd, 0x1E, crc & 0xFFFF)


def inode_update_csum(sb: bytes | bytearray, ino: int, raw: bytearray, isz: int) -> None:
    ro = struct.unpack_from("<I", sb, 0x64)[0]
    if not (ro & EXT4_RO_METADATA_CSUM):
        return
    seed = sb_csum_seed(sb)
    gen = struct.unpack_from("<I", raw, 0x64)[0]
    crc = crc32c(seed, struct.pack("<II", ino, gen))
    crc = crc32c(crc, raw[:0x7C])
    crc = crc32c(crc, b"\x00\x00")
    crc = crc32c(crc, raw[0x7E:0x80])
    extra = struct.unpack_from("<H", raw, 0x80)[0] if isz > 128 else 0
    if isz > 128:
        crc = crc32c(crc, raw[0x80:0x82])
        if isz >= 132 and extra >= 4:
            crc = crc32c(crc, b"\x00\x00")
            if isz > 0x84:
                crc = crc32c(crc, raw[0x84:isz])
            struct.pack_into("<H", raw, 0x7C, crc & 0xFFFF)
            struct.pack_into("<H", raw, 0x82, (crc >> 16) & 0xFFFF)
            return
        if isz > 0x82:
            crc = crc32c(crc, raw[0x82:isz])
    struct.pack_into("<H", raw, 0x7C, crc & 0xFFFF)


def parse_ext4_geom(f, p2_off: int) -> dict:
    f.seek(p2_off + 1024)
    sb = bytearray(f.read(1024))
    magic = struct.unpack_from("<H", sb, 0x38)[0]
    if magic != 0xEF53:
        raise RuntimeError(f"Partition 2 has invalid ext4 magic 0x{magic:04x}")
    log_bs = struct.unpack_from("<I", sb, 0x18)[0]
    bs = 1024 << log_bs
    incompat = struct.unpack_from("<I", sb, 0x60)[0]
    ro_compat = struct.unpack_from("<I", sb, 0x64)[0]
    is_64 = bool(incompat & EXT4_INCOMPAT_64BIT)
    s_desc_sz = struct.unpack_from("<H", sb, 0xFE)[0]
    desc_sz = s_desc_sz if (is_64 and s_desc_sz >= 64) else 32
    gdt_blk = struct.unpack_from("<I", sb, 0x14)[0] + 1
    isz = struct.unpack_from("<H", sb, 0x58)[0]
    bpg = struct.unpack_from("<I", sb, 0x20)[0]
    ipg = struct.unpack_from("<I", sb, 0x28)[0]
    first_data_block = struct.unpack_from("<I", sb, 0x14)[0]
    blocks_count = struct.unpack_from("<I", sb, 0x04)[0]
    if is_64:
        blocks_count |= struct.unpack_from("<I", sb, 0x150)[0] << 32
    ngroups = (blocks_count - first_data_block + bpg - 1) // bpg
    f.seek(p2_off + gdt_blk * bs)
    gdt = bytearray(f.read(bs))
    bbm_blk = struct.unpack_from("<I", gdt, 0x00)[0]
    ibm_blk = struct.unpack_from("<I", gdt, 0x04)[0]
    itab_blk = struct.unpack_from("<I", gdt, 0x08)[0]
    if is_64 and desc_sz >= 64:
        bbm_blk |= struct.unpack_from("<I", gdt, 0x20)[0] << 32
        ibm_blk |= struct.unpack_from("<I", gdt, 0x24)[0] << 32
        itab_blk |= struct.unpack_from("<I", gdt, 0x28)[0] << 32
    return {
        "sb": sb,
        "bs": bs,
        "is_64": is_64,
        "desc_sz": desc_sz,
        "gdt_blk": gdt_blk,
        "gdt": gdt,
        "isz": isz,
        "bpg": bpg,
        "ipg": ipg,
        "first_data_block": first_data_block,
        "blocks_count": blocks_count,
        "ngroups": ngroups,
        "bbm_blk": bbm_blk,
        "ibm_blk": ibm_blk,
        "itab_blk": itab_blk,
        "incompat": incompat,
        "ro_compat": ro_compat,
    }


def bmap_extent_py(f, p2_off: int, bs: int, raw_ino: bytes, lblk: int) -> int:
    node = raw_ino[0x28:0x64]
    for _ in range(6):
        magic, entries, _max, depth = struct.unpack_from("<HHHH", node, 0)
        if magic != 0xF30A or entries == 0:
            raise RuntimeError(f"bad extent header magic=0x{magic:04x} entries={entries}")
        chosen = None
        for i in range(entries):
            e = node[12 + i * 12 : 24 + i * 12]
            key = struct.unpack_from("<I", e, 0)[0]
            if key <= lblk:
                chosen = e
            else:
                break
        if chosen is None:
            raise RuntimeError(f"lblk {lblk} not mapped in extent tree")
        if depth == 0:
            ee_blk, ee_len, start_hi, start_lo = struct.unpack_from("<IHHI", chosen, 0)
            if ee_len > 32768:
                ee_len -= 32768
            if lblk >= ee_blk + ee_len:
                raise RuntimeError(f"lblk {lblk} out of leaf extent")
            return ((start_hi << 32) | start_lo) + (lblk - ee_blk)
        leaf_lo, leaf_hi = struct.unpack_from("<IH", chosen, 4)
        child = (leaf_hi << 32) | leaf_lo
        f.seek(p2_off + child * bs)
        node = f.read(bs)
    raise RuntimeError("extent tree depth exceeded")


def inject_jbd2_replay(img_path: str, p2_off: int) -> dict:
    """Write a committed JBD2 txn modifying an untouched inode without checkpointing.

    Prefers inode 11 (lost+found) i_mtime so MODE=unit_tests file activity in '/'
    does not overwrite the replayed timestamp; falls back to root inode 2 i_atime.
    """
    with open(img_path, "r+b") as f:
        g = parse_ext4_geom(f, p2_off)
        sb, bs, isz = g["sb"], g["bs"], g["isz"]
        itab_blk = g["itab_blk"]

        # Read inode 8 (journal inode, index 7 in group 0)
        ino8_byte = 7 * isz
        f.seek(p2_off + (itab_blk + ino8_byte // bs) * bs + (ino8_byte % bs))
        ino8 = f.read(isz)

        # Map journal logical block 0 (JBD2 superblock) via inode 8's extent tree
        j_sb_p = bmap_extent_py(f, p2_off, bs, ino8, 0)

        f.seek(p2_off + j_sb_p * bs)
        jsb = bytearray(f.read(bs))
        j_magic, j_btype = struct.unpack_from(">II", jsb, 0)
        if j_magic != JBD2_MAGIC or j_btype not in (JBD2_SB_V1, JBD2_SB_V2):
            raise RuntimeError(f"Invalid JBD2 SB magic=0x{j_magic:08x} type={j_btype}")
        j_first = struct.unpack_from(">I", jsb, 0x14)[0]
        j_seq = struct.unpack_from(">I", jsb, 0x18)[0]
        j_incompat = struct.unpack_from(">I", jsb, 0x28)[0] if j_btype == JBD2_SB_V2 else 0
        j_uuid = bytes(jsb[0x30:0x40])
        j_is64 = bool(j_incompat & JBD2_INCOMPAT_64BIT)
        j_v3 = bool(j_incompat & JBD2_INCOMPAT_CSUM_V3)
        j_has_csum = bool(j_incompat & (JBD2_INCOMPAT_CSUM_V2 | JBD2_INCOMPAT_CSUM_V3))
        j_seed = crc32c(0xFFFFFFFF, j_uuid) if j_has_csum else 0

        # Map j_first, j_first+1, j_first+2 (typically 1, 2, 3)
        j_desc_p = bmap_extent_py(f, p2_off, bs, ino8, j_first)
        j_data_p = bmap_extent_py(f, p2_off, bs, ino8, j_first + 1)
        j_comm_p = bmap_extent_py(f, p2_off, bs, ino8, j_first + 2)

        # Choose untouched target inode: prefer inode 11 (lost+found) i_mtime,
        # fallback to root inode 2 i_atime (never touched on mount/unlink).
        target_ino = 2
        field_off = 0x08  # i_atime
        ino11_byte = 10 * isz
        f.seek(p2_off + (itab_blk + ino11_byte // bs) * bs + (ino11_byte % bs))
        ino11_raw = f.read(isz)
        if len(ino11_raw) == isz and struct.unpack_from("<H", ino11_raw, 0x00)[0] != 0 and struct.unpack_from("<I", ino11_raw, 0x14)[0] == 0:
            target_ino = 11
            field_off = 0x10  # i_mtime

        target_byte = (target_ino - 1) * isz
        target_blk = itab_blk + (target_byte // bs)
        target_off = target_byte % bs

        f.seek(p2_off + target_blk * bs)
        mod_itb = bytearray(f.read(bs))
        t_ino = bytearray(mod_itb[target_off : target_off + isz])
        old_val = struct.unpack_from("<I", t_ino, field_off)[0]
        new_val = (old_val + 321) & 0xFFFFFFFF
        if new_val == 0:
            new_val = 321
        struct.pack_into("<I", t_ino, field_off, new_val)
        inode_update_csum(sb, target_ino, t_ino, isz)
        mod_itb[target_off : target_off + isz] = t_ino

        # Compute tag data checksum over unescaped block
        tag_csum = 0
        if j_has_csum:
            tag_csum = crc32c(crc32c(j_seed, struct.pack(">I", j_seq)), mod_itb)

        j_data = bytearray(mod_itb)
        t_flags = JBD2_FLAG_SAME_UUID | JBD2_FLAG_LAST_TAG
        if struct.unpack_from(">I", j_data, 0)[0] == JBD2_MAGIC:
            t_flags |= JBD2_FLAG_ESCAPE
            struct.pack_into(">I", j_data, 0, 0)

        # Build descriptor block
        desc = bytearray(bs)
        struct.pack_into(">III", desc, 0, JBD2_MAGIC, JBD2_DESCRIPTOR_BLOCK, j_seq)
        home_lo = target_blk & 0xFFFFFFFF
        home_hi = (target_blk >> 32) & 0xFFFFFFFF
        if j_v3:
            struct.pack_into(">IIII", desc, 12, home_lo, t_flags, home_hi, tag_csum)
        elif j_is64:
            struct.pack_into(">IHHI", desc, 12, home_lo, tag_csum & 0xFFFF, t_flags, home_hi)
        else:
            struct.pack_into(">IHH", desc, 12, home_lo, tag_csum & 0xFFFF, t_flags)
        if j_has_csum:
            dc = crc32c(crc32c(j_seed, desc[: bs - 4]), b"\x00\x00\x00\x00")
            struct.pack_into(">I", desc, bs - 4, dc)

        # Build commit block
        comm = bytearray(bs)
        struct.pack_into(">III", comm, 0, JBD2_MAGIC, JBD2_COMMIT_BLOCK, j_seq)
        if j_has_csum:
            cc = crc32c(j_seed, comm[:0x10])
            cc = crc32c(cc, b"\x00\x00\x00\x00")
            cc = crc32c(cc, comm[0x14:])
            struct.pack_into(">I", comm, 0x10, cc)

        # Write descriptor, data, commit blocks to journal
        f.seek(p2_off + j_desc_p * bs)
        f.write(desc)
        f.seek(p2_off + j_data_p * bs)
        f.write(j_data)
        f.seek(p2_off + j_comm_p * bs)
        f.write(comm)

        # Update JBD2 superblock (s_start = j_first)
        struct.pack_into(">I", jsb, 0x1C, j_first)
        if j_has_csum:
            tmp = bytearray(jsb[:1024])
            tmp[0xFC:0x100] = b"\x00\x00\x00\x00"
            struct.pack_into(">I", jsb, 0xFC, crc32c(0xFFFFFFFF, tmp))
        f.seek(p2_off + j_sb_p * bs)
        f.write(jsb)

        # Mark ext4 SB dirty + INCOMPAT_RECOVER
        incompat = struct.unpack_from("<I", sb, 0x60)[0] | EXT4_INCOMPAT_RECOVER
        struct.pack_into("<I", sb, 0x60, incompat)
        struct.pack_into("<H", sb, 0x3A, 0)
        sb_update_csum(sb)
        f.seek(p2_off + 1024)
        f.write(sb)
        f.flush()
    return {
        "target_ino": target_ino,
        "target_blk": target_blk,
        "target_off": target_off,
        "field_off": field_off,
        "bs": bs,
        "new_val": new_val,
    }


def inject_zero_primary_sb(img_path: str, p2_off: int) -> None:
    with open(img_path, "r+b") as f:
        f.seek(p2_off + 1024)
        f.write(b"\x00" * 1024)
        f.flush()


def inject_bitmap_drift(img_path: str, p2_off: int) -> None:
    """Scan all block groups (0..ngroups-1) for an initialized group with a free
    block, leak one block bitmap bit, drift that group's & SB's free block counts,
    and clear EXT2_VALID_FS."""
    with open(img_path, "r+b") as f:
        g = parse_ext4_geom(f, p2_off)
        sb, bs, desc_sz = g["sb"], g["bs"], g["desc_sz"]
        bpg = g["bpg"]
        is_64 = g["is_64"]
        ngroups = g["ngroups"]
        first_data_block = g["first_data_block"]
        blocks_count = g["blocks_count"]
        seed = sb_csum_seed(sb)

        chosen_g = -1
        chosen_gdt_blk = 0
        chosen_gd_off = 0
        chosen_gdt_buf = None
        chosen_bbm_blk = 0
        chosen_bbm = None
        chosen_nblks = 0

        for grp in range(ngroups):
            gd_byte = grp * desc_sz
            gdt_blk_i = g["gdt_blk"] + (gd_byte // bs)
            gd_off = gd_byte % bs
            f.seek(p2_off + gdt_blk_i * bs)
            gdt_buf = bytearray(f.read(bs))
            gd = gdt_buf[gd_off : gd_off + desc_sz]
            gd_flags = struct.unpack_from("<H", gd, 0x12)[0]
            if gd_flags & 0x0002:  # EXT4_BG_BLOCK_UNINIT
                continue
            bbm_blk = struct.unpack_from("<I", gd, 0x00)[0]
            if is_64 and desc_sz >= 64:
                bbm_blk |= struct.unpack_from("<I", gd, 0x20)[0] << 32
            g_start = first_data_block + grp * bpg
            nblks_g = min(bpg, blocks_count - g_start)
            f.seek(p2_off + bbm_blk * bs)
            bbm = bytearray(f.read(bs))
            leaked = -1
            for b in range(nblks_g):
                if not ((bbm[b >> 3] >> (b & 7)) & 1):
                    bbm[b >> 3] |= 1 << (b & 7)
                    leaked = b
                    break
            if leaked >= 0:
                chosen_g = grp
                chosen_gdt_blk = gdt_blk_i
                chosen_gd_off = gd_off
                chosen_gdt_buf = gdt_buf
                chosen_bbm_blk = bbm_blk
                chosen_bbm = bbm
                chosen_nblks = nblks_g
                break

        if chosen_g < 0 or chosen_gdt_buf is None or chosen_bbm is None:
            raise RuntimeError(f"No free block found across {ngroups} block groups to leak")

        f.seek(p2_off + chosen_bbm_blk * bs)
        f.write(chosen_bbm)

        gd_slice = bytearray(chosen_gdt_buf[chosen_gd_off : chosen_gd_off + desc_sz])
        bbm_cs = crc32c(seed, chosen_bbm[: (bpg + 7) // 8])
        struct.pack_into("<H", gd_slice, 0x18, bbm_cs & 0xFFFF)
        if is_64 and desc_sz >= 64:
            struct.pack_into("<H", gd_slice, 0x38, (bbm_cs >> 16) & 0xFFFF)

        # Drift GDT free_b and SB free_blocks while keeping gd_free_b <= nblks_g
        gd_fb = struct.unpack_from("<H", gd_slice, 0x0C)[0]
        if is_64 and desc_sz >= 64:
            gd_fb |= struct.unpack_from("<H", gd_slice, 0x2C)[0] << 16
        delta = 5 if (gd_fb + 5 <= chosen_nblks) else -1
        new_gd_fb = gd_fb + delta
        struct.pack_into("<H", gd_slice, 0x0C, new_gd_fb & 0xFFFF)
        if is_64 and desc_sz >= 64:
            struct.pack_into("<H", gd_slice, 0x2C, (new_gd_fb >> 16) & 0xFFFF)

        gdt_update_csum(sb, chosen_g, gd_slice, desc_sz)
        chosen_gdt_buf[chosen_gd_off : chosen_gd_off + desc_sz] = gd_slice
        f.seek(p2_off + chosen_gdt_blk * bs)
        f.write(chosen_gdt_buf)

        sb_fb = struct.unpack_from("<I", sb, 0x0C)[0]
        if is_64:
            sb_fb |= struct.unpack_from("<I", sb, 0x158)[0] << 32
        new_sb_fb = max(0, sb_fb + delta)
        struct.pack_into("<I", sb, 0x0C, new_sb_fb & 0xFFFFFFFF)
        if is_64:
            struct.pack_into("<I", sb, 0x158, (new_sb_fb >> 32) & 0xFFFFFFFF)
        struct.pack_into("<H", sb, 0x3A, 0)
        sb_update_csum(sb)
        f.seek(p2_off + 1024)
        f.write(sb)
        f.flush()


def inject_corrupt_inode_csum(img_path: str, p2_off: int) -> None:
    """Corrupt checksum of first allocated user inode (fallback: root ino 2)
    so ext4_fsck returns 4 (unfixed) while '/' can still mount read-only."""
    with open(img_path, "r+b") as f:
        g = parse_ext4_geom(f, p2_off)
        sb, bs, isz = g["sb"], g["bs"], g["isz"]
        ipg = g["ipg"]
        first_ino = struct.unpack_from("<I", sb, 0x54)[0]
        f.seek(p2_off + g["ibm_blk"] * bs)
        ibm = f.read(bs)

        target_ino = 2
        for idx in range(first_ino - 1, min(ipg, first_ino + 256)):
            if (ibm[idx >> 3] >> (idx & 7)) & 1:
                ino = idx + 1
                byte_off = idx * isz
                blk = g["itab_blk"] + (byte_off // bs)
                off = byte_off % bs
                f.seek(p2_off + blk * bs + off)
                raw = f.read(isz)
                mode = struct.unpack_from("<H", raw, 0x00)[0]
                dtime = struct.unpack_from("<I", raw, 0x14)[0]
                if mode != 0 and dtime == 0:
                    target_ino = ino
                    break

        idx = target_ino - 1
        byte_off = idx * isz
        blk = g["itab_blk"] + (byte_off // bs)
        off = byte_off % bs
        f.seek(p2_off + blk * bs)
        itb = bytearray(f.read(bs))
        cs_lo = struct.unpack_from("<H", itb, off + 0x7C)[0]
        struct.pack_into("<H", itb, off + 0x7C, cs_lo ^ 0x55AA)
        f.seek(p2_off + blk * bs)
        f.write(itb)
        # Clear EXT2_VALID_FS so boot takes full 4-pass check immediately
        struct.pack_into("<H", sb, 0x3A, 0)
        sb_update_csum(sb)
        f.seek(p2_off + 1024)
        f.write(sb)
        f.flush()


def build_qemu_cmd(disk_path: str, edk2: str, smp: int, mem_mb: int, accel: str) -> list[str]:
    if accel == "hvf":
        mach = ["-M", "virt,gic-version=3,highmem=on", "-cpu", "host", "-accel", "hvf"]
    else:
        mach = ["-M", "virt", "-cpu", "cortex-a53", "-accel", "tcg,thread=multi", "-semihosting"]
    return [
        "qemu-system-aarch64",
        *mach,
        "-smp", str(smp),
        "-m", f"{mem_mb}M",
        "-bios", edk2,
        "-display", "none",
        "-serial", "stdio",
        "-drive", f"if=none,file={disk_path},format=raw,id=hd0",
        "-device", "virtio-blk-device,drive=hd0",
        "-device", "virtio-gpu-device",
        "-device", "virtio-keyboard-device",
        "-device", "virtio-tablet-device",
        "-netdev", "user,id=net0",
        "-device", "virtio-net-device,netdev=net0,mac=52:54:00:12:34:56",
        "-action", "shutdown=poweroff",
    ]


def run_qemu_boot(
    cmd: list[str],
    timeout_s: float,
    stop_markers: list[str] | None = None,
) -> tuple[str, bool, float]:
    """Run QEMU headless, return (serial_log, exited_cleanly, elapsed_s)."""
    t0 = time.monotonic()
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        stdin=subprocess.DEVNULL,
        bufsize=0,
    )
    chunks: list[bytes] = []
    exited_cleanly = False
    try:
        assert proc.stdout is not None
        os.set_blocking(proc.stdout.fileno(), False)
        while True:
            elapsed = time.monotonic() - t0
            if elapsed >= timeout_s:
                break
            try:
                data = proc.stdout.read(4096)
                if data:
                    chunks.append(data)
            except BlockingIOError:
                pass
            if proc.poll() is not None:
                # Drain any remaining buffered serial output
                while True:
                    try:
                        more = proc.stdout.read(4096)
                        if not more:
                            break
                        chunks.append(more)
                    except BlockingIOError:
                        break
                exited_cleanly = True
                break
            if stop_markers:
                text = b"".join(chunks).decode("utf-8", errors="replace")
                if all(m in text for m in stop_markers):
                    # Give the kernel 0.5s in case it is already halting cleanly
                    time.sleep(0.5)
                    if proc.poll() is not None:
                        exited_cleanly = True
                    break
            else:
                text = b"".join(chunks).decode("utf-8", errors="replace")
                if "Mode: DESKTOP" in text and "mounted at '/'" in text:
                    time.sleep(0.5)
                    break
            time.sleep(0.05)
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=3)
        if proc.stdout is not None:
            try:
                rem = proc.stdout.read()
                if rem:
                    chunks.append(rem)
            except Exception:
                pass
    log = b"".join(chunks).decode("utf-8", errors="replace")
    return log, exited_cleanly, time.monotonic() - t0


def run_e2fsck_on_p2(e2fsck: str, disk_path: str, p2_off: int, p2_len: int, tmpdir: str) -> tuple[int, str]:
    p2_raw = os.path.join(tmpdir, "p2_check.ext4")
    with open(disk_path, "rb") as src, open(p2_raw, "wb") as dst:
        src.seek(p2_off)
        rem = p2_len
        while rem > 0:
            buf = src.read(min(rem, 4 * 1024 * 1024))
            if not buf:
                break
            dst.write(buf)
            rem -= len(buf)
    res = subprocess.run([e2fsck, "-fn", p2_raw], capture_output=True, text=True)
    os.unlink(p2_raw)
    return res.returncode, res.stdout + res.stderr


def main() -> int:
    ap = argparse.ArgumentParser(description="ARM64 headless QEMU boot ext4 fsck recovery test")
    ap.add_argument("--disk", default="disk.img", help="Source GPT ext4 disk.img (read-only)")
    ap.add_argument("--timeout", type=float, default=30.0, help="Per-case timeout seconds (default: 30)")
    ap.add_argument("--smp", type=int, default=4, help="QEMU SMP cores (>= 4, default: 4)")
    ap.add_argument("--mem-mb", type=int, default=16384, help="QEMU RAM MiB (default: 16384)")
    ap.add_argument("--accel", choices=["auto", "hvf", "tcg"], default="auto")
    ap.add_argument("--cases", default="clean,jbd2_replay,backup_sb,bitmap_drift,unfixed_ro",
                    help="Comma-separated cases to run")
    ap.add_argument("--verbose", action="store_true", help="Print full serial logs")
    args = ap.parse_args()

    if args.smp < 4:
        print("ERROR: --smp must be >= 4 (GEMINI.md SMP requirement)", file=sys.stderr)
        return 2

    if not os.path.isfile(args.disk):
        print(f"ERROR: disk image not found: {args.disk}", file=sys.stderr)
        return 2

    if not find_tool(["qemu-system-aarch64"]):
        print("ERROR: qemu-system-aarch64 not found on PATH", file=sys.stderr)
        return 2

    edk2 = find_edk2_aarch64()
    if not edk2:
        print("ERROR: edk2-aarch64-code.fd not found", file=sys.stderr)
        return 2

    e2fsck = find_tool(["e2fsck", "fsck.ext4"])
    accel = args.accel
    if accel == "auto":
        accel = "hvf" if (platform.system() == "Darwin" and platform.machine() == "arm64") else "tcg"

    p2_lba, p2_secs = find_gpt_linux_part(args.disk)
    p2_off = p2_lba * 512
    p2_len = p2_secs * 512

    print(f"[boot-fsck] disk={args.disk} p2_lba={p2_lba} ({p2_len // (1024*1024)} MiB) "
          f"accel={accel} smp={args.smp} e2fsck={e2fsck or 'missing'}")

    selected = [c.strip() for c in args.cases.split(",") if c.strip()]
    failures: list[str] = []

    with tempfile.TemporaryDirectory(prefix="hobbyos_boot_fsck_") as tmpdir:
        for case in selected:
            work_img = os.path.join(tmpdir, f"{case}.img")
            shutil.copyfile(args.disk, work_img)

            meta = {}
            if case == "clean":
                pass
            elif case == "jbd2_replay":
                meta = inject_jbd2_replay(work_img, p2_off)
            elif case == "backup_sb":
                inject_zero_primary_sb(work_img, p2_off)
            elif case == "bitmap_drift":
                inject_bitmap_drift(work_img, p2_off)
            elif case == "unfixed_ro":
                inject_corrupt_inode_csum(work_img, p2_off)
            else:
                print(f"[SKIP] unknown case: {case}")
                continue

            # For unfixed_ro we only need boot fsck + RO mount markers (do not
            # wait for desktop/test wave to fail writing to an RO root).
            stop_markers = None
            if case == "unfixed_ro":
                stop_markers = ["[FSCK] / (ext4): unfixed errors", "mounting read-only"]

            cmd = build_qemu_cmd(work_img, edk2, args.smp, args.mem_mb, accel)
            log, exited_cleanly, elapsed = run_qemu_boot(cmd, args.timeout, stop_markers)

            if args.verbose:
                print(f"--- serial ({case}, {elapsed:.1f}s, clean_exit={exited_cleanly}) ---")
                print(log)
                print("--- end serial ---")

            ok = True
            detail = []

            if case == "clean":
                if "[FSCK] / (ext4): clean" not in log:
                    ok = False
                    detail.append("missing '[FSCK] / (ext4): clean'")
                if "ext4 root filesystem mounted at '/'" not in log and "[UNIT] ext4 root mounted at '/'" not in log:
                    ok = False
                    detail.append("missing ext4 root mounted marker")
            elif case == "jbd2_replay":
                if "[FSCK] JBD2 replayed 1 txns" not in log:
                    ok = False
                    detail.append("missing '[FSCK] JBD2 replayed 1 txns'")
                if "[FSCK] / (ext4): repaired" not in log or "replayed=1" not in log:
                    ok = False
                    detail.append("missing repaired/replayed=1 marker")
                with open(work_img, "rb") as f:
                    f.seek(p2_off + meta["target_blk"] * meta["bs"] + meta["target_off"] + meta["field_off"])
                    got_val = struct.unpack("<I", f.read(4))[0]
                if got_val != meta["new_val"]:
                    ok = False
                    detail.append(
                        f"replayed ino {meta['target_ino']} field 0x{meta['field_off']:x} mismatch "
                        f"({got_val} != {meta['new_val']})"
                    )
            elif case == "backup_sb":
                if "restored from group 1 backup" not in log:
                    ok = False
                    detail.append("missing backup SB restore log")
                if "[FSCK] / (ext4): repaired" not in log or "backup_sb=1" not in log:
                    ok = False
                    detail.append("missing repaired/backup_sb=1 marker")
                if "ext4 root filesystem mounted at '/'" not in log and "[UNIT] ext4 root mounted at '/'" not in log:
                    ok = False
                    detail.append("missing ext4 root mounted after backup SB restore")
                with open(work_img, "rb") as f:
                    f.seek(p2_off + 1024 + 0x38)
                    magic = struct.unpack("<H", f.read(2))[0]
                if magic != 0xEF53:
                    ok = False
                    detail.append(f"primary SB magic still 0x{magic:04x}")
            elif case == "bitmap_drift":
                if "[FSCK] / (ext4): repaired" not in log or "fixed=" not in log:
                    ok = False
                    detail.append("missing repaired/fixed= marker")
                if "ext4 root filesystem mounted at '/'" not in log and "[UNIT] ext4 root mounted at '/'" not in log:
                    ok = False
                    detail.append("missing ext4 root mounted after bitmap repair")
            elif case == "unfixed_ro":
                if "[FSCK] / (ext4): unfixed errors" not in log:
                    ok = False
                    detail.append("missing '[FSCK] / (ext4): unfixed errors'")
                if "mounting read-only" not in log:
                    ok = False
                    detail.append("missing 'mounting read-only' fallback marker")

            # Run e2fsck -fn verification on repaired cases when QEMU halted cleanly
            e2_note = "e2fsck=skip"
            if e2fsck and case != "unfixed_ro":
                if exited_cleanly:
                    rc, eout = run_e2fsck_on_p2(e2fsck, work_img, p2_off, p2_len, tmpdir)
                    e2_note = f"e2fsck_rc={rc}"
                    if rc != 0:
                        ok = False
                        detail.append(f"e2fsck -fn failed rc={rc}: {eout.strip()[:200]}")
                else:
                    e2_note = "e2fsck=skipped(guest_did_not_halt)"
            elif e2fsck and case == "unfixed_ro":
                rc, _ = run_e2fsck_on_p2(e2fsck, work_img, p2_off, p2_len, tmpdir)
                e2_note = f"e2fsck_rc={rc}(expected!=0)"
                if rc == 0:
                    ok = False
                    detail.append("e2fsck unexpectedly passed on corrupted unfixed_ro image")

            # Print concise FSCK lines from serial for visibility
            fsck_lines = [ln.strip() for ln in log.splitlines() if "[FSCK]" in ln]
            status = "PASS" if ok else "FAIL"
            print(f"[{status}] {case:12s} ({elapsed:4.1f}s, halt={int(exited_cleanly)}, {e2_note})")
            for fl in fsck_lines[:6]:
                print(f"       {fl}")
            if not ok:
                failures.append(f"{case}: {'; '.join(detail)}")
                for d in detail:
                    print(f"       ERROR: {d}")
                if not args.verbose:
                    tail = "\n".join(log.splitlines()[-20:])
                    print(f"       --- serial tail ---\n{tail}\n       -------------------")

    if failures:
        print(f"\nBOOT-FSCK FAILED ({len(failures)}/{len(selected)}): {failures}")
        return 1
    print(f"\nBOOT-FSCK ALL PASSED ({len(selected)}/{len(selected)})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
