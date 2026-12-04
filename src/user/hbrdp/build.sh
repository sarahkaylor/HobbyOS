#!/usr/bin/env bash
# src/user/hbrdp/build.sh — Build hbrdpd + hbrdp_test against HobbyOS glibc 2.31 sysroot.
#
# Links statically against libx264.a, libmbedtls.a, libmbedx509.a,
# libmbedcrypto.a, and libturbojpeg.a with AVX2 enabled.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"

SYSROOT="${SYSROOT:-$HOME/cp/vk2-build/sysroot-glibc231}"
[ -d "$SYSROOT" ] || SYSROOT="$HOME/cp/vk-build/sysroot-glibc231"
DEPS_PREFIX="${DEPS_PREFIX:-/tmp/hbrdp-deps-prefix}"
OUT_DIR="${OUT_DIR:-$HERE/out}"

[ -d "$SYSROOT/usr/include" ] || { echo "ERROR: sysroot-glibc231 not found ($SYSROOT)" >&2; exit 2; }
[ -f "$DEPS_PREFIX/lib/libx264.a" ] || { echo "ERROR: missing libx264.a in $DEPS_PREFIX" >&2; exit 2; }
[ -f "$DEPS_PREFIX/lib/libmbedtls.a" ] || { echo "ERROR: missing libmbedtls.a in $DEPS_PREFIX" >&2; exit 2; }
if ! grep -q '^#define MBEDTLS_THREADING_PTHREAD' "$DEPS_PREFIX/include/mbedtls/mbedtls_config.h" 2>/dev/null; then
  echo "ERROR: $DEPS_PREFIX/lib/libmbedtls.a was built without MBEDTLS_THREADING_PTHREAD; re-run build_deps.sh" >&2
  exit 2
fi
[ -f "$DEPS_PREFIX/lib/libturbojpeg.a" ] || { echo "ERROR: missing libturbojpeg.a in $DEPS_PREFIX" >&2; exit 2; }

mkdir -p "$OUT_DIR"

CC="${CC:-clang}"
CFLAGS=(
  --sysroot="$SYSROOT"
  -O3 -g -Wall -Wextra -Werror
  -std=gnu11
  -mavx2 -mfma -mbmi2
  -fPIE -pie
  -I"$HERE"
  -I"$DEPS_PREFIX/include"
)
LDFLAGS=(
  --sysroot="$SYSROOT"
  -fuse-ld=lld
  -pie
  -Wl,--disable-new-dtags,-rpath,/CP/X11/lib:/CP/VK/lib:/LIB64
  -Wl,--dynamic-linker=/lib64/ld-linux-x86-64.so.2
)
LIBS=(
  "$DEPS_PREFIX/lib/libx264.a"
  "$DEPS_PREFIX/lib/libturbojpeg.a"
  "$DEPS_PREFIX/lib/libmbedtls.a"
  "$DEPS_PREFIX/lib/libmbedx509.a"
  "$DEPS_PREFIX/lib/libmbedcrypto.a"
)

if [ -f "$DEPS_PREFIX/lib/libopus.a" ]; then
  CFLAGS+=(-DHBRDP_HAVE_OPUS=1)
  LIBS+=("$DEPS_PREFIX/lib/libopus.a")
fi
LIBS+=(-lpthread -lm -ldl)

SRCS=(
  "$HERE/auth.c"
  "$HERE/tls_prov.c"
  "$HERE/tls.c"
  "$HERE/dirty_rect.c"
  "$HERE/x11_bridge.c"
  "$HERE/enc.c"
  "$HERE/capture.c"
  "$HERE/audio.c"
  "$HERE/http_ws.c"
)

"$CC" "${CFLAGS[@]}" "${LDFLAGS[@]}" \
  "${SRCS[@]}" "$HERE/main.c" "${LIBS[@]}" -o "$OUT_DIR/hbrdpd"

"$CC" "${CFLAGS[@]}" "${LDFLAGS[@]}" \
  "${SRCS[@]}" "$HERE/hbrdp_test.c" \
  "${LIBS[@]}" -o "$OUT_DIR/hbrdp_test"

llvm-strip --strip-debug "$OUT_DIR/hbrdpd" 2>/dev/null || true
echo "[hbrdp] built $OUT_DIR/hbrdpd ($(stat -c%s "$OUT_DIR/hbrdpd" 2>/dev/null || stat -f%z "$OUT_DIR/hbrdpd") bytes)"
echo "[hbrdp] built $OUT_DIR/hbrdp_test"
