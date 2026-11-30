#!/usr/bin/env bash
# src/user/hbrdp/build_deps.sh — Build static libx264, mbedtls-3.6.7, libjpeg-turbo-3.1.0
# against HobbyOS glibc 2.31 sysroot for hbrdpd.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"

SYSROOT="${SYSROOT:-$HOME/cp/vk2-build/sysroot-glibc231}"
[ -d "$SYSROOT" ] || SYSROOT="$HOME/cp/vk-build/sysroot-glibc231"
DEPS_PREFIX="${DEPS_PREFIX:-/tmp/hbrdp-deps-prefix}"
BUILD_TMP="${BUILD_TMP:-/tmp/hbrdp-deps-build}"
JOBS="${JOBS:-16}"

[ -d "$SYSROOT/usr/include" ] || { echo "ERROR: sysroot-glibc231 not found ($SYSROOT)" >&2; exit 2; }
mkdir -p "$DEPS_PREFIX" "$BUILD_TMP"

if ! command -v nasm >/dev/null 2>&1; then
  if [ -x /tmp/hbrdp-tools/root/usr/bin/nasm ]; then
    export PATH="/tmp/hbrdp-tools/root/usr/bin:$PATH"
  else
    echo "ERROR: nasm is required for libx264 and libjpeg-turbo SIMD" >&2
    exit 2
  fi
fi

# 1. libx264.a
if [ ! -f "$DEPS_PREFIX/lib/libx264.a" ]; then
  X264_SRC="${X264_SRC:-$BUILD_TMP/x264}"
  if [ ! -d "$X264_SRC" ]; then
    git clone --depth 1 https://github.com/mirror/x264.git "$X264_SRC"
  fi
  (
    cd "$X264_SRC"
    CC=clang CFLAGS="--sysroot=$SYSROOT -O3 -fPIC" LDFLAGS="--sysroot=$SYSROOT -fuse-ld=lld" \
      ./configure --prefix="$DEPS_PREFIX" --host=x86_64-linux-gnu --enable-static --enable-pic \
      --disable-cli --disable-opencl --disable-avs --disable-swscale --disable-lavf \
      --disable-ffms --disable-gpac --disable-lsmash --bit-depth=8 --chroma-format=420
    make -j"$JOBS"
    make install
  )
fi

# 2. mbedtls-3.6.7 (pinned tarball in third_party/)
if [ ! -f "$DEPS_PREFIX/lib/libmbedtls.a" ]; then
  (cd "$ROOT/third_party" && sha256sum -c mbedtls-3.6.7.tar.bz2.sums)
  rm -rf "$BUILD_TMP/mbedtls-3.6.7"
  tar -xjf "$ROOT/third_party/mbedtls-3.6.7.tar.bz2" -C "$BUILD_TMP"
  make -C "$BUILD_TMP/mbedtls-3.6.7" -j"$JOBS" lib CC="clang --sysroot=$SYSROOT -O2 -fPIC"
  mkdir -p "$DEPS_PREFIX/include" "$DEPS_PREFIX/lib"
  cp -r "$BUILD_TMP/mbedtls-3.6.7/include/mbedtls" "$BUILD_TMP/mbedtls-3.6.7/include/psa" "$DEPS_PREFIX/include/"
  cp "$BUILD_TMP/mbedtls-3.6.7/library"/libmbed*.a "$DEPS_PREFIX/lib/"
fi

# 3. libjpeg-turbo-3.1.0 (pinned tarball in third_party/)
if [ ! -f "$DEPS_PREFIX/lib/libturbojpeg.a" ]; then
  rm -rf "$BUILD_TMP/libjpeg-turbo-3.1.0" "$BUILD_TMP/lj-build"
  mkdir -p "$BUILD_TMP/libjpeg-turbo-3.1.0"
  tar -xzf "$ROOT/third_party/libjpeg-turbo-3.1.0/libjpeg-turbo-3.1.0.tar.gz" \
    -C "$BUILD_TMP/libjpeg-turbo-3.1.0" --strip-components=1
  cmake -S "$BUILD_TMP/libjpeg-turbo-3.1.0" -B "$BUILD_TMP/lj-build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$DEPS_PREFIX" \
    -DCMAKE_C_COMPILER=clang \
    -DCMAKE_SYSROOT="$SYSROOT" \
    -DCMAKE_C_FLAGS="-O3 -fPIC -mavx2" \
    -DENABLE_SHARED=OFF -DENABLE_STATIC=ON \
    -DWITH_SIMD=ON -DWITH_TURBOJPEG=ON \
    -DWITH_12BIT=OFF -DWITH_FUZZ=OFF -DWITH_JAVA=OFF \
    -DCMAKE_ASM_NASM_COMPILER="$(command -v nasm)"
  cmake --build "$BUILD_TMP/lj-build" -j"$JOBS"
  cmake --install "$BUILD_TMP/lj-build"
fi

echo "[hbrdp] dependencies ready in $DEPS_PREFIX"
