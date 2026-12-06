#!/usr/bin/env bash
# third_party/vlc/build.sh -- cross-build VLC 3.0.21 for HobbyOS.
#
#   bash third_party/vlc/build.sh --arch arm|intel [-j N] [--force]
#
# Static-only build: the VLC configure script in the 3.0.21 tarball refuses to
# build without shared plugins, so patches/vlc/0001-hobbyos.patch removes that
# check and adds the small HobbyOS portability changes.  The plugin set is
# linked directly into bin/vlc through static_modules.c; no dlopen is used.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
VLC_DIR="$ROOT/third_party/vlc"
ARCH=""
JOBS="${JOBS:-8}"
FORCE=0
while [ $# -gt 0 ]; do
  case "$1" in
    --arch) ARCH="$2"; shift 2;;
    -j) JOBS="$2"; shift 2;;
    -j*) JOBS="${1#-j}"; shift;;
    --force) FORCE=1; shift;;
    -h|--help) sed -n '2,9p' "$0"; exit 0;;
    *) echo "vlc/build.sh: unknown argument $1" >&2; exit 2;;
  esac
done
case "$ARCH" in arm|intel) ;; *) echo "vlc/build.sh: --arch arm|intel required" >&2; exit 2;; esac

BUILD="$VLC_DIR/build/$ARCH"
SRC="$BUILD/src/vlc-3.0.21"
PREFIX="$ROOT/third_party/x11/build/$ARCH/prefix"
FFMPEG_PREFIX="$ROOT/third_party/ffmpeg/build/$ARCH/prefix"
TARBALL="$VLC_DIR/dl/vlc-3.0.21.tar.xz"
SUMFILE="$VLC_DIR/sums/vlc-3.0.21.tar.xz.sha256"

[ -f "$TARBALL" ] || { echo "missing $TARBALL" >&2; exit 1; }
[ -f "$PREFIX/lib/pkgconfig/xcb.pc" ] || {
  echo "missing X11 prefix at $PREFIX; run third_party/x11/build.sh first" >&2; exit 1; }
if [ ! -f "$FFMPEG_PREFIX/lib/libavcodec.a" ]; then
  echo "[vlc:$ARCH] building FFmpeg closure first"
  bash "$ROOT/third_party/ffmpeg/build.sh" --arch "$ARCH" -j "$JOBS"
fi

if [ -f "$BUILD/VLC.BIN" ] && [ "$FORCE" = 0 ]; then
  echo "[vlc:$ARCH] up to date: $BUILD/VLC.BIN"
  exit 0
fi

mkdir -p "$BUILD" "$BUILD/logs"
# shellcheck source=../x11/cross/env.sh
. "$ROOT/third_party/x11/cross/env.sh" "$ARCH" "$PREFIX" "$BUILD/tools"

export CFLAGS="$CFLAGS -O2 -g -DHOBBYOS -DHOBBYOS_NO_OVERRIDE -DALLOW_RUN_AS_ROOT"
export CPPFLAGS="$CPPFLAGS -DHOBBYOS -DHOBBYOS_NO_OVERRIDE -DALLOW_RUN_AS_ROOT -I$FFMPEG_PREFIX/include"
export LDFLAGS="$LDFLAGS -L$FFMPEG_PREFIX/lib"
export NCURSES_CFLAGS="-I$PREFIX/include/ncursesw -I$PREFIX/include"
export NCURSES_LIBS="-L$PREFIX/lib -lncursesw -ltinfow"
export PKG_CONFIG="$(command -v pkg-config)"
export PKG_CONFIG_LIBDIR="$FFMPEG_PREFIX/lib/pkgconfig:$PREFIX/lib/pkgconfig:$PREFIX/share/pkgconfig"
export PKG_CONFIG_PATH=

echo "[vlc:$ARCH] extracting"
rm -rf "$SRC"
mkdir -p "$SRC"
tar xf "$TARBALL" -C "$SRC" --strip-components=1
(
  cd "$SRC"
  patch -p1 < "$VLC_DIR/patches/vlc/0001-hobbyos.patch"
) >"$BUILD/logs/patch.log" 2>&1

echo "[vlc:$ARCH] configure"
(
  cd "$SRC"
  ./configure \
    --host="$HB_TRIPLE" --build=aarch64-apple-darwin \
    --prefix="$BUILD/prefix" \
    --disable-nls --disable-qt \
    --enable-xcb --enable-ncurses --disable-xvideo \
    --disable-alsa --disable-pulse --disable-oss \
    --disable-sdl --disable-sdl-image \
    --enable-avcodec --enable-avformat \
    --disable-swscale --disable-postproc \
    --disable-live555 --disable-lua --disable-dbus --disable-libva --disable-v4l2 \
    --disable-mad --disable-vorbis --disable-ogg --disable-flac --disable-faad \
    --disable-theora --disable-speex --disable-opus --disable-x264 --disable-vpx \
    --disable-aom --disable-dav1d --disable-gnutls --disable-openssl \
    --disable-libxml2 --disable-fontconfig --disable-freetype --disable-fribidi \
    --disable-harfbuzz --disable-skins2 --disable-sout --disable-vlm \
    --disable-gl --disable-egl --disable-wayland --disable-adaptive \
    --disable-a52 --disable-dca --disable-dvbsub --disable-dvbpsi --disable-libass \
    --disable-libmpeg2 --disable-mpg123 --disable-gme --disable-sid --disable-mod \
    --disable-mpc --disable-shine --disable-chromaprint --disable-fluidsynth \
    --disable-gst-decode --disable-twolame --disable-crystalhd \
    --disable-omxil --disable-omxil-vout --disable-mmal --disable-aa \
    --disable-caca --disable-projectm --disable-goom --disable-vsxu
) >"$BUILD/logs/configure.log" 2>&1

# The adaptive demuxer drags in C++/xml and is not part of this port.  The
# --disable-adaptive switch is accepted by configure but does not remove the
# convenience archives, so drop them from the generated modules Makefile.
python3 - "$SRC" <<'PY'
import sys
src = sys.argv[1]
p = src + "/modules/Makefile"
s = open(p).read()
for token in ("libadaptive_plugin.la", "libvlc_adaptive.la"):
    s = s.replace(token, "")
open(p, "w").write(s)
PY

PREFIX_LIBS="-L$FFMPEG_PREFIX/lib -lavcodec -lavformat -lavutil -lswscale -lswresample -L$PREFIX/lib -lxcb-shm -lxcb-composite -lxcb-xfixes -lxcb-shape -lxcb-randr -lxcb-render -lxcb -lXau -lncursesw -ltinfow"
python3 - "$SRC" "$PREFIX_LIBS" <<'PY'
import re, sys
src, prefix_libs = sys.argv[1], sys.argv[2]
p = src + "/bin/Makefile"
s = open(p).read()
mods = " ".join(
    "../modules/.libs/lib%s_plugin.a" % n
    for n in (
        "filesystem", "wav", "avi", "araw", "rawvideo", "afile", "yuv",
        "idummy", "dummy", "file_logger", "avcodec", "avformat",
        "xcb_x11", "xcb_window", "ncurses", "i420_rgb", "i420_yuy2",
        "yuy2_i420",
    )
) + " ../modules/.libs/libvlc_xcb_events.a " + prefix_libs

s = s.replace("vlc_OBJECTS = $(am_vlc_OBJECTS)",
              "vlc_OBJECTS = $(am_vlc_OBJECTS) static_modules.o", 1)
s = s.replace("vlc_CPPFLAGS = ",
              "vlc_CPPFLAGS = -DHOBBYOS -DHOBBYOS_NO_OVERRIDE -DALLOW_RUN_AS_ROOT ", 1)
if "\nvlc_LDFLAGS = " in s:
    s = re.sub(r"^vlc_LDFLAGS =.*$",
               "vlc_LDFLAGS = -Wl,--allow-multiple-definition", s, count=1, flags=re.M)
else:
    s += "\nvlc_LDFLAGS = -Wl,--allow-multiple-definition\n"
s = s.replace("vlc_LDADD = ../lib/libvlc.la",
              "vlc_LDADD = ../lib/libvlc.la -Wl,--start-group " + mods + " -Wl,--end-group",
              1)
open(p, "w").write(s)
PY

echo "[vlc:$ARCH] compiling static module table"
"$CC" $CFLAGS $CPPFLAGS -I"$SRC/include" -I"$SRC" \
  -c "$VLC_DIR/static_modules.c" -o "$SRC/bin/static_modules.o"

echo "[vlc:$ARCH] make"
if ! make -C "$SRC" -j"$JOBS" >"$BUILD/logs/make.log" 2>&1; then
  echo "[vlc:$ARCH] make failed; tail of log:" >&2
  tail -60 "$BUILD/logs/make.log" >&2
  exit 1
fi
if ! make -C "$SRC/bin" vlc >"$BUILD/logs/link.log" 2>&1; then
  echo "[vlc:$ARCH] link failed; tail of log:" >&2
  tail -60 "$BUILD/logs/link.log" >&2
  exit 1
fi

"${OBJCOPY:-llvm-objcopy}" -O binary "$SRC/bin/vlc" "$BUILD/VLC.BIN"
ls -lh "$BUILD/VLC.BIN"
echo "[vlc:$ARCH] done"
