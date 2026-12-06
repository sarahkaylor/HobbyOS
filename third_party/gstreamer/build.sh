#!/usr/bin/env bash
# third_party/gstreamer/build.sh -- static GStreamer 1.24.10 for HobbyOS.
#
#   bash third_party/gstreamer/build.sh --arch arm|intel [-j N] [--force]
#
# Builds the four packages Parole needs from GStreamer:
#   gstreamer-1.24.10       core, static-full (gst_init_static_plugins)
#   gst-plugins-base        typefind, playback, videoconvert, ximagesink
#   gst-plugins-good        isomp4, avi, wavparse, deinterlace, autodetect
#   gst-libav               libav decoder/encoder bridge over the FFmpeg closure
#
# Everything is static.  There is no plugin .so, no gst-plugin-scanner and no
# dlopen: Parole registers the archives it links through
# src/parole-static-gst.c (see third_party/parole).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
GST_DIR="$ROOT/third_party/gstreamer"
ARCH=""
JOBS="${JOBS:-8}"
FORCE=0
while [ $# -gt 0 ]; do
  case "$1" in
    --arch) ARCH="$2"; shift 2;;
    -j) JOBS="$2"; shift 2;;
    -j*) JOBS="${1#-j}"; shift;;
    --force) FORCE=1; shift;;
    -h|--help) sed -n '2,16p' "$0"; exit 0;;
    *) echo "gstreamer/build.sh: unknown argument $1" >&2; exit 2;;
  esac
done
case "$ARCH" in arm|intel) ;; *) echo "gstreamer/build.sh: --arch arm|intel required" >&2; exit 2;; esac

BUILD="$GST_DIR/build/$ARCH"
SRC="$BUILD/src"
PREFIX="$BUILD/prefix"
X11_PREFIX="$ROOT/third_party/x11/build/$ARCH/prefix"
FFMPEG_PREFIX="$ROOT/third_party/ffmpeg/build/$ARCH/prefix"
CORE_TAR="$GST_DIR/dl/gstreamer-1.24.10.tar.xz"
BASE_TAR="$GST_DIR/dl/gst-plugins-base-1.24.10.tar.xz"
GOOD_TAR="$GST_DIR/dl/gst-plugins-good-1.24.10.tar.xz"
LIBAV_TAR="$GST_DIR/dl/gst-libav-1.24.10.tar.xz"

for t in "$CORE_TAR" "$BASE_TAR" "$GOOD_TAR" "$LIBAV_TAR"; do
  [ -f "$t" ] || { echo "gstreamer/build.sh: missing $t" >&2; exit 1; }
done
[ -f "$X11_PREFIX/lib/pkgconfig/glib-2.0.pc" ] || {
  echo "missing X11 prefix at $X11_PREFIX; run third_party/x11/build.sh first" >&2; exit 1; }

if [ ! -f "$FFMPEG_PREFIX/lib/libavcodec.a" ]; then
  echo "[gstreamer:$ARCH] building FFmpeg closure first"
  bash "$ROOT/third_party/ffmpeg/build.sh" --arch "$ARCH" -j "$JOBS"
fi

if [ -f "$PREFIX/lib/gstreamer-1.0/libgstdeinterlace.a" ] && [ "$FORCE" = 0 ]; then
  echo "[gstreamer:$ARCH] up to date: $PREFIX"
  exit 0
fi

mkdir -p "$BUILD" "$BUILD/logs" "$SRC" "$PREFIX"
# shellcheck source=../x11/cross/env.sh
. "$ROOT/third_party/x11/cross/env.sh" "$ARCH" "$PREFIX" "$BUILD/tools"
export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:$PATH"
export PKG_CONFIG=/opt/homebrew/bin/pkg-config
export PKG_CONFIG_PATH=
export PKG_CONFIG_SYSROOT_DIR=
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig:$PREFIX/share/pkgconfig:$FFMPEG_PREFIX/lib/pkgconfig:$X11_PREFIX/lib/pkgconfig:$X11_PREFIX/share/pkgconfig"

CROSS="$BUILD/meson-cross.ini"
cat > "$CROSS" <<EOF
[binaries]
c = '$BUILD/tools/hobbyos-cc'
cpp = '$BUILD/tools/hobbyos-c++'
pkg-config = '/opt/homebrew/bin/pkg-config'
[built-in options]
c_args = ['-O2','-g','-DHOBBYOS','-fno-common','-Wno-error']
c_link_args = ['-L$X11_PREFIX/lib','-L$FFMPEG_PREFIX/lib','-L$PREFIX/lib']
[host_machine]
system = 'hobbyos'
cpu_family = 'aarch64'
cpu = 'cortex-a53'
endian = 'little'
[properties]
needs_exe_wrapper = true
EOF

build_pkg() { # build_pkg <name> <tarball> <meson-opts...>
  local name="$1" tar="$2"; shift 2
  local src="$SRC/$name" bdir="$BUILD/$name"
  if [ -d "$bdir" ] && [ "$FORCE" = 0 ] && [ -f "$bdir/build.ninja" ]; then
    :
  else
    rm -rf "$src" "$bdir"
    mkdir -p "$src"
    echo "[gstreamer:$ARCH] extracting $name"
    tar xf "$tar" -C "$src" --strip-components=1
    if [ "$name" = "gstreamer-1.24.10" ]; then
      ( cd "$src" && patch -p1 < "$GST_DIR/patches/gstreamer/0001-hobbyos.patch" ) \
        >"$BUILD/logs/$name-patch.log" 2>&1
    fi
    echo "[gstreamer:$ARCH] configuring $name"
    if ! meson setup "$bdir" "$src" \
          --cross-file "$CROSS" \
          --prefix "$PREFIX" \
          --libdir lib \
          --buildtype debugoptimized \
          "$@" >"$BUILD/logs/$name-setup.log" 2>&1; then
      echo "[gstreamer:$ARCH] $name setup failed; tail of log:" >&2
      tail -80 "$BUILD/logs/$name-setup.log" >&2
      exit 1
    fi
  fi
  echo "[gstreamer:$ARCH] building $name"
  if ! ninja -C "$bdir" -j "$JOBS" >"$BUILD/logs/$name-build.log" 2>&1; then
    echo "[gstreamer:$ARCH] $name build failed; tail of log:" >&2
    tail -80 "$BUILD/logs/$name-build.log" >&2
    exit 1
  fi
  echo "[gstreamer:$ARCH] installing $name"
  if ! meson install -C "$bdir" --no-rebuild >"$BUILD/logs/$name-install.log" 2>&1; then
    echo "[gstreamer:$ARCH] $name install failed; tail of log:" >&2
    tail -50 "$BUILD/logs/$name-install.log" >&2
    exit 1
  fi
}

# Core.  gst-parse=false removes the bison-2.3 dependency; static-full makes
# gst_init() call gst_init_static_plugins(), which Parole provides.
build_pkg gstreamer-1.24.10 "$CORE_TAR" \
  -Ddefault_library=static \
  -Dgstreamer-static-full=true \
  -Dgst_parse=false \
  -Dgst_debug=true \
  -Dregistry=true \
  -Dptp-helper=disabled \
  -Dcheck=disabled \
  -Dlibunwind=disabled \
  -Dlibdw=disabled \
  -Dcoretracers=disabled \
  -Dpoisoning=false \
  -Dmemory-alignment=malloc \
  -Dexamples=disabled \
  -Dtests=disabled \
  -Dbenchmarks=disabled \
  -Dtools=disabled \
  -Dintrospection=disabled \
  -Dnls=disabled \
  -Ddoc=disabled

# Base: the ximagesink path and the converters playbin needs.
build_pkg gst-plugins-base-1.24.10 "$BASE_TAR" \
  -Ddefault_library=static \
  -Dgl=disabled \
  -Dx11=enabled \
  -Dxvideo=disabled \
  -Dxshm=disabled \
  -Dalsa=disabled \
  -Dcdparanoia=disabled \
  -Dlibvisual=disabled \
  -Dogg=disabled \
  -Dopus=disabled \
  -Dpango=disabled \
  -Dtheora=disabled \
  -Dvorbis=disabled \
  -Dorc=disabled \
  -Dqt5=disabled \
  -Dapp=enabled \
  -Daudioconvert=enabled \
  -Daudioresample=enabled \
  -Dplayback=enabled \
  -Drawparse=enabled \
  -Dsubparse=enabled \
  -Dtypefind=enabled \
  -Dvideoconvertscale=enabled \
  -Dvolume=enabled \
  -Dexamples=disabled \
  -Dtests=disabled \
  -Dtools=disabled \
  -Dintrospection=disabled \
  -Dnls=disabled \
  -Ddoc=disabled

# Good: demuxers/parsers and deinterlace (playbin inserts it for MP4 video).
build_pkg gst-plugins-good-1.24.10 "$GOOD_TAR" \
  -Ddefault_library=static \
  -Dautodetect=enabled \
  -Davi=enabled \
  -Daudioparsers=enabled \
  -Ddeinterlace=enabled \
  -Dflv=enabled \
  -Disomp4=enabled \
  -Dmatroska=enabled \
  -Dwavparse=enabled \
  -Dudp=disabled -Drtp=disabled -Drtsp=disabled -Drtpmanager=disabled \
  -Djpeg=disabled \
  -Dpng=disabled \
  -Dgtk3=disabled \
  -Dqt5=disabled \
  -Dv4l2=disabled \
  -Dexamples=disabled \
  -Dtests=disabled \
  -Dnls=disabled \
  -Dorc=disabled \
  -Ddoc=disabled

# libav bridge; uses the same static FFmpeg closure as VLC/Parole.
build_pkg gst-libav-1.24.10 "$LIBAV_TAR" \
  -Ddefault_library=static \
  -Ddoc=disabled \
  -Dtests=disabled

ls -lh "$PREFIX/lib/gstreamer-1.0/libgstdeinterlace.a" \
       "$PREFIX/lib/gstreamer-1.0/libgstlibav.a" \
       "$PREFIX/lib/libgstreamer-1.0.a"
echo "[gstreamer:$ARCH] done"
