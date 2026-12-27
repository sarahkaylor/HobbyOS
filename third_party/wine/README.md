# HobbyOS default Wine runtime payload

`hobbyos-wine-11.0-amd64.tar.xz` is the pinned, prebuilt x86_64 Wine 11.0
(`hobbyos-wine` `11.0-2`) stage that ships in every HobbyOS x86_64 rootfs and
USB installer image at `/CP/WINE`, and is packaged as the `hobbyos-wine` apt
package for updates.

- Provenance: built from upstream Wine 11.0 with the tracked patches in
  `tools/cp/wine-patches/` (including `0003-ntdll-steamclient-lsteamclient-trampolines.patch`
  for Valve SteamStub / `lsteamclient` support), against the glibc 2.31
  sysroot, with the X11 (`winex11`), ALSA (`winealsa` + `libasound.so.2` +
  `share/alsa`), GnuTLS (`libgnutls.so.30` closure in `CP/WINE/lib`), ntsync
  and winevulkan drivers (`tools/wine/build-wine-default.sh` is the recipe).
- Layout inside the tarball: `CP/WINE/{bin,lib,share}` (1,022 files, ~211 MiB
  unpacked; 36 MiB xz).
- Verify: `cd third_party/wine && sha256sum -c SHA256SUMS`.
- Refresh after a Wine rebuild: `bash tools/wine/update-runtime.sh
  /path/to/stage/CP/WINE 11.0`, bump the version in
  `tools/pkg/pkgs/hobbyos-wine.toml` if the runtime changes, rebuild the
  rootfs/USB image and publish the package to the apt archive.
- Wine is LGPL-2.1-or-later; corresponding source is upstream Wine 11.0 plus
  the in-tree `tools/cp/wine-patches/` and build recipe.
