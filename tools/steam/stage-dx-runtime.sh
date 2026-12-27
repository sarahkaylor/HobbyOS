#!/usr/bin/env bash
# tools/steam/stage-dx-runtime.sh — stage external vkd3d-proton and DXVK x64
# DLLs into obj/intel/{vkd3d-proton,dxvk}/x64/ for tools/pkg/build.py without
# committing third-party binaries to git.
#
# Usage:
#   bash tools/steam/stage-dx-runtime.sh [--vkd3d-dir DIR] [--dxvk-dir DIR]
#                                        [--from-proton DIR] [--from-cp-runtime DIR]
#                                        [--obj-dir DIR]
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$HERE/../.." && pwd)"
OBJ_DIR="$REPO_ROOT/obj/intel"
VKD3D_DIR=""
DXVK_DIR=""
PROTON_DIR=""
CP_RT_DIR=""

while [ $# -gt 0 ]; do
  case "$1" in
    --vkd3d-dir) VKD3D_DIR="${2:-}"; shift 2 ;;
    --dxvk-dir) DXVK_DIR="${2:-}"; shift 2 ;;
    --from-proton) PROTON_DIR="${2:-}"; shift 2 ;;
    --from-cp-runtime) CP_RT_DIR="${2:-}"; shift 2 ;;
    --obj-dir) OBJ_DIR="${2:-}"; shift 2 ;;
    -h|--help)
      sed -n '2,10p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    *) echo "stage-dx-runtime: unknown option: $1" >&2; exit 2 ;;
  esac
done

TMP=""
cleanup() { if [ -n "$TMP" ]; then rm -rf "$TMP"; fi; }
trap cleanup EXIT

if [ -n "$PROTON_DIR" ]; then
  [ -z "$VKD3D_DIR" ] && VKD3D_DIR="$PROTON_DIR/files/lib/wine/vkd3d-proton/x86_64-windows"
  [ -z "$DXVK_DIR" ] && DXVK_DIR="$PROTON_DIR/files/lib/wine/dxvk/x86_64-windows"
fi

if [ -n "$CP_RT_DIR" ]; then
  TMP="$(mktemp -d "${TMPDIR:-/tmp}/hgos-dxrt.XXXXXX")"
  vk_arc="$(find "$CP_RT_DIR" -maxdepth 2 -name 'vkd3d-proton-*.tar.zst' | head -1 || true)"
  dx_arc="$(find "$CP_RT_DIR" -maxdepth 2 -name 'dxvk-*.tar.gz' | head -1 || true)"
  if [ -z "$VKD3D_DIR" ] && [ -n "$vk_arc" ]; then
    tar --zstd -xf "$vk_arc" -C "$TMP"
    VKD3D_DIR="$(find "$TMP" -maxdepth 3 -type d -name x64 -path '*vkd3d*' | head -1 || true)"
  fi
  if [ -z "$DXVK_DIR" ] && [ -n "$dx_arc" ]; then
    tar -xzf "$dx_arc" -C "$TMP"
    DXVK_DIR="$(find "$TMP" -maxdepth 3 -type d -name x64 -path '*dxvk*' | head -1 || true)"
  fi
fi

staged=0
if [ -n "$VKD3D_DIR" ]; then
  mkdir -p "$OBJ_DIR/vkd3d-proton/x64"
  for dll in d3d12.dll d3d12core.dll; do
    [ -f "$VKD3D_DIR/$dll" ] || { echo "stage-dx-runtime: missing $VKD3D_DIR/$dll" >&2; exit 1; }
    cp -f "$VKD3D_DIR/$dll" "$OBJ_DIR/vkd3d-proton/x64/$dll"
    chmod 0644 "$OBJ_DIR/vkd3d-proton/x64/$dll"
  done
  echo "stage-dx-runtime: staged vkd3d-proton -> $OBJ_DIR/vkd3d-proton/x64/"
  staged=$((staged + 1))
fi

if [ -n "$DXVK_DIR" ]; then
  mkdir -p "$OBJ_DIR/dxvk/x64"
  for dll in dxgi.dll d3d11.dll d3d10core.dll d3d9.dll; do
    [ -f "$DXVK_DIR/$dll" ] || { echo "stage-dx-runtime: missing $DXVK_DIR/$dll" >&2; exit 1; }
    cp -f "$DXVK_DIR/$dll" "$OBJ_DIR/dxvk/x64/$dll"
    chmod 0644 "$OBJ_DIR/dxvk/x64/$dll"
  done
  echo "stage-dx-runtime: staged dxvk -> $OBJ_DIR/dxvk/x64/"
  staged=$((staged + 1))
fi

if [ "$staged" -eq 0 ]; then
  echo "stage-dx-runtime: specify --from-proton, --from-cp-runtime, or --vkd3d-dir/--dxvk-dir" >&2
  exit 2
fi
