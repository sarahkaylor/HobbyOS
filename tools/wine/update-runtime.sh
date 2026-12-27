#!/usr/bin/env bash
# update-runtime.sh — pack a built Wine stage into the git-tracked runtime
# tarball and refresh its checksum.  Run after tools/wine/build-wine-default.sh
# reports success (or after unpacking a newer pinned Wine build):
#
#   bash tools/wine/update-runtime.sh /path/to/wine-cp2/stage/CP/WINE 11.0
#
# The resulting third_party/wine/hobbyos-wine-<version>-amd64.tar.xz is
# verified by stage-wine-rootfs.sh on every rootfs build.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
STAGE="${1:-}"
VER="${2:-11.0}"
OUT="$ROOT/third_party/wine/hobbyos-wine-${VER}-amd64.tar.xz"
if [ -z "$STAGE" ] || [ ! -f "$STAGE/bin/wine" ]; then
  echo "usage: $0 <path-to-stage/CP/WINE> [version]" >&2
  exit 2
fi
for f in bin/wineserver lib/wine/x86_64-unix/ntdll.so share/wine/wine.inf; do
  [ -f "$STAGE/$f" ] || { echo "update-runtime: $STAGE missing $f" >&2; exit 1; }
done
mkdir -p "$ROOT/third_party/wine"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/CP"
cp -a "$STAGE" "$TMP/CP/WINE"
tar -C "$TMP" -I 'xz -T0 -6' -cf "$OUT.tmp" CP/WINE
tar -tJf "$OUT.tmp" CP/WINE/bin/wine >/dev/null
mv "$OUT.tmp" "$OUT"
(cd "$ROOT/third_party/wine" && sha256sum "$(basename "$OUT")") > "$ROOT/third_party/wine/SHA256SUMS"
echo "packed $OUT ($(du -h "$OUT" | awk '{print $1}'))"
cat "$ROOT/third_party/wine/SHA256SUMS"
