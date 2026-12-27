#!/usr/bin/env bash
# tools/mesa/nvk/build.sh — Cross-build Mesa 26.2.6 NVK (Vulkan 1.4 + Rust NAK)
# and Zink (OpenGL 4.6 over Vulkan/NVK, GLX DRI/Kopper) for HobbyOS's pinned
# glibc 2.31 compat class.
#
# Usage:
#   tools/mesa/nvk/build.sh [sysroot|clc|patch|configure|build|stage|audit|all]
#
# Env:
#   MESA_SRC      unpacked Mesa 26.2.6 source tree
#                 (default ~/cp/vk2-build/src/mesa-26.2.6 or ~/.cache/hobbyos-mesa/mesa-26.2.6)
#   NVK_WORK      build workspace (default ~/cp/nvk-build)
#   CP_VK_WORK    existing Vulkan/glibc-2.31 build dir (default ~/cp/vk-build)
#   CP_X11_WORK   existing X11 stage dir (default ~/cp/x11-build)
#   MESA_STAGE    staging root (default $NVK_WORK/stage)
#   JOBS          parallel jobs (default $(nproc 2>/dev/null || sysctl -n hw.ncpu))
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
STEP="${1:-all}"
NVK_WORK="${NVK_WORK:-$HOME/cp/nvk-build}"
VKW="${CP_VK_WORK:-}"
if [ -z "$VKW" ]; then
  for d in "$HOME/cp/vk-build" "$HOME/cp/vk2-build"; do
    if [ -d "$d/sysroot-glibc231" ]; then VKW="$d"; break; fi
  done
  VKW="${VKW:-$HOME/cp/vk-build}"
fi
X11W="${CP_X11_WORK:-}"
if [ -z "$X11W" ]; then
  for d in "$HOME/cp/x11-build" "$HOME/cp/x11-build-x2" "$HOME/cp/vk2-x11"; do
    if [ -d "$d/pc" ]; then X11W="$d"; break; fi
  done
  X11W="${X11W:-$HOME/cp/x11-build}"
fi
SRC="${MESA_SRC:-$NVK_WORK/src/mesa-26.2.6}"
STAGE="${MESA_STAGE:-$NVK_WORK/stage}"
PREFIX="/CP/VK"
JOBS="${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 8)}"

SYS="$VKW/sysroot-glibc231"
LCXX="$VKW/libcxx"
if [ -d "$X11W/stage/CP/X11/lib" ]; then
  X11DEV="$X11W/stage/CP/X11"
else
  X11DEV="$X11W/destdir/CP/X11"
fi
X11PC="$X11W/pc"
SYS_EXTRA="$NVK_WORK/sysroot-extra"
HOST_TOOLS="$NVK_WORK/host-tools"
B_CLC="$NVK_WORK/build-clc"
B="$NVK_WORK/build"

say() { printf '[nvk-build] %s\n' "$*"; }
die() { printf '[nvk-build] ERROR: %s\n' "$*" >&2; exit 2; }

FOCAL_POOL="https://mirrors.edge.kernel.org/ubuntu/pool/main"
LIBELF_DEB="e/elfutils/libelf1_0.176-1.1ubuntu0.1_amd64.deb"
LIBELF_SHA="f98f46d3d7a10fc9c6dc52599c722bb90d5671c5cb960f943980c2f1b4d8e6f1"
LIBELF_DEV_DEB="e/elfutils/libelf-dev_0.176-1.1ubuntu0.1_amd64.deb"
LIBELF_DEV_SHA="d76f8f474351da5ddcf8debb31c8c30a01c3163b4501c11257c7f5a7b9f48e29"

prepare_src() {
  if [ ! -d "$SRC" ]; then
    local tar=""
    for c in "$VKW/dl/mesa-26.2.6.tar.xz" "$HOME/.cache/hobbyos-mesa/mesa-26.2.6.tar.xz"; do
      [ -f "$c" ] && { tar="$c"; break; }
    done
    [ -n "$tar" ] || die "MESA_SRC missing ($SRC) and no mesa-26.2.6.tar.xz found"
    say "unpacking clean Mesa 26.2.6 into $SRC"
    mkdir -p "$(dirname "$SRC")"
    tar -xf "$tar" -C "$(dirname "$SRC")"
  fi
  # Copy any pre-cached subproject dirs/tarballs (libdrm + Rust crates) so
  # --wrap-mode=nodownload works offline without network access.
  for cache_src in "$HOME/mesa-oracle/mesa-26.2.6/subprojects" "$VKW/src/mesa-26.2.6/subprojects"; do
    [ -d "$cache_src" ] || continue
    mkdir -p "$SRC/subprojects/packagecache"
    if [ -d "$cache_src/packagecache" ]; then
      cp -n "$cache_src"/packagecache/* "$SRC/subprojects/packagecache/" 2>/dev/null || true
    fi
    for sub in "$cache_src"/*; do
      [ -d "$sub" ] || continue
      local b
      b="$(basename "$sub")"
      [ "$b" = "packagecache" ] || [ "$b" = "packagefiles" ] && continue
      [ -e "$SRC/subprojects/$b" ] || cp -a "$sub" "$SRC/subprojects/$b"
    done
  done
}

need_tools() {
  for t in clang clang++ ld.lld llvm-ar llvm-strip llvm-readelf readelf \
           meson ninja pkg-config python3 rustc cargo bindgen dpkg-deb; do
    command -v "$t" >/dev/null 2>&1 || die "missing host tool: $t"
  done
  prepare_src
  [ -d "$SRC" ] || die "MESA_SRC not found (set MESA_SRC=...)"
  [ -f "$SYS/lib/x86_64-linux-gnu/libc-2.31.so" ] || die "missing glibc 2.31 sysroot at $SYS (run tools/cp/vk/build.sh sysroot)"
  [ -d "$LCXX/lib" ] || die "missing libc++.a at $LCXX (run tools/cp/vk/build.sh libcxx)"
  [ -d "$X11DEV/lib" ] || die "missing CP/X11 stage at $X11DEV (run tools/cp/x11/build.sh all)"
}

do_sysroot() {
  mkdir -p "$SYS_EXTRA/debs" "$SYS_EXTRA/root" "$SYS_EXTRA/pc"
  # Extract Focal libelf-dev headers (<libelf.h>, <gelf.h>), then compile our
  # -fPIC static hb_libelf_shim.c into libhbelf.a so NVK links cleanly with zero
  # R_X86_64_TPOFF32 TLS relocations and zero libelf.so.1 / libz.so.1 deps.
  if [ ! -f "$SYS_EXTRA/root/usr/include/libelf.h" ]; then
    say "staging Focal libelf headers into $SYS_EXTRA"
    for spec in "$LIBELF_DEV_DEB"; do
      local f="$SYS_EXTRA/debs/$(basename "$spec")"
      if [ ! -f "$f" ]; then
        curl -fsSL "$FOCAL_POOL/$spec" -o "$f" || die "failed to fetch $spec"
      fi
      dpkg-deb -x "$f" "$SYS_EXTRA/root"
    done
    rm -f "$SYS_EXTRA"/root/usr/lib/x86_64-linux-gnu/libelf* \
          "$SYS_EXTRA"/root/lib/x86_64-linux-gnu/libelf* 2>/dev/null || true
  fi
  clang --sysroot="$SYS" -O2 -fPIC -Wall -Wextra \
    -I"$SYS_EXTRA/root/usr/include" \
    -c "$ROOT/tools/mesa/nvk/hb_libelf_shim.c" -o "$SYS_EXTRA/hb_libelf_shim.o"
  llvm-ar rcs "$SYS_EXTRA/root/usr/lib/x86_64-linux-gnu/libhbelf.a" "$SYS_EXTRA/hb_libelf_shim.o"
  cat > "$SYS_EXTRA/pc/libelf.pc" <<EOF
prefix=$SYS_EXTRA/root/usr
libdir=$SYS_EXTRA/root/usr/lib/x86_64-linux-gnu
includedir=$SYS_EXTRA/root/usr/include

Name: libelf
Description: HobbyOS static -fPIC libelf shim for Mesa NVK
Version: 0.176
Libs: $SYS_EXTRA/root/usr/lib/x86_64-linux-gnu/libhbelf.a
Cflags: -I$SYS_EXTRA/root/usr/include
EOF

  local ZLIB_TAR="$ROOT/third_party/zlib-1.3.1/zlib-1.3.1.tar.gz"
  local ZLIB_SRC="$SYS_EXTRA/src/zlib-1.3.1"
  local ZLIB_A="$SYS_EXTRA/root/usr/lib/x86_64-linux-gnu/libhbz.a"
  if [ -f "$ZLIB_TAR" ] && [ ! -f "$ZLIB_A" ]; then
    say "building static -fPIC zlib 1.3.1 into $SYS_EXTRA"
    rm -rf "$ZLIB_SRC"
    mkdir -p "$ZLIB_SRC" "$SYS_EXTRA/src/zlib-obj"
    tar -xzf "$ZLIB_TAR" -C "$ZLIB_SRC" --strip-components=1
    local zobjs=()
    for zc in adler32 compress crc32 deflate gzclose gzlib gzread gzwrite \
              infback inffast inflate inftrees trees uncompr zutil; do
      local zo="$SYS_EXTRA/src/zlib-obj/${zc}.o"
      clang --sysroot="$SYS" -O2 -fPIC -DZ_HAVE_UNISTD_H \
        -c "$ZLIB_SRC/${zc}.c" -o "$zo"
      zobjs+=("$zo")
    done
    llvm-ar rcs "$ZLIB_A" "${zobjs[@]}"
    cp -f "$ZLIB_SRC/zlib.h" "$ZLIB_SRC/zconf.h" "$SYS_EXTRA/root/usr/include/"
  fi
  if [ -f "$ZLIB_A" ]; then
    cat > "$SYS_EXTRA/pc/zlib.pc" <<EOF
prefix=$SYS_EXTRA/root/usr
libdir=$SYS_EXTRA/root/usr/lib/x86_64-linux-gnu
includedir=$SYS_EXTRA/root/usr/include

Name: zlib
Description: HobbyOS static -fPIC zlib 1.3.1 for Mesa shader-cache
Version: 1.3.1
Libs: $ZLIB_A
Cflags: -I$SYS_EXTRA/root/usr/include
EOF
  fi
  say "sysroot overlay ok ($SYS_EXTRA)"
}

do_clc() {
  need_tools
  if [ -x "$HOST_TOOLS/bin/mesa_clc" ] && [ -x "$HOST_TOOLS/bin/vtn_bindgen2" ]; then
    say "host mesa_clc + vtn_bindgen2 already built at $HOST_TOOLS/bin"
    return 0
  fi
  say "building host-native mesa_clc + vtn_bindgen2 (log $NVK_WORK/clc.log)"
  rm -rf "$B_CLC" "$HOST_TOOLS"
  mkdir -p "$NVK_WORK"
  meson setup "$B_CLC" "$SRC" \
    --prefix="$HOST_TOOLS" --buildtype=release -Db_ndebug=true \
    -Dplatforms= -Dvulkan-drivers= -Dgallium-drivers= \
    -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Degl=disabled -Dglx=disabled \
    -Dinstall-mesa-clc=true -Dinstall-precomp-compiler=true \
    -Dmesa-clc=enabled -Dprecomp-compiler=enabled \
    -Dbuild-tests=false -Dvideo-codecs= -Dvulkan-layers= \
    > "$NVK_WORK/clc.log" 2>&1 || { tail -40 "$NVK_WORK/clc.log"; die "clc configure failed"; }
  ninja -C "$B_CLC" -j"$JOBS" >> "$NVK_WORK/clc.log" 2>&1 || { tail -40 "$NVK_WORK/clc.log"; die "clc build failed"; }
  meson install -C "$B_CLC" >> "$NVK_WORK/clc.log" 2>&1 || { tail -20 "$NVK_WORK/clc.log"; die "clc install failed"; }
  [ -x "$HOST_TOOLS/bin/mesa_clc" ] && [ -x "$HOST_TOOLS/bin/vtn_bindgen2" ] ||
    die "host mesa_clc or vtn_bindgen2 missing after install"
  say "host tools ready in $HOST_TOOLS/bin"
}

do_patch() {
  need_tools
  cp "$ROOT/tools/mesa/nvk/hb_present_stats.h" \
     "$ROOT/tools/mesa/nvk/hb_wsi_x11.h" \
     "$SRC/src/vulkan/wsi/"
  python3 "$ROOT/tools/mesa/nvk/patch_mesa.py" --src "$SRC"
}

build_shim_obj() {
  local obj="$NVK_WORK/hb_glibc231_shim.o"
  clang --sysroot="$SYS" -O2 -fPIC -Wall -Wextra -c \
    "$ROOT/tools/mesa/nvk/hb_glibc231_shim.c" -o "$obj"
  echo "$obj"
}

do_configure() {
  need_tools
  do_sysroot
  do_clc
  do_patch

  local SHIM_OBJ
  SHIM_OBJ="$(build_shim_obj)"

  local NF="$NVK_WORK/meson-native.ini"
  local ELF_INC="$SYS_EXTRA/root/usr/include"
  local CPU_ARCH="${NVK_CPU_ARCH:-x86-64-v3}"
  local LIBDRM_PC="$SYS_EXTRA/pc:$X11PC:$SYS/usr/lib/x86_64-linux-gnu/pkgconfig"
  local RPATH_FLAGS="'-L$X11DEV/lib', '-Wl,-rpath-link,$X11DEV/lib', '-Wl,--disable-new-dtags', '-Wl,-rpath,/CP/X11/lib:/CP/VK/lib', '-Wl,-z,nodelete'"

  cat > "$NF" <<EOF
[binaries]
c = ['clang', '--sysroot=$SYS']
cpp = ['clang++', '--sysroot=$SYS', '-stdlib=libc++', '-nostdinc++', '-isystem', '$LCXX/include/c++/v1']
ar = 'llvm-ar'
strip = 'llvm-strip'
pkg-config = 'pkg-config'
mesa_clc = '$HOST_TOOLS/bin/mesa_clc'
vtn_bindgen2 = '$HOST_TOOLS/bin/vtn_bindgen2'

[built-in options]
c_args = ['-g1', '-march=$CPU_ARCH', '-I$ELF_INC']
cpp_args = ['-g1', '-march=$CPU_ARCH', '-I$ELF_INC']
rust_args = ['-C', 'target-cpu=$CPU_ARCH']
c_link_args = ['-fuse-ld=lld', '-Wl,--build-id=sha1', '$SHIM_OBJ', '-Wl,--exclude-libs,libdrm.a:libelf.a:libhbz.a', $RPATH_FLAGS]
cpp_link_args = ['-fuse-ld=lld', '-Wl,--build-id=sha1', '$SHIM_OBJ', '-stdlib=libc++', '-L$LCXX/lib', '-static-libgcc', '-Wl,--as-needed', '-Wl,--exclude-libs,libc++.a:libc++abi.a:libunwind.a:libdrm.a:libelf.a:libhbz.a', '-lpthread', $RPATH_FLAGS]

[properties]
pkg_config_libdir = '$LIBDRM_PC'
EOF

  rm -rf "$B"
  say "configuring Mesa 26.2.6 NVK + Zink (CPU_ARCH=$CPU_ARCH, log $NVK_WORK/configure.log)"
  # Stay offline when subprojects/packagecache is pre-populated; allow downloads
  # on fresh build hosts unless MESA_WRAP_MODE / CARGO_NET_OFFLINE is explicitly set.
  local WRAP_MODE="${MESA_WRAP_MODE:-}"
  if [ -z "$WRAP_MODE" ]; then
    if [ -d "$SRC/subprojects/packagecache" ] && [ -n "$(ls -A "$SRC/subprojects/packagecache" 2>/dev/null)" ]; then
      WRAP_MODE="nodownload"
    else
      WRAP_MODE="default"
    fi
  fi
  if [ -z "${CARGO_NET_OFFLINE:-}" ]; then
    [ "$WRAP_MODE" = "nodownload" ] && export CARGO_NET_OFFLINE="true" || export CARGO_NET_OFFLINE="false"
  fi
  export PATH="$HOST_TOOLS/bin:$PATH"
  PKG_CONFIG_LIBDIR="$LIBDRM_PC" PKG_CONFIG_PATH= \
  meson setup "$B" "$SRC" --native-file "$NF" \
    --prefix="$PREFIX" --libdir=lib --buildtype=release -Db_ndebug=true \
    --wrap-mode="$WRAP_MODE" -Dallow-fallback-for=libdrm -Dlibdrm:default_library=static \
    -Dcpp_rtti=false \
    -Dplatforms=x11 \
    -Dvulkan-drivers=nouveau \
    -Dgallium-drivers=zink \
    -Dglx=dri -Dglvnd=disabled \
    -Dopengl=true -Dgles1=disabled -Dgles2=enabled -Degl=disabled -Dgbm=disabled \
    -Dllvm=disabled -Dmesa-clc=system \
    -Dshader-cache=enabled -Dzlib=enabled -Dzstd=disabled -Dexpat=disabled -Dxmlconfig=disabled \
    -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled \
    -Dspirv-tools=disabled -Dbuild-tests=false -Dvideo-codecs= -Dtools= -Dvulkan-layers= \
    -Dandroid-libbacktrace=disabled \
    > "$NVK_WORK/configure.log" 2>&1 || { tail -50 "$NVK_WORK/configure.log"; die "configure failed"; }
  grep -A16 -E '^  (Vulkan|OpenGL|Gallium)' "$NVK_WORK/configure.log" | head -30 || true

  # If libdrm was unpacked during meson setup, patch xf86drm.c right away and retry if needed
  python3 "$ROOT/tools/mesa/nvk/patch_mesa.py" --src "$SRC" >/dev/null
}

do_build() {
  need_tools
  [ -f "$B/build.ninja" ] || do_configure
  # Refresh headers/shim in case workspace files were edited
  cp "$ROOT/tools/mesa/nvk/hb_present_stats.h" \
     "$ROOT/tools/mesa/nvk/hb_wsi_x11.h" \
     "$SRC/src/vulkan/wsi/"
  build_shim_obj >/dev/null
  python3 "$ROOT/tools/mesa/nvk/patch_mesa.py" --src "$SRC"
  export PATH="$HOST_TOOLS/bin:$PATH"
  export CARGO_NET_OFFLINE="${CARGO_NET_OFFLINE:-true}"
  say "building Mesa NVK + Zink (log $NVK_WORK/build.log)"
  ninja -C "$B" -j"$JOBS" > "$NVK_WORK/build.log" 2>&1 || {
    grep -E 'error(:|\[)|undefined symbol' "$NVK_WORK/build.log" | head -40
    tail -30 "$NVK_WORK/build.log"
    die "build failed"
  }
  say "build ok"
}

do_stage() {
  rm -rf "$STAGE"
  DESTDIR="$STAGE" meson install -C "$B" --no-rebuild --skip-subprojects > "$NVK_WORK/install.log" 2>&1 || {
    tail -30 "$NVK_WORK/install.log"; die "install failed"
  }

  local LIBDIR="$STAGE$PREFIX/lib"
  local ICDDIR="$STAGE$PREFIX/share/vulkan/icd.d"

  # Dereference symlinks so NFS/FAT staging on HobbyOS works without symlink traps
  if [ -f "$LIBDIR/libGL.so.1.2.0" ]; then
    rm -f "$LIBDIR/libGL.so.1" "$LIBDIR/libGL.so"
    cp -f "$LIBDIR/libGL.so.1.2.0" "$LIBDIR/libGL.so.1"
    cp -f "$LIBDIR/libGL.so.1.2.0" "$LIBDIR/libGLX.so.0"
  elif [ -f "$LIBDIR/libGL.so.1" ]; then
    cp -Lf "$LIBDIR/libGL.so.1" "$LIBDIR/libGLX.so.0"
  fi
  if [ -d "$LIBDIR/dri" ]; then
    for d in "$LIBDIR"/dri/*.so; do
      [ -e "$d" ] || continue
      if [ -L "$d" ]; then
        cp -Lf "$d" "${d}.tmp" && mv "${d}.tmp" "$d"
      fi
    done
  fi

  for s in "$LIBDIR"/*.so* "$LIBDIR"/dri/*.so; do
    [ -f "$s" ] && llvm-strip --strip-debug "$s" || true
  done

  local json
  json=$(ls "$ICDDIR"/nouveau_icd*.json 2>/dev/null | head -1 || true)
  [ -n "$json" ] || die "nouveau_icd JSON missing in $ICDDIR"
  if [ "$json" != "$ICDDIR/nouveau_icd.x86_64.json" ]; then
    mv "$json" "$ICDDIR/nouveau_icd.x86_64.json"
  fi
  # Ensure library_path uses HobbyOS canonical /CP/VK/lib path
  python3 - "$ICDDIR/nouveau_icd.x86_64.json" <<'EOF'
import json, sys
p = sys.argv[1]
d = json.load(open(p))
d["ICD"]["library_path"] = "/CP/VK/lib/libvulkan_nouveau.so"
json.dump(d, open(p, "w"), indent=4)
EOF
  say "staged NVK + Zink into $STAGE$PREFIX"
}

audit_one() {
  local so="$1"
  local base
  base="$(basename "$so")"
  local bad=0
  echo "=== AUDIT $base ===" | tee -a "$NVK_WORK/audit.txt"
  readelf -dW "$so" | grep -E 'NEEDED|RPATH|RUNPATH|FLAGS_1' | tee -a "$NVK_WORK/audit.txt"

  # 1. Zero undefined symbols > GLIBC_2.31
  local maxv
  maxv=$(llvm-readelf --dyn-syms "$so" | sed -n 's/.*@GLIBC_\([0-9.]*\).*/\1/p' | sort -V | tail -1 || true)
  maxv="${maxv:-0.0}"
  echo "  max GLIBC_ undefined version: $maxv" | tee -a "$NVK_WORK/audit.txt"
  if [ "$(printf '%s\n2.31\n' "$maxv" | sort -V | tail -1)" != "2.31" ]; then
    say "FAIL $base: GLIBC_$maxv > 2.31"
    llvm-readelf --dyn-syms "$so" | grep -E '@GLIBC_2\.(3[2-9]|[4-9][0-9])' | head -20 | tee -a "$NVK_WORK/audit.txt"
    bad=1
  fi

  # Check non-GLIBC versioned symbols (e.g., GLIBCXX_, GCC_ > compatible)
  if llvm-readelf --dyn-syms "$so" | grep -E 'GLIBCXX_|CXXABI_' >/dev/null; then
    say "FAIL $base: libstdc++ C++ ABI symbol dependency leaked"
    bad=1
  fi

  # 2. Forbidden DT_NEEDED
  if readelf -dW "$so" | grep -E 'NEEDED.*(libdrm|libelf|libstdc\+\+|libc\+\+|libXxf86vm|libLLVM)' >/dev/null; then
    say "FAIL $base: forbidden DT_NEEDED leaked"
    bad=1
  fi
  if readelf -dW "$so" | grep 'RPATH.*/home/' >/dev/null; then
    say "FAIL $base: build-host RPATH leaked"
    bad=1
  fi

  # 3. PT_TLS <= 1664
  local tls_hex tls_dec
  tls_hex=$(readelf -lW "$so" | awk '$1 == "TLS" { print $6; exit }')
  if [ -n "$tls_hex" ]; then
    tls_dec=$((tls_hex))
    echo "  PT_TLS MemSiz: $tls_dec bytes (limit 1664)" | tee -a "$NVK_WORK/audit.txt"
    if [ "$tls_dec" -gt 1664 ]; then
      say "FAIL $base: PT_TLS $tls_dec > 1664"
      bad=1
    fi
  else
    echo "  PT_TLS MemSiz: 0 bytes" | tee -a "$NVK_WORK/audit.txt"
  fi

  # 4. -z nodelete (FLAGS_1 NODELETE)
  if ! readelf -dW "$so" | grep 'NODELETE' >/dev/null; then
    say "FAIL $base: missing DF_1_NODELETE (-z nodelete)"
    bad=1
  fi

  return "$bad"
}

do_audit() {
  local LIBDIR="$STAGE$PREFIX/lib"
  : > "$NVK_WORK/audit.txt"
  local bad=0
  for target in \
    "$LIBDIR/libvulkan_nouveau.so" \
    "$LIBDIR/libGL.so.1" \
    "$LIBDIR/libGLX.so.0" \
    "$LIBDIR"/libgallium-*.so \
    "$LIBDIR"/dri/*.so; do
    [ -f "$target" ] || continue
    audit_one "$target" || bad=1
  done
  [ -f "$LIBDIR/libvulkan_nouveau.so" ] || die "libvulkan_nouveau.so missing"
  [ -f "$LIBDIR/libGL.so.1" ] || die "libGL.so.1 missing"
  if ! nm -D --defined-only "$LIBDIR/libvulkan_nouveau.so" | grep 'vk_icdGetInstanceProcAddr' >/dev/null; then
    say "FAIL: libvulkan_nouveau.so missing vk_icdGetInstanceProcAddr export"
    bad=1
  fi
  if [ "$bad" -ne 0 ]; then
    die "audit failed (see $NVK_WORK/audit.txt)"
  fi
  say "ALL AUDITS PASSED (zero >GLIBC_2.31, PT_TLS <= 1664, NODELETE, RPATH clean)"
}

case "$STEP" in
  sysroot)   do_sysroot ;;
  clc)       do_clc ;;
  patch)     do_patch ;;
  configure) do_configure ;;
  build)     do_build ;;
  stage)     do_stage ;;
  audit)     do_audit ;;
  all)       do_configure; do_build; do_stage; do_audit ;;
  *)         die "unknown step '$STEP'" ;;
esac
