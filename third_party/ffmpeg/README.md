# FFmpeg 6.1.2 closure for HobbyOS

A deliberately small, static FFmpeg build that supplies VLC's `avcodec` and
`avformat` modules. No ffmpeg/ffprobe executables, network protocols,
encoders, muxers or devices are built.

## Enabled closure

| Library | Purpose |
|---|---|
| `libavcodec` | H.264, HEVC, MPEG-4, H.263, MSMPEG4v3, rawvideo, PCM, AAC, MP3, AC-3/E-AC-3, FLAC, Vorbis, Opus |
| `libavformat` | MOV/MP4, Matroska, AVI, FLV, MPEG-TS, WAV, rawvideo |
| `libavutil` | Shared FFmpeg runtime |
| `libswscale` / `libswresample` | Pixel/audio conversion support |

## Build

```sh
bash third_party/ffmpeg/build.sh --arch arm -j8
```

Outputs `third_party/ffmpeg/build/arm/prefix/lib/libav*.a`, headers, and
pkg-config files. VLC's build script invokes this automatically when the
closure is missing.

The only source patch is `libavformat/utils.c` including `<unistd.h>`, because
HobbyOS declares `mkdir()` in `unistd.h` rather than `sys/stat.h`. The libc
also gained real `cbrtf`, `lrintf`, `llrintf`, `erf`, and `erff` symbols so
FFmpeg's configure tests can use the implementations instead of emitting
conflicting static fallbacks.

## Validation

The repo-built VLC links this closure and reports:

```text
using demux module "avformat"
using video decoder module "avcodec"
Received first picture
```

A 20 s H.264 MP4 plays through the XCB vout under IceWM, and the input reaches
EOF with a clean status-0 exit. See `docs/evidence/vlc/h264-mp4.png`.
