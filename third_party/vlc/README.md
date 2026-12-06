# VLC 3.0.21 on HobbyOS

Static-only VLC port. HobbyOS has no `dlopen`, so `build.sh` links a small
module bank directly into `bin/vlc` through `static_modules.c`:

| Role | Modules |
|---|---|
| demux | filesystem, wav, avi, araw, rawvideo, avformat |
| decode | rawvideo, avcodec |
| audio | afile, dummy |
| video | yuv, xcb_x11, xcb_window, i420_rgb, i420_yuy2, yuy2_i420 |
| interface | ncurses, dummy |
| misc | file logger |

`avformat`/`avcodec` come from the `third_party/ffmpeg` closure; it supplies
H.264/HEVC/MPEG-4/AAC/MP3 and the MP4/MKV/AVI/FLV/TS demuxers.

## Build

```sh
bash third_party/x11/build.sh --arch arm --stage curses
bash third_party/ffmpeg/build.sh --arch arm -j8
bash third_party/vlc/build.sh --arch arm -j8
```

`third_party/vlc/build.sh` builds the FFmpeg closure automatically if it is
missing. The final command writes `third_party/vlc/build/arm/VLC.BIN`. `make
ARCH=arm DESKTOP=icewm disk.img` depends on `obj/arm/vlc.bin`, which copies
that binary and stages it as `/VLC.BIN`.

The X11 prefix must already contain `libxcb-shm` (`xcb-shm.pc`); the normal
`third_party/x11` clientlibs stage enables it.

## Port patches

`patches/vlc/0001-hobbyos.patch` contains the source changes:

- allow a static-only build (VLC 3.0.21's configure otherwise aborts);
- `HOBBYOS_NO_OVERRIDE` stubs in `bin/override.c` (no `dlsym` on HobbyOS);
- ANSI prototypes in `compat/tfind.c` (the fallback used when `search.h` is
  absent is K&R C, which modern clang rejects);
- use `fopen()` rather than `vlc_open()` + `fdopen()` for file sinks;
- handle the missing `pipe2` in `vlc_cloexec`;
- use the vout window's XID directly and force `visible` (the HobbyOS X server
  does not send `VisibilityNotify`);
- call `video_format_FixRgb(&fmt_pic)` after taking masks from the X visual
  (without it the RGB shifts stay at zero and video comes out blue-only);
- skip the decoder/vout join in `End()` and stop the input loop at EOF; the
  static build otherwise waits forever during teardown.

## Controls

There is no Qt GUI in this port. The ncurses interface provides the control
surface and runs inside HBHOST's terminal window:

```text
HBHOST.BIN VLC.BIN -I ncurses --no-video --aout=dummy
```

Without media it shows `Source: <no current item>`, the playlist, and
`[ h for help ]`; pressing `h` opens the keyboard-control help overlay.

## Known limitations

- The input teardown is intentionally short-circuited on HobbyOS. Playback
  exits with status 0, but the `afile` sink does not get its WAV header sizes
  finalized; the PCM payload is correct.
- No graphical (Qt) playback buttons; use the ncurses interface.
- Audio is validated through `--aout=file`; there is no ARM audio device in the
  test VM.
