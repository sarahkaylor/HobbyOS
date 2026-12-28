#!/usr/bin/env python3
"""Assemble a bootable HobbyOS GPT disk.img with a Debian 13 (Trixie) ext2 rootfs.

Partition layout matches tools/mkdisk_ext2.py and src/kernel/main.c exactly:
  - Partition 1: sectors 2048..133119 (64 MiB FAT16 EFI System Partition -> /boot)
  - Partition 2: sectors 133120..end   (ext2 root filesystem -> /)

Key property: unlike tools/mkdisk_ext2.py (which flattens file modes/owners),
this script injects HobbyOS native root files (/XSESSION.BIN, /XHOBBY.BIN,
/ICEWM.BIN, /DESKTOP.BIN, /X11/, /ICEWM/, etc.) into a copy of the pre-built
Debian 13 ext2 image via `debugfs -w`, preserving 100% of Debian uid/gid,
setuid (`4755` sudo/chrome-sandbox), sticky bits (`1777` /tmp, /dev/shm), and
symlinks (`/dev/fd -> /proc/self/fd`) WITHOUT needing root or loop mounts!

Also supports `--update-esp-only` to refresh Partition 1 (e.g. a newly rebuilt
ARM64 hobbyos.elf kernel on macOS) inside an existing GPT disk image using only
mkfs.fat + mtools (zero e2fsprogs required).
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib

_REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
_TOOLS_DIR = os.path.join(_REPO_ROOT, "tools")
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)
from icewm_app_entries import (  # noqa: E402
    CHROME_LAUNCH_ENTRY,
    ENTRY_TRIGGERS,
    patch_icewm_menu_text as _patch_entries,
)
from app_installer_stage import repo_installer_files  # noqa: E402

SECTOR_SIZE = 512
P1_START_LBA = 2048
P1_SECTORS = 131072  # 64 MiB
P1_END_LBA = P1_START_LBA + P1_SECTORS - 1
P2_START_LBA = 133120
GPT_ENTRIES = 128
GPT_ENTRY_SZ = 128
GPT_ARRAY_SECTORS = (GPT_ENTRIES * GPT_ENTRY_SZ) // SECTOR_SIZE
GPT_HEADER_SZ = 92

GUID_ESP = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").bytes_le
GUID_LINUX_FS = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4").bytes_le


def find_tool(names: list[str]) -> str | None:
    search_path = os.pathsep.join(
        [
            os.environ.get("PATH", ""),
            "/opt/homebrew/opt/e2fsprogs/sbin",
            "/opt/homebrew/opt/e2fsprogs/bin",
            "/opt/homebrew/sbin",
            "/opt/homebrew/bin",
            "/usr/local/sbin",
            "/usr/local/bin",
            "/usr/sbin",
            "/sbin",
            "/usr/bin",
            "/bin",
            os.path.expanduser("~/Library/Android/sdk/platform-tools"),
            os.path.expanduser("~/Library/Android/sdk/emulator/bin64"),
        ]
    )
    for n in names:
        hit = shutil.which(n, path=search_path)
        if hit:
            return hit
    return None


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
    struct.pack_into(
        "<QIII", hdr, 72, part_entry_lba, GPT_ENTRIES, GPT_ENTRY_SZ, array_crc
    )
    crc = zlib.crc32(hdr[:GPT_HEADER_SZ]) & 0xFFFFFFFF
    struct.pack_into("<I", hdr, 16, crc)
    return bytes(hdr)


def make_gpt_entries(p2_end_lba: int) -> bytes:
    ents = bytearray(GPT_ENTRIES * GPT_ENTRY_SZ)
    ns = uuid.UUID("6ba7b810-9dad-11d1-80b4-00c04fd430c8")
    ents[0:16] = GUID_ESP
    ents[16:32] = uuid.uuid5(ns, "hobbyos-esp-part").bytes_le
    struct.pack_into("<QQQ", ents, 32, P1_START_LBA, P1_END_LBA, 0)
    name0 = "EFI System Partition".encode("utf-16-le")[:72]
    ents[56 : 56 + len(name0)] = name0

    off = GPT_ENTRY_SZ
    ents[off : off + 16] = GUID_LINUX_FS
    ents[off + 16 : off + 32] = uuid.uuid5(ns, "hobbyos-ext2-root").bytes_le
    struct.pack_into("<QQQ", ents, off + 32, P2_START_LBA, p2_end_lba, 0)
    name1 = "HobbyOS Root".encode("utf-16-le")[:72]
    ents[off + 56 : off + 56 + len(name1)] = name1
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


def populate_esp_from_dir(esp_img: str, esp_dir: str) -> None:
    mkfs_fat = find_tool(["mkfs.fat", "mkdosfs"])
    mmd = find_tool(["mmd"])
    mcopy = find_tool(["mcopy"])
    if not (mkfs_fat and mmd and mcopy):
        raise RuntimeError("missing mkfs.fat/mmd/mcopy")

    with open(esp_img, "wb") as f:
        f.truncate(P1_SECTORS * SECTOR_SIZE)
    subprocess.run(
        [mkfs_fat, "-F", "16", "-R", "8", "-n", "HOBBYBOOT", esp_img],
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


def extract_esp_from_gpt(src_disk: str, esp_img: str) -> None:
    with open(src_disk, "rb") as sf, open(esp_img, "wb") as df:
        sf.seek(P1_START_LBA * SECTOR_SIZE)
        remaining = P1_SECTORS * SECTOR_SIZE
        while remaining > 0:
            chunk = sf.read(min(remaining, 4 * 1024 * 1024))
            if not chunk:
                raise RuntimeError(f"short read extracting ESP from {src_disk}")
            df.write(chunk)
            remaining -= len(chunk)


def is_exec_file(rel_path: str, fp: str) -> bool:
    st = os.lstat(fp)
    if st.st_mode & 0o111:
        return True
    upper = os.path.basename(rel_path).upper()
    if upper.endswith((".BIN", ".ELF", ".SO", ".SH")) or ".SO." in upper:
        return True
    try:
        with open(fp, "rb") as f:
            magic = f.read(4)
        return magic == b"\x7fELF" or magic[:2] == b"#!"
    except OSError:
        return False


def debugfs_quote(s: str) -> str:
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def ext2_stat_entry(ext2_img: str, path: str, debugfs: str) -> tuple[str | None, str | None]:
    """Inspect `path` inside an ext2/ext4 image via debugfs.

    Returns ("symlink", target), ("dir", None), ("other", None), or (None, None).
    """
    qpath = "/" + path.lstrip("/")
    r = subprocess.run(
        [debugfs, "-R", f"stat {debugfs_quote(qpath)}", ext2_img],
        capture_output=True,
        text=True,
    )
    if r.returncode != 0 or "Inode:" not in r.stdout:
        return None, None
    if re.search(r"Type:\s*symlink\b", r.stdout):
        m = re.search(r'Fast link dest:\s*"(.*)"', r.stdout)
        if m:
            return "symlink", m.group(1)
        rcat = subprocess.run(
            [debugfs, "-R", f"cat {debugfs_quote(qpath)}", ext2_img],
            capture_output=True,
            text=True,
        )
        return "symlink", rcat.stdout.rstrip("\x00")
    if re.search(r"Type:\s*directory\b", r.stdout):
        return "dir", None
    return "other", None


class Ext2SymlinkResolver:
    """Resolve overlay/inject paths through existing ext2/ext4 directory symlinks.

    Debian 13 (Trixie) is usrmerged (/bin -> usr/bin, /sbin -> usr/sbin,
    /lib -> usr/lib, /lib64 -> usr/lib64). debugfs does not follow symlinks on
    mkdir/write, so injecting HobbyOS's rootfs_stage/{bin,sbin}/fsck.ext4
    directly would fail (`Ext2 inode is not a directory`) or risk clobbering
    usrmerge symlinks. Resolve every parent directory component through its
    symlink target before emitting debugfs commands.
    """

    def __init__(self, ext2_img: str, debugfs: str) -> None:
        self.ext2_img = ext2_img
        self.debugfs = debugfs
        self._cache: dict[str, tuple[str | None, str | None]] = {}
        self.existing_dirs: set[str] = set()

    def _lookup(self, rel_path: str) -> tuple[str | None, str | None]:
        key = rel_path.strip("/")
        if not key:
            return "dir", None
        if key not in self._cache:
            kind, target = ext2_stat_entry(self.ext2_img, key, self.debugfs)
            self._cache[key] = (kind, target)
            if kind == "dir":
                self.existing_dirs.add(key)
        return self._cache[key]

    def resolve_path(self, rel_path: str, *, is_dir: bool = False) -> str:
        parts = [p for p in rel_path.strip("/").split("/") if p and p != "."]
        if not parts:
            return ""
        resolved: list[str] = []
        remaining = list(parts)
        hops = 0
        while remaining:
            comp = remaining.pop(0)
            if comp == ".":
                continue
            if comp == "..":
                if resolved:
                    resolved.pop()
                continue
            is_leaf_file = (not is_dir) and (len(remaining) == 0)
            cand = "/".join(resolved + [comp])
            if not is_leaf_file:
                kind, target = self._lookup(cand)
                if kind == "symlink" and target is not None:
                    hops += 1
                    if hops > 16:
                        raise RuntimeError(f"symlink loop resolving /{rel_path}")
                    tparts = [p for p in target.split("/") if p and p != "."]
                    if target.startswith("/"):
                        resolved = []
                    remaining = tparts + remaining
                    continue
            resolved.append(comp)
        return "/".join(resolved)


def inject_tree_debugfs(
    ext2_img: str,
    overlay_dir: str,
    extra_files: list[tuple[str, str, int]],
    debugfs: str,
) -> int:
    """Overlay HobbyOS root files into an ext2/ext4 image without altering existing Debian symlinks."""
    cmds: list[str] = []
    # Skip directories that belong to Debian FHS and might be empty placeholders in HobbyOS rootfs_stage
    skip_top = {"_e2r_tmp"}
    # Never overlay the native rootfs's identity databases or boot autostart on
    # a Debian 13 rootfs: Debian owns its passwd/group/shadow (many system
    # users) and its desktop-services supervisor starts sshd; an overlay copy
    # from rootfs_stage would clobber root/system users or execute a native
    # XSTART line.  Explicit --xstart/--inject still override.
    skip_files = {
        "etc/passwd", "etc/group", "etc/shadow", "etc/gshadow",
        "XSTART.TXT",
    }
    file_count = 0
    resolver = Ext2SymlinkResolver(ext2_img, debugfs)
    made_dirs: set[str] = set()
    written_files: set[str] = set()

    def ensure_dir(rel_dir: str) -> None:
        if not rel_dir:
            return
        parts = rel_dir.split("/")
        for i in range(1, len(parts) + 1):
            d = "/".join(parts[:i])
            if d in made_dirs or d in resolver.existing_dirs:
                made_dirs.add(d)
                continue
            kind, _ = resolver._lookup(d)
            if kind == "dir":
                made_dirs.add(d)
                continue
            if kind == "symlink":
                # Never overwrite a symlink with mkdir.
                continue
            cmds.append(f"mkdir {debugfs_quote(d)}")
            made_dirs.add(d)

    resolved_extra: list[tuple[str, str, int]] = []
    for src_fp, dst_rel, mode in extra_files:
        resolved_dst = resolver.resolve_path(dst_rel.lstrip("/"), is_dir=False)
        if resolved_dst:
            resolved_extra.append((src_fp, resolved_dst, mode))
    override_paths = {dst for _, dst, _ in resolved_extra}

    if overlay_dir and os.path.isdir(overlay_dir):
        for cur, dirs, files in os.walk(overlay_dir):
            dirs.sort()
            files.sort()
            rel_cur = os.path.relpath(cur, overlay_dir)
            if rel_cur == ".":
                dirs[:] = [d for d in dirs if d not in skip_top]
            else:
                rel_unix = rel_cur.replace("\\", "/")
                resolved_dir = resolver.resolve_path(rel_unix, is_dir=True)
                ensure_dir(resolved_dir)
            for fn in files:
                fp = os.path.join(cur, fn)
                if os.path.islink(fp):
                    continue
                rel_f = fn if rel_cur == "." else f"{rel_cur}/{fn}".replace("\\", "/")
                if rel_f in skip_files:
                    continue
                dst_f = resolver.resolve_path(rel_f, is_dir=False)
                if not dst_f or dst_f in override_paths or dst_f in written_files:
                    continue
                ensure_dir(os.path.dirname(dst_f))
                mode = 0o100755 if is_exec_file(dst_f, fp) else 0o100644
                cmds.append(f"rm {debugfs_quote(dst_f)}")
                cmds.append(f"write {debugfs_quote(fp)} {debugfs_quote(dst_f)}")
                cmds.append(f"sif {debugfs_quote(dst_f)} mode 0{mode:o}")
                written_files.add(dst_f)
                file_count += 1

    for src_fp, dst_rel, mode in resolved_extra:
        if dst_rel in written_files:
            continue
        ensure_dir(os.path.dirname(dst_rel))
        cmds.append(f"rm {debugfs_quote(dst_rel)}")
        cmds.append(f"write {debugfs_quote(src_fp)} {debugfs_quote(dst_rel)}")
        cmds.append(f"sif {debugfs_quote(dst_rel)} mode 0{mode:o}")
        written_files.add(dst_rel)
        file_count += 1

    if not cmds:
        return 0

    with tempfile.NamedTemporaryFile("w", prefix="hb_dbg_", suffix=".cmds", delete=False) as tf:
        tf.write("\n".join(cmds) + "\n")
        cmd_file = tf.name
    try:
        r = subprocess.run(
            [debugfs, "-w", "-f", cmd_file, ext2_img],
            capture_output=True,
            text=True,
        )
        # debugfs returns 0 even if mkdir/rm on existing/missing entry emits a benign notice;
        # check for actual fatal errors (e.g., ENOSPC / corrupt / unfollowed symlink / cannot open).
        if (
            r.returncode != 0
            or "No space left" in r.stderr
            or "Could not open" in r.stderr
            or "Ext2 inode is not a directory" in r.stderr
        ):
            raise RuntimeError(f"debugfs failed (rc={r.returncode}): {r.stderr[-800:]}")
    finally:
        os.unlink(cmd_file)
    return file_count


def ext2_has_path(ext2_img: str, path: str, debugfs: str) -> bool:
    r = subprocess.run(
        [debugfs, "-R", f"stat {debugfs_quote(path)}", ext2_img],
        capture_output=True,
        text=True,
    )
    return r.returncode == 0 and "Inode:" in r.stdout


def ext2_cat_text(ext2_img: str, path: str, debugfs: str) -> str | None:
    r = subprocess.run(
        [debugfs, "-R", f"cat {debugfs_quote(path)}", ext2_img],
        capture_output=True,
        text=True,
    )
    if r.returncode != 0 or not r.stdout:
        return None
    return r.stdout


CHROME_ICEWM_ENTRY = CHROME_LAUNCH_ENTRY


def patch_icewm_menu_text(text: str, is_toolbar: bool) -> str | None:
    """Insert the Chrome/Steam Start-menu entries that are missing."""
    return _patch_entries(
        text,
        [entry for entry, _ in ENTRY_TRIGGERS],
        is_toolbar=is_toolbar,
    )


def collect_icewm_chrome_menu_files(
    ext2_img: str,
    overlay_dir: str | None,
    debugfs: str | None,
    tmp_dir: str,
) -> list[tuple[str, str, int]]:
    """Ensure /ICEWM/menu and /ICEWM/toolbar expose Chrome/Steam entries.

    Works on the HobbyOS USB installer / Debian rootfs GPT disks: adds
    "Google Chrome" / "Steam" launcher entries and the "Install Google Chrome"
    / "Install Steam" entries.  main() always injects the four canonical
    scripts into /usr/local/bin, so all four entries are always required.
    """
    if not debugfs:
        return []

    entries = [entry for entry, _ in ENTRY_TRIGGERS]
    if not entries:
        return []

    out: list[tuple[str, str, int]] = []
    for name, is_toolbar in (("menu", False), ("toolbar", True)):
        # Prefer the image's own menu/toolbar so a customized rootfs keeps its
        # extra entries (Terminal, ...); fall back to the HobbyOS overlay.
        src_text: str | None = ext2_cat_text(ext2_img, f"/ICEWM/{name}", debugfs)
        if src_text is None and overlay_dir:
            cand = os.path.join(overlay_dir, "ICEWM", name)
            if os.path.isfile(cand):
                src_text = open(cand, "r", encoding="utf-8", errors="replace").read()
        if src_text is None:
            continue
        patched = _patch_entries(src_text, entries, is_toolbar=is_toolbar)
        if patched is not None:
            tmp_path = os.path.join(tmp_dir, f"icewm_{name}")
            with open(tmp_path, "w", encoding="utf-8") as f:
                f.write(patched)
            out.append((tmp_path, f"ICEWM/{name}", 0o100644))
    return out


def elf_arch_compatible_with_ext2(bin_path: str, ext2_path: str) -> bool:
    """Avoid auto-injecting an x86_64 hbrdpd into an arm64 ext2 image (or vice versa)."""
    try:
        with open(bin_path, "rb") as f:
            hdr = f.read(20)
        if len(hdr) < 20 or hdr[:4] != b"\x7fELF":
            return False
        em = struct.unpack("<H", hdr[18:20])[0]
    except OSError:
        return False
    base = os.path.basename(ext2_path).lower()
    if "arm64" in base or "aarch64" in base:
        return em == 183
    if "amd64" in base or "x86_64" in base or "intel" in base:
        return em == 62
    return True


def collect_hbrdp_files(
    hbrdp_dir: str | None,
    ext2_img: str,
    debian_ext2_path: str,
    debugfs: str | None,
) -> list[tuple[str, str, int]]:
    """Resolve hbrdpd + www (+ optional certs/auth.db) files to inject into /opt/hbrdp."""
    bin_src: str | None = None
    www_src: str | None = None
    certs_src: str | None = None
    auth_src: str | None = None

    if hbrdp_dir:
        for cand in (os.path.join(hbrdp_dir, "hbrdpd"), os.path.join(hbrdp_dir, "out", "hbrdpd")):
            if os.path.isfile(cand):
                bin_src = cand
                break
        if not bin_src:
            raise RuntimeError(f"--hbrdp-dir {hbrdp_dir!r} does not contain hbrdpd")
        for cand in (os.path.join(hbrdp_dir, "www"), os.path.join(os.path.dirname(os.path.abspath(hbrdp_dir)), "www")):
            if os.path.isdir(cand):
                www_src = cand
                break
        if os.path.isdir(os.path.join(hbrdp_dir, "certs")):
            certs_src = os.path.join(hbrdp_dir, "certs")
        if os.path.isfile(os.path.join(hbrdp_dir, "auth.db")):
            auth_src = os.path.join(hbrdp_dir, "auth.db")
    else:
        if not debugfs or ext2_has_path(ext2_img, "/opt/hbrdp/hbrdpd", debugfs):
            return []
        repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
        out_dir = os.path.join(repo_root, "src", "user", "hbrdp", "out")
        cand_bin = os.path.join(out_dir, "hbrdpd")
        cand_www = os.path.join(repo_root, "src", "user", "hbrdp", "www")
        if not (os.path.isfile(cand_bin) and os.path.isdir(cand_www)):
            return []
        if not elf_arch_compatible_with_ext2(cand_bin, debian_ext2_path):
            return []
        bin_src = cand_bin
        www_src = cand_www
        if os.path.isdir(os.path.join(out_dir, "certs")):
            certs_src = os.path.join(out_dir, "certs")
        if os.path.isfile(os.path.join(out_dir, "auth.db")):
            auth_src = os.path.join(out_dir, "auth.db")

    files: list[tuple[str, str, int]] = [(bin_src, "opt/hbrdp/hbrdpd", 0o100755)]
    if www_src:
        for cur, dirs, fns in os.walk(www_src):
            dirs.sort()
            fns.sort()
            rel_cur = os.path.relpath(cur, www_src)
            for fn in fns:
                fp = os.path.join(cur, fn)
                if os.path.islink(fp):
                    continue
                rel_f = fn if rel_cur == "." else f"{rel_cur}/{fn}".replace("\\", "/")
                files.append((fp, f"opt/hbrdp/www/{rel_f}", 0o100644))
    if certs_src:
        for cur, dirs, fns in os.walk(certs_src):
            dirs.sort()
            fns.sort()
            rel_cur = os.path.relpath(cur, certs_src)
            for fn in fns:
                fp = os.path.join(cur, fn)
                if os.path.islink(fp):
                    continue
                rel_f = fn if rel_cur == "." else f"{rel_cur}/{fn}".replace("\\", "/")
                files.append((fp, f"opt/hbrdp/certs/{rel_f}", 0o100644))
    if auth_src:
        files.append((auth_src, "opt/hbrdp/auth.db", 0o100644))
    return files


def copy_into(dst_f, src_path: str, offset_bytes: int) -> None:
    dst_f.seek(offset_bytes)
    with open(src_path, "rb") as sf:
        while True:
            chunk = sf.read(4 * 1024 * 1024)
            if not chunk:
                break
            dst_f.write(chunk)


def main() -> int:
    ap = argparse.ArgumentParser(description="Assemble HobbyOS GPT disk.img with Debian 13 ext2 rootfs")
    ap.add_argument("--out", required=True, help="Output GPT disk.img path")
    ap.add_argument("--debian-ext2", help="Pre-built Debian 13 ext2 rootfs image (from mk_debian13_rootfs.sh)")
    ap.add_argument("--esp-dir", help="HobbyOS ESP staging directory (e.g. obj/intel/esp_stage)")
    ap.add_argument("--esp-from-disk", help="Extract Partition 1 (ESP) from an existing HobbyOS GPT disk.img")
    ap.add_argument("--hobbyos-root-dir", help="HobbyOS root staging dir (e.g. obj/intel/rootfs_stage) to overlay onto /")
    ap.add_argument(
        "--hbrdp-dir",
        help="Optional dir containing hbrdpd + www/ (+ optional certs/, auth.db) to inject into /opt/hbrdp "
             "(auto-detects repo src/user/hbrdp/out + www when absent from ext2 image)",
    )
    ap.add_argument("--xstart", help="Optional file to install as /XSTART.TXT")
    ap.add_argument("--xenv", help="Optional file to install as /X11/XSESSION.ENV")
    ap.add_argument(
        "--inject",
        action="append",
        default=[],
        metavar="LOCAL:DEST[:OCTALMODE]",
        help="Extra file(s) to inject into ext2 root (repeatable)",
    )
    ap.add_argument(
        "--update-esp-only",
        action="store_true",
        help="Refresh only Partition 1 (ESP) inside existing --out GPT disk.img (no e2fsprogs needed)",
    )
    args = ap.parse_args()

    if args.update_esp_only:
        if not os.path.exists(args.out):
            print(f"mk_chrome_disk: --update-esp-only requires existing {args.out}", file=sys.stderr)
            return 1
        with tempfile.TemporaryDirectory(prefix="hb_esp_") as td:
            esp_img = os.path.join(td, "esp.img")
            if args.esp_dir:
                populate_esp_from_dir(esp_img, args.esp_dir)
            elif args.esp_from_disk:
                extract_esp_from_gpt(args.esp_from_disk, esp_img)
            else:
                print("mk_chrome_disk: specify --esp-dir or --esp-from-disk", file=sys.stderr)
                return 1
            with open(args.out, "r+b") as df:
                copy_into(df, esp_img, P1_START_LBA * SECTOR_SIZE)
        print(f"[mk_chrome_disk] updated ESP partition in {args.out}")
        return 0

    if not args.debian_ext2 or not os.path.exists(args.debian_ext2):
        print("mk_chrome_disk: --debian-ext2 is required and must exist", file=sys.stderr)
        return 1
    if not (args.esp_dir or args.esp_from_disk):
        print("mk_chrome_disk: provide --esp-dir or --esp-from-disk", file=sys.stderr)
        return 1

    debugfs = find_tool(["debugfs"])
    e2fsck = find_tool(["e2fsck", "fsck.ext2"])
    if not debugfs:
        print("mk_chrome_disk: debugfs not found (install e2fsprogs)", file=sys.stderr)
        return 1

    extra_files: list[tuple[str, str, int]] = []
    if args.xstart:
        extra_files.append((args.xstart, "XSTART.TXT", 0o100644))
    if args.xenv:
        extra_files.append((args.xenv, "X11/XSESSION.ENV", 0o100644))
    for spec in args.inject:
        parts = spec.split(":")
        if len(parts) < 2:
            print(f"mk_chrome_disk: invalid --inject {spec!r}", file=sys.stderr)
            return 2
        mode = int(parts[2], 8) if len(parts) >= 3 else 0o100755
        if mode < 0o100000:
            mode |= 0o100000
        extra_files.append((parts[0], parts[1], mode))
    try:
        extra_files.extend(repo_installer_files())
    except RuntimeError as exc:
        print(f"mk_chrome_disk: {exc}", file=sys.stderr)
        return 1
    # HobbyOS uname wrapper: normalize GNU coreutils' hardcoded GNU/Linux
    # operating-system field to HobbyOS in Linux-ABI shells.
    uname_wrapper = os.path.join(_REPO_ROOT, "src", "user", "uname.sh")
    if not os.path.isfile(uname_wrapper):
        print(f"mk_chrome_disk: missing uname wrapper {uname_wrapper}", file=sys.stderr)
        return 1
    extra_files.append((uname_wrapper, "/usr/local/bin/uname", 0o100755))

    with tempfile.TemporaryDirectory(prefix="hb_chrome_disk_") as td:
        esp_img = os.path.join(td, "esp.img")
        p2_img = os.path.join(td, "root.ext2")

        if args.esp_dir:
            populate_esp_from_dir(esp_img, args.esp_dir)
        else:
            extract_esp_from_gpt(args.esp_from_disk, esp_img)

        shutil.copyfile(args.debian_ext2, p2_img)
        hbrdp_files = collect_hbrdp_files(args.hbrdp_dir, p2_img, args.debian_ext2, debugfs)
        if hbrdp_files:
            extra_files.extend(hbrdp_files)
            print(f"[mk_chrome_disk] staging {len(hbrdp_files)} hbrdp file(s) into /opt/hbrdp")
        chrome_menu_files = collect_icewm_chrome_menu_files(p2_img, args.hobbyos_root_dir, debugfs, td)
        if chrome_menu_files:
            extra_files.extend(chrome_menu_files)
            print(f"[mk_chrome_disk] added Chrome/Steam installer entries to {len(chrome_menu_files)} IceWM file(s)")
        injected = 0
        if debugfs and (args.hobbyos_root_dir or extra_files):
            injected = inject_tree_debugfs(p2_img, args.hobbyos_root_dir or "", extra_files, debugfs)
        if e2fsck:
            subprocess.run([e2fsck, "-fn", p2_img], check=True, stdout=subprocess.DEVNULL)

        p2_bytes = os.path.getsize(p2_img)
        if p2_bytes % 4096 != 0:
            raise RuntimeError(f"ext2 image size {p2_bytes} not a multiple of 4096")
        p2_sectors = p2_bytes // SECTOR_SIZE
        p2_end_lba = P2_START_LBA + p2_sectors - 1
        backup_array_lba = p2_end_lba + 1
        backup_hdr_lba = backup_array_lba + GPT_ARRAY_SECTORS
        total_sectors = backup_hdr_lba + 1
        first_usable = 34
        last_usable = backup_array_lba - 1

        ents = make_gpt_entries(p2_end_lba)
        array_crc = zlib.crc32(ents) & 0xFFFFFFFF
        ns = uuid.UUID("6ba7b810-9dad-11d1-80b4-00c04fd430c8")
        disk_guid = uuid.uuid5(ns, "hobbyos-chrome-gpt-disk").bytes_le
        pri_hdr = make_gpt_header(1, backup_hdr_lba, first_usable, last_usable, disk_guid, 2, array_crc)
        bak_hdr = make_gpt_header(backup_hdr_lba, 1, first_usable, last_usable, disk_guid, backup_array_lba, array_crc)
        pmbr = make_protective_mbr(total_sectors)

        out_tmp = args.out + ".tmp"
        with open(out_tmp, "wb") as df:
            df.truncate(total_sectors * SECTOR_SIZE)
            df.seek(0)
            df.write(pmbr)
            df.write(pri_hdr)
            df.write(ents)
            copy_into(df, esp_img, P1_START_LBA * SECTOR_SIZE)
            copy_into(df, p2_img, P2_START_LBA * SECTOR_SIZE)
            df.seek(backup_array_lba * SECTOR_SIZE)
            df.write(ents)
            df.write(bak_hdr)
        os.replace(out_tmp, args.out)

    total_mb = (total_sectors * SECTOR_SIZE) // (1024 * 1024)
    print(
        f"[mk_chrome_disk] {args.out}: {total_mb} MiB GPT "
        f"(ESP p1 {P1_START_LBA}..{P1_END_LBA}, Debian13+HobbyOS ext2 p2 {P2_START_LBA}..{p2_end_lba}, "
        f"injected={injected} files, e2fsck={'ok' if e2fsck else 'skipped'})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
