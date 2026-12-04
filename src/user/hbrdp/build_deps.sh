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
# Must enable MBEDTLS_THREADING_C + MBEDTLS_THREADING_PTHREAD for concurrent
# TLS 1.3 / PSA Crypto handshakes across conn_thread_fn pthreads.
if [ ! -f "$DEPS_PREFIX/lib/libmbedtls.a" ] || \
   ! grep -q '^#define MBEDTLS_THREADING_PTHREAD' "$DEPS_PREFIX/include/mbedtls/mbedtls_config.h" 2>/dev/null; then
  (cd "$ROOT/third_party" && sha256sum -c mbedtls-3.6.7.tar.bz2.sums)
  rm -rf "$BUILD_TMP/mbedtls-3.6.7"
  tar -xjf "$ROOT/third_party/mbedtls-3.6.7.tar.bz2" -C "$BUILD_TMP"
  python3 "$BUILD_TMP/mbedtls-3.6.7/scripts/config.py" \
    -f "$BUILD_TMP/mbedtls-3.6.7/include/mbedtls/mbedtls_config.h" \
    set MBEDTLS_THREADING_C
  python3 "$BUILD_TMP/mbedtls-3.6.7/scripts/config.py" \
    -f "$BUILD_TMP/mbedtls-3.6.7/include/mbedtls/mbedtls_config.h" \
    set MBEDTLS_THREADING_PTHREAD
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

# 4. libopus-1.5.2 (static, low-delay audio streaming codec)
if [ ! -f "$DEPS_PREFIX/lib/libopus.a" ]; then
  OPUS_TAR="$BUILD_TMP/opus-1.5.2.tar.gz"
  OPUS_SHA256="65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1"
  if [ ! -f "$OPUS_TAR" ]; then
    curl -fsSL "https://downloads.xiph.org/releases/opus/opus-1.5.2.tar.gz" -o "$OPUS_TAR"
  fi
  echo "$OPUS_SHA256  $OPUS_TAR" | sha256sum -c -
  rm -rf "$BUILD_TMP/opus-1.5.2" "$BUILD_TMP/opus-build"
  tar -xzf "$OPUS_TAR" -C "$BUILD_TMP"
  cmake -S "$BUILD_TMP/opus-1.5.2" -B "$BUILD_TMP/opus-build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$DEPS_PREFIX" \
    -DCMAKE_C_COMPILER=clang \
    -DCMAKE_SYSROOT="$SYSROOT" \
    -DCMAKE_C_FLAGS="-O3 -fPIC -mavx2 -mfma" \
    -DBUILD_SHARED_LIBS=OFF \
    -DOPUS_BUILD_PROGRAMS=OFF \
    -DOPUS_BUILD_TESTING=OFF \
    -DOPUS_INSTALL_PKG_CONFIG_MODULE=OFF \
    -DOPUS_INSTALL_CMAKE_CONFIG_MODULE=OFF
  cmake --build "$BUILD_TMP/opus-build" -j"$JOBS"
  cmake --install "$BUILD_TMP/opus-build"
fi

echo "[hbrdp] dependencies ready in $DEPS_PREFIX"
