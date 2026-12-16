#!/usr/bin/env python3
"""Stage the Chrome/Steam installer scripts + IceWM entries into HobbyOS trees.

Every way of producing a HobbyOS image (Makefile disk.img via mkdisk_ext2.py,
the USB installer image via mkusb.py, and the Debian-13 GPT disks via
mk_chrome_disk.py / mk_steam_disk.py) must ship these four canonical scripts
in /usr/local/bin and expose them in /ICEWM/menu + /ICEWM/toolbar:

  hobbyos-install-chrome   (IceWM "Install Google Chrome")
  hobbyos-install-steam    (IceWM "Install Steam")
  hobbyos-launch-chrome    (IceWM "Google Chrome")
  hobbyos-launch-steam     (IceWM "Steam")

The scripts live in src/user/installers/.  Keep the staging logic here so a
rootfs tree or ext2 image cannot be built without them.
"""

from __future__ import annotations

import os
import shutil
import sys

_TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)

from icewm_app_entries import ALL_APP_ENTRIES, patch_icewm_menu_text  # noqa: E402

INSTALLER_SCRIPT_NAMES: tuple[str, ...] = (
    "hobbyos-install-chrome",
    "hobbyos-install-steam",
    "hobbyos-launch-chrome",
    "hobbyos-launch-steam",
)

# Backwards-compatible name used by tools/mkusb.py and its tests.
APP_INSTALLER_FILES = INSTALLER_SCRIPT_NAMES


def repo_root() -> str:
    return os.path.dirname(_TOOLS_DIR)


def repo_installer_files(repo_root_path: str | None = None) -> list[tuple[str, str, int]]:
    """Return (abs_source, dest_path, mode) for the four canonical scripts.

    Raises RuntimeError if any canonical script is missing from the checkout:
    shipping an image without them is a hard error, not a warning.
    """
    root = repo_root_path or repo_root()
    src_dir = os.path.join(root, "src", "user", "installers")
    out: list[tuple[str, str, int]] = []
    missing: list[str] = []
    for name in INSTALLER_SCRIPT_NAMES:
        src = os.path.join(src_dir, name)
        if not os.path.isfile(src):
            missing.append(src)
            continue
        out.append((src, f"/usr/local/bin/{name}", 0o100755))
    if missing:
        raise RuntimeError(
            "canonical app installer script(s) missing from checkout: " + ", ".join(missing)
        )
    return out


def stage_app_scripts_and_menu(root_dir: str, repo_root_path: str | None = None) -> int:
    """Copy the four installer/launcher scripts into root_dir/usr/local/bin.

    Also patches an existing root_dir/ICEWM/menu + toolbar with the Start-menu
    entries (idempotently) and returns the number of files written/patched.
    Existing launcher files are preserved (a Debian rootfs builder may provide
    its own env-aware launcher); missing launchers and every installer script
    are always written from the canonical checkout.
    """
    files = repo_installer_files(repo_root_path)
    dst_dir = os.path.join(root_dir, "usr", "local", "bin")
    os.makedirs(dst_dir, exist_ok=True)
    written = 0
    for src, dest, mode in files:
        name = os.path.basename(dest)
        dst = os.path.join(dst_dir, name)
        if name.startswith("hobbyos-launch-") and os.path.isfile(dst):
            continue
        shutil.copy2(src, dst)
        os.chmod(dst, mode & 0o777)
        if os.geteuid() == 0:
            try:
                os.chown(dst, 0, 0)
            except OSError:
                pass
        written += 1

    for name, is_toolbar in (("menu", False), ("toolbar", True)):
        path = os.path.join(root_dir, "ICEWM", name)
        if not os.path.isfile(path) or os.path.islink(path):
            continue
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                text = f.read()
        except OSError:
            continue
        patched = patch_icewm_menu_text(text, ALL_APP_ENTRIES, is_toolbar=is_toolbar)
        if patched is None:
            continue
        with open(path, "w", encoding="utf-8") as f:
            f.write(patched)
        if os.geteuid() == 0:
            try:
                os.chown(path, 0, 0)
            except OSError:
                pass
        written += 1
    return written
