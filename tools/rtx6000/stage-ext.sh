#!/usr/bin/env bash
# tools/rtx6000/stage-ext.sh — Stage NVK + Zink + Wine + vkd3d-proton + DXVK +
# X11 + glibc 2.31 + PE probes + optional ad102 GSP firmware onto an ext2/NFS
# staging tree for VM 211 (nv-hobbyos) or VM 210 validation.
#
# Never commits firmware or game binaries; copies from host-local caches only.
#
# Env:
#   STAGE_DEST    destination directory (required, e.g. /srv/nfs/rtx6000 or mnt)
#   NVK_WORK      NVK+Zink build workspace (default ~/cp/nvk-build)
#   CP_VK_WORK    Vulkan loader + glibc 2.31 workspace (default ~/cp/vk-build)
#   CP_X11_WORK   X11 stage workspace (default ~/cp/x11-build)
#   CP_WINE_STAGE Wine 11.0 stage with winex11+winevulkan (default ~/cp/wine-stage/CP/WINE)
#   CP_P5_PE      DXVK + vkd3d-proton PE DLLs (default ~/cp/vk2-pe)
#   PE_OUT        Compiled PE probes dir (default obj/cp-p5/pe)
#   FW_DIR        Host NVIDIA ad102 GSP firmware dir (default /lib/firmware/nvidia/ad102/gsp)
#   STAGE_EXT_IMG Optional ext2 disk image to populate /EXT via e2tools/debugfs or mount
set -euo pipefail

DEST="${STAGE_DEST:-${1:-}}"
[ -n "$DEST" ] || { echo "Usage: STAGE_DEST=/path/to/stage $0" >&2; exit 2; }

NVK_WORK="${NVK_WORK:-$HOME/cp/nvk-build}"
VKW="${CP_VK_WORK:-$HOME/cp/vk2-build}"
[ -d "$VKW/sysroot-glibc231" ] || VKW="$HOME/cp/vk-build"
X11W="${CP_X11_WORK:-$HOME/cp/x11-build-x2}"
[ -d "$X11W" ] || X11W="$HOME/cp/x11-build"
WINE="${CP_WINE_STAGE:-$HOME/cp/wine-cp2/stage/CP/WINE}"
[ -d "$WINE/bin" ] || WINE="$HOME/cp/wine-stage/CP/WINE"
PE="${CP_P5_PE:-$HOME/cp/vk2-pe}"
PE_OUT="${PE_OUT:-obj/cp-p5/pe}"
FW_DIR="${FW_DIR:-}"
if [ -z "$FW_DIR" ]; then
  for d in /srv/nfs/staging/fw /lib/firmware/nvidia/ad102/gsp; do
    if [ -d "$d" ]; then FW_DIR="$d"; break; fi
  done
  FW_DIR="${FW_DIR:-/lib/firmware/nvidia/ad102/gsp}"
fi

say() { printf '[stage-ext] %s\n' "$*"; }
die() { printf '[stage-ext] ERROR: %s\n' "$*" >&2; exit 2; }

NVK_STAGE="$NVK_WORK/stage/CP/VK"
LOADER_STAGE="$VKW/stage-x11/CP/VK"
X11_STAGE="$X11W/stage/CP/X11"
[ -d "$X11_STAGE/lib" ] || X11_STAGE="$X11W/destdir/CP/X11"

[ -f "$NVK_STAGE/lib/libvulkan_nouveau.so" ] || die "missing NVK build ($NVK_STAGE); run tools/mesa/nvk/build.sh"
[ -f "$NVK_STAGE/lib/libGL.so.1" ] || die "missing Zink libGL.so.1 ($NVK_STAGE)"
[ -d "$X11_STAGE/lib" ] || die "missing X11 stage ($X11_STAGE)"

mkdir -p "$DEST/CP/VK/lib/dri" "$DEST/CP/VK/share/vulkan/icd.d" \
         "$DEST/CP/X11" "$DEST/CP/P5/dxvk" "$DEST/CP/P5/vkd3d" \
         "$DEST/LIB64" "$DEST/EXT/fw/nvidia/ad102/gsp" "$DEST/EXT/pfx"

# 1. Vulkan loader + headers + tools from vk-build (dereferenced, no symlinks)
if [ -d "$LOADER_STAGE/lib" ]; then
  rsync -aL --delete --exclude='libvulkan_lvp*' "$LOADER_STAGE/" "$DEST/CP/VK/"
fi
mkdir -p "$DEST/CP/VK/lib/dri" "$DEST/CP/VK/share/vulkan/icd.d"

# 2. Overlay our cross-built NVK + Zink libraries + ICD JSON
cp -Lf "$NVK_STAGE/lib/libvulkan_nouveau.so" "$DEST/CP/VK/lib/"
cp -Lf "$NVK_STAGE/lib/libGL.so.1" "$DEST/CP/VK/lib/"
cp -Lf "$NVK_STAGE/lib/libGLX.so.0" "$DEST/CP/VK/lib/"
cp -Lf "$NVK_STAGE"/lib/libgallium-*.so "$DEST/CP/VK/lib/"
cp -Lf "$NVK_STAGE"/lib/dri/*.so "$DEST/CP/VK/lib/dri/"
cp -f "$NVK_STAGE/share/vulkan/icd.d/nouveau_icd.x86_64.json" "$DEST/CP/VK/share/vulkan/icd.d/"
rm -f "$DEST/CP/VK/share/vulkan/icd.d/lvp_icd"* 2>/dev/null || true

# 3. X11 client libraries (dereferenced)
rsync -aL --delete "$X11_STAGE/" "$DEST/CP/X11/"

# 4. Wine + DXVK + vkd3d-proton + PE probes (optional if staging minimal VK/GL)
if [ -d "$WINE/bin" ]; then
  mkdir -p "$DEST/CP/WINE"
  rsync -aL --delete "$WINE/" "$DEST/CP/WINE/"
fi
if [ -d "$PE" ]; then
  for d in dxvk/d3d11.dll dxvk/dxgi.dll dxvk/d3d10core.dll vkd3d/d3d12.dll vkd3d/d3d12core.dll; do
    [ -f "$PE/$d" ] && cp -Lf "$PE/$d" "$DEST/CP/P5/$d"
  done
fi
if [ -d "$PE_OUT" ]; then
  for exe in "$PE_OUT"/*.exe; do
    [ -f "$exe" ] && cp -f "$exe" "$DEST/CP/P5/"
  done
fi

# 5. AD102 GSP firmware blobs (host-only, never committed to git)
if [ -d "$FW_DIR" ]; then
  fw_count=0
  for fw in "$FW_DIR"/*.bin; do
    [ -f "$fw" ] || continue
    cp -Lf "$fw" "$DEST/EXT/fw/nvidia/ad102/gsp/"
    fw_count=$((fw_count + 1))
  done
  if [ "$fw_count" -eq 0 ] && command -v zstd >/dev/null 2>&1; then
    for fw in "$FW_DIR"/*.bin.zst; do
      [ -f "$fw" ] || continue
      base="$(basename "$fw" .zst)"
      zstd -q -d -f "$fw" -o "$DEST/EXT/fw/nvidia/ad102/gsp/$base"
      fw_count=$((fw_count + 1))
    done
  fi
  say "staged $fw_count GSP firmware blob(s) from $FW_DIR"
else
  say "note: $FW_DIR not present here (GSP firmware staged separately on target host)"
fi

# 6. Pinned glibc 2.31 runtime libraries (dereferenced for NFS/FAT staging)
GLIBC_DIR="$VKW/sysroot-glibc231/lib/x86_64-linux-gnu"
if [ -d "$GLIBC_DIR" ]; then
  for lib in libc.so.6 libm.so.6 libpthread.so.0 libdl.so.2 librt.so.1 \
             libresolv.so.2 libnss_files.so.2 libgcc_s.so.1 ld-linux-x86-64.so.2; do
    [ -e "$GLIBC_DIR/$lib" ] && cp -Lf "$GLIBC_DIR/$lib" "$DEST/LIB64/$lib"
  done
  say "staged glibc 2.31 runtime DSOs into $DEST/LIB64"
fi

# Ensure all staged files are world-readable for NFS all_squash exports
chmod -R a+rX "$DEST/CP" "$DEST/LIB64" "$DEST/EXT"

# 7. Optional ext2 cpdata.img generation (populates /EXT directly so kernel
#    nv_gsp_init() sees /EXT/fw/nvidia/ad102/gsp/*-570.144.bin before NFS).
if [ -n "${STAGE_EXT_IMG:-}" ]; then
  PATH="/usr/sbin:/sbin:$PATH"
  command -v mke2fs >/dev/null 2>&1 || die "STAGE_EXT_IMG requires mke2fs (e2fsprogs)"
  ext_sz="${STAGE_EXT_SIZE:-8G}"
  rm -f "$STAGE_EXT_IMG"
  truncate -s "$ext_sz" "$STAGE_EXT_IMG"
  mke2fs -q -F -t ext2 -b 4096 -I 256 -O ^dir_index -m 0 -L cpdata \
    -E root_owner=0:0 -d "$DEST/EXT" "$STAGE_EXT_IMG"
  say "populated ext2 image $STAGE_EXT_IMG ($ext_sz) from $DEST/EXT"
fi
say "stage-ext complete at $DEST"
