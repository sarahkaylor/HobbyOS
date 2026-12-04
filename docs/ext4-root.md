# HobbyOS ext4 Primary Root Filesystem

HobbyOS boots with a GPT-partitioned `disk.img` whose primary root filesystem (`/`) defaults to **ext4** (`ROOT_FS ?= ext4`), paired with a 64 MiB FAT16 EFI System Partition mounted at `/boot`.

## 1. Disk Layout & Partitioning

- **Protective MBR + GPT** (created by `tools/mkdisk_ext2.py` / `tools/mkdisk_ext4.py`):
  - **Partition 1 (ESP, FAT16)**: LBA `2048..133119` (64 MiB, GUID `C12A7328-F81F-11D2-BA4B-00A0C93EC93B`), containing `/EFI/BOOT/BOOT{X64,AA64}.EFI`, `/boot/limine.conf`, and the kernel image. Mounted at `/boot` in the kernel VFS.
  - **Partition 2 (Linux Filesystem Data, ext4)**: LBA `133120..end` (4 KiB blocks, GUID `0FC63DAF-8483-4772-8E79-3D69D8477DE4`), formatted with `mke2fs -t ext4 -b 4096 -I 256` and mounted at `/` as read-write ext4.
- **Backward Compatibility**:
  - `make ROOT_FS=ext2 ...` formats Partition 2 as rev-1 ext2.
  - `make ROOT_FS=fat16 ...` builds the legacy unpartitioned raw FAT16 `disk.img` at LBA 0.
- `src/kernel/part.c` (`part_probe()`, `part_is_ext4_sb()`, `part_is_ext2_sb()`, `part_is_fat16_bpb()`) probes the GPT/MBR tables byte-wise without unaligned wide loads.

## 2. Supported ext4 Features

`tools/mkdisk_ext2.py --fs ext4` (and `tools/mkdisk_ext4.py`) formats Partition 2 with:

```
mke2fs -t ext4 -b 4096 -I 256 \
  -O filetype,extents,64bit,flex_bg,sparse_super,large_file,huge_file,dir_nlink,extra_isize,metadata_csum,has_journal,^dir_index,^orphan_file \
  -m 0 -L HOBBYROOT -F -q -d <root_dir> <p2_img> <p2_blocks>
```

| Category | Supported Flags | Policy |
|---|---|---|
| **COMPAT** | `HAS_JOURNAL` (0x0004), `EXT_ATTR` (0x0008), `RESIZE_INODE` (0x0010), `DIR_INDEX` (0x0020), `SPARSE_SUPER2` (0x0200) | Accepted; `EXT2_INDEX_FL` is cleared on modified directories while preserving `metadata_csum` tails. |
| **INCOMPAT** | `FILETYPE` (0x0002), `RECOVER` (0x0004), `EXTENTS` (0x0040), `64BIT` (0x0080), `FLEX_BG` (0x0200), `CSUM_SEED` (0x2000) | Unknown `INCOMPAT` flags fail mount with `-ENOTSUP`. |
| **RO_COMPAT** | `SPARSE_SUPER` (0x0001), `LARGE_FILE` (0x0002), `HUGE_FILE` (0x0008), `GDT_CSUM` (0x0010), `DIR_NLINK` (0x0020), `EXTRA_ISIZE` (0x0040), `METADATA_CSUM` (0x0400) | Unknown `RO_COMPAT` flags force a read-only mount (`-EROFS` on writes). |

Key core capabilities in `src/kernel/ext2.c` + `src/kernel/crc32c.c`:
- **64-bit Group Descriptors & 48-bit Block Addressing**: `s_desc_size >= 64` combines `_lo`/`_hi` GDT fields and handles `EXT4_BG_INODE_UNINIT` / `EXT4_BG_BLOCK_UNINIT` / `bg_itable_unused`.
- **Read-Write Extent Trees**: Allocates, coalesces (up to 32,768 blocks), splits unwritten extents on write, splits full leaf/index nodes up to depth 5, truncates/frees extent trees, and writes `ext4_extent_tail` CRC32C checksums. Legacy indirect-block paths remain active for non-extent inodes.
- **256-byte Inodes (`EXTRA_ISIZE`)**: Preserves extra timestamps, `i_generation`, and computes `i_checksum_lo`/`i_checksum_hi`.
- **Metadata Checksums (`METADATA_CSUM`)**: Castagnoli CRC32C (`0x82F63B78`, un-inverted accumulator) covering the superblock (`0x3FC`), group descriptors (`bg_checksum`), block/inode bitmaps, inodes, extent blocks (`ext4_extent_tail`), and linear directory blocks (`ext4_dir_entry_tail` with `file_type = 0xDE`).

## 3. JBD2 Journaling & Crash Replay

`src/kernel/jbd2.c` (`src/include/jbd2.h`) implements JBD2 journal reading, commit, checkpoint, and crash recovery against inode 8:
- **Mount / Boot Replay (`jbd2_replay`)**: Validates the big-endian JBD2 superblock (`JBD2_MAGIC_NUMBER = 0xC03B3998`, `CSUM_V2`/`CSUM_V3`), scans descriptor/revoke/commit blocks (including 64-bit block tags, `JBD2_FLAG_ESCAPE`, `JBD2_FLAG_SAME_UUID`, `JBD2_FLAG_LAST_TAG`), replays committed non-revoked blocks to their home locations, resets `s_start = 0`, bumps `s_sequence`, and clears `INCOMPAT_RECOVER`.
- **Runtime Commit & Clean Unmount**: `ext2_flush()` commits dirty metadata blocks via JBD2 transactions and checkpoints them. At clean shutdown, `ext2v_shutdown_all()` stops background flushers and calls `ext2_umount()` on every mounted ext2/ext4 volume to flush dirty buffers, checkpoint the journal, clear `INCOMPAT_RECOVER`, mark `s_state |= EXT2_VALID_FS`, and update superblock CRC32C.

## 4. Boot-Time Integrity Check (`ext4_fsck`) & `FSCKEXT4.BIN`

- **Boot-Time Check**: `src/kernel/main.c` invokes `ext2v_boot_fsck_root()` before `ext2v_init_root()` (and after `frame_test_suite()` in `MODE=unit_tests`). Even if Partition 2's primary superblock is corrupted/zeroed, boot falls back to the GPT/MBR Linux Filesystem partition so `ext4_fsck_run()` can restore the primary superblock from group 1 before mounting. `ext4_fsck_run()` is fully re-entrant (zero global mutable state), allocates paged bitmaps in `4080`-byte chunks (`4096 - 16`) so each chunk fits in a single 4 KiB kernel frame, and emits `[FSCK] / (ext4): ...`. On unfixed errors (`EXT4_FSCK_UNFIXED` / `4`), boot logs `[FSCK] / (ext4): mounting read-only` and mounts `/` read-only so corruption is not compounded. A non-fatal `fat16_boot_fsck_bpb()` check also validates the FAT16 ESP BPB and dual-FAT consistency before mounting `/boot`.
- **Fast Clean Path vs. Full 4-Pass Check**: Clean volumes (`EXT2_VALID_FS`, `s_errors == 0`, `s_last_orphan == 0`, no journal replay, under `s_max_mnt_count`) take a fast validation path (superblock CRC32C, GDT bounds/checksums, root inode, clean journal). Unclean, post-replay, orphan-present, max-mount-count, or forced checks run all 4 passes:
  - **Pass 1**: Inode & extent/indirect tree scan, `s_last_orphan` chain walk, per-inode `ino_ftype` caching (eliminating Pass 2 per-dirent inode reads), per-group GDT checksum tracking.
  - **Pass 2**: Directory & `ext4_dir_entry_tail` validation using cached `ino_ftype`.
  - **Pass 3**: Link-count audit and safe preen reclamation of unattached zero-link orphan inodes (unclaiming non-duplicated data/extent/indirect blocks, setting `i_dtime`, updating inode CRC32C).
  - **Pass 4**: Block/inode bitmap reconciliation (including reclaimed orphans), GDT count and `bg_checksum` repair, `s_last_orphan = 0` & `EXT4_ORPHAN_FS` clearing, `s_mnt_count = 0` reset after a clean max-mount-count check, superblock CRC32C recomputation, and group-1 backup superblock restoration.
- **Clean Unmount on All Shutdown Paths**: Idempotent (atomic-once) `ext2v_shutdown_all()` flushes, checkpoints the JBD2 journal, clears `INCOMPAT_RECOVER`, and marks `EXT2_VALID_FS` on normal `main.c` halt, `unit_test.c` halt, SMP non-CPU0 halt (`process.c`), `SYS_POWEROFF` (ARM64 + x86_64), and Linux `reboot(POWER_OFF/HALT)` (x86_64).
- **Userland `FSCKEXT4.BIN`**: Built from `src/user/fsck_ext4.c` linked with user-compiled `ext4_fsck.c`, `ext2.c`, `jbd2.c`, `crc32c.c`, `part.c`, and `libc.a`. Staged in `disk.img` at `/FSCKEXT4.BIN`, `/sbin/fsck.ext4`, and `/bin/fsck.ext4`. Supports `-n`, `-p`, `-a`, `-y`, `-f`, `-v`, `-h` on both raw ext2/ext3/ext4 images and GPT/MBR disk images, returning standard e2fsck exit codes (`0`, `1`, `4`, `8`).

## 5. Tooling & Migration Notes

- **Disk Creation**: `tools/mkdisk_ext2.py --fs {ext4,ext2}` defaults to `ext4`; `tools/mkdisk_ext4.py` delegates to `mkdisk_ext2.py` with `--fs ext4`. Both run `e2fsck -fn` on Partition 2 when available.
- **Disk Injection**: `tools/disk_inject.py probe` reports `gpt-ext4`, `gpt-ext2`, `mbr-ext4`, `mbr-ext2`, or `fat16-raw`. Injection uses `debugfs -w` when `e2fsprogs` is installed. On hosts without `debugfs`, the pure-Python fallback supports reading/listing ext4 images (64-bit GDT + extent trees) and refuses writes to checksummed/extent ext4 images with an actionable error so CRC32C checksums are never corrupted.
- **Artifact & Tier Gates**: `tools/t3_tier.sh` defaults `ROOT_FS` to `ext4` and regenerates `disk.img` automatically when `ROOT_FS` changes. `skills/hobbyos-x64-remote-build/scripts/verify_artifacts.sh` verifies GPT ext4/ext2 images via `disk_inject.py` (ESP `/boot/hobbyos.elf` + root `FSCKEXT4.BIN`, `ICEWM.BIN`, `XHOBBY.BIN`).
- **Host, Boot-Fault & In-OS Tests**:
  - `make ext2_test_run` / `make ext4_fsck_test_run` (in `host_tests_portable` and `host_tests_linux`) validate ext4 RW, extents, JBD2 replay, GDT checksum repair, `s_mnt_count` reset, orphan inode reclamation, and `ext4_fsck` against `mke2fs` and `e2fsck -fn`.
  - `python3 tools/test_ext4_boot_fsck.py --disk disk.img` runs deterministic ARM64 headless QEMU boot corruption/recovery tests (clean fast path, JBD2 crash replay, zeroed primary SB backup restore, leaked bitmap/GDT drift preen, and unfixed corrupt inode checksum -> RO mount fallback) and verifies repaired images with `e2fsck -fn`.
  - `EXT2ROOT.BIN` (`src/user/ext2_root_test.c`) exercises ext4 root operations and smoke-tests `/FSCKEXT4.BIN` and `/sbin/fsck.ext4` in-OS on both ext2 and ext4 (clean + dirty `-n=4 -> -p=1 -> -n=0` + `-a -f=0`) images.
