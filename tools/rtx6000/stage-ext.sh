#!/usr/bin/env bash
# tools/rtx6000/stage-ext.sh — Stage NVK + Zink + Wine + vkd3d-proton + DXVK +
# X11 + glibc 2.31 + M4 probes (vkenum, vulkaninfo, vkcubex, gl_probe, PE probes)
# + multi-GPU GSP firmware (ad102 for RTX 4090/6000 Ada, gb202 for RTX 5090)
# onto an ext2/NFS staging tree for HobbyOS VMs on r1 and c2.
#
# Never commits firmware or game binaries; copies from host-local caches only.
set -euo pipefail

DEST="${STAGE_DEST:-${1:-}}"
[ -n "$DEST" ] || { echo "Usage: STAGE_DEST=/path/to/stage $0" >&2; exit 2; }

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

NVK_WORK="${NVK_WORK:-$HOME/cp/nvk-build}"
VKW="${CP_VK_WORK:-$HOME/cp/vk2-build}"
[ -d "$VKW/sysroot-glibc231" ] || VKW="$HOME/cp/vk-build"
X11W="${CP_X11_WORK:-$HOME/cp/x11-build-x2}"
[ -d "$X11W" ] || X11W="$HOME/cp/x11-build"
WINE="${CP_WINE_STAGE:-}"
if [ -z "$WINE" ]; then
  for d in "$HOME/cp/wine-cp2/stage/CP/WINE" \
           "$HOME/cp/wine-build/stage/CP/WINE" \
           "$HOME/cp/wine-stage/CP/WINE"; do
    if [ -d "$d/bin" ]; then WINE="$d"; break; fi
  done
  WINE="${WINE:-$HOME/cp/wine-stage/CP/WINE}"
fi
PE="${CP_P5_PE:-$HOME/cp/vk2-pe}"
PE_OUT="${PE_OUT:-obj/cp-p5/pe}"
FW_ROOT="${FW_ROOT:-}"
STAGE_FW_CHIPS="${STAGE_FW_CHIPS:-ad102 gb202}"

say() { printf '[stage-ext] %s\n' "$*"; }
die() { printf '[stage-ext] ERROR: %s\n' "$*" >&2; exit 2; }

NVK_STAGE="$NVK_WORK/stage/CP/VK"
LOADER_STAGE="$VKW/stage-x11/CP/VK"
[ -d "$LOADER_STAGE/lib" ] || LOADER_STAGE="$VKW/stage/CP/VK"
X11_STAGE="$X11W/stage/CP/X11"
[ -d "$X11_STAGE/lib" ] || X11_STAGE="$X11W/destdir/CP/X11"
X11_INC="$X11W/destdir/CP/X11/include"
[ -d "$X11_INC" ] || X11_INC="$X11_STAGE/include"

[ -f "$NVK_STAGE/lib/libvulkan_nouveau.so" ] || die "missing NVK build ($NVK_STAGE); run tools/mesa/nvk/build.sh"
[ -f "$NVK_STAGE/lib/libGL.so.1" ] || die "missing Zink libGL.so.1 ($NVK_STAGE)"
[ -d "$X11_STAGE/lib" ] || die "missing X11 stage ($X11_STAGE)"

mkdir -p "$DEST/CP/VK/lib/dri" "$DEST/CP/VK/share/vulkan/icd.d" \
         "$DEST/CP/X11" "$DEST/CP/P5/dxvk" "$DEST/CP/P5/vkd3d" \
         "$DEST/LIB64" "$DEST/EXT/pfx"
for chip in $STAGE_FW_CHIPS; do
  mkdir -p "$DEST/EXT/fw/nvidia/$chip/gsp"
done

# 1. Vulkan loader + headers + tools from vk-build (dereferenced, no symlinks)
if [ -d "$LOADER_STAGE/lib" ]; then
  rsync -aL --delete --exclude='libvulkan_lvp*' "$LOADER_STAGE/" "$DEST/CP/VK/"
fi
mkdir -p "$DEST/CP/VK/bin" "$DEST/CP/VK/lib/dri" "$DEST/CP/VK/share/vulkan/icd.d"

# Guard against accidentally staging a headless libvulkan.so.1 without X11 WSI
if [ -f "$DEST/CP/VK/lib/libvulkan.so.1" ]; then
  _vk_syms="$(nm -D --defined-only "$DEST/CP/VK/lib/libvulkan.so.1")"
  grep -q ' vkCreateXcbSurfaceKHR$' <<< "$_vk_syms" || \
    die "staged libvulkan.so.1 lacks vkCreateXcbSurfaceKHR (headless loader; use X11-WSI stage-x11)"
  grep -q ' vkCreateXlibSurfaceKHR$' <<< "$_vk_syms" || \
    die "staged libvulkan.so.1 lacks vkCreateXlibSurfaceKHR (headless loader; use X11-WSI stage-x11)"
fi

# 2. Overlay our cross-built NVK + Zink libraries + ICD JSON
cp -Lf "$NVK_STAGE/lib/libvulkan_nouveau.so" "$DEST/CP/VK/lib/"
cp -Lf "$NVK_STAGE/lib/libGL.so.1" "$DEST/CP/VK/lib/"
cp -Lf "$NVK_STAGE/lib/libGLX.so.0" "$DEST/CP/VK/lib/"
cp -Lf "$NVK_STAGE"/lib/libgallium-*.so "$DEST/CP/VK/lib/"
cp -Lf "$NVK_STAGE"/lib/dri/*.so "$DEST/CP/VK/lib/dri/"
cp -f "$NVK_STAGE/share/vulkan/icd.d/nouveau_icd.x86_64.json" "$DEST/CP/VK/share/vulkan/icd.d/"
rm -f "$DEST/CP/VK/share/vulkan/icd.d/lvp_icd"* 2>/dev/null || true

# 2b. Build & stage glibc 2.31 M4 probes (vkenum, vkcubex, gl_probe, vulkaninfo)
SYS="$VKW/sysroot-glibc231"
LCXX="$VKW/libcxx"
PROBE_DIR="$NVK_WORK/probes"
mkdir -p "$PROBE_DIR"

if [ -f "$ROOT/src/user/cp/vkenum.c" ] && [ -f "$ROOT/src/user/cp/vkcubex.c" ] && \
   [ -d "$VKW/vulkan-headers/include" ] && [ -f "$SYS/lib/x86_64-linux-gnu/libc-2.31.so" ]; then
  CF=(--sysroot="$SYS" -O2 -g -Wall -Wextra -fPIE -pie
      -I"$VKW/vulkan-headers/include" -I"$ROOT/src/user/cp"
      -fuse-ld=lld -Wl,--disable-new-dtags,-rpath,/CP/X11/lib:/CP/VK/lib -Wl,--build-id=sha1)
  clang "${CF[@]}" -o "$PROBE_DIR/vkenum" "$ROOT/src/user/cp/vkenum.c" -ldl
  clang "${CF[@]}" -I"$X11_INC" -L"$X11_STAGE/lib" -Wl,-rpath-link,"$X11_STAGE/lib" \
    -o "$PROBE_DIR/vkcubex" "$ROOT/src/user/cp/vkcubex.c" "$X11_STAGE/lib/libxcb.so.1" -ldl -lm
  cp -f "$PROBE_DIR/vkenum" "$DEST/CP/VK/bin/vkenum"
  cp -f "$PROBE_DIR/vkcubex" "$DEST/CP/VK/bin/vkcubex"
  say "built & staged glibc 2.31 vkenum + vkcubex"
fi

if [ -f "$ROOT/src/user/gl_probe.c" ] && [ -f "$SYS/lib/x86_64-linux-gnu/libc-2.31.so" ] && [ -d "$X11_INC" ]; then
  DLIB="$SYS/usr/lib/x86_64-linux-gnu"
  LDIR="$SYS/lib/x86_64-linux-gnu"
  clang --target=x86_64-linux-gnu -fuse-ld=lld \
    -isystem "$SYS/usr/include" -isystem "$SYS/usr/include/x86_64-linux-gnu" \
    -isystem "$NVK_STAGE/include" -isystem "$X11_INC" \
    -O2 -std=gnu11 -fPIE -pie -nostdlib -nostartfiles \
    -o "$PROBE_DIR/gl_probe" "$ROOT/src/user/gl_probe.c" \
    "$DLIB/Scrt1.o" "$DLIB/crti.o" "$X11_STAGE/lib/libX11.so.6" \
    -Wl,--no-as-needed "$LDIR/libdl-2.31.so" "$LDIR/libm-2.31.so" "$LDIR/libpthread-2.31.so" \
    -Wl,--as-needed "$DLIB/libc_nonshared.a" "$LDIR/libc-2.31.so" "$DLIB/crtn.o" \
    -Wl,--allow-shlib-undefined -Wl,--dynamic-linker=/lib64/ld-linux-x86-64.so.2 \
    -Wl,--disable-new-dtags -Wl,-rpath,/CP/X11/lib:/CP/VK/lib \
    -Wl,-rpath-link,"$LDIR" -Wl,--build-id=none
  cp -f "$PROBE_DIR/gl_probe" "$DEST/CP/VK/bin/gl_probe"
  say "built & staged glibc 2.31 gl_probe"
fi

VT_TAR="$VKW/dl/Vulkan-Tools-1.4.363.0.tar.gz"
VT_SRC="$NVK_WORK/src/Vulkan-Tools-vulkan-sdk-1.4.363.0"
if [ ! -x "$PROBE_DIR/vulkaninfo" ] && [ -d "$LCXX/lib" ] && command -v cmake >/dev/null 2>&1; then
  if [ ! -f "$VT_TAR" ] && command -v curl >/dev/null 2>&1; then
    curl -fsSL https://github.com/KhronosGroup/Vulkan-Tools/archive/refs/tags/vulkan-sdk-1.4.363.0.tar.gz -o "$VT_TAR" || true
  fi
  if [ -f "$VT_TAR" ] && [ ! -d "$VT_SRC" ]; then
    mkdir -p "$(dirname "$VT_SRC")"
    tar -xf "$VT_TAR" -C "$(dirname "$VT_SRC")"
  fi
  if [ -d "$VT_SRC" ] && [ -d "$VKW/vulkan-headers/share/cmake/VulkanHeaders" ]; then
    rm -rf "$NVK_WORK/build-vtools"
    PKG_CONFIG_LIBDIR="$X11W/pc" PKG_CONFIG_PATH= \
    cmake -B "$NVK_WORK/build-vtools" -S "$VT_SRC" -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
      -DCMAKE_SYSROOT="$SYS" \
      -DCMAKE_C_FLAGS="-O2" \
      -DCMAKE_CXX_FLAGS="-O2 -stdlib=libc++ -nostdinc++ -isystem $LCXX/include/c++/v1 -I$X11_INC" \
      -DCMAKE_EXE_LINKER_FLAGS="-fuse-ld=lld -stdlib=libc++ -L$LCXX/lib -static-libgcc -Wl,--as-needed -Wl,--exclude-libs,libc++.a:libc++abi.a:libunwind.a -Wl,--disable-new-dtags -Wl,-rpath,/CP/X11/lib:/CP/VK/lib -L$X11_STAGE/lib -Wl,-rpath-link,$X11_STAGE/lib" \
      -DCMAKE_PREFIX_PATH="$X11_STAGE;$VKW/vulkan-headers" \
      -DCMAKE_IGNORE_PREFIX_PATH="/usr/lib/x86_64-linux-gnu;/lib/x86_64-linux-gnu" \
      -DVulkanHeaders_DIR="$VKW/vulkan-headers/share/cmake/VulkanHeaders" \
      -DXCB_LIBRARIES="$X11_STAGE/lib/libxcb.so.1" -DXCB_INCLUDE_DIRS="$X11_INC" \
      -DX11_X11_LIB="$X11_STAGE/lib/libX11.so.6" -DX11_X11_INCLUDE_PATH="$X11_INC" \
      -DBUILD_CUBE=OFF -DBUILD_ICD=OFF -DBUILD_VULKANINFO=ON \
      -DBUILD_WSI_XCB_SUPPORT=ON -DBUILD_WSI_XLIB_SUPPORT=ON \
      -DBUILD_WSI_WAYLAND_SUPPORT=OFF -DBUILD_WSI_DIRECTFB_SUPPORT=OFF
    ninja -C "$NVK_WORK/build-vtools" vulkaninfo
    cp -f "$NVK_WORK/build-vtools/vulkaninfo/vulkaninfo" "$PROBE_DIR/vulkaninfo"
    llvm-strip --strip-debug "$PROBE_DIR/vulkaninfo" 2>/dev/null || true
  fi
fi
if [ -x "$PROBE_DIR/vulkaninfo" ]; then
  cp -f "$PROBE_DIR/vulkaninfo" "$DEST/CP/VK/bin/vulkaninfo"
  say "staged glibc 2.31 vulkaninfo"
fi

# 3. X11 client libraries (dereferenced)
rsync -aL --delete "$X11_STAGE/" "$DEST/CP/X11/"

# 4. Wine + DXVK + vkd3d-proton + PE probes
if [ -d "$WINE/bin" ]; then
  mkdir -p "$DEST/CP/WINE"
  rsync -aL --delete "$WINE/" "$DEST/CP/WINE/"
  # Guard against accidentally staging a headless Wine build without X11/Vulkan drivers
  [ -f "$DEST/CP/WINE/lib/wine/x86_64-unix/winex11.so" ] || \
    die "staged Wine lacks winex11.so (headless build; stage wine-cp2 with X11+Vulkan)"
  [ -f "$DEST/CP/WINE/lib/wine/x86_64-unix/winevulkan.so" ] || \
    die "staged Wine lacks winevulkan.so (stage wine-cp2 with Vulkan support)"
fi
if [ -d "$PE" ]; then
  for d in dxvk/d3d11.dll dxvk/dxgi.dll dxvk/d3d10core.dll vkd3d/d3d12.dll vkd3d/d3d12core.dll; do
    if [ -f "$PE/$d" ]; then
      cp -Lf "$PE/$d" "$DEST/CP/P5/$d"
      # Also place DLLs directly beside PE probe EXEs for Wine native DLL search
      cp -Lf "$PE/$d" "$DEST/CP/P5/$(basename "$d")"
    fi
  done
fi
if [ -d "$PE_OUT" ]; then
  for exe in "$PE_OUT"/*.exe; do
    [ -f "$exe" ] && cp -f "$exe" "$DEST/CP/P5/"
  done
fi

# 5. Multi-GPU GSP firmware blobs (host-only, never committed to git)
#    Stages decompressed blobs into /EXT/fw/nvidia/{ad102,gb202}/gsp/.
stage_chip_fw() {
  local chip="$1"
  local dst="$DEST/EXT/fw/nvidia/$chip/gsp"
  mkdir -p "$dst"
  local candidates=()
  if [ "$chip" = "ad102" ]; then
    [ -n "${AD102_FW_DIR:-}" ] && candidates+=("$AD102_FW_DIR")
    [ -n "${FW_DIR:-}" ] && candidates+=("$FW_DIR")
  elif [ "$chip" = "gb202" ]; then
    [ -n "${GB202_FW_DIR:-}" ] && candidates+=("$GB202_FW_DIR")
  fi
  [ -n "$FW_ROOT" ] && candidates+=("$FW_ROOT/$chip/gsp" "$FW_ROOT/nvidia/$chip/gsp" "$FW_ROOT/$chip")
  candidates+=(
    "/srv/nfs/staging/EXT/fw/nvidia/$chip/gsp"
    "/srv/nfs/staging/fw/nvidia/$chip/gsp"
    "/srv/nfs/staging/fw/$chip/gsp"
    "/srv/nfs/staging/fw/$chip"
    "/lib/firmware/nvidia/$chip/gsp"
  )
  [ "$chip" = "ad102" ] && candidates+=("/srv/nfs/staging/fw")

  local src=""
  for d in "${candidates[@]}"; do
    [ -d "$d" ] || continue
    local has_blob=0
    for probe in "$d"/*.bin "$d"/*.bin.zst "$d"/*.bin.xz; do
      if [ -e "$probe" ]; then has_blob=1; break; fi
    done
    if [ "$has_blob" -eq 1 ]; then
      src="$d"
      break
    fi
  done
  if [ -z "$src" ]; then
    say "note: no $chip GSP firmware directory found here (stage separately on target host)"
    return 0
  fi

  local src_real dst_real
  src_real="$(cd "$src" && pwd -P)"
  dst_real="$(cd "$dst" && pwd -P)"
  local fw_count=0
  for fw in "$src"/*.bin; do
    [ -e "$fw" ] || continue
    if [ "$src_real" != "$dst_real" ]; then
      cp -Lf "$fw" "$dst/"
    fi
    fw_count=$((fw_count + 1))
  done
  if command -v zstd >/dev/null 2>&1; then
    for fw in "$src"/*.bin.zst; do
      [ -e "$fw" ] || continue
      local base
      base="$(basename "$fw" .zst)"
      [ -f "$dst/$base" ] && continue
      zstd -q -d -f "$fw" -o "$dst/$base"
      fw_count=$((fw_count + 1))
    done
  fi
  if command -v xz >/dev/null 2>&1; then
    for fw in "$src"/*.bin.xz; do
      [ -e "$fw" ] || continue
      local base
      base="$(basename "$fw" .xz)"
      [ -f "$dst/$base" ] && continue
      xz -dc "$fw" > "$dst/$base"
      fw_count=$((fw_count + 1))
    done
  fi
  say "staged $fw_count $chip GSP firmware blob(s) from $src -> $dst"
}

for chip in $STAGE_FW_CHIPS; do
  stage_chip_fw "$chip"
done

# 6. Pinned glibc 2.31 runtime libraries (dereferenced for NFS/FAT staging)
GLIBC_DIR="$VKW/sysroot-glibc231/lib/x86_64-linux-gnu"
if [ -d "$GLIBC_DIR" ]; then
  for lib in libc.so.6 libm.so.6 libpthread.so.0 libdl.so.2 librt.so.1 \
             libresolv.so.2 libnss_files.so.2 libgcc_s.so.1 ld-linux-x86-64.so.2; do
    [ -e "$GLIBC_DIR/$lib" ] && cp -Lf "$GLIBC_DIR/$lib" "$DEST/LIB64/$lib"
  done
  say "staged glibc 2.31 runtime DSOs into $DEST/LIB64"
fi

# 7. zlib (libz.so.1) built against glibc 2.31 + non-X11 xcompat shims (for RimWorld/Mono)
ZLIB_TAR="$ROOT/third_party/zlib-1.3.1/zlib-1.3.1.tar.gz"
ZLIB_SRC="$NVK_WORK/src/zlib-1.3.1"
if [ ! -f "$PROBE_DIR/libz.so.1" ] && [ -f "$ZLIB_TAR" ] && [ -d "$SYS/usr/include" ]; then
  rm -rf "$ZLIB_SRC"
  mkdir -p "$ZLIB_SRC"
  tar -xzf "$ZLIB_TAR" -C "$ZLIB_SRC" --strip-components=1
  clang --sysroot="$SYS" -O2 -fPIC -shared -fuse-ld=lld -DZ_HAVE_UNISTD_H \
    -Wl,-soname,libz.so.1 -Wl,--version-script,"$ZLIB_SRC/zlib.map" \
    "$ZLIB_SRC"/adler32.c "$ZLIB_SRC"/compress.c "$ZLIB_SRC"/crc32.c \
    "$ZLIB_SRC"/deflate.c "$ZLIB_SRC"/gzclose.c "$ZLIB_SRC"/gzlib.c \
    "$ZLIB_SRC"/gzread.c "$ZLIB_SRC"/gzwrite.c "$ZLIB_SRC"/infback.c \
    "$ZLIB_SRC"/inffast.c "$ZLIB_SRC"/inflate.c "$ZLIB_SRC"/inftrees.c \
    "$ZLIB_SRC"/trees.c "$ZLIB_SRC"/uncompr.c "$ZLIB_SRC"/zutil.c \
    -o "$PROBE_DIR/libz.so.1"
  llvm-strip --strip-debug "$PROBE_DIR/libz.so.1" 2>/dev/null || true
  say "built glibc 2.31 libz.so.1"
fi
if [ -f "$PROBE_DIR/libz.so.1" ]; then
  cp -f "$PROBE_DIR/libz.so.1" "$DEST/LIB64/libz.so.1"
  say "staged libz.so.1 into $DEST/LIB64"
fi

if [ ! -f "$ROOT/obj/xcompat/libudev.so.1" ] && [ -f "$ROOT/src/user/xcompat/Makefile.inc" ]; then
  make -C "$ROOT" -s ARCH=intel xcompat_dsos >/dev/null 2>&1 || true
fi
for xlib in libudev.so.1 libasound.so.2 libpulse.so.0 libpulse-simple.so.0; do
  if [ -f "$ROOT/obj/xcompat/$xlib" ]; then
    cp -f "$ROOT/obj/xcompat/$xlib" "$DEST/LIB64/$xlib"
  fi
done
[ -f "$DEST/LIB64/libudev.so.1" ] && say "staged xcompat audio/udev shims into $DEST/LIB64"

# 7b. HobbyOS Remote Desktop daemon (hbrdpd) + web client assets (/EXT/hbrdp/)
HBRDP_OUT="$ROOT/src/user/hbrdp/out/hbrdpd"
if [ -z "${HBRDP_BIN:-}" ] && [ ! -x "$HBRDP_OUT" ] && [ -x "$ROOT/src/user/hbrdp/build.sh" ]; then
  if [ -f "${DEPS_PREFIX:-/tmp/hbrdp-deps-prefix}/lib/libx264.a" ]; then
    bash "$ROOT/src/user/hbrdp/build.sh" || true
  fi
fi
HBRDP_SRC="${HBRDP_BIN:-$HBRDP_OUT}"
if [ -x "$HBRDP_SRC" ]; then
  mkdir -p "$DEST/EXT/hbrdp"
  cp -f "$HBRDP_SRC" "$DEST/EXT/hbrdp/hbrdpd"
  chmod 0755 "$DEST/EXT/hbrdp/hbrdpd"
  say "staged hbrdpd -> $DEST/EXT/hbrdp/hbrdpd"
fi
if [ -d "$ROOT/src/user/hbrdp/www" ]; then
  mkdir -p "$DEST/EXT/hbrdp/www"
  rsync -aL --delete "$ROOT/src/user/hbrdp/www/" "$DEST/EXT/hbrdp/www/"
  say "staged hbrdp web client -> $DEST/EXT/hbrdp/www"
fi

# Ensure all staged files are world-readable for NFS all_squash exports
chmod -R a+rX "$DEST/CP" "$DEST/LIB64" "$DEST/EXT"

# 8. Optional ext2 cpdata.img generation (populates /EXT directly so kernel
#    nv_gsp_init() sees /EXT/fw/nvidia/{ad102,gb202}/gsp/*.bin before NFS).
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
