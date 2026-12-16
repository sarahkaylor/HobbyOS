# Installing Google Chrome and Steam from the HobbyOS desktop

HobbyOS ships two guest-side installer scripts, plus their IceWM launchers, on
the USB installer rootfs and in every system installed from it:

| Script (in `/usr/local/bin/`) | IceWM Start-menu entry | What it does |
|---|---|---|
| `hobbyos-install-chrome` | **Install Google Chrome** | Downloads the official `google-chrome-stable_current_{amd64,arm64}.deb` from `dl.google.com` and installs it with `apt-get install -y <deb>`, then verifies `google-chrome-stable --version`, the `4755` `chrome-sandbox` helper and `dpkg --verify`. |
| `hobbyos-install-steam` | **Install Steam** | Enables i386 multiarch (`dpkg --add-architecture i386`), downloads Valve's `steam.deb` from `cdn.fastly.steamstatic.com`, installs it with `apt-get install -y <deb>`, then installs the 32-bit Steam runtime link libraries (`steam-libs-amd64`, `steam-libs-i386`, `libegl1:i386`, `libgbm1:i386`, `libgl1:i386`, `libgl1-mesa-dri:i386`) and verifies `/usr/bin/steam`. x86_64 (`ARCH=intel`) only. |
| `hobbyos-launch-chrome` | **Google Chrome** | Launches Chrome as uid=1000 `hobby` (via `hobbyos-run-as-hobby`); if Chrome is not installed yet it runs `hobbyos-install-chrome` instead. |
| `hobbyos-launch-steam` | **Steam** | Launches Steam as uid=1000 `hobby`; if Steam is not installed yet it runs `hobbyos-install-steam` instead. |

The installers are idempotent: if the package is already registered with dpkg
they skip straight to verification. Launching from the Start menu opens an
`xterm` window with live apt output (Steam/Chrome rootfs desktop builds include
`xterm`); from a terminal they print to stdout. Logs are written to
`/var/log/hobbyos-install-chrome.log` and `/var/log/hobbyos-install-steam.log`.

## Requirements

Both installers target the **Debian 13 (trixie) Linux-ABI rootfs desktop**
(glibc 2.41, `apt-get`, `curl`/`wget`, Debian sources):

- Chrome runs on amd64 (`ARCH=intel`) **and** arm64 (`ARCH=arm`) Debian 13
  rootfs images (`tools/chrome/mk_debian13_rootfs.sh`).
- Steam runs on amd64 only (`tools/steam/mk_steam_rootfs.sh` builds the
  multiarch rootfs with the i386 dependency closure pre-installed).

On a rootfs without `apt-get`, `curl`/`wget`, or the Debian 13 userspace the
scripts exit with code 2 and an explanatory message in the log; the stock
native HobbyOS (FAT/ext4 `.BIN` userland) cannot run Chrome or Steam.

## Where the scripts come from

The canonical sources live in `src/user/installers/`. Every build path that
produces a bootable image stages them into `/usr/local/bin` (mode 0755) and
adds the IceWM entries to `/ICEWM/menu` and `/ICEWM/toolbar`. The shared
`tools/app_installer_stage.py` (`stage_app_scripts_and_menu` /
`repo_installer_files`) is the single source of truth for that staging; it is
wired into every image builder so no HobbyOS VM can be created without them:

1. **`make disk.img` / `make usb-image`** — the `disk.img` recipe copies
   `$(APP_INSTALLER_SCRIPTS)` into `obj/<arch>/rootfs_stage/usr/local/bin`
   *before* `src/user/x11sess/stage-disk.sh` runs, so `gen-icewm-menu.sh` emits:

   ```
   prog "Google Chrome" app /usr/local/bin/hobbyos-launch-chrome
   prog "Install Google Chrome" app /usr/local/bin/hobbyos-install-chrome
   prog "Steam" app /usr/local/bin/hobbyos-launch-steam
   prog "Install Steam" app /usr/local/bin/hobbyos-install-steam
   ```

   `tools/mkdisk_ext2.py` (the GPT disk builder used by `disk.img` and its
   `mkdisk_ext4.py` wrapper) also calls `stage_app_scripts_and_menu()` on every
   `--root-dir` before formatting, so even a direct invocation on an older
   rootfs tree stages the four scripts and patches the menu.

2. **`tools/mkusb.py`** — always injects the four scripts into the USB live
   rootfs (`stage_app_scripts_and_menu`) and patches `/ICEWM/menu` +
   `/ICEWM/toolbar` if the entries are missing, so any USB installer image
   (native rootfs or a Debian 13 rootfs staging tree passed via `--root-dir`)
   carries and exposes them.

3. **Debian rootfs builders** — `tools/chrome/mk_debian13_rootfs.sh` and
   `tools/steam/mk_steam_rootfs.sh` stage both installers and both launchers
   into their rootfs (and `mk_debian13_rootfs.sh` also installs
   `xterm`/`zenity` for the Start-menu launcher UI). Their ext2 metadata
   verification fails the build if any of the four scripts is missing.

4. **GPT disk assemblers** — `tools/chrome/mk_chrome_disk.py` and
   `tools/steam/mk_steam_disk.py` use `tools/app_installer_stage.py` to
   *unconditionally inject* the four canonical scripts into Partition 2 and
   always patch `/ICEWM/{menu,toolbar}` with all four entries via
   `tools/icewm_app_entries.py` — even when the input Debian rootfs image
   predates them.

## Options

```
hobbyos-install-chrome [--deb PATH_OR_URL]
hobbyos-install-steam  [--deb PATH_OR_URL]
```

`--deb` installs a local `.deb` (or an alternate URL) instead of downloading
from the vendor. Local copies in `/opt/hobbyos/debs/` or
`/home/hobby/Downloads/` are also picked up automatically.

## Verification

```sh
python3 tools/test_app_installers.py     # host test (also run by make installer_host_test)
```

The test checks the script syntax/`--help`, the generated IceWM menu and
toolbar entries, `mkusb.py` staging (and its idempotence), the shared menu
patcher, and that `mkdisk_ext2.main()` and the Chrome/Steam GPT assemblers
inject all four scripts + all four menu entries into a *bare* rootfs/ext2 that
contains none of them. After `make ARCH=arm usb-image`, the built
`hobbyos-usb.img` Partition 2 can be inspected with `debugfs`:

```sh
debugfs -R 'cat /ICEWM/menu' <p2.img>            # shows the four entries
debugfs -R 'stat /usr/local/bin/hobbyos-install-chrome' <p2.img>  # Mode: 0755
```
