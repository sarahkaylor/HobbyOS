#!/usr/bin/env bash
# third_party/ffmpeg/build.sh -- cross-build a small static FFmpeg for HobbyOS.
#
#   bash third_party/ffmpeg/build.sh --arch arm|intel [-j N] [--force]
#
# The closure is intentionally codec/demuxer-only: VLC's avcodec and avformat
# modules need libavcodec/libavformat/libavutil/libswscale/libswresample, but
# no ffmpeg/ffprobe programs, network protocols, encoders or devices.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
FF_DIR="$ROOT/third_party/ffmpeg"
ARCH=""
JOBS="${JOBS:-8}"
FORCE=0
while [ $# -gt 0 ]; do
  case "$1" in
    --arch) ARCH="$2"; shift 2;;
    -j) JOBS="$2"; shift 2;;
    -j*) JOBS="${1#-j}"; shift;;
    --force) FORCE=1; shift;;
    -h|--help) sed -n '2,8p' "$0"; exit 0;;
    *) echo "ffmpeg/build.sh: unknown argument $1" >&2; exit 2;;
  esac
done
case "$ARCH" in arm|intel) ;; *) echo "ffmpeg/build.sh: --arch arm|intel required" >&2; exit 2;; esac

BUILD="$FF_DIR/build/$ARCH"
SRC="$BUILD/src/ffmpeg-6.1.2"
PREFIX="$BUILD/prefix"
TARBALL="$FF_DIR/dl/ffmpeg-6.1.2.tar.xz"

[ -f "$TARBALL" ] || { echo "missing $TARBALL" >&2; exit 1; }
if [ -f "$PREFIX/lib/libavcodec.a" ] && [ "$FORCE" = 0 ]; then
  echo "[ffmpeg:$ARCH] up to date: $PREFIX"
  exit 0
fi

mkdir -p "$BUILD" "$BUILD/logs"
# shellcheck source=../x11/cross/env.sh
. "$ROOT/third_party/x11/cross/env.sh" "$ARCH" "$PREFIX" "$BUILD/tools"
export PATH=/opt/homebrew/opt/llvm/bin:$PATH

echo "[ffmpeg:$ARCH] extracting"
rm -rf "$SRC" "$PREFIX"
mkdir -p "$SRC"
tar xf "$TARBALL" -C "$SRC" --strip-components=1
(
  cd "$SRC"
  patch -p1 < "$FF_DIR/patches/ffmpeg/0001-hobbyos.patch"
) >"$BUILD/logs/patch.log" 2>&1

echo "[ffmpeg:$ARCH] configure"
(
  cd "$SRC"
  ./configure --prefix="$PREFIX" \
    --target-os=none --arch=aarch64 --cpu=cortex-a53 --enable-cross-compile \
    --cc="$CC" --cxx="$CXX" --ar=llvm-ar --ranlib=llvm-ranlib \
    --nm=llvm-nm --strip=llvm-strip \
    --disable-asm --disable-inline-asm \
    --disable-programs --disable-doc --disable-network --disable-autodetect \
    --disable-everything \
    --enable-decoder=h264,hevc,mpeg4,msmpeg4v3,h263,rawvideo,pcm_s16le,aac,mp3,ac3,eac3,flac,vorbis,opus \
    --enable-demuxer=mov,matroska,avi,flv,mpegts,wav,rawvideo \
    --enable-parser=h264,hevc,h263,mpeg4video,aac,ac3 \
    --enable-protocol=file,pipe \
    --enable-avcodec --enable-avformat --enable-swscale --enable-swresample \
    --disable-postproc --disable-avdevice --disable-filters \
    --disable-encoders --disable-muxers --disable-devices \
    --disable-zlib --disable-bzlib --disable-lzma --disable-iconv \
    --disable-sdl2 --disable-xlib --disable-securetransport \
    --disable-videotoolbox --disable-audiotoolbox
) >"$BUILD/logs/configure.log" 2>&1

echo "[ffmpeg:$ARCH] make"
if ! make -C "$SRC" -j"$JOBS" >"$BUILD/logs/make.log" 2>&1; then
  echo "[ffmpeg:$ARCH] make failed; tail of log:" >&2
  tail -60 "$BUILD/logs/make.log" >&2
  exit 1
fi
if ! make -C "$SRC" install >"$BUILD/logs/install.log" 2>&1; then
  echo "[ffmpeg:$ARCH] install failed; tail of log:" >&2
  tail -40 "$BUILD/logs/install.log" >&2
  exit 1
fi

ls -lh "$PREFIX/lib/libavcodec.a" "$PREFIX/lib/libavformat.a" "$PREFIX/lib/libavutil.a"
echo "[ffmpeg:$ARCH] done"
