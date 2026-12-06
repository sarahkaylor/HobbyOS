# VLC 3.0.21 on HobbyOS

Static-only VLC port. HobbyOS has no `dlopen`, so `build.sh` links a small
module bank directly into `bin/vlc` through `static_modules.c`:

| Role | Modules |
|---|---|
| demux | filesystem, wav, avi, araw, rawvideo |
| decode | rawvideo |
| audio | afile, dummy |
| video | yuv, xcb_x11, xcb_window, i420_rgb, i420_yuy2, yuy2_i420 |
| interface | ncurses, dummy |
| misc | file logger |

## Build

```sh
bash third_party/x11/build.sh --arch arm --stage curses
bash third_party/vlc/build.sh --arch arm -j8
```

The second command writes `third_party/vlc/build/arm/VLC.BIN`. `make
ARCH=arm DESKTOP=icewm disk.img` depends on `obj/arm/vlc.bin`, which copies
that binary and stages it as `/VLC.BIN`.

The X11 prefix must already contain `libxcb-shm` (`xcb-shm.pc`); the normal
`third_party/x11` clientlibs stage enables it.

## Port patches

`patches/vlc/0001-hobbyos.patch` contains the source changes:

- allow a static-only build (VLC 3.0.21's configure otherwise aborts);
- `HOBBYOS_NO_OVERRIDE` stubs in `bin/override.c` (no `dlsym` on HobbyOS);
- use `fopen()` rather than `vlc_open()` + `fdopen()` for file sinks;
- handle the missing `pipe2` in `vlc_cloexec`;
- use the vout window's XID directly and force `visible` (the HobbyOS X server
  does not send `VisibilityNotify`);
- call `video_format_FixRgb(&fmt_pic)` after taking masks from the X visual
  (without it the RGB shifts stay at zero and video comes out blue-only);
- skip the decoder/vout join in `End()` and stop the input loop at EOF; the
  static build otherwise waits forever during teardown.

## Known limitations

- The input teardown is intentionally short-circuited on HobbyOS. Playback
  exits with status 0, but the `afile` sink does not get its WAV header sizes
  finalized; the PCM payload is correct.
- No libav/ffmpeg: only raw/native containers (WAV, AVI rawvideo, YUV/ARAW).
- Audio is validated through `--aout=file`; there is no ARM audio device in the
  test VM.
