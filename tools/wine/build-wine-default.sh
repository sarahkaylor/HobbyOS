#!/usr/bin/env bash
# build-wine-default.sh — reproducible recipe for the default HobbyOS Wine
# runtime (the stage that is packed into third_party/wine/ and shipped in
# every x86_64 rootfs).  Run on a build host with the cp prerequisites
# (clang 21, the pinned glibc 2.31 sysroot, X11/ALSA/ntsync build inputs),
# see docs/wine.md.
#
# Defaults match the strix wine-cp2 build used for the shipped 11.0-1 payload:
#   CP_WINE_VARIANT=x            X11 + winevulkan + winemac? (no: X11/ALSA)
#   CP_WINE_NTSYNC=<linux/ntsync.h>
#   CP_WINE_ALSA=<alsa destdir>
#   CP_WINE_PATCHES=tools/cp/wine-patches
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

export CP_WINE_VARIANT="${CP_WINE_VARIANT:-x}"
export CP_WINE_WORK="${CP_WINE_WORK:-$HOME/cp/wine-cp2}"
export CP_WINE_SYSROOT="${CP_WINE_SYSROOT:-$HOME/cp/sysroot-glibc231}"
export CP_X11_WORK="${CP_X11_WORK:-$HOME/cp/x11-build-x2}"
export CP_RUNTIME="${CP_RUNTIME:-$HOME/cp/wine-rt}"
export CP_WINE_ALSA="${CP_WINE_ALSA:-$HOME/cp/lanes/audio-alsa/destdir/CP/WINE}"
export CP_WINE_NTSYNC="${CP_WINE_NTSYNC:-/usr/include/linux/ntsync.h}"
export CP_WINE_PATCHES="$ROOT/tools/cp/wine-patches"
export JOBS="${JOBS:-16}"

exec bash "$ROOT/tools/cp/build-wine.sh" "${1:-all}"
