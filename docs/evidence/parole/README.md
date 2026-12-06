# Parole 4.18.1 on HobbyOS

Parole is the Xfce GTK3 media player.  This lane builds the **upstream Parole
UI** (not a lookalike) against a static GStreamer closure and runs it as a
normal HobbyOS userland program.

## Build

The app is part of the normal `disk.img` build:

```sh
make ARCH=arm DESKTOP=icewm disk.img
```

The relevant dependencies are built automatically:

```sh
bash third_party/ffmpeg/build.sh --arch arm -j 8
bash third_party/gstreamer/build.sh --arch arm -j 8
bash third_party/parole/build.sh --arch arm -j 8
```

`third_party/parole/build.sh` emits `third_party/parole/build/arm/PAROLE.BIN`;
the Makefile copies it to `obj/arm/parole.bin` and stages it as `/PAROLE.BIN`.

## Running

Autostart line used for the evidence:

```text
PAROLE.BIN -p -i /H264L.MP4
```

`-p` asks Parole to play after loading; `-i` forces a new instance because
HobbyOS has no D-Bus session bus.  The fixture is a 20 s, 320x240 H.264/AAC
MP4 generated with FFmpeg's `testsrc2` source.

## Evidence

| File | What it proves |
|---|---|
| `controls-idle.png` | The upstream Parole window, menu bar, seek bar, time 0:00 / 0:00, volume and fullscreen controls — no media loaded. |
| `h264-mp4.png` | Parole decoding `/H264L.MP4` through GStreamer `playbin` → `qtdemux` → `avdec_h264`, rendered in the embedded video area.  The in-frame test pattern timecode is **00:00:06.100**. |

Both screenshots were taken from the QEMU virtio-gpu scanout with a QMP
`screendump`, using the binary produced by the repository build recipe (not a
hand-copied lab binary).

## What was ported

* Parole, unmodified UI resources and all — `data/interfaces/parole.ui` is
  compiled into the executable.
* GStreamer 1.24.10 core, plugins-base, plugins-good and gst-libav, all
  **static**.  HobbyOS has no `dlopen`, so Parole supplies
  `gst_init_static_plugins()` in `src/parole-static-gst.c`.
* The `deinterlace` element (plugins-good) is required by `playbin` for the
  MP4 path; it is linked and registered explicitly.
* FFmpeg 6.1.2 static codec/demuxer closure for `avdec_h264`/`qtdemux`.
* Xfce compatibility shims for `libxfce4util`, `libxfce4ui` and `xfconf`
  (headers plus `compat/xfce-compat.c`), because HobbyOS ships GTK3 but not the
  Xfce desktop stack.
* A GtkBuilder signal resolver (`src/parole-builder-connect.c`) that replaces
  GModule symbol lookup; HobbyOS's GLib has no working `g_module_open(NULL)`.
* No D-Bus: `src/dbus/parole-dbus.*` are single-instance no-ops, and the
  optional notify/tray/mpris2/taglib/Wayland plugins are disabled.
* No `xdg-screensaver` child process: the screensaver inhibit paths are
  compiled out under `HOBBYOS`.

## Known limits

* Settings live in the in-memory xfconf shim for the current session; they are
  not persisted across boots.
* The GStreamer registry still emits harmless `GModule-CRITICAL` messages when
  it probes for a plugin scanner; playback does not use them.
* The still-current VLC port remains in the tree but is not part of this lane.
