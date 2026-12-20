#!/usr/bin/env bash
# stage-wine-rootfs.sh — install the default HobbyOS Wine runtime into a
# rootfs staging tree.  Called by the disk.img recipe for every x86_64
# (ARCH=intel) rootfs; the USB installer image inherits the same tree via
# tools/mkusb.py --root-dir, and tools/pkg/pkgs/hobbyos-wine.toml packages
# the identical /CP/WINE tree for apt updates.
#
# Usage: bash tools/wine/stage-wine-rootfs.sh --root <rootfs_stage> --arch intel|arm
# Env:   WINE_TARBALL   override tarball path (default third_party/wine/hobbyos-wine-11.0-amd64.tar.xz)
#        WINE_SKIP_SHA=1 skip checksum verification (development only)
set -euo pipefail

ROOT=""
ARCH="intel"
TARBALL=""
while [ $# -gt 0 ]; do
  case "$1" in
    --root) ROOT="${2:-}"; shift 2 ;;
    --arch) ARCH="${2:-}"; shift 2 ;;
    --tarball) TARBALL="${2:-}"; shift 2 ;;
    -h|--help) sed -n '2,12p' "$0"; exit 0 ;;
    *) echo "stage-wine-rootfs: unknown argument: $1" >&2; exit 2 ;;
  esac
done

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
WINE_DIR="$REPO_ROOT/third_party/wine"
TARBALL="${TARBALL:-${WINE_TARBALL:-$WINE_DIR/hobbyos-wine-11.0-amd64.tar.xz}}"
WINE_DIR_BIN="$REPO_ROOT/tools/wine/bin"

if [ -z "$ROOT" ]; then
  echo "stage-wine-rootfs: --root <rootfs_stage> is required" >&2
  exit 2
fi
if [ "$ARCH" != "intel" ]; then
  # The Wine runtime is x86_64 Linux-ABI only; keep ARM64 rootfs builds green.
  echo "[wine] ARCH=$ARCH: x86_64 Wine runtime not applicable; skipping /CP/WINE"
  exit 0
fi
if [ ! -d "$ROOT" ]; then
  echo "stage-wine-rootfs: rootfs stage directory not found: $ROOT" >&2
  exit 1
fi
if [ ! -f "$TARBALL" ]; then
  echo "stage-wine-rootfs: missing Wine runtime tarball: $TARBALL" >&2
  echo "  (run tools/wine/update-runtime.sh or see docs/wine.md)" >&2
  exit 1
fi

if [ "${WINE_SKIP_SHA:-0}" != "1" ]; then
  sha_file="$WINE_DIR/SHA256SUMS"
  base="$(basename "$TARBALL")"
  want="$(awk -v f="$base" '$2 == f || $2 == "*" f {print $1}' "$sha_file" 2>/dev/null | head -1)"
  if [ -z "$want" ]; then
    echo "stage-wine-rootfs: no checksum entry for $base in $sha_file" >&2
    exit 1
  fi
  got="$(sha256sum "$TARBALL" | awk '{print $1}')"
  if [ "$got" != "$want" ]; then
    echo "stage-wine-rootfs: SHA-256 mismatch for $base" >&2
    echo "  expected $want" >&2
    echo "  got      $got" >&2
    exit 1
  fi
fi

mkdir -p "$ROOT/CP" "$ROOT/usr/local/bin"
rm -rf "$ROOT/CP/WINE"
echo "[wine] extracting $(basename "$TARBALL") -> $ROOT/CP/WINE"
tar -C "$ROOT" -xJf "$TARBALL" CP/WINE

for b in wine wineserver wineboot winecfg; do
  install -m 0755 "$WINE_DIR_BIN/$b" "$ROOT/usr/local/bin/$b"
done

# Fail loudly if the payload is incomplete: Wine cannot run without these.
for f in \
  "$ROOT/CP/WINE/bin/wine" \
  "$ROOT/CP/WINE/bin/wineserver" \
  "$ROOT/CP/WINE/lib/wine/x86_64-unix/ntdll.so" \
  "$ROOT/CP/WINE/share/wine/wine.inf"; do
  if [ ! -f "$f" ]; then
    echo "stage-wine-rootfs: staged Wine tree is missing $f" >&2
    exit 1
  fi
done
echo "[wine] staged $(find "$ROOT/CP/WINE" -type f | wc -l) files ($(du -sh "$ROOT/CP/WINE" | awk '{print $1}')) at $ROOT/CP/WINE"
echo "[wine] installed /usr/local/bin/{wine,wineserver,wineboot,winecfg}"
