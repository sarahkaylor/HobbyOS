#!/usr/bin/env python3
"""Canonical IceWM Start-menu entries for the HobbyOS Linux-ABI app scripts.

The Chrome / Steam installer scripts and launchers live at canonical
/usr/local/bin/ paths inside the Debian 13 Linux-ABI rootfs.  Three builders
put them on disk and must expose them in IceWM's /ICEWM/menu and
/ICEWM/toolbar:

  * src/user/x11sess/gen-icewm-menu.sh   (make disk.img / rootfs_stage)
  * tools/mkusb.py                       (USB installer image)
  * tools/chrome/mk_chrome_disk.py + tools/steam/mk_steam_disk.py (GPT disks)

Keeping the entry strings and the insertion logic here stops the generators
from drifting apart: every menu has the same labels, commands and ordering.
"""

from __future__ import annotations

CHROME_LAUNCH_ENTRY = 'prog "Google Chrome" app /usr/local/bin/hobbyos-launch-chrome'
CHROME_INSTALL_ENTRY = 'prog "Install Google Chrome" app /usr/local/bin/hobbyos-install-chrome'
STEAM_LAUNCH_ENTRY = 'prog "Steam" app /usr/local/bin/hobbyos-launch-steam'
STEAM_INSTALL_ENTRY = 'prog "Install Steam" app /usr/local/bin/hobbyos-install-steam'

ALL_APP_ENTRIES = [
    CHROME_LAUNCH_ENTRY,
    CHROME_INSTALL_ENTRY,
    STEAM_LAUNCH_ENTRY,
    STEAM_INSTALL_ENTRY,
]

# Which rootfs paths (under a staging tree or inside an ext2 image) make each
# entry available.  A launch entry appears when the launcher or the real
# binary exists; an installer entry appears when the installer script exists.
ENTRY_TRIGGERS: list[tuple[str, tuple[str, ...]]] = [
    (CHROME_LAUNCH_ENTRY, ("/usr/local/bin/hobbyos-launch-chrome", "/usr/bin/google-chrome-stable")),
    (CHROME_INSTALL_ENTRY, ("/usr/local/bin/hobbyos-install-chrome",)),
    (STEAM_LAUNCH_ENTRY, ("/usr/local/bin/hobbyos-launch-steam", "/usr/bin/steam")),
    (STEAM_INSTALL_ENTRY, ("/usr/local/bin/hobbyos-install-steam",)),
]


def entry_path(entry: str) -> str:
    """The command path of an entry (its last whitespace-separated token)."""
    return entry.rsplit(" ", 1)[-1]


def entry_present(text: str, entry: str) -> bool:
    """True when the entry (or its command path) is already in a menu text."""
    return entry in text or entry_path(entry) in text


def patch_icewm_menu_text(text: str, entries: list[str], is_toolbar: bool = False) -> str | None:
    """Insert missing entries into an IceWM menu/toolbar text.

    Returns the patched text, or None when every entry was already present
    (or the input is empty).  Menu entries go just before the trailing
    `separator` + `menufile "Tool bar"` lines; toolbar entries go before
    XEyes, matching gen-icewm-menu.sh's layout.
    """
    if not text:
        return None
    missing = [e for e in entries if not entry_present(text, e)]
    if not missing:
        return None
    lines = text.splitlines()
    if is_toolbar:
        ins = len(lines)
        for i, line in enumerate(lines):
            if "XEYESR.BIN" in line:
                ins = i
                break
        lines[ins:ins] = missing
    else:
        ins = len(lines)
        for i, line in enumerate(lines):
            if line.strip().startswith('menufile "Tool bar"'):
                ins = i - 1 if (i > 0 and lines[i - 1].strip() == "separator") else i
                break
        lines[ins:ins] = missing
    return "\n".join(lines) + "\n"
