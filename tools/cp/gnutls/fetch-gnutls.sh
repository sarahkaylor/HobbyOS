#!/usr/bin/env bash
# tools/cp/gnutls/fetch-gnutls.sh — download + verify the pinned focal GnuTLS
# dev/lib debs and extract them into a GnuTLS prefix for
#   CP_WINE_GNUTLS=<DESTDIR> bash tools/cp/build-wine.sh configure|build|install|audit|all
#
# Why focal: the Wine build sysroot is the pinned glibc 2.31 (focal) set, so the
#   GnuTLS we link has to come from the same era (GLIBC_ symbols <= 2.31).
# What lands in DESTDIR (dpkg-deb -x of the 10 debs):
#   usr/include/gnutls/*.h                 (libgnutls28-dev, gnutls 3.6.13)
#   usr/lib/x86_64-linux-gnu/libgnutls.so  (dev symlink; configure -lgnutls)
#   usr/lib/x86_64-linux-gnu/libgnutls.so.30.27.0 + its closure
#     (nettle/hogweed/gmp, p11-kit + libffi, idn2 + unistring, tasn1)
# The build script stages libgnutls.so.30 + closure into /CP/WINE/lib and
# requires SONAME_LIBGNUTLS + HAVE_GNUTLS_CIPHER_INIT (bcrypt asymmetric keys).
#
# Usage:  bash tools/cp/gnutls/fetch-gnutls.sh [DESTDIR]
# Env:    GNUTLS_DEBS  download dir (default <DESTDIR>/../debs)
# Exit:   0 ok, 1 verification failure, 2 tooling/network error.
set -euo pipefail

DEST="${1:-$HOME/cp/e2-gnutls/root}"
DEBS="${GNUTLS_DEBS:-$DEST/../debs}"
BASE="http://archive.ubuntu.com/ubuntu/pool/main"

PINS='libgnutls28-dev_3.6.13-2ubuntu1.12_amd64.deb|g/gnutls28|cd4d367894de00dde4e6907fd02e952b65e1384898669ffdb97baba0e31bc5a5
libgnutls30_3.6.13-2ubuntu1.12_amd64.deb|g/gnutls28|af6ff8ce571a81d8aae3f55e84ff4bb777598f3a348660e53086e3ba2554d74a
libnettle7_3.5.1+really3.5.1-2_amd64.deb|n/nettle|6bdca19cb53cda650dee1c7789b298b4a7a0089693da754a8511604c80f3ca24
libhogweed5_3.5.1+really3.5.1-2_amd64.deb|n/nettle|f6d44532a0d12bf5c7046295755c4a5897f8e06c814d36acb545c50f9652f852
libgmp10_6.2.0+dfsg-4_amd64.deb|g/gmp|23096fc84d7f5baebf73e2e401349ac03fe171b6953f1ec23b6359f5447d1aa9
libp11-kit0_0.23.20-1ubuntu0.1_amd64.deb|p/p11-kit|e6c415cef9c7e829e43cac6cfea7371222005650cf4751eee22fd19710d4fa8e
libidn2-0_2.2.0-2_amd64.deb|libi/libidn2|698abe11d444c7e87c656c2083373d1e0fae04b3a64be0371adb2bb180092537
libunistring2_0.9.10-2_amd64.deb|libu/libunistring|4ccfbc1e3a1cbc42616bd4fd407e01eb1434996c8500ac2fbccb7a2e1bcb166a
libtasn1-6_4.16.0-2_amd64.deb|libt/libtasn1-6|f4d9cbcc2c915a58557ecf3ea6ffb42321c8a2f444945af57e64d9ce18744329
libffi7_3.3-4_amd64.deb|libf/libffi|4584aa8fef1bf5086168ce2f7078cd2ebd78fdc4cc0d86d958d795d4e0b0f50d'

command -v dpkg-deb >/dev/null || { echo "fetch-gnutls: missing dpkg-deb" >&2; exit 2; }
command -v curl >/dev/null || { echo "fetch-gnutls: missing curl" >&2; exit 2; }
command -v sha256sum >/dev/null || { echo "fetch-gnutls: missing sha256sum" >&2; exit 2; }
mkdir -p "$DEBS"

while IFS='|' read -r name pool sha; do
  [ -n "$name" ] || continue
  f="$DEBS/$name"
  if [ ! -f "$f" ] || [ "$(sha256sum "$f" | cut -d' ' -f1)" != "$sha" ]; then
    curl -fsS -m 120 -o "$f.part" "$BASE/$pool/$name" || { echo "fetch-gnutls: download failed: $name" >&2; exit 2; }
    got=$(sha256sum "$f.part" | cut -d' ' -f1)
    [ "$got" = "$sha" ] || { echo "fetch-gnutls: sha256 mismatch for $name: $got" >&2; exit 1; }
    mv "$f.part" "$f"
  fi
  echo "fetch-gnutls: $name ok"
done <<<"$PINS"

rm -rf "$DEST"
mkdir -p "$DEST"
while IFS='|' read -r name _ _; do
  [ -n "$name" ] || continue
  dpkg-deb -x "$DEBS/$name" "$DEST"
done <<<"$PINS"

[ -f "$DEST/usr/include/gnutls/gnutls.h" ] && [ -e "$DEST/usr/lib/x86_64-linux-gnu/libgnutls.so" ] || {
  echo "fetch-gnutls: prefix incomplete at $DEST" >&2; exit 1; }
echo "fetch-gnutls: prefix ready at $DEST"
echo "  use:  CP_WINE_GNUTLS=$DEST bash tools/cp/build-wine.sh all"
