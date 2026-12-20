# Wine on HobbyOS (default runtime)

Wine 11.0 is a **default, required part** of HobbyOS on x86_64.  Every rootfs
built for `ARCH=intel` — `disk.img`, the live USB rootfs, the USB installer
payload and every system installed from it — carries the runtime at
`/CP/WINE` and the user-facing launchers in `/usr/local/bin/`.  The same tree
is shipped as the `hobbyos-wine` apt package so it can be updated with the
rest of HobbyOS.

## Layout

| Path | Contents |
|---|---|
| `/CP/WINE/bin/` | `wine`, `wineserver`, `wineboot`, `winecfg`, `regedit`, `wineconsole`, … |
| `/CP/WINE/lib/wine/x86_64-unix/` | `ntdll.so`, `win32u.so`, `winex11.so`, `winealsa.so`, `winevulkan.so`, … |
| `/CP/WINE/lib/wine/x86_64-windows/` | Wine's PE DLLs (including the fake system32 modules) |
| `/CP/WINE/lib/libasound.so.2` | pinned ALSA library for `winealsa`; `/CP/WINE/share/alsa` |
| `/CP/WINE/share/wine/` | NLS tables, fonts, `wine.inf`, patch provenance (`cp-wine-patches.txt`) |
| `/usr/local/bin/{wine,wineserver,wineboot,winecfg}` | small wrappers exec'ing `/CP/WINE/bin/*` |

The runtime is built from upstream Wine 11.0 against the pinned glibc 2.31
sysroot with the X11, ntsync, ALSA and Vulkan drivers and the tracked patches
in `tools/cp/wine-patches/`.  The exact strix recipe is reproduced by
`tools/wine/build-wine-default.sh`; the packed stage came from the
`wine-cp2/stage/CP/WINE` build (205 MiB unpacked, 1,013 files).

## Repository and images

- **Tracked payload:** `third_party/wine/hobbyos-wine-11.0-amd64.tar.xz`
  (SHA-256 in `third_party/wine/SHA256SUMS`; provenance in
  `third_party/wine/README.md`).
- **Rootfs staging:** `tools/wine/stage-wine-rootfs.sh --root <ROOT_STAGE>
  --arch intel` verifies the checksum, extracts to `<ROOT_STAGE>/CP/WINE`
  and installs the four wrappers.  The `Makefile` calls it from the
  `disk.img` recipe for every `ARCH=intel` build, right before the package
  database is built/seeded; `make usb-image` inherits `/CP/WINE` through
  `tools/mkusb.py --root-dir` (the `--slim` filter keeps `/CP`).
- **Package repo:** `tools/pkg/pkgs/hobbyos-wine.toml` (amd64, priority
  `required`, `depends = hobbyos-base, libc6 (>= 2.31)`) packages the same
  `/CP/WINE` tree + wrappers as `hobbyos-wine_11.0-1_amd64.deb`.
  `hobbyos-wine` is appended to `PKG_INSTALLED` for `ARCH=intel` in the
  Makefile, so it is seeded into every x86_64 image's dpkg database and
  `apt update && apt upgrade` updates it in place.  Publish with the normal
  `tools/pkg/repo.py` + `tools/pkg/deploy_repo.sh` flow (add the new `.deb`
  to the signed archive).
- **ARM64:** the runtime is x86_64 Linux-ABI only; `stage-wine-rootfs.sh`
  prints a skip notice on `ARCH=arm` so ARM64 rootfs/unit builds stay green.

## Updating

1. Rebuild with `bash tools/wine/build-wine-default.sh` (or stage a newer
   pinned Wine build).
2. Repack: `bash tools/wine/update-runtime.sh /path/to/wine-cp2/stage/CP/WINE 11.0`
   (updates `third_party/wine/hobbyos-wine-<ver>-amd64.tar.xz` + `SHA256SUMS`).
3. Bump `version` in `tools/pkg/pkgs/hobbyos-wine.toml` and rebuild
   `disk.img` / `usb-image`; then rebuild and deploy the apt archive.

## Smoke test

On a booted image:

```sh
/CP/WINE/bin/wine --version          # wine-11.0
wine cmd /c echo HELLO               # first run creates $WINEPREFIX (default ~/.wine)
WINEDEBUG=-all winecfg               # X11 UI (needs the session DISPLAY)
```

Seeded prefixes for games/Windows applications live in writable home storage
(or a per-game prefix directory); `/CP/WINE` itself is read-only system
content and is replaced only by package upgrades.
