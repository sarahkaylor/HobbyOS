# HobbyOS app installer scripts and IceWM launchers

Staged into the Linux-ABI rootfs at `/usr/local/bin/` by the Makefile
(`disk.img`), `tools/mkusb.py` (USB installer image) and the Debian 13 rootfs
builders, and exposed in the IceWM Start menu by
`src/user/x11sess/gen-icewm-menu.sh`:

| file | purpose | IceWM Start menu entry |
|---|---|---|
| `hobbyos-install-chrome` | downloads the official Google Chrome `.deb` and installs it with `apt-get` (amd64/arm64) | `Install Google Chrome` |
| `hobbyos-install-steam` | enables i386 multiarch, downloads Valve's `steam.deb`, installs it + 32-bit runtime libs (x86_64) | `Install Steam` |
| `hobbyos-launch-chrome` | launches Chrome as uid=1000 `hobby` (runs the installer if Chrome is not installed) | `Google Chrome` |
| `hobbyos-launch-steam` | launches Steam as uid=1000 `hobby` (runs the installer if Steam is not installed) | `Steam` |

The installers open an `xterm` window when launched from the Start menu (no
tty) and log to `/var/log/hobbyos-install-{chrome,steam}.log`.
