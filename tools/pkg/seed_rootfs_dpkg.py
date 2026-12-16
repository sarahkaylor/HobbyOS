#!/usr/bin/env python3
"""seed_rootfs_dpkg.py — register pre-installed HobbyOS packages in a rootfs.

The HobbyOS rootfs image ships the core system already deployed as flat files.
For `apt update && apt upgrade` to update those files, dpkg must know they are
installed at their current versions and own their paths.  This script reads the
built HobbyOS .deb packages and writes a seeded dpkg database into the staging
rootfs:

    /var/lib/dpkg/status             one stanza per package, Status installed
    /var/lib/dpkg/info/<pkg>.list    absolute file paths (dpkg -L / verify)
    /var/lib/dpkg/info/<pkg>.md5sums relative paths + md5 (dpkg --verify)
    /var/lib/dpkg/arch               native architecture

It never changes payload files; the Makefile already staged them.  Existing
stanzas for packages not in this run are preserved, so the script is safe to
re-run and safe to call after another package set has been seeded.

Usage:
    python3 tools/pkg/seed_rootfs_dpkg.py --root obj/arm/rootfs_stage \
        --deb-dir obj/arm/pkg-debs --arch arm64 \
        --packages hobbyos-base hobbyos-archive-keyring hobbyos-kernel \
                   hobbyos-core hobbyos-x11
"""

from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from pkgcommon import PkgError, deb_control, parse_control, require_tool  # noqa: E402

DEFAULT_PACKAGES = [
    "hobbyos-base",
    "hobbyos-archive-keyring",
    "hobbyos-kernel",
    "hobbyos-core",
    "hobbyos-x11",
    "hobbyos-desktop-apps",
    "hobbyos-games",
    "hobbyos-gnu-tools",
    "hobbyos-build-tools",
    "hobbyos-ldso",
    "hobbyos-installer",
    "hobbyos-fbcon",
    "hobbyos-fsck",
    "hobbyos-nano",
    "hobbyos-net-tools",
    "hobbyos-proc-tools",
    "hobbyos-x11-apps",
    "hobbyos-curses",
    "hobbyos-selfhost",
]

ARCH_MAP = {"arm": "arm64", "arm64": "arm64", "intel": "amd64", "amd64": "amd64"}


def normalize_arch(value: str) -> str:
    a = ARCH_MAP.get(value.lower())
    if not a:
        raise SystemExit(f"seed_rootfs_dpkg: unknown arch {value!r} (arm|arm64|intel|amd64)")
    return a


def raw_control_text(deb: str) -> str:
    """Full control stanza text as dpkg-deb prints it (keeps Description body)."""
    proc = subprocess.run(
        [require_tool("dpkg-deb"), "-f", deb],
        capture_output=True, text=True, check=False,
    )
    if proc.returncode != 0:
        raise PkgError(f"dpkg-deb -f {deb} failed: {proc.stderr.strip()}")
    return proc.stdout.strip("\n")


def pick_deb(deb_dir: str, package: str, arch: str) -> str | None:
    """Find <package>_<ver>_<arch>.deb or _all.deb for this run."""
    if not os.path.isdir(deb_dir):
        return None
    candidates = []
    for fn in sorted(os.listdir(deb_dir)):
        if not fn.endswith(".deb") or not fn.startswith(package + "_"):
            continue
        stem = fn[:-4]
        parts = stem.rsplit("_", 2)
        if len(parts) != 3 or parts[0] != package:
            continue
        _, _ver, darch = parts
        if darch in (arch, "all"):
            candidates.append((darch != arch, os.path.join(deb_dir, fn)))
    if not candidates:
        return None
    candidates.sort()
    return candidates[0][1]


def hash_file(path: str) -> str:
    h = hashlib.md5()
    with open(path, "rb") as f:
        while True:
            b = f.read(1024 * 1024)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def split_stanzas(text: str) -> list[str]:
    return [s.strip("\n") for s in text.split("\n\n") if s.strip()]


def stanza_package(stanza: str) -> str | None:
    for line in stanza.splitlines():
        if line.startswith("Package:"):
            return line.split(":", 1)[1].strip()
    return None


def deb_info(deb: str, arch: str, root: str | None = None) -> tuple[dict, str, list[str], list[str]]:
    """Return (control dict, status stanza, .list lines, .md5sums lines).

    The .deb payload is extracted to a temporary directory.  When ``root`` is
    given, any payload file missing from the staged rootfs (docs, release
    markers, ...) is materialized from the package, and md5sums are recorded
    from the file actually present on disk.  That keeps `dpkg --verify` clean
    for the whole seeded database while never clobbering an already-configured
    file such as a mirror-specific /etc/apt/sources.list.d/hobbyos.sources.
    Payloads under /boot live on the ESP at runtime and are left alone; their
    md5 comes straight from the package.
    """
    ctl = deb_control(deb)
    name = ctl.get("Package") or ""
    if not name:
        raise PkgError(f"{deb}: control has no Package field")
    text = raw_control_text(deb)
    # Insert the dpkg database state right after Package.
    lines = text.splitlines()
    out_lines = []
    inserted = False
    for line in lines:
        out_lines.append(line)
        if not inserted and line.startswith("Package:"):
            out_lines.append("Status: install ok installed")
            inserted = True
    if not inserted:
        out_lines.insert(0, "Status: install ok installed")
    stanza = "\n".join(out_lines)

    tmp = tempfile.mkdtemp(prefix="hobbyos-seed-")
    try:
        subprocess.run(
            [require_tool("dpkg-deb"), "-x", deb, tmp],
            check=True, capture_output=True, text=True,
        )
        file_list: list[str] = []
        md5_lines: list[str] = []
        for cur, dirs, files in os.walk(tmp):
            dirs.sort()
            files.sort()
            for fn in files:
                full = os.path.join(cur, fn)
                rel = os.path.relpath(full, tmp).replace(os.sep, "/")
                if os.path.islink(full):
                    # dpkg tracks symlinks in .list but md5sums has only files.
                    if root is not None and not rel.startswith("boot/"):
                        dst = os.path.join(root, *rel.split("/"))
                        if not os.path.lexists(dst):
                            os.makedirs(os.path.dirname(dst), exist_ok=True)
                            os.symlink(os.readlink(full), dst)
                    file_list.append("/" + rel)
                    continue
                file_list.append("/" + rel)
                deb_md5 = hash_file(full)
                if root is not None and not rel.startswith("boot/"):
                    dst = os.path.join(root, *rel.split("/"))
                    if not os.path.exists(dst):
                        os.makedirs(os.path.dirname(dst), exist_ok=True)
                        shutil.copyfile(full, dst)
                        try:
                            os.chmod(dst, os.stat(full).st_mode & 0o777)
                        except OSError:
                            pass
                    # Record what is actually installed on disk (a pre-seeded
                    # apt source may intentionally differ from the package's
                    # generic default).
                    md5_lines.append(f"{hash_file(dst)}  {rel}")
                else:
                    md5_lines.append(f"{deb_md5}  {rel}")
        # Also record directories as dpkg normally does, so dpkg -L is complete.
        for cur, dirs, _files in os.walk(tmp):
            dirs.sort()
            for dn in dirs:
                full = os.path.join(cur, dn)
                rel = os.path.relpath(full, tmp).replace(os.sep, "/")
                file_list.append("/" + rel)
        file_list.sort()
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return ctl, stanza, file_list, md5_lines


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", required=True, help="rootfs staging directory")
    ap.add_argument("--deb-dir", required=True, help="directory containing built .deb files")
    ap.add_argument("--arch", default="arm64", help="arm|arm64|intel|amd64 (default arm64)")
    ap.add_argument("--packages", nargs="*", default=DEFAULT_PACKAGES,
                    help="package names to seed (default: core system set)")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args(argv)

    arch = normalize_arch(args.arch)
    root = os.path.abspath(args.root)
    if not os.path.isdir(root):
        print(f"seed_rootfs_dpkg: rootfs staging dir not found: {root}", file=sys.stderr)
        return 2
    dpkg_dir = os.path.join(root, "var", "lib", "dpkg")
    info_dir = os.path.join(dpkg_dir, "info")
    for d in (dpkg_dir, info_dir, os.path.join(dpkg_dir, "updates"),
              os.path.join(dpkg_dir, "triggers")):
        os.makedirs(d, exist_ok=True)

    status_path = os.path.join(dpkg_dir, "status")
    old_stanzas: list[str] = []
    if os.path.isfile(status_path):
        try:
            old_stanzas = split_stanzas(open(status_path, "r", encoding="utf-8").read())
        except OSError:
            old_stanzas = []

    selected = list(dict.fromkeys(args.packages))
    new_stanzas: dict[str, str] = {}
    new_keys: dict[tuple[str, str], str] = {}
    seeded = []
    missing = []
    for pkg in selected:
        deb = pick_deb(args.deb_dir, pkg, arch)
        if not deb:
            missing.append(pkg)
            continue
        ctl, stanza, file_list, md5_lines = deb_info(deb, arch, root)
        name = ctl["Package"]
        new_stanzas[name] = stanza
        new_keys[(name, ctl.get("Architecture", ""))] = stanza
        with open(os.path.join(info_dir, f"{name}.list"), "w", encoding="utf-8") as f:
            f.write("/.\n")
            for p in file_list:
                f.write(p + "\n")
        with open(os.path.join(info_dir, f"{name}.md5sums"), "w", encoding="utf-8") as f:
            for line in md5_lines:
                f.write(line + "\n")
        seeded.append(f"{name} {ctl.get('Version', '?')} {ctl.get('Architecture', '?')}")

    # Preserve foreign stanzas, replace/insert ours, deterministic order.
    # Stanzas are keyed by (package, architecture): a multiarch rootfs holds
    # e.g. libc6:amd64 and libc6:i386 as two stanzas with the same Package
    # name, and keying on the name alone silently drops one of them.
    def stanza_key(st: str) -> tuple[str, str] | None:
        p = stanza_package(st)
        if not p:
            return None
        a = ""
        for line in st.splitlines():
            if line.startswith("Architecture:"):
                a = line.split(":", 1)[1].strip()
                break
        return (p, a)

    final: dict[tuple[str, str], str] = {}
    for st in old_stanzas:
        k = stanza_key(st)
        if k and k not in new_keys:
            final[k] = st
    final.update(new_keys)
    with open(status_path, "w", encoding="utf-8") as f:
        for k in sorted(final):
            f.write(final[k].strip("\n") + "\n\n")
    # Merge into the existing dpkg architecture list (dpkg --add-architecture
    # i386 keeps i386 in this file; overwriting it would drop foreign arches).
    arch_path = os.path.join(dpkg_dir, "arch")
    existing_arches: list[str] = []
    if os.path.isfile(arch_path):
        try:
            existing_arches = [ln.strip() for ln in open(arch_path, encoding="utf-8") if ln.strip()]
        except OSError:
            existing_arches = []
    if arch not in existing_arches:
        existing_arches.append(arch)
    with open(arch_path, "w", encoding="utf-8") as f:
        for a in existing_arches:
            f.write(a + "\n")
    for extra in ("diversions", "statoverride"):
        p = os.path.join(dpkg_dir, extra)
        if not os.path.exists(p):
            open(p, "w").close()

    if not args.quiet:
        print(f"seed_rootfs_dpkg: {len(seeded)} package(s) seeded into {status_path} ({arch})")
        for s in seeded:
            print(f"  {s}")
        if missing:
            print("  not seeded (no matching .deb): " + " ".join(missing))
    # Missing packages are normal for partial sets; report but do not fail the build.
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except PkgError as exc:
        print(f"seed_rootfs_dpkg: ERROR: {exc}", file=sys.stderr)
        sys.exit(1)
