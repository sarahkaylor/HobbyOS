#!/usr/bin/env bash
# third_party/parole/build.sh -- build Parole 4.18.1 as a static HobbyOS app.
#
#   bash third_party/parole/build.sh --arch arm|intel [-j N] [--force]
#
# Parole is the GTK3 media player (the same UI/controls as Xfce).  HobbyOS has
# no Xfce stack, no D-Bus session bus and no dlopen, so this recipe supplies:
#   * compat/include + compat/xfce-compat.c  -- libxfce4util/libxfce4ui/xfconf
#   * patches/parole/0001-hobbyos.patch      -- GtkBuilder signal resolver,
#                                               file filter, screensaver, and
#                                               the GStreamer static registry
#   * a static GStreamer closure from third_party/gstreamer
# The result is a flat PAROLE.BIN, like the other HobbyOS programs.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
PAROLE_DIR="$ROOT/third_party/parole"
ARCH=""
JOBS="${JOBS:-8}"
FORCE=0
while [ $# -gt 0 ]; do
  case "$1" in
    --arch) ARCH="$2"; shift 2;;
    -j) JOBS="$2"; shift 2;;
    -j*) JOBS="${1#-j}"; shift;;
    --force) FORCE=1; shift;;
    -h|--help) sed -n '2,17p' "$0"; exit 0;;
    *) echo "parole/build.sh: unknown argument $1" >&2; exit 2;;
  esac
done
case "$ARCH" in arm|intel) ;; *) echo "parole/build.sh: --arch arm|intel required" >&2; exit 2;; esac

BUILD="$PAROLE_DIR/build/$ARCH"
SRC="$BUILD/src/parole-4.18.1"
PREFIX="$BUILD/prefix"
X11_PREFIX="$ROOT/third_party/x11/build/$ARCH/prefix"
GST_PREFIX="$ROOT/third_party/gstreamer/build/$ARCH/prefix"
FFMPEG_PREFIX="$ROOT/third_party/ffmpeg/build/$ARCH/prefix"
TARBALL="$PAROLE_DIR/dl/parole-4.18.1.tar.bz2"

[ -f "$TARBALL" ] || { echo "missing $TARBALL" >&2; exit 1; }
[ -f "$X11_PREFIX/lib/pkgconfig/gtk+-3.0.pc" ] || {
  echo "missing X11 prefix at $X11_PREFIX; run third_party/x11/build.sh first" >&2; exit 1; }
if [ ! -f "$GST_PREFIX/lib/libgstreamer-1.0.a" ]; then
  echo "[parole:$ARCH] building GStreamer closure first"
  bash "$ROOT/third_party/gstreamer/build.sh" --arch "$ARCH" -j "$JOBS"
fi

if [ -f "$BUILD/PAROLE.BIN" ] && [ "$FORCE" = 0 ]; then
  echo "[parole:$ARCH] up to date: $BUILD/PAROLE.BIN"
  exit 0
fi

mkdir -p "$BUILD" "$BUILD/logs" "$SRC" "$PREFIX" "$BUILD/lib" "$BUILD/pkgconfig"

# shellcheck source=../x11/cross/env.sh
. "$ROOT/third_party/x11/cross/env.sh" "$ARCH" "$X11_PREFIX" "$BUILD/tools"
export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:$PATH"
export PKG_CONFIG=/opt/homebrew/bin/pkg-config
export PKG_CONFIG_PATH=
export PKG_CONFIG_SYSROOT_DIR=
export PKG_CONFIG_LIBDIR="$BUILD/pkgconfig:$GST_PREFIX/lib/pkgconfig:$FFMPEG_PREFIX/lib/pkgconfig:$X11_PREFIX/lib/pkgconfig:$X11_PREFIX/share/pkgconfig"
export CFLAGS="$CFLAGS -O2 -g -DHOBBYOS -DHOBBYOS_NO_DBUS"
export CPPFLAGS="$CPPFLAGS -DHOBBYOS -DHOBBYOS_NO_DBUS -I$PAROLE_DIR/compat/include"
export LDFLAGS="$LDFLAGS -L$BUILD/lib -L$GST_PREFIX/lib -L$FFMPEG_PREFIX/lib"

# intltool is a build-time translation helper; Parole's UI is already compiled
# into the tarball, and translations are disabled.  Provide the handful of
# version probes configure wants without requiring the host package.
mkdir -p "$BUILD/tools/bin"
for n in intltool-update intltool-merge intltool-extract; do
  cat > "$BUILD/tools/bin/$n" <<EOF
#!/bin/sh
if [ "\$1" = "--version" ]; then echo "$n (intltool) 0.51.0"; exit 0; fi
exit 0
EOF
  chmod +x "$BUILD/tools/bin/$n"
done
export PATH="$BUILD/tools/bin:$PATH"

# Xfce compatibility shim.  Header shims live in the repo (compat/include);
# the implementation is linked into the app like any other static library.
echo "[parole:$ARCH] building Xfce compatibility shim"
XFCE_CFLAGS="$("$PKG_CONFIG" --cflags gtk+-3.0)"
"$CC" $CFLAGS $CPPFLAGS $XFCE_CFLAGS -I"$PAROLE_DIR/compat/include" \
  -c "$PAROLE_DIR/compat/xfce-compat.c" -o "$BUILD/xfce-compat.o"
llvm-ar rcs "$BUILD/lib/libxfce-compat.a" "$BUILD/xfce-compat.o"

cat > "$BUILD/pkgconfig/libxfce4util-1.0.pc" <<EOF
prefix=$BUILD
libdir=\${prefix}/lib
includedir=$PAROLE_DIR/compat/include
Name: libxfce4util
Description: HobbyOS Xfce utility shim
Version: 4.18.1
Requires: glib-2.0
Libs: -L\${libdir} -lxfce-compat
Cflags: -I\${includedir}
EOF
cat > "$BUILD/pkgconfig/libxfce4ui-2.pc" <<EOF
prefix=$BUILD
libdir=\${prefix}/lib
includedir=$PAROLE_DIR/compat/include
Name: libxfce4ui
Description: HobbyOS Xfce UI shim
Version: 4.18.1
Requires: gtk+-3.0 libxfce4util-1.0
Libs: -L\${libdir} -lxfce-compat
Cflags: -I\${includedir}
EOF
cat > "$BUILD/pkgconfig/libxfconf-0.pc" <<EOF
prefix=$BUILD
libdir=\${prefix}/lib
includedir=$PAROLE_DIR/compat/include
Name: libxfconf
Description: HobbyOS in-memory xfconf shim
Version: 4.18.1
Requires: glib-2.0
Libs: -L\${libdir} -lxfce-compat
Cflags: -I\${includedir}
EOF
cat > "$BUILD/pkgconfig/dbus-1.pc" <<EOF
prefix=$BUILD
Name: dbus
Description: HobbyOS no-op D-Bus headers
Version: 1.14.0
Cflags: -I$PAROLE_DIR/compat/include
Libs:
EOF
cat > "$BUILD/pkgconfig/dbus-glib-1.pc" <<EOF
prefix=$BUILD
Name: dbus-glib
Description: HobbyOS no-op dbus-glib shim
Version: 0.112
Requires: glib-2.0 dbus-1
Cflags: -I$PAROLE_DIR/compat/include
Libs:
EOF

echo "[parole:$ARCH] extracting"
rm -rf "$SRC"
mkdir -p "$SRC"
tar xf "$TARBALL" -C "$SRC" --strip-components=1
(
  cd "$SRC"
  patch -p1 < "$PAROLE_DIR/patches/parole/0001-hobbyos.patch"
) >"$BUILD/logs/patch.log" 2>&1

echo "[parole:$ARCH] configure"
(
  cd "$SRC"
  ./configure --host="$HB_TRIPLE" --build=aarch64-apple-darwin \
    --prefix="$PREFIX" \
    --disable-maintainer-mode --disable-gtk-doc --disable-debug --disable-nls \
    --disable-notify-plugin --disable-tray-plugin --disable-mpris2-plugin \
    --disable-wayland --disable-taglib --enable-x11
) >"$BUILD/logs/configure.log" 2>&1 || {
  echo "[parole:$ARCH] configure failed; tail of log:" >&2
  tail -80 "$BUILD/logs/configure.log" >&2
  exit 1
}

# Add the two HobbyOS-only translation units and the static GStreamer closure
# to the automake-generated Makefile.  (Parole's .am is not regenerated by the
# release tarball, so doing this here keeps the recipe self-contained.)
echo "[parole:$ARCH] wiring Parole's static GStreamer closure"
python3 - "$SRC" "$BUILD" "$GST_PREFIX" "$FFMPEG_PREFIX" <<'PY'
import sys
src, build, gst, ffmpeg = sys.argv[1:5]
p = src + "/src/Makefile"
s = open(p).read()

s = s.replace(
    "parole-plugin-player.$(OBJEXT) $(am__objects_2)",
    "parole-plugin-player.$(OBJEXT) parole-static-gst.$(OBJEXT) "
    "parole-builder-connect.$(OBJEXT) $(am__objects_2)", 1)
s = s.replace(
    "parole-button.h parole-plugin-player.c parole-plugin-player.h \\\n\t$(am__append_3)",
    "parole-button.h parole-plugin-player.c parole-plugin-player.h \\\n\t"
    "parole-static-gst.c parole-builder-connect.c \\\n\t$(am__append_3)", 1)

start = s.index("parole_LDADD = ")
end = s.index("\n", s.index("$(am__append_4)", start))
old = s[start:end]
plugins = " ".join("%s/lib/gstreamer-1.0/libgst%s.a" % (gst, n) for n in (
    "coreelements", "app", "playback", "typefindfunctions", "ximagesink",
    "videoconvertscale", "audioresample", "audioconvert", "volume", "isomp4",
    "avi", "wavparse", "autodetect", "audioparsers", "libav", "deinterlace"))
libs = (
    " -L%s/lib -L%s/lib "
    "-lgstbase-1.0 -lgstvideo-1.0 -lgstaudio-1.0 -lgstpbutils-1.0 "
    "-lgsttag-1.0 -lgstriff-1.0 -lgstrtp-1.0 -lgstrtsp-1.0 -lgstsdp-1.0 "
    "-lgstnet-1.0 -lgstapp-1.0 -lgstcontroller-1.0 -lgstfft-1.0 "
    "%s "
    "-lavfilter -lavcodec -lavformat -lavutil -lswscale -lswresample "
    "-L%s/lib -lX11 -lXext -lXi -lXfixes -lXcursor -lXrandr -lXcomposite "
    "-lXdamage -lXrender -lexpat -lepoxy "
    "-lxcb-shm -lxcb-composite -lxcb-xfixes -lxcb-shape -lxcb-randr "
    "-lxcb-render -lxcb -lXau " % (gst, ffmpeg, plugins, build)
)
new = "parole_LDADD = -Wl,--start-group " + old[len("parole_LDADD = "):] + libs + "-Wl,--end-group"
s = s[:start] + new + s[end:]
s = s.replace("parole_LDFLAGS = -export-dynamic",
              "parole_LDFLAGS = -export-dynamic -Wl,--allow-multiple-definition", 1)
open(p, "w").write(s)
PY

echo "[parole:$ARCH] make"
if ! make -C "$SRC" -j"$JOBS" >"$BUILD/logs/make.log" 2>&1; then
  echo "[parole:$ARCH] make failed; tail of log:" >&2
  tail -80 "$BUILD/logs/make.log" >&2
  exit 1
fi

llvm-objcopy -O binary "$SRC/src/parole" "$BUILD/PAROLE.BIN"
ls -lh "$BUILD/PAROLE.BIN"
echo "[parole:$ARCH] done"
