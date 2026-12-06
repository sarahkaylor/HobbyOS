# Parole 4.18.1 for HobbyOS

Parole is the Xfce GTK3 media player.  This directory ports it as a normal
HobbyOS userland program: the binary is built by `build.sh`, linked statically
against the X11/GTK stack and the GStreamer/FFmpeg closure, and staged by the
top-level `Makefile` as `/PAROLE.BIN`.

## Layout

| Path | Contents |
|---|---|
| `dl/parole-4.18.1.tar.bz2` | upstream release |
| `patches/parole/0001-hobbyos.patch` | no-D-Bus stubs, GtkBuilder signal resolver, file-filter fallback, screensaver guard, static GStreamer table |
| `compat/include/` | `libxfce4util`, `libxfce4ui`, `xfconf`, `dbus-glib` header shims |
| `compat/xfce-compat.c` | XfceRc, resource paths, signal helper, XfceSMClient and in-memory xfconf channel |
| `build.sh` | cross build; emits `build/<arch>/PAROLE.BIN` |

## Build

```sh
bash third_party/parole/build.sh --arch arm -j 8
# or, as part of the OS image:
make ARCH=arm DESKTOP=icewm disk.img
```

The build script builds FFmpeg/GStreamer first if their prefixes are missing,
generates the temporary `.pc` files for the Xfce shims, configures Parole with
`--disable-notify-plugin --disable-tray-plugin --disable-mpris2-plugin
--disable-wayland --disable-taglib --enable-x11`, then wires the static
GStreamer plugin archives into the automake-generated `src/Makefile`.

## Runtime wiring

* `src/parole-static-gst.c` defines `gst_init_static_plugins()` and registers
  coreelements, playback/playbin, typefind, ximagesink, videoconvertscale,
  audio converters/volume, isomp4, avi, wavparse, autodetect, audioparsers,
  libav and deinterlace.
* `src/parole-builder-connect.c` resolves GtkBuilder `<signal>` handlers from a
  compile-time table instead of `g_module_symbol()`, which is unavailable on
  HobbyOS.
* `src/dbus/parole-dbus.*` and `compat/include/dbus/*` make the single-instance
  calls no-ops; Parole runs as a direct GTK process.
* `src/misc/parole-filters.c` accepts regular media files without GIO
  content-type sniffing (HobbyOS has no MIME database).

## Evidence

See `docs/evidence/parole/README.md` for the idle controls screenshot and the
H.264 playback screenshot (in-frame timecode `00:00:09.500`).
