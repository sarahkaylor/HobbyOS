#!/usr/bin/env python3
"""Host test for the HobbyOS Chrome/Steam installer scripts and IceWM launchers.

Checks (all real files/scripts, no mocks of the code under test):
  1. src/user/installers/{hobbyos-install-chrome,hobbyos-install-steam,
     hobbyos-launch-chrome,hobbyos-launch-steam} exist, are executable, pass
     `bash -n`, and the installers' --help works.
  2. gen-icewm-menu.sh emits "Install Google Chrome", "Install Steam",
     "Google Chrome" and "Steam" in /ICEWM/menu and /ICEWM/toolbar when the
     scripts are present on a rootfs tree, and none of them on an empty tree.
  3. tools/mkusb.py stage_app_scripts_and_menu() copies all four scripts into
     /usr/local/bin (0755) and patches /ICEWM/menu + /ICEWM/toolbar, and is
     idempotent (a second run adds no duplicate lines).
  4. tools/icewm_app_entries.py patch_icewm_menu_text() inserts only missing
     entries, in canonical order, before the trailing separator/menufile (menu)
     and XEyes (toolbar) lines.
  5. mk_chrome_disk.py / mk_steam_disk.py expose the same canonical entries.
  6. Every HobbyOS image builder guarantees the four scripts + menu entries:
     tools/app_installer_stage.py (shared staging), mkdisk_ext2.main() (disk.img),
     and mk_chrome_disk.py / mk_steam_disk.py (Debian-13 GPT disks) all inject
     them even when the input rootfs tree/image has none of them.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "tools"))

from icewm_app_entries import (  # noqa: E402
    ALL_APP_ENTRIES,
    CHROME_INSTALL_ENTRY,
    CHROME_LAUNCH_ENTRY,
    STEAM_INSTALL_ENTRY,
    STEAM_LAUNCH_ENTRY,
    entry_path,
    patch_icewm_menu_text,
)

INSTALLERS = [
    "hobbyos-install-chrome",
    "hobbyos-install-steam",
    "hobbyos-launch-chrome",
    "hobbyos-launch-steam",
]
SRC_DIR = os.path.join(REPO, "src", "user", "installers")
GEN_MENU = os.path.join(REPO, "src", "user", "x11sess", "gen-icewm-menu.sh")
DESKTOP_C = os.path.join(REPO, "src", "user", "desktop.c")

failures: list[str] = []


def check(name: str, cond: bool, detail: str = "") -> None:
    if cond:
        print(f"[PASS] {name}")
    else:
        print(f"[FAIL] {name}: {detail}")
        failures.append(name)


def find_bash() -> str:
    for cand in ("/bin/bash", "/usr/bin/bash", "/opt/homebrew/bin/bash"):
        if os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    return "bash"


def test_scripts() -> None:
    bash = find_bash()
    for name in INSTALLERS:
        path = os.path.join(SRC_DIR, name)
        ok = os.path.isfile(path) and os.access(path, os.X_OK)
        check(f"script {name} exists and is executable", ok, path)
        if not ok:
            continue
        with open(path, "rb") as f:
            first = f.readline().decode("utf-8", "replace").strip()
        check(
            f"script {name} shebang is /usr/bin/bash (works on native + usrmerge rootfs)",
            first == "#!/usr/bin/bash",
            first,
        )
        r = subprocess.run([bash, "-n", path], capture_output=True, text=True)
        check(f"script {name} bash -n", r.returncode == 0, r.stderr.strip())
    for name in ("hobbyos-install-chrome", "hobbyos-install-steam"):
        path = os.path.join(SRC_DIR, name)
        if not os.path.isfile(path):
            continue
        env = dict(os.environ)
        env["PATH"] = "/usr/bin:/bin"
        r = subprocess.run([bash, path, "--help"], capture_output=True, text=True, env=env)
        check(
            f"{name} --help prints usage",
            r.returncode == 0 and "--deb" in r.stdout and "--tty" in r.stdout,
            f"rc={r.returncode} out={r.stdout[:120]!r} err={r.stderr[:120]!r}",
        )

    chrome = open(os.path.join(SRC_DIR, "hobbyos-install-chrome"), encoding="utf-8").read()
    steam = open(os.path.join(SRC_DIR, "hobbyos-install-steam"), encoding="utf-8").read()
    check("chrome installer uses official dl.google.com deb URL", "dl.google.com/linux/direct/google-chrome-stable_current_" in chrome)
    check("chrome installer installs via apt-get install -y <deb>", 'apt-get install -y "$DEB_FILE"' in chrome)
    check("steam installer enables i386 multiarch", "dpkg --add-architecture i386" in steam)
    check("steam installer uses Valve CDN steam.deb", "cdn.fastly.steamstatic.com/client/installer/steam.deb" in steam)
    check("steam installer installs 32-bit runtime libs", "libegl1:i386" in steam and "steam-libs-amd64" in steam)
    check("installers open xterm when launched from the Start menu", "exec xterm -T" in chrome and "exec xterm -T" in steam)


def run_gen_menu(disk: str, out: str) -> tuple[str, str]:
    r = subprocess.run(
        ["sh", GEN_MENU, disk, DESKTOP_C, out],
        capture_output=True,
        text=True,
    )
    if r.returncode != 0:
        raise RuntimeError(f"gen-icewm-menu.sh failed: {r.stdout}\n{r.stderr}")
    return (
        open(os.path.join(out, "menu"), encoding="utf-8").read(),
        open(os.path.join(out, "toolbar"), encoding="utf-8").read(),
    )


def test_gen_menu() -> None:
    with tempfile.TemporaryDirectory(prefix="hb_app_menu_") as td:
        disk = os.path.join(td, "disk")
        os.makedirs(os.path.join(disk, "usr", "local", "bin"))
        for name in INSTALLERS:
            dst = os.path.join(disk, "usr", "local", "bin", name)
            shutil.copy2(os.path.join(SRC_DIR, name), dst)
        out = os.path.join(td, "out")
        menu, toolbar = run_gen_menu(disk, out)
        for entry in (CHROME_LAUNCH_ENTRY, CHROME_INSTALL_ENTRY, STEAM_LAUNCH_ENTRY, STEAM_INSTALL_ENTRY):
            check(f"gen-icewm-menu menu has {entry_path(entry)}", entry in menu, menu[-600:])
            check(f"gen-icewm-menu toolbar has {entry_path(entry)}", entry in toolbar, toolbar)
        # Menu entries sit after the "All programs" block and before menufile.
        check(
            "gen-icewm-menu installs Chrome/Steam entries before menufile line",
            menu.index(CHROME_INSTALL_ENTRY) < menu.index('menufile "Tool bar"'),
        )

        # Empty rootfs (no installer scripts / launchers) -> no Linux-app entries.
        disk2 = os.path.join(td, "disk2")
        os.makedirs(disk2)
        out2 = os.path.join(td, "out2")
        menu2, toolbar2 = run_gen_menu(disk2, out2)
        check(
            "gen-icewm-menu omits app entries when scripts are absent",
            "hobbyos-install-" not in menu2 and "hobbyos-launch-" not in toolbar2,
            menu2[-400:],
        )


def test_mkusb_staging() -> None:
    sys.path.insert(0, os.path.join(REPO, "tools"))
    import mkusb  # noqa: E402

    with tempfile.TemporaryDirectory(prefix="hb_mkusb_apps_") as td:
        os.makedirs(os.path.join(td, "ICEWM"))
        with open(os.path.join(td, "ICEWM", "menu"), "w", encoding="utf-8") as f:
            f.write(
                "menu \"Apps\" folder {\n"
                "    prog \"CONSOLE\" app HBHOST.BIN CONSOLE.BIN\n"
                "}\n"
                "separator\n"
                "prog \"XEyes (X11)\" xload XEYESR.BIN\n"
                "separator\n"
                "menufile \"Tool bar\" folder toolbar\n"
            )
        with open(os.path.join(td, "ICEWM", "toolbar"), "w", encoding="utf-8") as f:
            f.write(
                "prog \"CONSOLE\" app HBHOST.BIN CONSOLE.BIN\n"
                "prog \"XEyes\" xload XEYESR.BIN\n"
                "prog \"XCalc\" app XCALCR.BIN\n"
            )
        mkusb.stage_app_scripts_and_menu(td)
        for name in INSTALLERS:
            p = os.path.join(td, "usr", "local", "bin", name)
            check(
                f"mkusb stages {name} (0755)",
                os.path.isfile(p) and (os.stat(p).st_mode & 0o777) == 0o755,
                p,
            )
        menu = open(os.path.join(td, "ICEWM", "menu"), encoding="utf-8").read()
        toolbar = open(os.path.join(td, "ICEWM", "toolbar"), encoding="utf-8").read()
        for entry in ALL_APP_ENTRIES:
            check(f"mkusb menu has {entry_path(entry)}", entry in menu, menu)
            check(f"mkusb toolbar has {entry_path(entry)}", entry in toolbar, toolbar)
        check("mkusb keeps existing menu lines", 'prog "CONSOLE" app HBHOST.BIN CONSOLE.BIN' in menu)
        check(
            "mkusb menu keeps separator before menufile",
            "separator\nmenufile \"Tool bar\" folder toolbar" in menu,
            menu,
        )

        before = (menu, toolbar)
        mkusb.stage_app_scripts_and_menu(td)
        after = (
            open(os.path.join(td, "ICEWM", "menu"), encoding="utf-8").read(),
            open(os.path.join(td, "ICEWM", "toolbar"), encoding="utf-8").read(),
        )
        check("mkusb staging is idempotent (no duplicate entries)", before == after)


def test_patch_helper() -> None:
    text = (
        "menu \"Apps\" folder {\n}\n"
        "separator\n"
        "prog \"XEyes (X11)\" xload XEYESR.BIN\n"
        "separator\n"
        "menufile \"Tool bar\" folder toolbar\n"
    )
    patched = patch_icewm_menu_text(text, ALL_APP_ENTRIES, is_toolbar=False)
    check("patch helper returns text when entries missing", patched is not None)
    if patched:
        for e in ALL_APP_ENTRIES:
            check(f"patch helper added {entry_path(e)}", e in patched, patched)
        check(
            "patch helper keeps entries before trailing separator",
            patched.index(STEAM_INSTALL_ENTRY) < patched.rindex("separator\nmenufile"),
            patched,
        )
        check(
            "patch helper is idempotent",
            patch_icewm_menu_text(patched, ALL_APP_ENTRIES, is_toolbar=False) is None,
        )
        # Only the missing one gets inserted when others are present.
        partial = patched.replace(STEAM_INSTALL_ENTRY + "\n", "")
        again = patch_icewm_menu_text(partial, ALL_APP_ENTRIES, is_toolbar=False)
        check(
            "patch helper inserts only missing entries",
            again is not None
            and again.count(STEAM_INSTALL_ENTRY) == 1
            and again.count(CHROME_LAUNCH_ENTRY) == 1,
            again or "",
        )

    tb = 'prog "XEyes" xload XEYESR.BIN\nprog "XCalc" app XCALCR.BIN\n'
    tb2 = patch_icewm_menu_text(tb, [STEAM_LAUNCH_ENTRY], is_toolbar=True)
    check(
        "patch helper inserts toolbar entry before XEyes",
        tb2 is not None and tb2.index(STEAM_LAUNCH_ENTRY) < tb2.index('"XEyes"'),
        tb2 or "",
    )


def test_disk_patchers() -> None:
    import importlib.util

    def load(path: str, name: str):
        spec = importlib.util.spec_from_file_location(name, path)
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        return mod

    chrome_disk = load(os.path.join(REPO, "tools", "chrome", "mk_chrome_disk.py"), "mk_chrome_disk_t")
    steam_disk = load(os.path.join(REPO, "tools", "steam", "mk_steam_disk.py"), "mk_steam_disk_t")
    text = (
        "menu \"Apps\" folder {\n}\n"
        "separator\n"
        "prog \"XEyes (X11)\" xload XEYESR.BIN\n"
        "separator\n"
        "menufile \"Tool bar\" folder toolbar\n"
    )
    for mod_name, mod in (("mk_chrome_disk", chrome_disk), ("mk_steam_disk", steam_disk)):
        out = mod.patch_icewm_menu_text(text, is_toolbar=False)
        check(
            f"{mod_name} menu patch adds Chrome/Steam install entries",
            out is not None
            and CHROME_INSTALL_ENTRY in out
            and STEAM_INSTALL_ENTRY in out
            and CHROME_LAUNCH_ENTRY in out
            and STEAM_LAUNCH_ENTRY in out,
            out or "(None)",
        )
        out_tb = mod.patch_icewm_menu_text('prog "XEyes" xload XEYESR.BIN\n', is_toolbar=True)
        check(
            f"{mod_name} toolbar patch adds entries before XEyes",
            out_tb is not None and CHROME_INSTALL_ENTRY in out_tb and out_tb.index(STEAM_INSTALL_ENTRY) < out_tb.index('"XEyes"'),
            out_tb or "(None)",
        )


def _find_host_tool(names: list[str]) -> str:
    cands: list[str] = []
    for n in names:
        for d in (
            "/opt/homebrew/opt/e2fsprogs/sbin",
            "/opt/homebrew/opt/e2fsprogs/bin",
            "/opt/homebrew/bin",
            "/opt/homebrew/sbin",
            "/usr/local/bin",
            "/usr/local/sbin",
            "/usr/sbin",
            "/sbin",
            "/usr/bin",
            "/bin",
        ):
            cands.append(os.path.join(d, n))
    for c in cands:
        if os.path.isfile(c) and os.access(c, os.X_OK):
            return c
    w = shutil.which(names[0])
    if w:
        return w
    raise RuntimeError(f"host tool not found: {names}")


def _minimal_menu_text() -> str:
    return (
        'menu "Apps" folder {\n'
        '    prog "CONSOLE" app HBHOST.BIN CONSOLE.BIN\n'
        "}\n"
        "separator\n"
        'prog "XEyes (X11)" xload XEYESR.BIN\n'
        "separator\n"
        'menufile "Tool bar" folder toolbar\n'
    )


def _minimal_toolbar_text() -> str:
    return (
        'prog "CONSOLE" app HBHOST.BIN CONSOLE.BIN\n'
        'prog "XEyes" xload XEYESR.BIN\n'
        'prog "XCalc" app XCALCR.BIN\n'
    )


def test_shared_stage_module() -> None:
    import app_installer_stage  # noqa: E402

    files = app_installer_stage.repo_installer_files()
    check(
        "app_installer_stage exposes all four canonical scripts (0755)",
        len(files) == 4
        and all(os.path.isfile(s) and d == "/usr/local/bin/" + os.path.basename(s) and m == 0o100755 for s, d, m in files),
        str(files),
    )
    with tempfile.TemporaryDirectory(prefix="hb_app_stage_") as td:
        os.makedirs(os.path.join(td, "ICEWM"))
        open(os.path.join(td, "ICEWM", "menu"), "w", encoding="utf-8").write(_minimal_menu_text())
        open(os.path.join(td, "ICEWM", "toolbar"), "w", encoding="utf-8").write(_minimal_toolbar_text())
        app_installer_stage.stage_app_scripts_and_menu(td)
        for name in INSTALLERS:
            p = os.path.join(td, "usr", "local", "bin", name)
            check(f"shared stage writes {name} (0755)", os.path.isfile(p) and (os.stat(p).st_mode & 0o777) == 0o755, p)
        menu = open(os.path.join(td, "ICEWM", "menu"), encoding="utf-8").read()
        toolbar = open(os.path.join(td, "ICEWM", "toolbar"), encoding="utf-8").read()
        for entry in ALL_APP_ENTRIES:
            check(f"shared stage menu has {entry_path(entry)}", entry in menu, menu)
            check(f"shared stage toolbar has {entry_path(entry)}", entry in toolbar, toolbar)


def _extract_partition(gpt_path: str, part_index: int, dst_path: str) -> str:
    """Copy GPT partition `part_index` (1-based) out of a raw disk image."""
    with open(gpt_path, "rb") as f:
        f.seek(1024 + (part_index - 1) * 128)
        entry = f.read(128)
    import struct

    first_lba, last_lba = struct.unpack_from("<QQ", entry, 32)
    size = (last_lba - first_lba + 1) * 512
    with open(gpt_path, "rb") as f, open(dst_path, "wb") as o:
        f.seek(first_lba * 512)
        remaining = size
        while remaining > 0:
            chunk = f.read(min(4 * 1024 * 1024, remaining))
            if not chunk:
                break
            o.write(chunk)
            remaining -= len(chunk)
    return dst_path


def test_mkdisk_ext2_staging() -> None:
    """disk.img builder must stage scripts + entries into a bare rootfs tree."""
    import mkdisk_ext2  # noqa: E402

    with tempfile.TemporaryDirectory(prefix="hb_mkdisk_apps_") as td:
        root = os.path.join(td, "root")
        os.makedirs(os.path.join(root, "ICEWM"))
        open(os.path.join(root, "ICEWM", "menu"), "w", encoding="utf-8").write(_minimal_menu_text())
        open(os.path.join(root, "ICEWM", "toolbar"), "w", encoding="utf-8").write(_minimal_toolbar_text())
        open(os.path.join(root, "HELLO.TXT"), "w", encoding="utf-8").write("hi\n")
        esp = os.path.join(td, "esp")
        os.makedirs(esp)
        out = os.path.join(td, "disk.img")
        rc = mkdisk_ext2.main(
            ["--out", out, "--esp-dir", esp, "--root-dir", root, "--fs", "ext2",
             "--disk-mb", "300", "--quiet"]
        )
        check("mkdisk_ext2.main builds disk from bare rootfs", rc == 0, f"rc={rc}")
        for name in INSTALLERS:
            p = os.path.join(root, "usr", "local", "bin", name)
            check(f"mkdisk_ext2 staged {name} into root-dir", os.path.isfile(p), p)
        menu = open(os.path.join(root, "ICEWM", "menu"), encoding="utf-8").read()
        toolbar = open(os.path.join(root, "ICEWM", "toolbar"), encoding="utf-8").read()
        for entry in ALL_APP_ENTRIES:
            check(f"mkdisk_ext2 menu entry {entry_path(entry)}", entry in menu, menu)
            check(f"mkdisk_ext2 toolbar entry {entry_path(entry)}", entry in toolbar, toolbar)
        if rc == 0:
            debugfs = _find_host_tool(["debugfs"])
            p2 = _extract_partition(out, 2, os.path.join(td, "p2.img"))
            img_has = 0
            for name in INSTALLERS:
                r = subprocess.run([debugfs, "-R", f"stat /usr/local/bin/{name}", p2], capture_output=True, text=True)
                if "Inode:" in r.stdout:
                    img_has += 1
            check("mkdisk_ext2 disk.img contains all four scripts", img_has == 4, f"found {img_has}")
            r = subprocess.run([debugfs, "-R", "cat /ICEWM/menu", p2], capture_output=True, text=True)
            check(
                "mkdisk_ext2 disk.img menu contains all four entries",
                all(entry in r.stdout for entry in ALL_APP_ENTRIES),
                r.stdout[-500:],
            )


def test_gpt_disk_builders_guarantee() -> None:
    """Chrome/Steam GPT builders inject the scripts+entries into a bare Debian ext2."""
    mke2fs = _find_host_tool(["mke2fs", "mkfs.ext2"])
    debugfs = _find_host_tool(["debugfs"])

    for mod_name, script_rel in (
        ("mk_chrome_disk", os.path.join("tools", "chrome", "mk_chrome_disk.py")),
        ("mk_steam_disk", os.path.join("tools", "steam", "mk_steam_disk.py")),
    ):
        script = os.path.join(REPO, script_rel)
        with tempfile.TemporaryDirectory(prefix=f"hb_{mod_name}_apps_") as td:
            debroot = os.path.join(td, "debroot")
            os.makedirs(os.path.join(debroot, "ICEWM"))
            os.makedirs(os.path.join(debroot, "etc"))
            open(os.path.join(debroot, "ICEWM", "menu"), "w", encoding="utf-8").write(_minimal_menu_text())
            open(os.path.join(debroot, "ICEWM", "toolbar"), "w", encoding="utf-8").write(_minimal_toolbar_text())
            open(os.path.join(debroot, "etc", "hostname"), "w", encoding="utf-8").write("hobby-test\n")
            ext2 = os.path.join(td, "deb.ext2")
            subprocess.run(
                [mke2fs, "-q", "-t", "ext2", "-b", "4096", "-d", debroot, ext2, "16384"],
                check=True,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            esp = os.path.join(td, "esp")
            os.makedirs(os.path.join(esp, "EFI", "BOOT"))
            open(os.path.join(esp, "EFI", "BOOT", "BOOTX64.EFI"), "wb").write(b"MZ" + b"\0" * 62)
            out = os.path.join(td, "disk.img")
            r = subprocess.run(
                ["python3", script, "--out", out, "--debian-ext2", ext2, "--esp-dir", esp],
                capture_output=True,
                text=True,
            )
            check(f"{mod_name} builds GPT disk from bare Debian ext2", r.returncode == 0, r.stderr[-400:] + r.stdout[-400:])
            if r.returncode != 0:
                continue
            p2 = _extract_partition(out, 2, os.path.join(td, "p2.img"))
            found = 0
            for name in INSTALLERS:
                rr = subprocess.run([debugfs, "-R", f"stat /usr/local/bin/{name}", p2], capture_output=True, text=True)
                if "Inode:" in rr.stdout:
                    found += 1
            check(f"{mod_name} injects all four scripts into old rootfs", found == 4, f"found {found}")
            rr = subprocess.run([debugfs, "-R", "cat /ICEWM/menu", p2], capture_output=True, text=True)
            check(
                f"{mod_name} injects all four menu entries",
                all(entry in rr.stdout for entry in ALL_APP_ENTRIES),
                rr.stdout[-500:],
            )
    # Regression guard: every image-builder entry point must reference shared staging.
    builders = {
        "tools/mkusb.py": "app_installer_stage",
        "tools/mkdisk_ext2.py": "stage_app_scripts_and_menu",
        "tools/chrome/mk_chrome_disk.py": "repo_installer_files",
        "tools/steam/mk_steam_disk.py": "repo_installer_files",
    }
    for rel, needle in builders.items():
        txt = open(os.path.join(REPO, rel), encoding="utf-8").read()
        check(f"{rel} hooks app installer staging", needle in txt, needle)
    for rel, needles in {
        "tools/chrome/mk_debian13_rootfs.sh": ("hobbyos-install-chrome", "hobbyos-install-steam", "hobbyos-launch-steam"),
        "tools/steam/mk_steam_rootfs.sh": ("hobbyos-install-chrome", "hobbyos-install-steam", "hobbyos-launch-chrome"),
    }.items():
        txt = open(os.path.join(REPO, rel), encoding="utf-8").read()
        for needle in needles:
            check(f"{rel} stages {needle}", needle in txt, needle)


def main() -> int:
    test_scripts()
    test_gen_menu()
    test_mkusb_staging()
    test_patch_helper()
    test_disk_patchers()
    test_shared_stage_module()
    test_mkdisk_ext2_staging()
    test_gpt_disk_builders_guarantee()
    if failures:
        print(f"test_app_installers: {len(failures)} FAILED")
        for f in failures:
            print("  -", f)
        return 1
    print("test_app_installers: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
